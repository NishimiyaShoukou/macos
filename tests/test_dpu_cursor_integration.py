#!/usr/bin/env python3
"""Integration tests for SC8280XP DPU 8.0 hardware cursor bridge (Power P2-A):
1. Compiles real board/gaokun3/native/GaokunDpuCursor.cpp under ASan+UBSan against host IOKit/XNU shims
   verifying default-OFF boot, gk-hw-cursor=1 opt-in, gk-hw-cursor=0 kill-switch, gaokun-landscape=0 fail-closed, topology
   mismatch fail-closed, seam-split update/hide, IORegistry GaokunDpuCursor, kern.gaokun_hw_cursor
   sysctl output, and runtime fault latching.
2. Verifies board/gaokun3/display/hw-cursor.patch applies cleanly to UniXNU GopFramebuffer after
   all preceding board display patches.
3. Verifies gk-hw-cursor is whitelisted in device_package.EXPERIMENTS and 0 B daily boot-args delta.
"""
from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device_package  # noqa: E402


SHIM_HEADERS = {
    "IOKit/IOLib.h": """#pragma once
#include <stdint.h>
#include <stdio.h>
#include <string.h>
extern "C" void IOLog(const char *fmt, ...);
extern "C" void IOSleep(unsigned ms);
""",
    "IOKit/IOLocks.h": """#pragma once
#include <mutex>
struct IOLock { std::mutex m; };
extern "C" IOLock *IOLockAlloc(void);
extern "C" void IOLockLock(IOLock *l);
extern "C" void IOLockUnlock(IOLock *l);
""",
    "libkern/c++/OSString.h": """#pragma once
#include <string>
struct OSString {
    std::string val;
    static OSString *withCString(const char *s) { return new OSString{s ? s : ""}; }
    void release() { delete this; }
};
""",
    "IOKit/IOService.h": """#pragma once
#include <libkern/c++/OSString.h>
struct IOService {
    static IOService *getPlatform();
    void setProperty(const char *k, OSString *v);
};
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "IOKit/IODeviceMemory.h": """#pragma once
#include <stdint.h>
typedef uint32_t IOOptionBits;
enum {
    kIOMapAnywhere = 0x1,
    kIOMapInhibitCache = 0x400,
    kIOMapWriteCombineCache = 0x800,
    kIOMapCacheMask = 0xf00,
    kIOMapReadOnly = 0x1000,
};
struct IOMemoryMap {
    void *va;
    uint64_t pa;
    uint64_t len;
    IOOptionBits opts;
    void *getVirtualAddress() const { return va; }
    uint64_t getPhysicalAddress() const { return pa; }
    uint64_t getLength() const { return len; }
    IOOptionBits getMapOptions() const { return opts; }
    void release();
};
struct IODeviceMemory {
    uint64_t pa;
    uint64_t len;
    static IODeviceMemory *withRange(uint64_t pa, uint64_t len);
    IOMemoryMap *map(IOOptionBits opts);
    void release();
};
""",
    "pexpert/pexpert.h": """#pragma once
#include <stddef.h>
extern "C" int PE_parse_boot_argn(const char *name, void *val, int max_len);
""",
    "kern/clock.h": """#pragma once
#include <stdint.h>
extern "C" uint64_t mach_absolute_time(void);
extern "C" void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
""",
    "sys/systm.h": "#pragma once\n#include <stdio.h>\n#include <string.h>\n",
    "sys/sysctl.h": """#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
struct sysctl_oid { const char *name; int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *); };
struct sysctl_req { char *out; size_t cap; size_t written; };
#define OID_AUTO -1
#define CTLTYPE_STRING 0x3
#define CTLFLAG_RD 0x80000000
#define CTLFLAG_LOCKED 0x00080000
static inline int SYSCTL_OUT(struct sysctl_req *r, const void *p, size_t n) {
    if (!r || !r->out || n > r->cap) return 12;
    memcpy(r->out, p, n);
    r->written = n;
    return 0;
}
extern struct sysctl_oid *gRegisteredCursorOid;
#define SYSCTL_PROC(parent, nbr, name, access, arg1, arg2, handler, fmt, descr) \\
    static struct sysctl_oid sysctl_##parent##_##name = {#name, handler}; \\
    struct sysctl_oid *gRegisteredCursorOid = &sysctl_##parent##_##name
""",
}

HARNESS_CPP = r"""
#include <algorithm>
#include <atomic>
#include <assert.h>
#include <chrono>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include <sys/sysctl.h>

#include "GaokunDpuCursor.h"
#include "GaokunDpuRoute.h"

static std::map<std::string, unsigned> gBootArgs;
static std::string gPropCursor;
static std::atomic<int> gLiveMaps{0};
static std::atomic<int> gMapCalls{0};
static std::atomic<int> gNonRoMapCalls{0};
static std::atomic<bool> gStallInitOnFirstMap{false};
static std::atomic<bool> gEnteredFirstMap{false};
static std::atomic<bool> gReleaseFirstMap{false};
static std::atomic<unsigned> gSleepCalls{0};
static uint64_t gTick = 1000000ULL;

static std::vector<uint32_t> gMdssMem(gaokun::dpu_cursor::kMdss0Len / 4U, 0U);
static std::vector<uint32_t> gDpuMem(gaokun::dpu_cursor::kDpu0CursorLen / 4U, 0U);
static std::vector<uint32_t> gVbifMem(gaokun::dpu_cursor::kVbifRtLen / 4U, 0U);
static std::vector<uint32_t> gSmmuGrMem(0x2000U / 4U, 0U);
static std::vector<uint32_t> gSmmuCbMem(0x100U / 4U, 0U);
static std::vector<uint8_t> gCarveoutMem(gaokun::dpu_cursor::kCarveoutSpanBytes, 0U);
static constexpr unsigned kTestSmmuCb = 12U;

