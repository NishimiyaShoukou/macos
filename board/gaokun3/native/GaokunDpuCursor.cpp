// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) DPU 8.0 single-pipe source-split SSPP_DMA3 Layer-1 hardware cursor bridge.
//
// Default-OFF on GK3_MAIN (0 B added to daily boot-args / GaokunProfile.def):
//   - Opt-in: `gk-hw-cursor=1` enables the DMA3 Layer-1 cursor. With the boot-arg
//     omitted (or `gk-hw-cursor=0`) nothing is mapped before returning, so
//     NativeLegacyDisplay stays strictly 1-layer with SkyLight's SW cursor.
//     Default-OFF because under the current `vmm-present=1` board config SkyLight
//     (SLCADisplay::supports_hardware_cursor) keeps the HW cursor pinned after a
//     runtime fault, so the SW pointer only returns after a WindowServer restart.
//   - Strictly read-only diagnostic mode: `gk-hw-cursor=2` maps MDSS0, DPU0,
//     VBIF_RT, and apps_smmu with `kIOMapReadOnly` only, performs zero MMIO
//     writes, never publishes CursorPlane (MaxNumLayers=1), immediately unmaps
//     all windows, and exposes the register + SMMU readout via `kern.gaokun_hw_cursor`.
//   - Requires `gaokun-landscape=1` and exact SC8280XP DPU 8.0 source-split dual-LM
//     topology (VIG1.OUT_XY=0x320, LM_1 SPLIT_LEFT_RIGHT=1); fails closed to 1-layer
//     on any mismatch, runtime topology fault, or new INTF_1/2 underrun.
//   - Pure integer 90 deg CW glyph rotation (-mgeneral-regs-only, zero FP/NEON)
//     into the 2 x 128 KiB Write-Combined carveout [0xc81c0000, 0xc8200000)
//     strictly inside the VIG0/1-proven Stage-2 CB126 32 MiB span.
//   - Exposes `GaokunDpuCursor` IORegistry property and read-only sysctl
//     `kern.gaokun_hw_cursor`.
#include "GaokunDpuCursor.h"
#include "GaokunDpuProbe.h"
#include "GaokunDpuRoute.h"
#include "GaokunDsiProbe.h"
#include "GaokunDpuPacked.h"
#include "GaokunDpuUbwcRot.h"
#include "GaokunDpuPcc.h"
#include "GaokunBootArgs.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
extern "C" {
#include <sys/sysctl.h>
}

// Compile-time Single Source of Truth cross-checks against existing display headers.
static_assert(gaokun::dpu_cursor::kMdss0Base == GaokunDpuProbe::kMdss0Base,
              "MDSS0 base mismatch");
static_assert(gaokun::dpu_cursor::kDpu0Base == GaokunDpuProbe::kDpu0Base,
              "DPU0 base mismatch");
static_assert(gaokun::dpu_cursor::kCtl0Base == GaokunDpuProbe::kCtlBase,
              "CTL0 base mismatch");
static_assert(gaokun::dpu_cursor::kCtlFlushOff == GaokunDpuProbe::kCtlFlushRegOff,
              "CTL_FLUSH offset mismatch");
static_assert(gaokun::dpu_cursor::kCtlFetchPipeOff == GaokunDpuProbe::kCtlFetchPipeOff,
              "CTL_FETCH_PIPE_ACTIVE offset mismatch");
static_assert(gaokun::dpu_cursor::kSlotPa[0] >=
                  gaokun::dpu_ubwc_rot::fullUbwcBase(0U) + gaokun::ubwc4::kGaokunLandscapeLayout.totalBytes16K,
              "cursor carveout overlaps landscape UBWC4 slot 0");
static_assert(gaokun::dpu_cursor::kSlotPa[0] >=
                  gaokun::dpu_ubwc_rot::fullUbwcBase(1U) + gaokun::ubwc4::kGaokunLandscapeLayout.totalBytes16K,
              "cursor carveout overlaps landscape UBWC4 slot 1");