static void resetHw(uint32_t mdssVer = gaokun::dpu_cursor::kExpectedMdssVer) {
    using namespace gaokun::dpu_cursor;
    std::fill(gMdssMem.begin(), gMdssMem.end(), 0U);
    std::fill(gDpuMem.begin(), gDpuMem.end(), 0U);
    std::fill(gVbifMem.begin(), gVbifMem.end(), 0U);
    std::fill(gSmmuGrMem.begin(), gSmmuGrMem.end(), 0U);
    std::fill(gSmmuCbMem.begin(), gSmmuCbMem.end(), 0U);
    std::fill(gCarveoutMem.begin(), gCarveoutMem.end(), 0U);
    gMdssMem[0] = mdssVer;
    gDpuMem[(kCtl0Base + kCtlTopOff) / 4U]        = 0xf0000000U;
    gDpuMem[(kCtl0Base + kCtlLayer0Off) / 4U]     = 0x01000005U;
    gDpuMem[(kCtl0Base + kCtlLayer1Off) / 4U]     = 0x01000028U;
    gDpuMem[(kCtl0Base + kCtlIntfActiveOff) / 4U] = kExpectedIntfActive;
    gDpuMem[(kCtl0Base + kCtlDscActiveOff) / 4U]  = kExpectedDscActive;
    gDpuMem[(kCtl0Base + kCtlFetchPipeOff) / 4U]  = kExpectedVigFetch;
    gDpuMem[(kMdpSplitDispEnOff) / 4U]            = 0x00000000U;
    gDpuMem[(kMdpIntrStatusOff) / 4U]             = 0x28000300U;
    gDpuMem[(kMdpDangerStatusOff) / 4U]           = 0x000000a0U;
    gDpuMem[(kLmBase[0] + kLmOpModeOff) / 4U]     = 0x00000000U;
    gDpuMem[(kLmBase[1] + kLmOpModeOff) / 4U]     = 0x80000000U;
    gDpuMem[(kLmBase[0] + kLmOutSizeOff) / 4U]    = kExpectedLmOutSize;
    gDpuMem[(kLmBase[1] + kLmOutSizeOff) / 4U]    = kExpectedLmOutSize;
    gDpuMem[(kLmBase[0] + kLmBlendOpOff) / 4U]    = kBlendOpOpaqueBoot;
    gDpuMem[(kLmBase[1] + kLmBlendOpOff) / 4U]    = kBlendOpOpaqueBoot;
    gDpuMem[(kLmBase[0] + kLmBlendConstOff) / 4U] = kConstAlphaOpaque;
    gDpuMem[(kLmBase[1] + kLmBlendConstOff) / 4U] = kConstAlphaOpaque;
    gDpuMem[(kVig1Base + kSsppOutXyOff) / 4U]     = kExpectedVig1OutXy;
    gDpuMem[(kCursorPipeBase + kSsppUbwcStaticOff) / 4U] = 0xc0000101U;
    gDpuMem[(kCursorPipeBase + kSsppFetchCfgOff) / 4U]   = 0x00000087U;
    gDpuMem[(kCursorPipeBase + kSsppDangerLutOff) / 4U]  = 0x0055aaffU;
    gDpuMem[(kCursorPipeBase + kSsppSafeLutOff) / 4U]    = 0x0000f000U;
    gDpuMem[(kCursorPipeBase + kSsppQosCtrlOff) / 4U]    = 0x00000001U;
    gDpuMem[(kCursorPipeBase + kSsppCreqLut0Off) / 4U]   = 0x44556677U;
    gDpuMem[(kCursorPipeBase + kSsppCreqLut1Off) / 4U]   = 0x00112233U;
    gDpuMem[(kCursorPipeBase + kSsppCdpCntlOff) / 4U]    = 0x00000000U;

    // VBIF_RT boot state.
    gVbifMem[kVbifVerOff / 4U]         = 0x50000000U;
    gVbifMem[kVbifAmemtypeOff[0] / 4U] = 0x00030003U;
    gVbifMem[kVbifAmemtypeOff[1] / 4U] = 0x00000000U;
    gVbifMem[kVbifInRdLim0Off / 4U]    = 0x00000010U;
    for (uint32_t lvl = 0U; lvl < kVbifQosLevels; ++lvl) {
        gVbifMem[(kVbifQosRpBaseOff + lvl * 8U) / 4U]  = 0x00030003U;
        gVbifMem[(kVbifQosLvlBaseOff + lvl * 8U) / 4U] = 0x00030003U;
    }

    // apps_smmu GR0/GR1 + exclusive MDSS0 CB12 (with sentinel TTBR0 that must NEVER be logged).
    gSmmuGrMem[0x20U / 4U] = 0x7c017ed4U; // IDR0
    gSmmuGrMem[0x24U / 4U] = 0x6000007fU; // IDR1
    gSmmuGrMem[0x28U / 4U] = 0x5111U;     // IDR2
    gSmmuGrMem[0x800U / 4U] = (1U << 31) | (gaokun::mdss::kMask << 16) | gaokun::mdss::kId;
    gSmmuGrMem[0xc00U / 4U] = kTestSmmuCb; // S2CR translation -> CB12
    gSmmuGrMem[(0x1000U + 4U * kTestSmmuCb) / 4U] = (1U << 16); // CBAR TYPE=1 (S1 bypass S2)
    gSmmuGrMem[(0x1800U + 4U * kTestSmmuCb) / 4U] = 1U;         // CBA2R VA64=1
    gSmmuCbMem[0x000U / 4U] = 1U;          // SCTLR.M=1
    gSmmuCbMem[0x010U / 4U] = 0x00000020U; // TCR2
    gSmmuCbMem[0x020U / 4U] = 0xdeadbeefU; // TTBR0 low sentinel (MUST NOT leak!)
    gSmmuCbMem[0x024U / 4U] = 0x00000001U; // TTBR0 high sentinel
    gSmmuCbMem[0x030U / 4U] = 0x00000019U; // TCR
    gSmmuCbMem[0x058U / 4U] = 0x00000000U; // FSR
}