static_assert(gaokun::dpu_cursor::kSlotPa[0] >=
                  gaokun::dpu_ubwc_rot::fullUbwcBase(1U) + gaokun::ubwc4::kGaokunPortraitLayout.totalBytes16K,
              "cursor carveout overlaps portrait UBWC4 slot 1");
static_assert(gaokun::dpu_cursor::kSlotPa[0] >= gaokun::packed::plane(2U),
              "cursor carveout overlaps RGB565 planes");
static_assert(gaokun::dpu_cursor::kSlotPa[0] >=
                  GaokunDsiProbe::kCarveoutBase + 1600U * 2560U * 4U,
              "cursor carveout overlaps UEFI boot GOP framebuffer");
static_assert(gaokun::dpu_cursor::kSlotPa[1] + gaokun::dpu_cursor::kSlotBytes ==
                  gaokun::dpu_cursor::kStage2ProvenEnd &&
                  gaokun::dpu_cursor::kStage2ProvenEnd <= GaokunDsiProbe::kCarveoutEnd,
              "cursor carveout must stay inside Stage-2 CB126 proven 32 MiB span");
static_assert((gaokun::dpu_cursor::kAllowedFlushMask & gaokun::dpu_pcc::kCtlFlushDsppBit) == 0U,
              "cursor flush mask overlaps DSPP PCC flush bit");
static_assert(gaokun::dpu_cursor::kAllowedFlushMask == 0x020200c0U,
              "cursor flush mask must match GaokunPackedBus coalescing mask");

extern "C" {
bool gaokun_hw_cursor_init(void);
bool gaokun_hw_cursor_enabled(void);
bool gaokun_hw_cursor_was_published(void);
bool gaokun_hw_cursor_faulted(void);
uint8_t gaokun_hw_cursor_update(const void *surfaceId, const void *srcPixels,
                                uint64_t srcBytes, uint64_t srcStride,
                                uint32_t srcW, uint32_t srcH,
                                uint32_t cropX, uint32_t cropY,
                                uint32_t cropW, uint32_t cropH,
                                int32_t panelX, int32_t panelY);
uint8_t gaokun_hw_cursor_stage(const void *surfaceId, const void *srcPixels,
                               uint64_t srcBytes, uint64_t srcStride,
                               uint32_t srcW, uint32_t srcH,
                               uint32_t cropX, uint32_t cropY,
                               uint32_t cropW, uint32_t cropH,
                               int32_t panelX, int32_t panelY);
void gaokun_hw_cursor_hide(void);
void gaokun_hw_cursor_stage_hide(void);
uint32_t gaokun_hw_cursor_take_pending_flush(void);
void gaokun_hw_cursor_flush_pending(void);
void gaokun_hw_cursor_note_diag(uint32_t kind);
}

namespace {
using namespace gaokun::dpu_cursor;

struct ScopedMmio {
    IOMemoryMap *map = nullptr;
    uint32_t len = 0U;
    bool writable = false;