extern "C" void IOLog(const char *, ...) {}
extern "C" void IOSleep(unsigned ms) {
    gSleepCalls.fetch_add(1U, std::memory_order_relaxed);
    std::this_thread::sleep_for(std::chrono::milliseconds(ms ? ms : 1U));
}
extern "C" IOLock *IOLockAlloc(void) { return new IOLock{}; }
extern "C" void IOLockLock(IOLock *l) { assert(l); l->m.lock(); }
extern "C" void IOLockUnlock(IOLock *l) { assert(l); l->m.unlock(); }
extern "C" uint64_t mach_absolute_time(void) { gTick += 240ULL; return gTick; }
extern "C" void absolutetime_to_nanoseconds(uint64_t a, uint64_t *r) { *r = a * 41ULL; }

extern "C" int PE_parse_boot_argn(const char *name, void *val, int max_len) {
    auto it = gBootArgs.find(name);
    if (it == gBootArgs.end()) return 0;
    if (max_len >= int(sizeof(unsigned))) *static_cast<unsigned *>(val) = it->second;
    return 1;
}

static IOService gPlatform;
static std::atomic<int> gPublishCalls{0};
IOService *IOService::getPlatform() { return &gPlatform; }
void IOService::setProperty(const char *k, OSString *v) {
    if (k && v && strcmp(k, "GaokunDpuCursor") == 0) {
        gPublishCalls.fetch_add(1, std::memory_order_relaxed);
        gPropCursor = v->val;
    }
}

void IOMemoryMap::release() { --gLiveMaps; delete this; }
IODeviceMemory *IODeviceMemory::withRange(uint64_t pa, uint64_t len) {
    gMapCalls.fetch_add(1, std::memory_order_relaxed);
    return new IODeviceMemory{pa, len};
}
IOMemoryMap *IODeviceMemory::map(IOOptionBits opts) {
    using namespace gaokun::dpu_cursor;
    if (gStallInitOnFirstMap.exchange(false, std::memory_order_acq_rel)) {
        gEnteredFirstMap.store(true, std::memory_order_release);
        while (!gReleaseFirstMap.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (!(opts & kIOMapReadOnly) || (opts & kIOMapCacheMask) != kIOMapInhibitCache) {
        gNonRoMapCalls.fetch_add(1, std::memory_order_relaxed);
    }
    void *va = nullptr;
    if (pa == kMdss0Base && len == kMdss0Len) va = gMdssMem.data();
    else if (pa == kDpu0Base && len == kDpu0CursorLen) va = gDpuMem.data();
    else if (pa == kVbifRtBase && len == kVbifRtLen) va = gVbifMem.data();
    else if (pa == gaokun::mdss::kAppsBase && len == 0x2000U) va = gSmmuGrMem.data();
    else if (pa == gaokun::mdss::kAppsBase + gaokun::mdss::kCbSpaceOff + kTestSmmuCb * gaokun::mdss::kCbStride &&
             len == 0x100U) va = gSmmuCbMem.data();
    else if (pa == kCarveoutSpanPa && len == kCarveoutSpanBytes) va = gCarveoutMem.data();
    if (!va) return nullptr;
    gLiveMaps.fetch_add(1, std::memory_order_relaxed);
    return new IOMemoryMap{va, pa, len, opts};
}
void IODeviceMemory::release() { delete this; }

extern "C" {
bool gaokun_hw_cursor_init(void);
bool gaokun_hw_cursor_enabled(void);
bool gaokun_hw_cursor_was_published(void);
bool gaokun_hw_cursor_faulted(void);
uint8_t gaokun_hw_cursor_update(const void *, const void *, uint64_t, uint64_t,
                                uint32_t, uint32_t, uint32_t, uint32_t,
                                uint32_t, uint32_t, int32_t, int32_t);
uint8_t gaokun_hw_cursor_stage(const void *, const void *, uint64_t, uint64_t,
                               uint32_t, uint32_t, uint32_t, uint32_t,
                               uint32_t, uint32_t, int32_t, int32_t);
void gaokun_hw_cursor_hide(void);
void gaokun_hw_cursor_stage_hide(void);
uint32_t gaokun_hw_cursor_take_pending_flush(void);
void gaokun_hw_cursor_flush_pending(void);
void gaokun_hw_cursor_note_diag(uint32_t);
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string mode = argv[1];
    using namespace gaokun::dpu_cursor;

    if (mode == "killswitch") {
        resetHw();
        gBootArgs["gaokun-landscape"] = 1U;
        gBootArgs["gk-hw-cursor"] = 0U;
        assert(!gaokun_hw_cursor_init());
        assert(!gaokun_hw_cursor_enabled());
        assert(gMapCalls == 0 && gLiveMaps == 0);
        char sbuf[256]{};
        sysctl_req req{sbuf, sizeof(sbuf), 0};
        assert(gRegisteredCursorOid->handler(gRegisteredCursorOid, nullptr, 0, &req) == 0);
        assert(strstr(sbuf, "en=0") != nullptr && strstr(sbuf, "rc=1") != nullptr);
        return 0;
    }

    if (mode == "default_off") {
        // No gk-hw-cursor boot-arg: default-OFF, zero MMIO/carveout maps, strictly 1-layer.
        resetHw();
        gBootArgs["gaokun-landscape"] = 1U;
        assert(!gaokun_hw_cursor_init());
        assert(!gaokun_hw_cursor_enabled());
        assert(!gaokun_hw_cursor_was_published());
        assert(gMapCalls == 0 && gLiveMaps == 0);
        char sbuf[256]{};
        sysctl_req req{sbuf, sizeof(sbuf), 0};
        assert(gRegisteredCursorOid->handler(gRegisteredCursorOid, nullptr, 0, &req) == 0);
        assert(strstr(sbuf, "en=0") != nullptr && strstr(sbuf, "rc=1") != nullptr);
        return 0;
    }

    if (mode == "non_landscape") {
        resetHw();
        gBootArgs["gk-hw-cursor"] = 1U;
        gBootArgs["gaokun-landscape"] = 0U;
        assert(!gaokun_hw_cursor_init());
        assert(!gaokun_hw_cursor_enabled());
        assert(gMapCalls == 0 && gLiveMaps == 0);
        return 0;
    }

    if (mode == "bad_topo") {
        resetHw(0x90000000U); // non-SC8280XP DPU
        gBootArgs["gk-hw-cursor"] = 1U;
        gBootArgs["gaokun-landscape"] = 1U;
        assert(!gaokun_hw_cursor_init());
        assert(!gaokun_hw_cursor_enabled());
        assert(gLiveMaps == 0); // all mappings cleanly released
        assert(gPropCursor.find("en=0 ok=0 rc=5") != std::string::npos);
        return 0;
    }

    if (mode == "active") {
        resetHw();
        gBootArgs["gk-hw-cursor"] = 1U; // explicit opt-in (default-OFF)
        gBootArgs["gaokun-landscape"] = 1U;
        assert(gaokun_hw_cursor_init());
        assert(gaokun_hw_cursor_enabled());
        assert(gaokun_hw_cursor_was_published());
        assert(!gaokun_hw_cursor_faulted());
        assert(gLiveMaps == 3); // MDSS0 + DPU0 + 2-slot WC carveout

        // Build a 64x64 cursor glyph and place it straddling the center seam ly=800 (px=800).
        std::vector<uint32_t> glyph(64U * 64U, 0U);
        for (uint32_t y = 4U; y < 36U; ++y)
            for (uint32_t x = 4U; x < 28U; ++x)
                glyph[y * 64U + x] = 0xff224466U;
        int tok = 42;
        assert(gaokun_hw_cursor_update(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 300, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCtl0Base + kCtlFetchPipeOff) / 4U] == 0x30008U);
        assert((gDpuMem[(kCtl0Base + kCtlLayerExt2Off[0]) / 4U] & kCtlExt2Mask) == 0x60U);
        assert((gDpuMem[(kCtl0Base + kCtlLayerExt2Off[1]) / 4U] & kCtlExt2Mask) == 0x60U);
        assert(gDpuMem[(kLmBase[0] + kLmBlendOpOff) / 4U] == kBlendOpCoverage);
        assert(gDpuMem[(kLmBase[1] + kLmBlendOpOff) / 4U] == kBlendOpCoverage);
        assert(gDpuMem[(kLmBase[0] + kLmOpModeOff) / 4U] == 0x00000000U);
        assert(gDpuMem[(kLmBase[1] + kLmOpModeOff) / 4U] == 0x80000000U);
        assert(gDpuMem[(kCursorPipeBase + kSsppOutXyOff) / 4U] == ((304U << 16) | 784U));
        assert(gDpuMem[(kCursorPipeBase + kSsppUbwcStaticOff) / 4U] == 0U);
        assert((gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] & kAllowedFlushMask) == kStageFlush);
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;

        // Pure move -> 0 extra rotations, SSPP_DMA3 pipe flush only.
        assert(gaokun_hw_cursor_update(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 320, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == kPipeFlushBit);
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;

        // Same-VBlank coalesced stage -> 0 CTL_FLUSH written until Layer 0 takes pending bits!
        assert(gaokun_hw_cursor_stage(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                      64U, 64U, 0U, 0U, 64U, 64U, 340, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == 0U);
        const uint32_t coal = gaokun_hw_cursor_take_pending_flush();
        assert(coal == kPipeFlushBit);
        gaokun_hw_cursor_flush_pending(); // must be a no-op after take_pending_flush
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == 0U);

        // Fallback flush path: stage without Layer-0 take -> flush_pending writes CTL_FLUSH.
        assert(gaokun_hw_cursor_stage(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                      64U, 64U, 0U, 0U, 64U, 64U, 360, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == 0U);
        gaokun_hw_cursor_flush_pending();
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == kPipeFlushBit);
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;

        char sbuf[448]{};
        sysctl_req req{sbuf, sizeof(sbuf), 0};
        assert(gRegisteredCursorOid->handler(gRegisteredCursorOid, nullptr, 0, &req) == 0);
        assert(strstr(sbuf, "en=1 ok=1 rc=0 vis=1 flt=0") != nullptr);
        assert(strstr(sbuf, "shows=1 hides=0 moves=3 rots=1 splits=4 coal=1 bdef=0") != nullptr);
        assert(strstr(sbuf, "uflt=0 mf=0 eg=0 cz=0") != nullptr);
        assert(strstr(sbuf, "d3=784,364") != nullptr);
        assert(strstr(sbuf, "glyph=24x32") != nullptr);

        // P1 #1 bridge check: glyph B (latch slot 1) -> move B (no VSync!) -> glyph C (slot 0) ->
        // glyph D before VSync MUST return DeferredBusy with bdef=1 and BOTH slots intact!
        std::vector<uint32_t> glyphB = glyph, glyphC = glyph, glyphD = glyph;
        glyphB[10U * 64U + 10U] = 0xff446688U;
        glyphC[10U * 64U + 10U] = 0xff88aaccU;
        glyphD[10U * 64U + 10U] = 0xffcceeffU;
        int tokB = 43, tokC = 44, tokD = 45;
        assert(gaokun_hw_cursor_update(&tokB, glyphB.data(), glyphB.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 360, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCursorPipeBase + kSsppSrc0AddrOff) / 4U] == kSlotPa[1]);
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U; // VSync latches slot[1] = B
        const std::vector<uint8_t> slot1SnapB(gCarveoutMem.begin() + kSlotBytes, gCarveoutMem.end());
        assert(gaokun_hw_cursor_update(&tokB, glyphB.data(), glyphB.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 370, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == kPipeFlushBit); // NO VSync yet!
        assert(gaokun_hw_cursor_update(&tokC, glyphC.data(), glyphC.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 370, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCursorPipeBase + kSsppSrc0AddrOff) / 4U] == kSlotPa[0]);
        assert(std::equal(slot1SnapB.begin(), slot1SnapB.end(), gCarveoutMem.begin() + kSlotBytes));
        const std::vector<uint8_t> slot0SnapC(gCarveoutMem.begin(), gCarveoutMem.begin() + kSlotBytes);
        assert(gaokun_hw_cursor_update(&tokD, glyphD.data(), glyphD.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 370, 780) == uint8_t(UpdateStatus::DeferredBusy));
        assert(std::equal(slot0SnapC.begin(), slot0SnapC.end(), gCarveoutMem.begin()));
        assert(std::equal(slot1SnapB.begin(), slot1SnapB.end(), gCarveoutMem.begin() + kSlotBytes));
        assert(gPropCursor.find("bdef=1") != std::string::npos);
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U; // VSync clears -> D lands in slot[1]
        assert(gaokun_hw_cursor_update(&tokD, glyphD.data(), glyphD.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 370, 780) == uint8_t(UpdateStatus::Ok));
        assert(gDpuMem[(kCursorPipeBase + kSsppSrc0AddrOff) / 4U] == kSlotPa[1]);
        assert(std::equal(slot0SnapC.begin(), slot0SnapC.end(), gCarveoutMem.begin()));
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;

        // Diagnostic counters (mapFail, cropZero, emptyGlyph) surface in sysctl & IORegistry.
        gaokun_hw_cursor_note_diag(1U);
        gaokun_hw_cursor_note_diag(2U);
        std::vector<uint32_t> emptyGlyph(64U * 64U, 0U);
        int emptyTok = 99;
        assert(gaokun_hw_cursor_update(&emptyTok, emptyGlyph.data(), emptyGlyph.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 360, 780) == uint8_t(UpdateStatus::Ok));
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;
        assert(gDpuMem[(kCtl0Base + kCtlFetchPipeOff) / 4U] == 0x30000U);
        assert(gDpuMem[(kLmBase[0] + kLmBlendOpOff) / 4U] == kBlendOpOpaqueBoot);
        assert(gDpuMem[(kLmBase[1] + kLmBlendOpOff) / 4U] == kBlendOpOpaqueBoot);
        memset(sbuf, 0, sizeof(sbuf));
        req = sysctl_req{sbuf, sizeof(sbuf), 0};
        assert(gRegisteredCursorOid->handler(gRegisteredCursorOid, nullptr, 0, &req) == 0);
        assert(strstr(sbuf, "uflt=0 mf=1 eg=1 cz=1") != nullptr);
        assert(gPropCursor.find("uflt=0 mf=1 eg=1 cz=1") != std::string::npos);

        // Re-show glyph, then staged hide + coalesced take -> detaches SSPP_DMA3 cleanly.
        assert(gaokun_hw_cursor_update(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 360, 780) == uint8_t(UpdateStatus::Ok));
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;
        gaokun_hw_cursor_stage_hide();
        assert(gDpuMem[(kCtl0Base + kCtlFetchPipeOff) / 4U] == 0x30000U);
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == 0U);
        assert(gaokun_hw_cursor_take_pending_flush() == kStageFlush);
        assert(gPropCursor.find("vis=0") != std::string::npos);
        assert(gPropCursor.find("hides=2") != std::string::npos);

        // Re-show, then inject INTF_1 underrun (BIT 26) -> auto-detaches DMA3 and latches fault!
        assert(gaokun_hw_cursor_update(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 320, 100) == uint8_t(UpdateStatus::Ok));
        gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] = 0U;
        gDpuMem[kMdpIntrStatusOff / 4U] |= (1U << 26);
        assert(gaokun_hw_cursor_update(&tok, glyph.data(), glyph.size() * 4ULL, 64U * 4ULL,
                                       64U, 64U, 0U, 0U, 64U, 64U, 325, 100) == uint8_t(UpdateStatus::Failed));
        assert(!gaokun_hw_cursor_enabled());
        assert(gaokun_hw_cursor_was_published());
        assert(gaokun_hw_cursor_faulted());
        assert(gDpuMem[(kCtl0Base + kCtlFetchPipeOff) / 4U] == 0x30000U);
        assert(gDpuMem[(kCtl0Base + kCtlLayerExt2Off[0]) / 4U] == 0U);
        assert(gDpuMem[(kCtl0Base + kCtlLayerExt2Off[1]) / 4U] == 0U);
        assert(gDpuMem[(kLmBase[0] + kLmBlendOpOff) / 4U] == kBlendOpOpaqueBoot);
        assert(gDpuMem[(kLmBase[1] + kLmBlendOpOff) / 4U] == kBlendOpOpaqueBoot);
        assert(gDpuMem[(kCtl0Base + kCtlFlushOff) / 4U] == kStageFlush);
        assert(gPropCursor.find("flt=1") != std::string::npos);
        assert(gPropCursor.find("uflt=1") != std::string::npos);
        // Post-fault teardown hide is a lock-free zero-MMIO, zero-IORegistry-churn no-op!
        const auto dpuAfterFault = gDpuMem;
        const int pubAfterFault = gPublishCalls.load(std::memory_order_relaxed);
        for (int i = 0; i < 8; ++i) {
            gaokun_hw_cursor_hide();
            gaokun_hw_cursor_stage_hide();
        }
        assert(gDpuMem == dpuAfterFault);
        assert(gPublishCalls.load(std::memory_order_relaxed) == pubAfterFault);
        assert(gaokun_hw_cursor_was_published() && gaokun_hw_cursor_faulted());
        return 0;
    }

    if (mode == "concurrent_init") {
        // #806 Blocker #3 regression: thread 2 calling gaokun_hw_cursor_init() while
        // thread 1 holds gInitState == 1 MUST wait for gInitState == 2 and return true!
        resetHw();
        gBootArgs["gk-hw-cursor"] = 1U;
        gBootArgs["gaokun-landscape"] = 1U;
        gStallInitOnFirstMap.store(true, std::memory_order_release);
        gEnteredFirstMap.store(false, std::memory_order_release);
        gReleaseFirstMap.store(false, std::memory_order_release);
        gSleepCalls.store(0U, std::memory_order_relaxed);
        bool r1 = false, r2 = false;
        std::thread t1([&]() { r1 = gaokun_hw_cursor_init(); });
        while (!gEnteredFirstMap.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        std::thread t2([&]() { r2 = gaokun_hw_cursor_init(); });
        while (gSleepCalls.load(std::memory_order_relaxed) == 0U) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        gReleaseFirstMap.store(true, std::memory_order_release);
        t1.join();
        t2.join();
        assert(r1 && r2);
        assert(gaokun_hw_cursor_enabled());
        assert(gLiveMaps.load() == 3);
        return 0;
    }

    if (mode == "diag_ro") {
        resetHw();
        gBootArgs["gaokun-landscape"] = 1U;
        gBootArgs["gk-hw-cursor"] = 2U;

        const auto mdssSnap = gMdssMem;
        const auto dpuSnap  = gDpuMem;
        const auto vbifSnap = gVbifMem;
        const auto grSnap   = gSmmuGrMem;
        const auto cbSnap   = gSmmuCbMem;
        const auto carvSnap = gCarveoutMem;

        // Must return false (CursorPlane NOT published, MaxNumLayers=1),
        // map strictly kIOMapReadOnly|kIOMapInhibitCache, unmap everything, and perform 0 writes.
        assert(!gaokun_hw_cursor_init());
        assert(!gaokun_hw_cursor_enabled());
        assert(gLiveMaps == 0);
        assert(gNonRoMapCalls == 0);
        assert(gMapCalls > 0);
        assert(gMdssMem == mdssSnap && gDpuMem == dpuSnap && gVbifMem == vbifSnap);
        assert(gSmmuGrMem == grSnap && gSmmuCbMem == cbSnap && gCarveoutMem == carvSnap);

        // IORegistry property has full RO readout and zero TTBR sentinel leaks.
        assert(gPropCursor.find("en=0 ok=0 rc=6 mode=diag hw=80000000 cap=1 valid=1") != std::string::npos);
        assert(gPropCursor.find("CTL top=f0000000 l=1000005/1000028") != std::string::npos);
        assert(gPropCursor.find("TOP split=0") != std::string::npos);
        assert(gPropCursor.find("VIG0 ") != std::string::npos && gPropCursor.find("DMA2 ") != std::string::npos);
        assert(gPropCursor.find("DMA3 ") != std::string::npos && gPropCursor.find("LM0 ") != std::string::npos);
        assert(gPropCursor.find("VBIF ok=1 ver=50000000 am=30003/0") != std::string::npos);
        assert(gPropCursor.find("SMMU DPU5 end=stable") != std::string::npos);
        assert(gPropCursor.find("DPU5B end=ready cb=12") != std::string::npos);
        assert(gPropCursor.find("deadbeef") == std::string::npos);

        // Rapid two-pass sysctl (< 50 ms) reuses exact snapshot without extra MMIO maps.
        const int mapsAfterBoot = gMapCalls.load();
        char sbuf1[2048]{};
        sysctl_req req1{sbuf1, sizeof(sbuf1), 0};
        assert(gRegisteredCursorOid->handler(gRegisteredCursorOid, nullptr, 0, &req1) == 0);
        assert(gMapCalls.load() == mapsAfterBoot);
        assert(strcmp(sbuf1, gPropCursor.c_str()) == 0);

        // Live desktop register update + >50 ms elapsed triggers fresh RO capture with 0 writes.
        gDpuMem[kMdpDangerStatusOff / 4U] = 0x12345678U;
        const auto dpuSnap2 = gDpuMem;
        gTick += 2000000ULL; // +82 ms
        char sbuf2[2048]{};
        sysctl_req req2{sbuf2, sizeof(sbuf2), 0};
        assert(gRegisteredCursorOid->handler(gRegisteredCursorOid, nullptr, 0, &req2) == 0);
        assert(gMapCalls.load() > mapsAfterBoot);
        assert(gLiveMaps == 0 && gNonRoMapCalls == 0);
        assert(gDpuMem == dpuSnap2 && gVbifMem == vbifSnap && gSmmuGrMem == grSnap && gSmmuCbMem == cbSnap);
        assert(strstr(sbuf2, "dng=12345678") != nullptr);
        assert(strstr(sbuf2, "deadbeef") == nullptr);
        return 0;
    }

    if (mode == "unknown_arg") {
        resetHw();
        gBootArgs["gaokun-landscape"] = 1U;
        gBootArgs["gk-hw-cursor"] = 3U;
        assert(!gaokun_hw_cursor_init());
        assert(!gaokun_hw_cursor_enabled());
        assert(gMapCalls == 0 && gLiveMaps == 0);
        return 0;
    }

    return 2;
}
"""


class DpuCursorIntegrationTest(unittest.TestCase):
    def test_kernel_bridge_modes_under_asan_ubsan(self):
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            inc = td / "inc"
            for rel, content in SHIM_HEADERS.items():
                dst = inc / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_text(content)

            # On x86_64/arm64 macOS host, replace arm64-only `dsb ld`/`dsb sy` with memory barrier in a tiny wrapper.
            src_orig = (ROOT / "board/gaokun3/native/GaokunDpuCursor.cpp").read_text()
            src_host = src_orig.replace(
                '__asm__ volatile("dsb ld" ::: "memory");',
                '__atomic_thread_fence(__ATOMIC_ACQUIRE);',
            ).replace(
                '__asm__ volatile("dsb sy" ::: "memory");',
                '__atomic_thread_fence(__ATOMIC_SEQ_CST);',
            )
            cursor_cpp = td / "GaokunDpuCursor_host.cpp"
            cursor_cpp.write_text(src_host)
            harness_cpp = td / "harness.cpp"
            harness_cpp.write_text(HARNESS_CPP)

            exe = td / "cursor_integration"
            cmd = [
                "clang++", "-std=c++17", "-O1", "-g",
                "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-fsanitize=address,undefined",
                "-pthread",
                f"-I{inc}",
                f"-I{ROOT / 'board/gaokun3/native'}",
                f"-I{ROOT / 'board/gaokun3/display'}",
                f"-I{ROOT / 'gpu/display'}",
                str(cursor_cpp), str(harness_cpp),
                "-o", str(exe),
            ]
            r = subprocess.run(cmd, capture_output=True, text=True)
            self.assertEqual(r.returncode, 0, msg=f"Compile failed:\n{r.stderr}\n{r.stdout}")

            for mode in ("default_off", "killswitch", "non_landscape", "bad_topo", "active", "concurrent_init", "diag_ro", "unknown_arg"):
                run = subprocess.run([str(exe), mode], capture_output=True, text=True)
                self.assertEqual(run.returncode, 0, msg=f"Mode {mode} failed:\n{run.stderr}\n{run.stdout}")

    def test_hw_cursor_patch_applies_cleanly_to_gop_framebuffer(self):
        gop_src = ROOT / ".build/src/UniXNU/drivers/GopFramebuffer"
        if not gop_src.is_dir():
            self.skipTest(".build/src/UniXNU/drivers/GopFramebuffer not present")
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp) / "GopFramebuffer"
            shutil.copytree(gop_src, stage, ignore=shutil.ignore_patterns(".git", "__pycache__"))
            Z = ROOT / "board/gaokun3"
            for patch in (
                "display/scale.patch",
                "display/landscape.patch",
                "display/producer-fence.patch",
                "display/hw-color.patch",
                "display/parallel-present.patch",
                "display/gpu-fence.patch",
                "display/frame-trace.patch",
                "display/interrupt-wake.patch",
                "display/live-rotate.patch",
                "display/swap-dispatch.patch",
                "display/dcvs-fence-complete.patch",
                "display/hw-cursor.patch",
            ):
                r = subprocess.run(
                    ["git", "apply", "--no-index", str(Z / patch)],
                    cwd=stage, capture_output=True, text=True,
                )
                self.assertEqual(r.returncode, 0, msg=f"Patch {patch} failed:\n{r.stderr}")
            nld = (stage / "NativeLegacyDisplay.cpp").read_text()
            for marker in (
                "gaokun_hw_cursor_init",
                "gaokun_hw_cursor_enabled",
                "gaokun_hw_cursor_was_published",
                "gaokun_hw_cursor_faulted",
                "gaokun_hw_cursor_update",
                "gaokun_hw_cursor_stage",
                "gaokun_hw_cursor_hide",
                "gaokun_hw_cursor_stage_hide",
                "gaokun_hw_cursor_flush_pending",
                "gaokun_hw_cursor_note_diag",
                "uint8_t validatedKind[8];",
                "uint8_t cursorBusyRetries;",
                "uint8_t postFaultL0L1Rejects;",
                "bool cursorFaultSynced;",
                "IOTimerEventSource *cursorFaultTimer;",
                "uint8_t cursorFaultBounceState;",
                "cursorFaultBounceFired",
                "cursorFaultBounceTick()",
                "initCursorFaultTimer()",
                "stopCursorFaultTimer()",
                "syncCursorFaultState()",
                'removeProperty("CursorPlane")',
                'setProperty("IOMFBSupportsHeadOfLineSwaps",kOSBooleanFalse)',
                'setProperty("IOMFBHotplugKeysChangedKey",kOSBooleanTrue)',
                "native_legacy_hotplug_notify(this,0)",
                "native_legacy_hotplug_notify(this,1)",
                "faultBounceBegin",
                "faultBounceTick",
                "faultBounceRecoverRearmFailure",
                "faultBounceCancel",
                "kFaultBounceDelayMs",
                "kFaultBounceReconnectMs",
                "GaokunDpuCursor: fault hotplug bounce complete (0->1)",
                "UpdateStatus::DeferredBusy",
                "if(cursorBusyRetries && timedKickDeferred && vsyncArmed)return;",
                "cursorBusyRetries<3U",
                "timedKickDeferred=true;",
                "timedKickDeferred=false;",
                "kMaxPostFaultL0L1Rejects",
                "isPostFaultL0L1ProbeReject",
                "kind==gaokun::dpu_cursor::SwapKind::Layer0AndCursorHide && !surfaces[1]",
                "validatedKindOf(request)",
                "addValidated(request,uint8_t(validatedSwapKind))",
                "mem->prepare(kIODirectionNone)",
                "mem->map(access)",
                "usedCopybackFallback",
                "GaokunDpuCursor: firstCall",
                "GaokunDpuCursor: mapFail",
                "GaokunDpuCursor: cropZero",
                'setProperty("CursorPlane",1ULL,32)',
                "IOMFBRGBSupportsCursorOnSCLregionKey",
                "IOMFBRGBMultiPlaneSupportKey",
                "IOMFBYUVSupportKey",
                "IOMFBYUV420UnSupported",
                "IOMFBYUVPackedUnSupported",
                "IOMFBSupportsICC",
                "MaxSrcRectWidthForPipe",
                "MaxSrcRectHeightForPipe",
                "8192ULL*4096ULL",
                "layer0RectSafeForCursorMode",
                "swapIsBlank(swapKind)",
                "const uint32_t fatalDrop=gaokun_hw_cursor_was_published()?(dropped & ~8U):dropped;",
                "if(!swap || fatalDrop)return kIOReturnUnsupported;",
            ):
                self.assertIn(marker, nld)
            # Verify post-fence paths NEVER re-read mutated request[+1148] (transaction->completed):
            # no classifySwapRequest helper, and programCursorLayer never touches kRequestMasks.
            self.assertNotIn("classifySwapRequest", nld)
            pcl_pos = nld.index("static gaokun::dpu_cursor::UpdateStatus programCursorLayer(")
            acl_pos = nld.index("static gaokun::dpu_cursor::UpdateStatus applyCursorLayer(", pcl_pos)
            pcl_code = "\n".join(
                ln for ln in nld[pcl_pos:acl_pos].splitlines()
                if not ln.lstrip().startswith("//")
            )
            self.assertNotIn("kRequestMasks", pcl_code)
            # Verify collectCompletionReports() masks kRequestDropReasons bit 3 (0x8)
            # whenever 2-layer cursor contract was published at boot (even after fault latch)
            # so in-flight & teardown swaps never fail completion reports.
            ccr_pos = nld.index("IOReturn collectCompletionReports(")
            fd_pos = nld.index("const uint32_t fatalDrop=gaokun_hw_cursor_was_published()?(dropped & ~8U):dropped;")
            self.assertGreater(fd_pos, ccr_pos)
            self.assertLess(fd_pos - ccr_pos, 420)
            # Verify CursorPlane & IOMFBNumLayers are published inside publishDisplayAttributes()
            # (before registerService() runs), while fault-only fallback properties are NEVER set on healthy boot.
            pub_pos = nld.index("bool publishDisplayAttributes(")
            pub_end = nld.index("void publishDisplayContainer(", pub_pos)
            pub_body = nld[pub_pos:pub_end]
            cp_pos = nld.index('setProperty("CursorPlane",1ULL,32)')
            self.assertGreater(cp_pos, pub_pos)
            self.assertNotIn("IOMFBSupportsHeadOfLineSwaps", pub_body)
            self.assertNotIn("IOMFBHotplugKeysChangedKey", pub_body)
            # Verify deferred hotplug bounce never fires synchronously inside syncCursorFaultState()
            # and never gets cancelled mid-bounce by cancelSwapsAfterTimeout().
            sync_pos = nld.index("void syncCursorFaultState()")
            sync_end = nld.index("uint64_t validatedMachAt(", sync_pos)
            self.assertNotIn("native_legacy_hotplug_notify", nld[sync_pos:sync_end])
            csto_pos = nld.index("bool cancelSwapsAfterTimeout() override {")
            csto_end = nld.index("IOReturn collectCompletionReports(", csto_pos)
            self.assertNotIn("cursorFaultTimer", nld[csto_pos:csto_end])
            # Verify clean timer cancellation & release in BOTH stop() (including work-loop revoke) and free().
            free_pos = nld.index("void free() override {")
            stop_pos = nld.index("void stop(IOService *provider) override {", free_pos)
            ann_pos = nld.index("void announcePoweredByFirmware()", stop_pos)
            self.assertIn("stopCursorFaultTimer();", nld[free_pos:stop_pos])
            self.assertIn("d->cursorFaultTimer->cancelTimeout();", nld[stop_pos:ann_pos])
            self.assertIn("faultBounceCancel(d->cursorFaultBounceState);", nld[stop_pos:ann_pos])
            self.assertIn("stopCursorFaultTimer();", nld[stop_pos:ann_pos])
            # Verify GaokunPackedBus.inc coalesces pending cursor flush into Layer-0 CTL_FLUSH.
            packed_bus = (ROOT / "gpu/native/GaokunPackedBus.inc").read_text()
            self.assertIn("gaokun_hw_cursor_take_pending_flush", packed_bus)
            self.assertIn("0x020200c0U", packed_bus)

    def test_boot_arg_whitelist_and_zero_daily_budget_delta(self):
        self.assertIn("gk-hw-cursor", device_package.EXPERIMENTS)
        self.assertEqual(device_package.options("gk-hw-cursor=0"), {"gk-hw-cursor": "0"})
        self.assertEqual(device_package.options("gk-hw-cursor=1"), {"gk-hw-cursor": "1"})
        self.assertEqual(device_package.options("gk-hw-cursor=2"), {"gk-hw-cursor": "2"})
        with self.assertRaises(ValueError):
            device_package.options("gk-hw-cursor=3")
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        self.assertNotIn("gk-hw-cursor", daily)
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertNotIn("gk-hw-cursor", profile)


if __name__ == "__main__":
    unittest.main()