    bool open(uint32_t phys, uint32_t bytes, bool rw) {
        if (map) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
        if (!mem) return false;
        const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache |
                                  (rw ? 0U : kIOMapReadOnly);
        IOMemoryMap *m = mem->map(opts);
        mem->release();
        if (!m || !m->getVirtualAddress() || m->getPhysicalAddress() != phys ||
            m->getLength() != bytes ||
            (m->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache ||
            (!rw && !(m->getMapOptions() & kIOMapReadOnly))) {
            if (m) m->release();
            return false;
        }
        map = m;
        len = bytes;
        writable = rw;
        return true;
    }

    void close() {
        if (map) {
            map->release();
            map = nullptr;
        }
        len = 0U;
        writable = false;
    }

    uint32_t read(uint32_t off) const {
        if (!map || (off & 3U) != 0U || uint64_t(off) + 4ULL > len) return UINT32_MAX;
        const uint32_t v = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress())[off / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    void write(uint32_t off, uint32_t val) {
        if (!map || !writable || !cursorWriteAllowed(off, val)) return;
        reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress())[off / 4U] = val;
    }

    static void barrier() {
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

// Strictly read-only RAII MMIO window for `gk-hw-cursor=2` diagnostic probe.
// Has no write() method and refuses any mapping without kIOMapReadOnly.
struct ScopedRoBus {
    IOMemoryMap *window = nullptr;
    uint32_t len = 0U;

    ScopedRoBus() = default;
    ScopedRoBus(const ScopedRoBus &) = delete;
    ScopedRoBus &operator=(const ScopedRoBus &) = delete;
    ~ScopedRoBus() { close(); }

    bool map(uint32_t phys, uint32_t bytes) {
        close();
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
        if (!mem) return false;
        IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
        mem->release();
        if (!m || !m->getVirtualAddress() || m->getPhysicalAddress() != phys ||
            m->getLength() != bytes ||
            (m->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache ||
            !(m->getMapOptions() & kIOMapReadOnly)) {
            if (m) m->release();
            return false;
        }
        window = m;
        len = bytes;
        return true;
    }

    void close() {
        if (window) {
            window->release();
            window = nullptr;
        }
        len = 0U;
    }

    uint32_t read(uint32_t off) const {
        if (!window || (off & 3U) != 0U || uint64_t(off) + 4ULL > len) return UINT32_MAX;
        const uint32_t v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[off / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
};

struct ScopedCarveout {
    IOMemoryMap *map = nullptr;
    volatile void *slotVa[2]{nullptr, nullptr};

    bool open() {
        if (map) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(kCarveoutSpanPa, kCarveoutSpanBytes);
        if (!mem) return false;
        IOMemoryMap *m = mem->map(kIOMapAnywhere | kIOMapWriteCombineCache);
        mem->release();
        if (!m || !m->getVirtualAddress() ||
            m->getPhysicalAddress() != kCarveoutSpanPa ||
            m->getLength() < kCarveoutSpanBytes) {
            if (m) m->release();
            return false;
        }
        auto *base = reinterpret_cast<volatile uint8_t *>(m->getVirtualAddress());
        map = m;
        slotVa[0] = base;
        slotVa[1] = base + kSlotBytes;
        return true;
    }

    void close() {
        if (map) {
            map->release();
            map = nullptr;
        }
        slotVa[0] = nullptr;
        slotVa[1] = nullptr;
    }
};

IOLock *gLock = nullptr;
volatile uint32_t gInitState = 0U;   // 0=uninit, 1=in-progress, 2=done
volatile uint32_t gReady = 0U;       // 1 iff enabled & hardware capable
volatile uint32_t gDiagMode = 0U;    // 1 iff gk-hw-cursor=2 strictly RO probe
volatile uint32_t gFaultLatched = 0U;
volatile uint32_t gBootReason = 0U;  // 0=ok, 1=killswitch, 2=non-landscape, 3=lock, 4=map, 5=topo, 6=diag-ro
volatile uint32_t gPendingFlush = 0U; // fast-path mirror of gCtrl.pendingFlush (lock-free 0 check)

ScopedMmio gMdss{};        // protected by gLock
ScopedMmio gDpu{};         // protected by gLock
ScopedCarveout gSlots{};   // protected by gLock
ProbeSnapshot gProbe{};    // protected by gLock
Controller gCtrl{};        // protected by gLock
uint32_t gFaultLogs = 0U;  // protected by gLock
uint32_t gEmptyLogs = 0U;  // protected by gLock
uint32_t gPublishSkip = 0U;
char gDiagText[2048]{};    // protected by gLock
uint64_t gDiagLastNs = 0ULL; // protected by gLock (monotonic ns of last RO diag capture)
DiagSnapshot gDiagSnap{};  // protected by gLock
gaokun::mdss::Snapshot gSmmuSnap{}; // protected by gLock (off-stack: ~2.7 KiB)

static uint64_t monotonicNowNs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

void publishStringLocked(const char *str) {
    IOService *plat = IOService::getPlatform();
    if (!plat || !str) return;
    if (OSString *s = OSString::withCString(str)) {
        plat->setProperty("GaokunDpuCursor", s);
        s->release();
    }
}

__attribute__((noinline)) void captureDiagLocked() {
    gDiagSnap = DiagSnapshot{};
    char smmuLine[128]{};
    char bankLine[128]{};

    {
        ScopedRoBus mdss{};
        ScopedRoBus dpu{};
        ScopedRoBus vbif{};
        if (mdss.map(kMdss0Base, kMdss0Len)) {
            const uint32_t ver = mdss.read(kMdssHwVerOff);
            gDiagSnap.mdssHwVer = ver;
            if (ver == kExpectedMdssVer && dpu.map(kDpu0Base, kDpu0CursorLen)) {
                const bool vbifOk = vbif.map(kVbifRtBase, kVbifRtLen);
                (void)probeDiag(mdss, dpu, vbifOk ? &vbif : nullptr, gDiagSnap);

                gaokun::mdss::Report smmuRep{};
                ScopedRoBus gr{}, cb1{}, cb2{};
                const char *sState = gSmmuSnap.capture(gr, smmuRep);
                smmuRep.format(sState, smmuLine, sizeof(smmuLine));
                if (strcmp(sState, "stable") == 0) {
                    gaokun::mdss::BankReport bankRep{};
                    const char *bState = gSmmuSnap.inspectBank(gr, cb1, cb2, smmuRep, bankRep);
                    bankRep.format(bState, bankLine, sizeof(bankLine));
                }
            }
        }
    } // All ScopedRoBus mappings released before formatting or returning.

    (void)formatDiagSummary(gDiagSnap, smmuLine, bankLine, gDiagText, sizeof(gDiagText));
    gDiagLastNs = monotonicNowNs();
    publishStringLocked(gDiagText);
}

void logDiagLines(const char *text) {
    if (!text) return;
    const char *p = text;
    while (*p) {
        const char *nl = strchr(p, '\n');
        const size_t n = nl ? size_t(nl - p) : strlen(p);
        char line[240];
        const size_t copy = n < sizeof(line) - 1U ? n : sizeof(line) - 1U;
        memcpy(line, p, copy);
        line[copy] = '\0';
        IOLog("GaokunDpuCursor: %s\n", line);
        if (!nl) break;
        p = nl + 1;
    }
}

void formatSummaryLocked(char *buf, size_t cap) {
    const uint32_t ready = __atomic_load_n(&gReady, __ATOMIC_ACQUIRE);
    const uint32_t reason = __atomic_load_n(&gBootReason, __ATOMIC_RELAXED);
    const bool vis = gCtrl.currentValid && gCtrl.current.visible();
    snprintf(buf, cap,
             "en=%u ok=%u rc=%u vis=%u flt=%u hw=%x ctl=%x/%x/%x "
             "shows=%u hides=%u moves=%u rots=%u splits=%u coal=%u bdef=%u noop=%u fb=%u err=%u uflt=%u "
             "mf=%u eg=%u cz=%u slot=%u pos=%d,%d d3=%u,%u glyph=%ux%u rotUs=%u/%u",
             ready,
             gProbe.capable ? 1U : 0U,
             reason,
             vis ? 1U : 0U,
             gCtrl.faultLatched ? 1U : 0U,
             gProbe.mdssHwVer,
             gProbe.ctlIntfActive, gProbe.ctlDscActive, gProbe.ctlFetchPipe,
             gCtrl.shows, gCtrl.hides, gCtrl.moves, gCtrl.rots,
             gCtrl.splitHits, gCtrl.coalesced, gCtrl.busyDefers, gCtrl.noOps, gCtrl.fallbacks, gCtrl.errs,
             gCtrl.underrunFaults,
             gCtrl.mapFails, gCtrl.emptyGlyphs, gCtrl.cropZeros,
             unsigned(gCtrl.queuedSlot),
             int(gCtrl.lastPanelX), int(gCtrl.lastPanelY),
             vis ? unsigned(gCtrl.current.outX) : 0U,
             vis ? unsigned(gCtrl.current.outY) : 0U,
             unsigned(gCtrl.cachedGlyph.w), unsigned(gCtrl.cachedGlyph.h),
             gCtrl.lastRotUs, gCtrl.maxRotUs);
}

__attribute__((noinline)) void publishLocked() {
    char buf[448];
    formatSummaryLocked(buf, sizeof(buf));
    publishStringLocked(buf);
}

int sysctlHwCursor(struct sysctl_oid *, void *, int, struct sysctl_req *req) {
    if (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) != 2U || !gLock) {
        char buf[128];
        snprintf(buf, sizeof(buf), "en=0 ok=0 rc=%u vis=0 flt=0",
                 __atomic_load_n(&gBootReason, __ATOMIC_RELAXED));
        return SYSCTL_OUT(req, buf, strlen(buf) + 1U);
    }
    if (__atomic_load_n(&gDiagMode, __ATOMIC_ACQUIRE) != 0U) {
        // Refresh RO snapshot at most once per 50 ms so two-pass sysctl(3)
        // (size probe followed immediately by read) always sees identical length.
        constexpr uint64_t kDiagMinRefreshNs = 50000000ULL;
        char local[sizeof(gDiagText)];
        IOLockLock(gLock);
        const uint64_t nowNs = monotonicNowNs();
        if (gDiagText[0] == '\0' || nowNs < gDiagLastNs ||
            (nowNs - gDiagLastNs) >= kDiagMinRefreshNs) {
            captureDiagLocked();
        }
        const size_t n = strlen(gDiagText);
        memcpy(local, gDiagText, n + 1U);
        IOLockUnlock(gLock);
        return SYSCTL_OUT(req, local, n + 1U);
    }
    char buf[448];
    IOLockLock(gLock);
    formatSummaryLocked(buf, sizeof(buf));
    IOLockUnlock(gLock);
    return SYSCTL_OUT(req, buf, strlen(buf) + 1U);
}

} // namespace

SYSCTL_PROC(_kern, OID_AUTO, gaokun_hw_cursor,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlHwCursor, "A",
            "SC8280XP DPU 8.0 SSPP_DMA3 Layer-1 hardware cursor telemetry");

extern "C" bool gaokun_hw_cursor_init(void) {
    uint32_t cur = __atomic_load_n(&gInitState, __ATOMIC_ACQUIRE);
    if (cur == 2U) {
        return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0U &&
               __atomic_load_n(&gFaultLatched, __ATOMIC_ACQUIRE) == 0U;
    }

    uint32_t expected = 0U;
    if (!__atomic_compare_exchange_n(&gInitState, &expected, 1U, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        // Another caller holds the init token (gInitState == 1): wait boundedly
        // until initialization completes (gInitState == 2) instead of returning false.
        for (unsigned tries = 0U; tries < 1000U; ++tries) {
            cur = __atomic_load_n(&gInitState, __ATOMIC_ACQUIRE);
            if (cur == 2U) {
                return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0U &&
                       __atomic_load_n(&gFaultLatched, __ATOMIC_ACQUIRE) == 0U;
            }
            IOSleep(1U);
        }
        return false;
    }

    unsigned arg = 0U; // Default-OFF (0 B daily boot-args delta); 1=opt-in, 0=off, 2=RO diag.
    const bool hasArg = GK_BOOT_ARG("gk-hw-cursor", &arg, sizeof(arg));
    unsigned land = 0U;
    (void)GK_BOOT_ARG("gaokun-landscape", &land, sizeof(land));

    if (arg == 0U) {
        __atomic_store_n(&gBootReason, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
        if (hasArg) IOLog("GaokunDpuCursor: disabled via gk-hw-cursor=0\n");
        else IOLog("GaokunDpuCursor: disabled by default (set gk-hw-cursor=1 to enable)\n");
        return false;
    }
    if (arg == 2U) {
        gLock = IOLockAlloc();
        if (!gLock) {
            __atomic_store_n(&gBootReason, 3U, __ATOMIC_RELEASE);
            __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
            return false;
        }
        IOLockLock(gLock);
        __atomic_store_n(&gBootReason, 6U, __ATOMIC_RELEASE);
        __atomic_store_n(&gDiagMode, 1U, __ATOMIC_RELEASE);
        captureDiagLocked();
        logDiagLines(gDiagText);
        IOLockUnlock(gLock);
        __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
        return false; // Strictly read-only: never publish CursorPlane (MaxNumLayers=1).
    }
    if (arg != 1U) {
        __atomic_store_n(&gBootReason, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
        IOLog("GaokunDpuCursor: disabled via unknown gk-hw-cursor=%u\n", arg);
        return false;
    }
    if (land != 1U) {
        __atomic_store_n(&gBootReason, 2U, __ATOMIC_RELEASE);
        __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
        IOLog("GaokunDpuCursor: disabled (gaokun-landscape=%u != 1)\n", land);
        return false;
    }

    gLock = IOLockAlloc();
    if (!gLock) {
        __atomic_store_n(&gBootReason, 3U, __ATOMIC_RELEASE);
        __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
        return false;
    }

    IOLockLock(gLock);
    gCtrl = Controller{};
    gProbe = ProbeSnapshot{};
    gFaultLogs = 0U;
    gEmptyLogs = 0U;
    gPublishSkip = 0U;

    const bool mapped = gMdss.open(kMdss0Base, kMdss0Len, false) &&
                        gDpu.open(kDpu0Base, kDpu0CursorLen, true) &&
                        gSlots.open();
    bool ok = false;
    if (mapped) {
        ok = probeHardware(gMdss, gDpu, gProbe);
        if (ok) {
            gCtrl.defaults = gProbe.defaults;
            __atomic_store_n(&gBootReason, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&gReady, 1U, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&gBootReason, 5U, __ATOMIC_RELEASE);
            gSlots.close();
            gDpu.close();
            gMdss.close();
        }
    } else {
        __atomic_store_n(&gBootReason, 4U, __ATOMIC_RELEASE);
        gSlots.close();
        gDpu.close();
        gMdss.close();
    }

    const ProbeSnapshot snap = gProbe;
    publishLocked();
    IOLockUnlock(gLock);

    __atomic_store_n(&gInitState, 2U, __ATOMIC_RELEASE);
    IOLog("GaokunDpuCursor: ready=%u rc=%u hw=%x ctl=%x/%x/%x lm=%x/%x out=%x/%x vig1=%x ext2=%x/%x b4=%x/%x\n",
          ok ? 1U : 0U,
          __atomic_load_n(&gBootReason, __ATOMIC_RELAXED),
          snap.mdssHwVer,
          snap.ctlIntfActive, snap.ctlDscActive, snap.ctlFetchPipe,
          snap.lmOpMode[0], snap.lmOpMode[1],
          snap.lmOutSize[0], snap.lmOutSize[1],
          snap.vig1OutXy,
          snap.ctlLayerExt2[0], snap.ctlLayerExt2[1],
          snap.defaults.savedBlendOp[0], snap.defaults.savedBlendOp[1]);
    return ok;
}

extern "C" bool gaokun_hw_cursor_enabled(void) {
    if (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) != 2U) {
        return gaokun_hw_cursor_init();
    }
    return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0U &&
           __atomic_load_n(&gFaultLatched, __ATOMIC_ACQUIRE) == 0U;
}

extern "C" bool gaokun_hw_cursor_was_published(void) {
    if (__atomic_load_n(&gInitState, __ATOMIC_ACQUIRE) != 2U) {
        (void)gaokun_hw_cursor_init();
    }
    return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0U;
}

extern "C" bool gaokun_hw_cursor_faulted(void) {
    return __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) != 0U &&
           __atomic_load_n(&gFaultLatched, __ATOMIC_ACQUIRE) != 0U;
}

static uint8_t updateImpl(const void *surfaceId, const void *srcPixels,
                          uint64_t srcBytes, uint64_t srcStride,
                          uint32_t srcW, uint32_t srcH,
                          uint32_t cropX, uint32_t cropY,
                          uint32_t cropW, uint32_t cropH,
                          int32_t panelX, int32_t panelY,
                          bool deferFlush) {
    if (__atomic_load_n(&gReady, __ATOMIC_ACQUIRE) == 0U ||
        __atomic_load_n(&gFaultLatched, __ATOMIC_ACQUIRE) != 0U ||
        !gLock || !srcPixels) {
        return static_cast<uint8_t>(UpdateStatus::Failed);
    }

    const uint64_t t0 = mach_absolute_time();
    UpdateStatus status = UpdateStatus::Failed;
    bool logFault = false;
    bool logEmpty = false;
    uint32_t faultErrs = 0U, faultFb = 0U, faultUflt = 0U, faultIntr = 0U;

    IOLockLock(gLock);
    const uint32_t prevRots = gCtrl.rots;
    const uint32_t prevShows = gCtrl.shows;
    const uint32_t prevHides = gCtrl.hides;
    const uint32_t prevBusy = gCtrl.busyDefers;
    const uint32_t prevEmpty = gCtrl.emptyGlyphs;
    const uint32_t prevCrop = gCtrl.cropZeros;
    status = gCtrl.updateCropped(gDpu, gSlots.slotVa, surfaceId, srcPixels, srcBytes, srcStride,
                                 srcW, srcH, cropX, cropY, cropW, cropH, panelX, panelY, deferFlush);
    __atomic_store_n(&gPendingFlush, gCtrl.pendingFlush, __ATOMIC_RELEASE);
    if (gCtrl.rots != prevRots) {
        uint64_t ns = 0ULL;
        absolutetime_to_nanoseconds(mach_absolute_time() - t0, &ns);
        const uint32_t us = uint32_t(ns / 1000ULL);
        gCtrl.lastRotUs = us;
        if (us > gCtrl.maxRotUs) gCtrl.maxRotUs = us;
    }
    if (gCtrl.emptyGlyphs != prevEmpty && gEmptyLogs < 4U) {
        ++gEmptyLogs;
        logEmpty = true;
    }
    if (gCtrl.faultLatched) {
        __atomic_store_n(&gFaultLatched, 1U, __ATOMIC_RELEASE);
        if (gFaultLogs < 4U) {
            ++gFaultLogs;
            logFault = true;
            faultErrs = gCtrl.errs;
            faultFb = gCtrl.fallbacks;
            faultUflt = gCtrl.underrunFaults;
            faultIntr = gCtrl.lastUnderrunIntr;
        }
        publishLocked();
    } else if (gCtrl.shows != prevShows || gCtrl.hides != prevHides ||
               gCtrl.rots != prevRots ||
               (gCtrl.busyDefers != prevBusy && gCtrl.busyDefers <= 4U) ||
               (gCtrl.emptyGlyphs != prevEmpty && gCtrl.emptyGlyphs <= 4U) ||
               (gCtrl.cropZeros != prevCrop && gCtrl.cropZeros <= 4U) ||
               (++gPublishSkip & 63U) == 0U) {
        publishLocked();
    }
    IOLockUnlock(gLock);

    if (logEmpty) {
        IOLog("GaokunDpuCursor: emptyGlyph w=%u h=%u stride=%llu crop=%u,%u,%u,%u pos=%d,%d\n",
              srcW, srcH, (unsigned long long)srcStride,
              cropX, cropY, cropW, cropH, int(panelX), int(panelY));
    }
    if (logFault) {
        IOLog("GaokunDpuCursor: runtime fault latched (err=%u fb=%u uflt=%u intr=%x); detached to SW\n",
              faultErrs, faultFb, faultUflt, faultIntr);
    }
    return static_cast<uint8_t>(status);
}

static void hideImpl(bool deferFlush) {
    if (__atomic_load_n(&gReady, __ATOMIC_ACQUIRE) == 0U ||
        __atomic_load_n(&gFaultLatched, __ATOMIC_ACQUIRE) != 0U || !gLock) return;

    IOLockLock(gLock);
    const bool wasFaulted = gCtrl.faultLatched;
    const uint32_t prevHides = gCtrl.hides;
    (void)gCtrl.hide(gDpu, deferFlush);
    __atomic_store_n(&gPendingFlush, gCtrl.pendingFlush, __ATOMIC_RELEASE);
    if (gCtrl.faultLatched) {
        __atomic_store_n(&gFaultLatched, 1U, __ATOMIC_RELEASE);
    }
    if (gCtrl.hides != prevHides || (!wasFaulted && gCtrl.faultLatched)) {
        publishLocked();
    }
    IOLockUnlock(gLock);
}

extern "C" uint8_t gaokun_hw_cursor_update(const void *surfaceId, const void *srcPixels,
                                           uint64_t srcBytes, uint64_t srcStride,
                                           uint32_t srcW, uint32_t srcH,
                                           uint32_t cropX, uint32_t cropY,
                                           uint32_t cropW, uint32_t cropH,
                                           int32_t panelX, int32_t panelY) {
    return updateImpl(surfaceId, srcPixels, srcBytes, srcStride, srcW, srcH,
                      cropX, cropY, cropW, cropH, panelX, panelY, false);
}

extern "C" uint8_t gaokun_hw_cursor_stage(const void *surfaceId, const void *srcPixels,
                                          uint64_t srcBytes, uint64_t srcStride,
                                          uint32_t srcW, uint32_t srcH,
                                          uint32_t cropX, uint32_t cropY,
                                          uint32_t cropW, uint32_t cropH,
                                          int32_t panelX, int32_t panelY) {
    return updateImpl(surfaceId, srcPixels, srcBytes, srcStride, srcW, srcH,
                      cropX, cropY, cropW, cropH, panelX, panelY, true);
}

extern "C" void gaokun_hw_cursor_hide(void) {
    hideImpl(false);
}

extern "C" void gaokun_hw_cursor_stage_hide(void) {
    hideImpl(true);
}

extern "C" uint32_t gaokun_hw_cursor_take_pending_flush(void) {
    if (__atomic_load_n(&gPendingFlush, __ATOMIC_ACQUIRE) == 0U ||
        __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) == 0U || !gLock) {
        return 0U;
    }
    IOLockLock(gLock);
    const uint32_t mask = gCtrl.takePendingFlush();
    __atomic_store_n(&gPendingFlush, gCtrl.pendingFlush, __ATOMIC_RELEASE);
    IOLockUnlock(gLock);
    return mask;
}

extern "C" void gaokun_hw_cursor_flush_pending(void) {
    if (__atomic_load_n(&gPendingFlush, __ATOMIC_ACQUIRE) == 0U ||
        __atomic_load_n(&gReady, __ATOMIC_ACQUIRE) == 0U || !gLock) {
        return;
    }
    IOLockLock(gLock);
    (void)gCtrl.flushPending(gDpu);
    __atomic_store_n(&gPendingFlush, gCtrl.pendingFlush, __ATOMIC_RELEASE);
    if (gCtrl.faultLatched) {
        __atomic_store_n(&gFaultLatched, 1U, __ATOMIC_RELEASE);
        publishLocked();
    }
    IOLockUnlock(gLock);
}

extern "C" void gaokun_hw_cursor_note_diag(uint32_t kind) {
    if (__atomic_load_n(&gReady, __ATOMIC_ACQUIRE) == 0U || !gLock) return;
    IOLockLock(gLock);
    uint32_t n = 0U;
    if (kind == 1U) n = ++gCtrl.mapFails;
    else if (kind == 2U) n = ++gCtrl.cropZeros;
    if (n > 0U && (n <= 4U || (n & 63U) == 0U)) {
        publishLocked();
    }
    IOLockUnlock(gLock);
}
