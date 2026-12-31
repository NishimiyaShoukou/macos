#ifndef GK3_DP_QHD_TPG
#define GK3_DP_QHD_TPG 1
#endif
// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpKernel.inc: IOKit adapter, serialized per-route worker and read-only
// sysctl (kern.gaokun_dp_probe) for SC8280XP DP0:
//   gk-dp-probe=1: Milestone 1 (AUX DPCD + EDID + full rollback)
//   gk-dp-probe=2: Milestone 2A (AUX + Link Training + DP0 P0 1080p60 TPG)
//   gk-dp-probe=3: Milestone 2B (AUX + Link Training + DPU CTL2/VIG2/LM2/PP2 -> INTF0 1024x768 Solid)
// Included at the end of GaokunCoverPhy.cpp under #if GK3_MAIN.
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include "GaokunDpProbe.h"
extern "C" void flush_dcache64(addr64_t addr, unsigned count, int phys);
#include "GaokunDpProbe.cpp"
#include "GaokunDpLink.h"
// Only the serialized DP worker emits these checkpoints. Give the remote
// log reader time to drain before bringing up a new clock domain.
static uint32_t gDpSubstep=0;
static void dpTrainStep(unsigned step,const char *name) {
    __atomic_store_n(&gDpSubstep,step,__ATOMIC_RELEASE);
    IOLog("GK3DP-R5 train=%u %s\n",step,name);
    if (step==600 || step==601 || step==603 || step==605 || step==610 || step==616 || step==619 || step==620)
        IOSleep(20);
}
#define GK_DP_STEP(n,s) dpTrainStep(n,s)
#include "GaokunDpLink.cpp"
#include "GaokunDpMainlink.h"
#include "GaokunDpMainlink.cpp"
#undef GK_DP_STEP
#include "GaokunDpDisplay.h"
#include "GaokunDpDisplay.cpp"
#include "GaokunDpVideo.h"
#include "GaokunDpVideo.cpp"
#include "GaokunDpStream.h"
#include "GaokunDpStream.cpp"
#include "GaokunDpDpu.h"
#include "GaokunDpDpu.cpp"
#include "GaokunDpProvider.h"
#include "GaokunDpProvider.cpp"
#include "GaokunDpDesktop.h"

namespace {

constexpr uint32_t kDpPageMask = 0x3fffu;

constexpr GaokunDp::DpMmioWindow kKernelDpWindows[] = {
    {GaokunDp::kDp0AhbBase,  GaokunDp::kDp0AhbLen,  "dp0_ahb"},
    {GaokunDp::kDp0AuxBase,  GaokunDp::kDp0AuxLen,  "dp0_aux"},
    {GaokunDp::kDp0LinkBase, GaokunDp::kDp0LinkLen, "dp0_link"},
    {GaokunDp::kDp0P0Base,   GaokunDp::kDp0P0Len,   "dp0_p0"},
    {GaokunDp::kDp0PhyBase,  GaokunDp::kDp0PhyLen,  "dp0_phy"},
    {GaokunDp::kTlmmBase,    GaokunDp::kTlmmLen,    "tlmm"},
    {GaokunDp::kQmp0Base,    GaokunDp::kQmp0Len,    "qmp0"},
    {GaokunDp::kGccBase,     GaokunDp::kGccLen,     "gcc"},
    {GaokunDp::kDispcc0Base, GaokunDp::kDispcc0Len, "dispcc0"},
    {GaokunDp::kDpDpuBase,   0x0008f000u,           "dpu0"},
};
constexpr uint32_t kKernelDpWindowCount =
    (uint32_t)(sizeof(kKernelDpWindows) / sizeof(kKernelDpWindows[0]));

struct KernelDpBus {
    IOMemoryMap *maps[kKernelDpWindowCount] = {};
    uint32_t alignedBase[kKernelDpWindowCount] = {};
    uint32_t alignedLen[kKernelDpWindowCount] = {};
    uintptr_t virtBase[kKernelDpWindowCount] = {};

    bool openAll() {
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            const auto &w = kKernelDpWindows[i];
            const uint32_t ab = w.base & ~kDpPageMask;
            const uint32_t end = (w.base + w.length + kDpPageMask) & ~kDpPageMask;
            const uint32_t al = end - ab;
            auto *mem = IODeviceMemory::withRange(ab, al);
            IOMemoryMap *m = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            if (mem) mem->release();
            if (!m || !m->getVirtualAddress() || m->getLength() < al) {
                OSSafeReleaseNULL(m);
                closeAll();
                return false;
            }
            maps[i] = m;
            alignedBase[i] = ab;
            alignedLen[i] = al;
            virtBase[i] = m->getVirtualAddress();
        }
        return true;
    }

    void closeAll() {
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            OSSafeReleaseNULL(maps[i]);
            alignedBase[i] = 0;
            alignedLen[i] = 0;
            virtBase[i] = 0;
        }
    }

    volatile uint32_t *resolve(uint32_t addr) const {
        if (addr & 3u) return nullptr;
        for (uint32_t i = 0; i < kKernelDpWindowCount; ++i) {
            const auto &w = kKernelDpWindows[i];
            if (addr >= w.base && w.length >= 4u && addr - w.base <= w.length - 4u && virtBase[i]) {
                return reinterpret_cast<volatile uint32_t *>(virtBase[i] + (addr - alignedBase[i]));
            }
        }
        return nullptr;
    }

    static uint32_t sRead32(void *ctx, uint32_t addr) {
        auto *self = static_cast<const KernelDpBus *>(ctx);
        auto *p = self->resolve(addr);
        if (!p) return GaokunDp::kMmioReadInvalid;
        const uint32_t v = *p;
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    static void sWrite32(void *ctx, uint32_t addr, uint32_t val) {
        auto *self = static_cast<const KernelDpBus *>(ctx);
        auto *p = self->resolve(addr);
        if (!p) return;
        *p = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    static void sDelayUs(void *, uint32_t us) {
        if (us >= 1000u) IOSleep(us / 1000u);
        if (us % 1000u) IODelay(us % 1000u);
    }

    GaokunDp::MmioBus asBus() {
        return {this, &KernelDpBus::sRead32, &KernelDpBus::sWrite32, &KernelDpBus::sDelayUs};
    }
};

enum : uint32_t { kLaneIdle, kLaneUsbPreparing, kLaneUsb, kLaneVideo, kLaneFault };
static uint32_t gDpLane = kLaneIdle;
static uint32_t gDpCompleted = 0;
static uint32_t gDpParked = 0;
static uint32_t gDpSwitchEnabled = 0;
// No active probe on boot. Bind a manual request to one physical route epoch.
static uint32_t gDpCommand=0, gDpAuxPassed=0, gDpPhase=0;
static uint32_t gDpLiveMode=0, gDpBootRoute=0;
static uint32_t gFirstDpMs=0;
static bool dpEarlyCable(unsigned bg, unsigned route, uint64_t ns) {
    return bg==3u && ns<90000000000ull && (route&0x3feu)==0x338u;
}
static unsigned dpMode(unsigned r) {
    const auto token=__atomic_load_n(&gDpCommand,__ATOMIC_ACQUIRE);
    return r && (token>>10)==(r>>10) ? token&15u : 0u;
}
static void dpPhase(unsigned id, const char *name) {
    __atomic_store_n(&gDpPhase,id,__ATOMIC_RELEASE);
    IOLog("GK3DP-R5 phase=%u %s\n",id,name);
}
static uint32_t gDpParks=0,gDpResumes=0,gDpSwitchErrors=0;
static uint32_t gDpThreadStarted = 0;
static GaokunDp::GkDpEcState gDpPendingEc{};
static char gDpReportScratch[4096] = {};
static uint32_t gDpLatest = 0;
static uint32_t gDpIrq = 0;
static uint32_t gDpPendingRoute = 0;
static constexpr uint32_t kDpWholePortOwner = 4u; // ExternalPortOwner::Dp
static constexpr uint32_t kDpRouteMask = 0x3ffu;

// Single writer. Keep sysctl copyout independent of worker lifetime and never
// overwrite a pinned snapshot. Slow readers can only delay a diagnostic.
struct DpReportSlot { uint32_t lock; char text[4096]; };
static DpReportSlot gDpReports[3] = {};
static uint32_t gDpPublished = 3;
static bool dpPin(DpReportSlot &slot) {
    uint32_t free = 0;
    return __atomic_compare_exchange_n(&slot.lock, &free, 1u, false,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static void dpPublish(const char *data) {
    const auto current = __atomic_load_n(&gDpPublished, __ATOMIC_ACQUIRE);
    for (unsigned j=0; j<3; ++j) {
        auto &slot = gDpReports[j];
        if (j == current || !dpPin(slot)) continue;
        snprintf(slot.text, sizeof(slot.text), "%s", data);
        __atomic_store_n(&slot.lock, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&gDpPublished, j, __ATOMIC_RELEASE);
        break;
    }
}
static bool dpUsbBusy() {
    const auto lane = __atomic_load_n(&gDpLane, __ATOMIC_ACQUIRE);
    return lane != kLaneIdle && lane != kLaneVideo;
}
static bool dpUsbCommitted() {
    return __atomic_load_n(&gDpLane, __ATOMIC_ACQUIRE) == kLaneUsb;
}
static bool dpTakeLane(uint32_t owner) {
    uint32_t free = kLaneIdle;
    return __atomic_compare_exchange_n(&gDpLane,&free,owner,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}
static bool dpBeginUsb() {
    if (__atomic_load_n(&gDpParked,__ATOMIC_ACQUIRE)) return false;
    const auto r = __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    // A known DP-only connection at boot uses the USB2 fallback.
    if (((r >> 2) & 3u) == 2u && (r & 0x100u) && (r & 3u) < 2u) return false;
    return dpTakeLane(kLaneUsbPreparing);
}
static void dpEndUsbPrepare(int rc) {
    uint32_t expected = kLaneUsbPreparing;
    const uint32_t next = rc == 0 ? kLaneUsb : rc == -12 ? kLaneFault : kLaneIdle;
    __atomic_compare_exchange_n(&gDpLane,&expected,next,false,
                                 __ATOMIC_RELEASE,__ATOMIC_RELAXED);
}
static void dpSchedule();
// Called by the existing C0 watcher every 250ms. One physical change gets
// one transition attempt. IRQ-only repeats never reset the PHY.
static bool dpRouteMatches(unsigned route) {
    return __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)==route &&
           gaokun_ext_usb_owner(0u)==kGaokunExtUsbCover;
}
static bool dpWatchUsb(void *ctx, bool (*idle)(void *),
                       int (*change)(void *,bool,unsigned,unsigned), unsigned &attempted) {
    if (!__atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE)) return dpUsbCommitted();
    static uint32_t candidate=0, tried=0;
    const uint32_t r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    const bool parked=__atomic_load_n(&gDpParked,__ATOMIC_ACQUIRE)!=0;
    const unsigned mux=(r>>2)&3u, cc=r&3u;
    const bool park=dpMode(r) && mux==2u && (r&0x100u) && cc<2u && !parked;
    // Restore immediately on a confirmed unplug, before USB2 enumeration
    // starts. For a fast swap use the freshly reported USB polarity.
    const bool unplug=mux==0u && !(r&0x100u);
    const bool resume=parked && (unplug || (mux==1u && cc<2u));
    if (!park && !resume) { candidate=0; return dpUsbCommitted(); }
    if (gaokun_ext_usb_owner(0u)!=kGaokunExtUsbCover ||
        __atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE)!=(park?kLaneUsb:kLaneIdle) ||
        tried==r || !idle(ctx)) { candidate=0; return false; }
    if (candidate!=r) { candidate=r; return false; }
    candidate=0;
    uint32_t old=park?kLaneUsb:kLaneIdle;
    if (!__atomic_compare_exchange_n(&gDpLane,&old,kLaneUsbPreparing,false,
                                      __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE)!=r ||
        gaokun_ext_usb_owner(0u)!=kGaokunExtUsbCover || !idle(ctx)) {
        __atomic_store_n(&gDpLane,old,__ATOMIC_RELEASE);
        return false;
    }
    const unsigned state=unplug?0u:1u|(cc<<1);
    if (park && !dpMode(r)) {
        __atomic_store_n(&gDpLane,old,__ATOMIC_RELEASE);
        return false;
    }
    dpPhase(park?2:11,park?"park-ss":"resume-ss");
    const int rc=change(ctx,park,state,r);
    tried=r;
    if (rc) __atomic_add_fetch(&gDpSwitchErrors,1u,__ATOMIC_RELAXED);
    if (!rc) {
        __atomic_add_fetch(park?&gDpParks:&gDpResumes,1u,__ATOMIC_RELAXED);
        attempted=park ? 0u : state;
        __atomic_store_n(&gDpParked,park?1u:0u,__ATOMIC_RELEASE);
    }
    const uint32_t next=rc<0?kLaneFault:rc>0?old:park?kLaneIdle:kLaneUsb;
    __atomic_store_n(&gDpLane,next,__ATOMIC_RELEASE);
    IOLog("GK3DP-switch route=%u park=%u rc=%d lane=%u\n",r,unsigned(park),rc,next);
    if (next==kLaneIdle) dpSchedule();
    return false;
}
static void dpFinishThread(uint32_t route, bool completed) {
    if (completed) __atomic_store_n(&gDpCompleted,route,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
    if (__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE) != route) dpSchedule();
}
static uint32_t dpRoute(const GaokunDp::GkDpEcState &ec) {
    return ec.cc | (ec.mux << 2) | (ec.pin << 4) | (ec.hpd << 8) | 0x200u;
}
// Count transitions, not reports. A fast unplug/replug can have the same CC.
// gDpEdgeSeq increments whenever CC, mux, or pin changes (or mux leaves DP-only)
// so a fast same-orientation unplug/replug between two 250ms polls never keeps
// a stale live session, while brief HPD-low pulses on the same mux/cc/pin do
// not bump it.
static uint32_t gDpEdgeSeq = 0;
static uint32_t dpRecordRoute(uint32_t route) {
    uint32_t old = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
    while ((old & kDpRouteMask) != route) {
        const uint32_t next = ((old & ~kDpRouteMask) + 1024u) | route;
        if (__atomic_compare_exchange_n(&gDpLatest, &old, next, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            const uint32_t oldCfg = old & 0xffu;
            const uint32_t newCfg = route & 0xffu;
            const unsigned newMux = (route >> 2) & 3u;
            if (oldCfg != newCfg || newMux != 2u) {
                __atomic_add_fetch(&gDpEdgeSeq, 1u, __ATOMIC_RELEASE);
            }
            return next;
        }
    }
    return old;
}
static bool dpStillConnected(const GaokunDp::GkDpEcState &ec) {
    return dpMode(gDpPendingRoute) && !dpUsbBusy() && ec.mux == 2u &&
        (gDpPendingRoute & kDpRouteMask) == dpRoute(ec) &&
        __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE) == gDpPendingRoute;
}

static void appendFmt(char *buf, size_t cap, uint32_t &pos, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void appendFmt(char *buf, size_t cap, uint32_t &pos, const char *fmt, ...) {
    if (pos + 1u >= cap) return;
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(buf + pos, cap - pos, fmt, ap);
    va_end(ap);
    if (n > 0) {
        const uint32_t avail = (uint32_t)(cap - 1u - pos);
        pos += (uint32_t)n < avail ? (uint32_t)n : avail;
    }
}


struct DpMdssSmmuInfo {
    bool ok = false;
    bool bypass = false;
    uint32_t hit = 0, bp = 0, tr = 0, ft = 0;
    uint32_t cb = 0xffu, cbar = 0, s1m = 0, tt0 = 0, s2 = 0xffu, s2m = 0, fsr = 0;
};

static DpMdssSmmuInfo dpProbeMdssSmmuRo() {
    DpMdssSmmuInfo info{};
    auto *grMem = IODeviceMemory::withRange(0x15000000u, 0x2000u);
    IOMemoryMap *grMap = grMem ? grMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (grMem) grMem->release();
    if (!grMap || !grMap->getVirtualAddress() || grMap->getLength() < 0x2000u) {
        OSSafeReleaseNULL(grMap);
        return info;
    }
    auto rd = [&](uintptr_t base, uint32_t off) -> uint32_t {
        uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    };
    const uintptr_t gr = grMap->getVirtualAddress();
    static constexpr uint32_t kSids[4] = {0x1000u, 0x1002u, 0x1400u, 0x1402u};
    for (uint32_t g = 0; g < 212u; ++g) {
        const uint32_t smr = rd(gr, 0x800u + 4u * g);
        if (!(smr >> 31)) continue;
        const uint32_t id = smr & 0x7fffu;
        const uint32_t mask = (smr >> 16) & 0x7fffu;
        for (uint32_t i = 0; i < 4u; ++i) {
            if ((kSids[i] & ~mask) != (id & ~mask)) continue;
            info.hit |= (1u << i);
            const uint32_t s2cr = rd(gr, 0xc00u + 4u * g);
            const uint32_t typ = (s2cr >> 16) & 3u;
            if (typ == 0u) {
                info.tr |= (1u << i);
                if (info.cb == 0xffu) info.cb = s2cr & 0xffu;
            } else if (typ == 1u) {
                info.bp |= (1u << i);
            } else {
                info.ft |= (1u << i);
            }
        }
    }
    if (info.cb < 127u && info.cb != 15u) {
        info.cbar = rd(gr, 0x1000u + 4u * info.cb);
        auto *cbMem = IODeviceMemory::withRange(0x15080000u + info.cb * 0x1000u, 0x100u);
        IOMemoryMap *cbMap = cbMem ? cbMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (cbMem) cbMem->release();
        if (cbMap && cbMap->getVirtualAddress() && cbMap->getLength() >= 0x100u) {
            const uintptr_t cb = cbMap->getVirtualAddress();
            const uint32_t sctlr = rd(cb, 0x00u);
            const uint32_t tt0lo = rd(cb, 0x20u);
            const uint32_t tt0hi = rd(cb, 0x24u);
            info.s1m = sctlr & 1u;
            info.tt0 = (tt0lo | tt0hi) ? 1u : 0u;
            info.fsr = rd(cb, 0x58u);
        }
        OSSafeReleaseNULL(cbMap);
        const uint32_t cbarType = (info.cbar >> 16) & 3u;
        if (cbarType == 3u) {
            info.s2 = (info.cbar >> 8) & 0xffu;
            if (info.s2 < 127u && info.s2 != 15u) {
                auto *s2Mem = IODeviceMemory::withRange(0x15080000u + info.s2 * 0x1000u, 0x100u);
                IOMemoryMap *s2Map = s2Mem ? s2Mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
                if (s2Mem) s2Mem->release();
                if (s2Map && s2Map->getVirtualAddress() && s2Map->getLength() >= 0x100u) {
                    info.s2m = rd(s2Map->getVirtualAddress(), 0x00u) & 1u;
                }
                OSSafeReleaseNULL(s2Map);
            }
        }
    }
    OSSafeReleaseNULL(grMap);
    info.ok = true;
    // CB126 may have stage two enabled. Never infer identity from a bank number.
    info.bypass = info.hit == 0xfu && info.bp == 0xfu && !info.tr && !info.ft;
    return info;
}

static void dpProbeThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-dp-probe");
    // Keep the boot settle window, debounce later cable edges more briefly.
    const bool early=gDpPendingRoute==__atomic_load_n(&gDpBootRoute,__ATOMIC_ACQUIRE);
    IOSleep(early || __atomic_load_n(&gDpCompleted,__ATOMIC_ACQUIRE) ? 250 : 1500);

    const unsigned modeBg=dpMode(gDpPendingRoute);
    GaokunDp::DpProbeRequest req{};
        req.bootArgValue = (modeBg >= 1u && modeBg <= 9u) ? 1u : 0u;
    req.ec = gDpPendingEc;
    req.usb3Owned = dpUsbBusy();
    if (!dpStillConnected(req.ec) || !req.bootArgValue) {
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    // Keep M1 configured when running M2A (2) or M2B (3); rollback in M1 (1).
    req.keepConfigured = (modeBg >= 2u);

    if (!dpTakeLane(kLaneVideo)) {
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    // Cover may keep the USB2 host. Its SS path must hold the same lane CAS.
    // For an unclaimed port also exclude standalone USB storage via its table.
    const bool wholePort = gaokun_ext_usb_try_claim(0u, kDpWholePortOwner);
    if (!wholePort && gaokun_ext_usb_owner(0u) != kGaokunExtUsbCover) {
        dpPublish("status=external_port_busy\n");
        __atomic_store_n(&gDpLane, kLaneIdle, __ATOMIC_RELEASE);
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    }
    auto dropLane = [&](bool safe) {
        if (wholePort && safe) safe = gaokun_ext_usb_release(0u,kDpWholePortOwner);
        __atomic_store_n(&gDpLane, safe ? kLaneIdle : kLaneFault, __ATOMIC_RELEASE);
    };
    bool clean = true;
    static GaokunDp::DpProbeResult res{};
    res = GaokunDp::DpProbeResult{};
    res.ec = req.ec;
    KernelDpBus kbus{};
    uint32_t pos = 0;
    char *reportBuf = gDpReportScratch;
    const size_t reportCap = sizeof(gDpReportScratch);
    reportBuf[0] = '\0';

    dpPhase(3,"mapping");
    if (!kbus.openAll()) {
        res.status = GaokunDp::DpProbeStatus::FailedPreflight;
        snprintf(res.detail, sizeof(res.detail), "iokit_map_failed");
        pos = GaokunDp::formatDpProbeResult(res, reportBuf, reportCap);
    } else if (!dpStillConnected(req.ec)) {
        kbus.closeAll();
        dropLane(true);
        dpFinishThread(gDpPendingRoute, false);
        thread_terminate(current_thread());
        return;
    } else {
        auto bus = kbus.asBus();
        dpPhase(4,"aux-enter");
        (void)GaokunDp::gaokunDpProbeRun(bus, req, res);
        dpPhase(5,res.status==GaokunDp::DpProbeStatus::Ok?"aux-ok":"aux-failed");
        pos = GaokunDp::formatDpProbeResult(res, reportBuf, reportCap);
        const uint32_t probeEnd = pos;
        appendFmt(reportBuf, reportCap, pos, "mode_bg=%u\n", modeBg);
        // Only display scanout diagnostics require DPU access, after a successful preflight.
        if (modeBg >= 3u && res.status == GaokunDp::DpProbeStatus::Ok && dpStillConnected(req.ec)) {
            if (modeBg>=7u) {
                const DpMdssSmmuInfo mdssSmmu = dpProbeMdssSmmuRo();
                appendFmt(reportBuf, reportCap, pos,
                          "mdss_smmu=ok:%u bypass:%u hit:0x%x bp:0x%x tr:0x%x ft:0x%x cb:%u cbar:0x%x s1m:%u tt0:%u s2:%u s2m:%u fsr:0x%x\n",
                          unsigned(mdssSmmu.ok), unsigned(mdssSmmu.bypass), mdssSmmu.hit, mdssSmmu.bp,
                          mdssSmmu.tr, mdssSmmu.ft, mdssSmmu.cb, mdssSmmu.cbar, mdssSmmu.s1m,
                          mdssSmmu.tt0, mdssSmmu.s2, mdssSmmu.s2m, mdssSmmu.fsr);

            }
            GaokunDp::DpDpuDsiGuard dg{};
            const bool dgOk = GaokunDp::dpCaptureDsiGuard(bus, dg);
            const uint32_t ctl1Act = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl1Base + GaokunDp::kCtlIntfActive);
            const uint32_t ctl2Act = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl2Base + GaokunDp::kCtlIntfActive);
            const uint32_t ctl2Fetch = bus.read32(bus.ctx, GaokunDp::kDpDpuCtl2Base + GaokunDp::kCtlFetchPipeActive);
            const uint32_t intf0En = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + GaokunDp::kIntfTimingEngineEn);
            const uint32_t intf0Mux = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x25cu);
            const uint32_t intf1Mux = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf1Base + 0x25cu);
            const uint32_t intf2Mux = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf2Base + 0x25cu);
            const uint32_t intf1Fc0 = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf1Base + 0x0acu);
            const uint32_t intf2Fc0 = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf2Base + 0x0acu);
            appendFmt(reportBuf, reportCap, pos,
                      "dpu_ro=ok:%u ctl0_top:0x%x ctl0_intf:0x%x ctl0_master:0x%x ctl0_dsc:0x%x ctl0_fetch:0x%x\n",
                      dgOk ? 1u : 0u, dg.ctlTop, dg.ctlIntfActive, dg.ctlIntfMaster,
                      dg.ctlDscActive, dg.ctlFetchPipe);
            appendFmt(reportBuf, reportCap, pos,
                      "dpu_ro2=ctl1_intf:0x%x ctl2_intf:0x%x ctl2_fetch:0x%x intf0_en:0x%x intf_mux:0x%x/0x%x/0x%x vig0_addr:0x%x vig1_addr:0x%x dsi_fc0:%u/%u\n",
                      ctl1Act, ctl2Act, ctl2Fetch, intf0En, intf0Mux, intf1Mux, intf2Mux,
                      dg.vigSrcAddr[0], dg.vigSrcAddr[1], intf1Fc0, intf2Fc0);
        }

        // Milestone 2A (modeBg==2) or 2B (modeBg==3): Link Training + Video!
        if (modeBg >= 2u && res.status == GaokunDp::DpProbeStatus::Ok) {
            uint32_t savedPcs = 0;
            bool pcsChanged = false;
            bool stopOk = true;
            const uint32_t startEdgeSeq = __atomic_load_n(&gDpEdgeSeq, __ATOMIC_ACQUIRE);
            // Separate immutable live and final reports. Keep the original
            // stream/DPU objects alive until EC indicates a route transition
            // or the user cancels via kern.gaokun_dp_run=0.
            auto waitDisconnect = [&]() {
                const uint32_t before = pos;
                appendFmt(reportBuf, reportCap, pos, "m2_video=started route=%u\n", gDpPendingRoute);
                dpPublish(reportBuf);
                pos = before;
                reportBuf[pos] = 0;
                dpPhase(9,"stream-live");
                // Tolerate brief (<1.5s) HPD IRQ/re-sync pulses from the sink while
                // the cable stays in DP mux==2 with unchanged CC/pin; exit immediately
                // on manual cancel (run=0), physical unplug, or fast unplug/replug.
                uint32_t hpdLowTicks = 0;
                for (;;) {
                    if (!dpMode(gDpPendingRoute)) break;
                    if (__atomic_load_n(&gDpEdgeSeq, __ATOMIC_ACQUIRE) != startEdgeSeq) break;
                    const uint32_t cur = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
                    const unsigned curMux = (cur >> 2) & 3u;
                    const unsigned curHpd = (cur >> 8) & 1u;
                    const unsigned curCc = cur & 3u;
                    const unsigned curPin = (cur >> 4) & 15u;
                    if (curMux != 2u || curCc != req.ec.cc || curPin != req.ec.pin) break;
                    if (curHpd == 0u) {
                        if (++hpdLowTicks >= 6u) break;
                    } else {
                        hpdLowTicks = 0u;
                    }
                    IOSleep(250);
                }
            };
            auto runVideo = [&]() -> bool {
                if (early && modeBg==8u) {
                    const auto &id=res.edid.info;
                    if (!id.valid || id.manufacturer[0]!='H' || id.manufacturer[1]!='K' ||
                        id.manufacturer[2]!='C' || id.productCode!=0x2776u ||
                        !dpStillConnected(req.ec)) {
                        appendFmt(reportBuf,reportCap,pos,"m2_abort=boot_sink_changed\n");
                        return false;
                    }
                    IOLog("GK3DP-R33: boot sink verified\n");
                }
                if (!dpStillConnected(req.ec)) return false;
                const bool reverse = (res.ec.cc == 1u);
                // Match Linux qmp_combo_com_init PCS power-down bit (8-bit masked).
                const uint32_t pcsPd = bus.read32(bus.ctx, GaokunDp::kQmp0Base + 0x1440u);
                if (pcsPd == GaokunDp::kMmioReadInvalid) return false;
                savedPcs = pcsPd;
                pcsChanged = (pcsPd & 1u) == 0;
                if (pcsChanged) {
                    bus.write32(bus.ctx, GaokunDp::kQmp0Base + 0x1440u, pcsPd | 1u);
                }

                GaokunDp::DpAux aux(bus);
                const auto auxReinit = aux.init();
                if (auxReinit != GaokunDp::DpAuxStatus::Ok || !dpStillConnected(req.ec)) {
                    appendFmt(reportBuf, reportCap, pos, "m2_abort=aux:%s\n", GaokunDp::dpAuxStatusName(auxReinit));
                    return false;
                }

                GaokunDp::DpLinkHardware hw(bus, GaokunDp::kDpPortC0, reverse);
                hw.markPrepared(); // M1 already did DP reset + QMP COM/AUX init!

                GaokunDp::DpLinkConfig lcfg{};
                lcfg.clearPatternOnSuccess = true;
                // 4 x RBR delivers 5.184 Gbit/s, sufficient for the 1080p60 TPG.
                // Keep this diagnostic at one rate rather than reprogramming a live PLL.
                if (res.dpcd.maxLaneCount < 4u) {
                    appendFmt(reportBuf,reportCap,pos,"m2_abort=rbr_needs_four_lanes\n");
                    return false;
                }
                lcfg.desiredRateKbps = GaokunDp::kDpRateRbrKbps;
                GaokunDp::DpDisplayMode tpgMode = GaokunDp::dpMode1080p60();
#if defined(GK3_DP_QHD_TPG) && GK3_DP_QHD_TPG
                // Diagnostic only. Never change boot auto-arm, M3A, M3B or the scanout range.
                if (modeBg == 2u || modeBg >= 5u) {
                    if (res.dpcd.maxLinkRateKbps >= GaokunDp::kDpRateHbrKbps &&
                        GaokunDp::dpQhdTrialMode(res.edid,tpgMode)) {
                        lcfg.desiredRateKbps = GaokunDp::kDpRateHbrKbps;
                    } else if (modeBg!=2u) {
                        appendFmt(reportBuf,reportCap,pos,"m2_abort=qhd_caps_or_edid\n");
                        return false;
                    }
                }
#endif
                lcfg.desiredLanes = 4;
                lcfg.singleAttempt = true;
                lcfg.allowTps3 = false;
                lcfg.allowTps4 = false;
                lcfg.shortTrainingDelays = false;

                GaokunDp::DpLinkTrainer trainer(aux, hw.phyOps(), lcfg);
                GaokunDp::DpLinkResult lres{};
                dpPhase(6,"train-enter");
                const auto lerr = trainer.run(res.dpcd, lres);
                IOLog("GK3DP-R5 result=%s hw=%u phy=%u clk=%u cr=%u eq=%u\n",
                    GaokunDp::dpLinkErrorName(lerr),hw.lastStep(),hw.qmp().lastStep(),
                    hw.clocks().lastStep(),lres.crAttempts,lres.eqAttempts);
                dpPhase(7,"train-return");

                if (lerr != GaokunDp::DpLinkError::Ok || !dpStillConnected(req.ec)) {
                    appendFmt(reportBuf, reportCap, pos, "m2_abort=link:%s\n", GaokunDp::dpLinkErrorName(lerr));
                    appendFmt(reportBuf,reportCap,pos,"train_fail=ctrl:%u aux:%u code:%d retries:%u cr:%u eq:%u\n",
                              lres.patternCtrlFailures,lres.patternAuxFailures,int(lres.patternAuxError),
                              lres.patternRetries,lres.crAttempts,lres.eqAttempts);
                    if (lerr == GaokunDp::DpLinkError::Ok && !dpUsbBusy()) hw.resetLink();
                    return false;
                }
                const uint32_t mlReady = bus.read32(bus.ctx, GaokunDp::kDp0LinkBase + GaokunDp::kDpLinkMainlinkReady);
                const uint32_t qmpStatus = bus.read32(bus.ctx, GaokunDp::kQmp0Base + GaokunDp::kQmpDpPhyOff + GaokunDp::kQmpDpPhyStatus);
                const uint32_t linkCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + GaokunDp::kDpPortC0.dispccLinkCbcr);
                const uint32_t linkIntfCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + GaokunDp::kDpPortC0.dispccLinkIntfCbcr);

                appendFmt(reportBuf, reportCap, pos,
                          "m2_link=err:%s aux_reinit:%s rate:%u lanes:%u pat:%u cleared:%u att:%u cr:%u eq:%u fb:%u v:%u p:%u\n",
                          GaokunDp::dpLinkErrorName(lerr), GaokunDp::dpAuxStatusName(auxReinit),
                          lres.trainedRateKbps, unsigned(lres.trainedLanes),
                          unsigned(lres.trainingPattern), lres.patternCleared ? 1u : 0u,
                          lres.attempts, lres.crAttempts, lres.eqAttempts, lres.fallbacks,
                          unsigned(lres.voltageLevel), unsigned(lres.preEmphasisLevel));
                appendFmt(reportBuf, reportCap, pos,
                          "m2_link_st=%02x%02x%02x%02x%02x%02x hw_step:%u qmp_step:%u qmp_rd:0x%x clk_step:%u ctrl_step:%u ml_rdy:0x%x qmp_st:0x%x link_cbcr:0x%x/0x%x\n",
                          lres.finalLinkStatus[0], lres.finalLinkStatus[1],
                          lres.finalLinkStatus[2], lres.finalLinkStatus[3],
                          lres.finalLinkStatus[4], lres.finalLinkStatus[5],
                          hw.lastStep(), hw.qmp().lastStep(), hw.qmp().lastReadDetail(),
                          hw.clocks().lastStep(), hw.ctrl().lastStep(),
                          mlReady, qmpStatus, linkCbcr, linkIntfCbcr);

                IOLog("GK3DP-M2: link=%s rate=%u lanes=%u st=%02x%02x%02x ml_rdy=0x%x\n",
                      GaokunDp::dpLinkErrorName(lerr), lres.trainedRateKbps,
                      unsigned(lres.trainedLanes),
                      lres.finalLinkStatus[0], lres.finalLinkStatus[1], lres.finalLinkStatus[2],
                      mlReady);


                if (!dpStillConnected(req.ec)) { hw.resetLink(); return false; }
                if (lerr == GaokunDp::DpLinkError::Ok && modeBg == 2u) {
                    // M2A: DP0 P0 built-in checkerboard TPG (zero DPU writes!).
                    // CRITICAL: Enable DISPCC PIXEL0 clock BEFORE any DP0_P0 (0x0ae91000)
                    // MMIO access, and disable TPG BEFORE stopping PIXEL0 clock!
                    const auto &mode = tpgMode;
                    if (!GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,lres.trainedLanes,24u)) {
                        appendFmt(reportBuf,reportCap,pos,"m2_abort=insufficient_payload\n");
                        hw.resetLink();
                        return false;
                    }
                    appendFmt(reportBuf,reportCap,pos,"tpg_mode=%ux%u pclk_khz=%u\n",
                              unsigned(mode.width),unsigned(mode.height),mode.pixelClockKHz);
                    GaokunDp::DpStream stream(bus, GaokunDp::kDpPortC0, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    dpPhase(8,"pixclk-enter");
                    const bool pixOk = stream.startPixelClock(mode, lres.trainedRateKbps, &sres);

                    GaokunDp::DpControllerTpg tpg(bus, GaokunDp::kDpPortC0);
                    GaokunDp::DpControllerTpgResult tres{};
                    dpPhase(81,"tpg-enter");
                    const bool tpgOk = pixOk && tpg.enable(mode, &tres);

                    dpPhase(82,"stream-enter");
                    const auto serr = tpgOk
                        ? stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres)
                        : (pixOk ? GaokunDp::DpStreamError::BadMode : GaokunDp::DpStreamError::PixelClockFailed);

                    const uint32_t mlReady2 = bus.read32(bus.ctx, GaokunDp::kDp0LinkBase + GaokunDp::kDpLinkMainlinkReady);
                    const uint32_t pixCbcr = bus.read32(bus.ctx, GaokunDp::kDispcc0Base + GaokunDp::kDpPortC0.dispccPixel0Cbcr);
                    const uint32_t p0En = pixOk ? bus.read32(bus.ctx, GaokunDp::kDp0P0Base + GaokunDp::kDpP0TimingEngineEn) : 0u;
                    const uint32_t ahbSt2 = bus.read32(bus.ctx, GaokunDp::kDp0AhbBase + GaokunDp::kDpAhbIntrStatus2);

                    appendFmt(reportBuf, reportCap, pos,
                              "m2a_tpg=pix:%u ok:%u en:%u step:%u rb:0x%x stream:%s sstep:%u pix_on:%u sent:%u ml_rdy:%u m:%u n:0x%x d:0x%x mvid:%u nvid:%u tu:%u vb:%u\n",
                              pixOk ? 1u : 0u, tpgOk ? 1u : 0u, tres.enabled ? 1u : 0u, tres.failedStep, tres.readback,
                              GaokunDp::dpStreamErrorName(serr), stream.lastStep(),
                              sres.pixelClockEnabled ? 1u : 0u, sres.videoSent ? 1u : 0u,
                              sres.mainlinkReady ? 1u : 0u,
                              sres.pixelM, sres.pixelN, sres.pixelD,
                              sres.mvid, sres.nvid, sres.tuSizeMinus1, sres.validBoundary);
                    appendFmt(reportBuf, reportCap, pos,
                              "m2a_post=ml_rdy:0x%x pix_cbcr:0x%x p0_en:0x%x ahb_st2:0x%x\n",
                              mlReady2, pixCbcr, p0En, ahbSt2);

                    IOLog("GK3DP-M2A: pix=%u tpg=%u stream=%s sent=%u ml_rdy=0x%x pix_cbcr=0x%x\n",
                          pixOk ? 1u : 0u, tpgOk ? 1u : 0u, GaokunDp::dpStreamErrorName(serr),
                          sres.videoSent ? 1u : 0u, mlReady2, pixCbcr);
                    const bool started = serr == GaokunDp::DpStreamError::Ok && dpStillConnected(req.ec);
                    if (started) waitDisconnect();
                    // Linux teardown: bridge push_idle, then encoder/TPG timing
                    // off, then pixel clock off (stop()). Keep PIXEL0 running
                    // until tpg.disable() has finished touching P0.
                    if (serr == GaokunDp::DpStreamError::Ok) stream.pushIdle();
                    // A failed readback may follow a successful enable write.
                    // Quiesce the partially programmed TPG while PIXEL0 is on.
                    stopOk = !pixOk || tpg.disable();
                    if (pixOk) stream.stop();
                    if (!dpUsbBusy()) hw.resetLink();
                    return started;
                } else if (modeBg == 4u || modeBg == 7u || modeBg == 8u) {
                    // M3B: Native macOS WindowServer Dual-Display (/arm-io/dispext0)!
                    // UEFI Display Carveout layout [0xc6200000, 0xc8600000) (36 MiB):
                    //   [0xc6200000, 0xc81b4000): internal UBWC 4.0 double-buffer (slots 0 & 1, both orientations)
                    //   [0xc81b4000, 0xc81f4000): PR #162 hardware cursor slots (256 KiB)
                    //   [0xc8200000, 0xc8600000): 4.00 MiB disjoint external scanout window
                    // 1920x1080@60Hz RGB565 = 4,147,200 bytes = 0x3f4800 -> [0xc8200000, 0xc85f4800) < 0xc8600000.
                    constexpr uint32_t kInternalUbwcEnd     = 0xc81b4000u;
                    constexpr uint32_t kCursorReservedBytes = 0x00040000u; // 256 KiB
                    constexpr uint32_t kCarveoutEnd         = 0xc8600000u;
                    constexpr uint32_t kFrontIova           = 0xc8200000u;
                    constexpr uint32_t kSlotCap             = 0x00400000u; // 4.00 MiB
                    constexpr uint32_t kStride              = 1920u * 2u;  // 3840 bytes (RGB565)
                    static_assert(kFrontIova >= kInternalUbwcEnd + kCursorReservedBytes,
                                  "External scanout must stay strictly past internal UBWC + cursor slots");
                    static_assert(kFrontIova + kSlotCap <= kCarveoutEnd,
                                  "External scanout must stay inside UEFI Display Carveout");
                    static_assert(kStride * 1080u <= kSlotCap,
                                  "1080p RGB565 frame must fit inside external scanout window");
                    const bool scaled = modeBg==8u;
                    const bool preview = modeBg==7u || scaled;
                    const auto mode = preview ? tpgMode : GaokunDp::dpMode1080p60();
                    if (preview && (mode.width!=2560u || mode.height!=1440u ||
                                    lres.trainedRateKbps!=GaokunDp::kDpRateHbrKbps ||
                                    lres.trainedLanes!=4u || !GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,4,24))) {
                        appendFmt(reportBuf,reportCap,pos,"preview_abort=mode_or_link\n");
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    if (preview) {
                        appendFmt(reportBuf, reportCap,pos,"qhd_preview=2560x1440 plane=1920x1080 requested_xy=%u,%u bytes=4147200\n",scaled?0u:320u,scaled?0u:180u);
                        if (scaled) appendFmt(reportBuf,reportCap,pos,"qhd_scale=VIG2 1920x1080->2560x1440 bilinear\n");
                        dpPhase(80,"preview-map");
                        dpPublish(reportBuf);
                    }

                    static KernelDpBus *sLiveBus = nullptr;
                    sLiveBus = &kbus;
                    GaokunDp::MmioBus fwdBus{
                        nullptr,
                        [](void *, uint32_t addr) -> uint32_t {
                            return sLiveBus ? KernelDpBus::sRead32(sLiveBus, addr) : GaokunDp::kMmioReadInvalid;
                        },
                        [](void *, uint32_t addr, uint32_t val) {
                            if (sLiveBus) KernelDpBus::sWrite32(sLiveBus, addr, val);
                        },
                        &KernelDpBus::sDelayUs
                    };
                    static GaokunDp::DpDpuPipe *sDesktopPipe = nullptr;
                    if (!sDesktopPipe) sDesktopPipe = new GaokunDp::DpDpuPipe(fwdBus);
                    if (!sDesktopPipe) {
                        sLiveBus=nullptr;
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    GaokunDp::DpDpuPipe &dpu = *sDesktopPipe;

                    auto *frontMem = IODeviceMemory::withRange(kFrontIova, kSlotCap);
                    IOMemoryMap *frontMap = frontMem ? frontMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
                    if (frontMem) frontMem->release();

                    const bool mapsOk = frontMap &&
                        frontMap->getVirtualAddress() &&
                        frontMap->getLength() >= kSlotCap;

                    if (mapsOk) {
                        auto *fcpu = reinterpret_cast<uint16_t *>(frontMap->getVirtualAddress());
                        for (uint32_t i = 0; i < 1920u * 1080u; ++i) fcpu[i] = 0x10a3u;
                        __asm__ volatile("dsb sy" ::: "memory");
                    }

                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"m3b-dpu-prep");
                    const auto perr = mapsOk
                        ? (preview ? (scaled ? dpu.prepareScaledPreview(mode,dprep) : dpu.preparePreview(mode,dprep)) : dpu.prepareLinear(mode, kFrontIova, kStride, &dprep, true))
                        : GaokunDp::DpDpuError::BufferInvalid;
                    GaokunDp::DpStream stream(bus, GaokunDp::kDpPortC0, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    auto serr = GaokunDp::DpStreamError::BadMode;
                    auto kerr = GaokunDp::DpDpuError::NotActive;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        dpPhase(84,"m3b-stream");
                        serr = stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres);
                        if (serr == GaokunDp::DpStreamError::Ok) {
                            dpPhase(85,"m3b-kick");
                            kerr = dpu.kickoff(&dkick);
                        }
                    }

                    const unsigned activeMode=dprep.centeredFallback?7u:modeBg;
                    if (scaled) {
                        appendFmt(reportBuf,reportCap,pos,"scale_op=ver:%x read:%x want:%x mode:%u exp:%x got:%x\n",
                                  dprep.scalerVersion,dprep.scalerOpRead,dprep.scalerOpTarget,activeMode,
                                  dkick.expectedReg,dkick.actualReg);
                        appendFmt(reportBuf,reportCap,pos,"scale_ready=prep:%s stream:%s kick:%s readback:%x guard:%u\n",
                                  GaokunDp::dpDpuErrorName(perr),GaokunDp::dpStreamErrorName(serr),
                                  GaokunDp::dpDpuErrorName(kerr),dkick.failedReadback,unsigned(dkick.guardOk));
                        dpPublish(reportBuf);
                    }
                    bool connected = false;
                    uint32_t vsyncTicks = 0, vsyncOk = 0;
                    static GaokunDp::DpDesktop *sDesktop = nullptr;
                    if (kerr == GaokunDp::DpDpuError::Ok && dpStillConnected(req.ec)) {
                        auto readyFn = [](void *, void *surface) -> bool {
                            return surface != nullptr;
                        };
                        auto syncFn = [](void *, const GaokunDp::DpScanSlot &, size_t) -> bool {
                            __asm__ volatile("dsb sy" ::: "memory");
                            return true;
                        };
                        GaokunDp::DpDisplayLimits limits{};
                        limits.maxWidth = 2560u; limits.maxHeight = 1440u;
                        if (!sDesktop) {
                            sDesktop = new GaokunDp::DpDesktop(dpu, GaokunDp::nativeDesktopHooks(nullptr, readyFn), limits);
                        }
                        // Build single-mode EDID view matching the programmed desktop
                        // timing while preserving the real sink's raw EDID & identity.
                        GaokunDp::DpEdidReadResult synthEdid = res.edid;
                        if (synthEdid.blocksRead >= 1u &&
                            uint32_t(synthEdid.raw[126]) + 1u != synthEdid.blocksRead) {
                            const uint8_t oldExt = synthEdid.raw[126];
                            const uint8_t newExt = uint8_t(synthEdid.blocksRead - 1u);
                            synthEdid.raw[126] = newExt;
                            synthEdid.raw[127] = uint8_t(synthEdid.raw[127] + oldExt - newExt);
                        }
                        GaokunDp::DpVideoMode vm{};
                        vm.pixelClockKHz = mode.pixelClockKHz;
                        vm.hActive = mode.width; vm.hBlank = mode.hTotal - mode.width;
                        vm.hFrontPorch = mode.hFrontPorch; vm.hSyncWidth = mode.hSyncWidth;
                        vm.hBackPorch = mode.hBackPorch; vm.hTotal = mode.hTotal;
                        vm.vActive = mode.height; vm.vBlank = mode.vTotal - mode.height;
                        vm.vFrontPorch = mode.vFrontPorch; vm.vSyncWidth = mode.vSyncWidth;
                        vm.vBackPorch = mode.vBackPorch; vm.vTotal = mode.vTotal;
                        vm.refreshMilliHz = mode.refreshMilliHz; vm.refreshHz = 60u;
                        vm.hSyncPositive = true; vm.vSyncPositive = true;
                        synthEdid.info.modes[0] = vm;
                        synthEdid.info.preferredMode = vm;
                        synthEdid.info.modeCount = 1u;
                        synthEdid.info.preferredModeIndex = 0u;
                        synthEdid.info.hasPreferredMode = true;
                        synthEdid.info.valid = true;

                        GaokunDp::NativeDesktopInput inp{};
                        inp.edid = &synthEdid;
                        inp.index = 0u;
                        const GaokunDp::DpScanSlot slot{
                            reinterpret_cast<uint8_t *>(frontMap->getVirtualAddress()), kSlotCap, kFrontIova, kStride, true
                        };
                        inp.front = slot;
                        inp.back  = slot;
                        inp.ctx = nullptr;
                        inp.sync = syncFn;
                        inp.allowSingleSlot = true;

                        if (preview) {
                            dpPhase(87,"preview-fc");
                            uint32_t f0=bus.read32(bus.ctx,GaokunDp::kDpDpuIntf0Base+0xacu);
                            IOSleep(100);
                            uint32_t f1=bus.read32(bus.ctx,GaokunDp::kDpDpuIntf0Base+0xacu);
                            appendFmt(reportBuf,reportCap,pos,"preview_fc=%u/%u guard=%u\n",f0,f1,unsigned(dkick.guardOk));
                            dpPublish(reportBuf);
                            if (f0==f1 || f0==GaokunDp::kMmioReadInvalid || f1==GaokunDp::kMmioReadInvalid || !dpStillConnected(req.ec)) {
                                stream.pushIdle();
                                stopOk=dpu.stop()==GaokunDp::DpDpuError::Ok;
                                stream.stop();
                                if (!dpUsbBusy()) hw.resetLink();
                                sLiveBus=nullptr;
                                if (stopOk) OSSafeReleaseNULL(frontMap);
                                return false;
                            }
                        }
                        dpPhase(86,"m3b-connect");
                        connected = sDesktop && GaokunDp::nativeDesktopConnect(*sDesktop, inp);
                        const uint32_t tok = (connected && sDesktop) ? sDesktop->token() : 0u;
                        IOLog("GK3DP-M3B: connect=%u tok=%u maps=%u prep=%s stream=%s kick=%s\n",
                              unsigned(connected), tok, unsigned(mapsOk),
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr));

                        const uint32_t before = pos;
                        appendFmt(reportBuf, reportCap, pos,
                                  "m3b_desktop=connect:%u tok:%u maps:%u prep:%s stream:%s kick:%s\n",
                                  unsigned(connected), tok, unsigned(mapsOk),
                                  GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                                  GaokunDp::dpDpuErrorName(kerr));
                        dpPublish(reportBuf);
                        pos = before;
                        reportBuf[pos] = 0;

                        if (connected && tok) {
                            __atomic_store_n(&gDpLiveMode,activeMode,__ATOMIC_RELEASE);
                            dpPhase(9,"m3b-live");
                            uint32_t lastFc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x0acu);
                            GaokunDp::DesktopActivity stats{};
                            uint32_t hpdLowTicks = 0;
                            uint32_t checkCounter = 0;
                            for (;;) {
                                IOSleep(1);
                                const uint32_t fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x0acu);
                                if (fc != GaokunDp::kMmioReadInvalid && fc != lastFc) {
                                    lastFc = fc;
                                    ++vsyncTicks;
                                    const uint64_t absT = mach_absolute_time();
                                    const uint64_t contT = mach_continuous_time();
                                    if (GaokunDp::nativeDesktopFrame(tok, absT, contT,&stats)) ++vsyncOk;
                                    if (vsyncTicks == 1u || (vsyncTicks%60u)==0u) {
                                        const auto saved=pos;
                                        appendFmt(reportBuf,reportCap,pos,"preview_live=connect:1 frame:%u vsync:%u/%u submitted:%u completed:%u notify:%u active_mode:%u\n",
                                                  fc,vsyncOk,vsyncTicks,stats.submitted,stats.completed,stats.notifications,activeMode);
                                        dpPublish(reportBuf);
                                        pos=saved; reportBuf[pos]=0;
                                    }
                                    // Phase-locked sleep: INTF0 ticks every 16.67 ms (60 Hz),
                                    // so sleep 13 ms immediately after a tick to cut wakeups ~5x.
                                    IOSleep(13);
                                    checkCounter += 14u;
                                } else {
                                    ++checkCounter;
                                }
                                if (checkCounter >= 250u) { // every ~250 ms
                                    checkCounter = 0u;
                                    const uint32_t cur = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
                                    const unsigned curMux = (cur >> 2) & 3u;
                                    const unsigned curHpd = (cur >> 8) & 1u;
                                    const unsigned curCc = cur & 3u;
                                    if (!dpMode(gDpPendingRoute) || curMux!=2u || curCc!=req.ec.cc ||
                                        ((cur>>4)&15u)!=req.ec.pin ||
                                        __atomic_load_n(&gDpEdgeSeq,__ATOMIC_ACQUIRE)!=startEdgeSeq) break;
                                    if (curHpd == 0u) {
                                        if (++hpdLowTicks >= 6u) break;
                                    } else {
                                        hpdLowTicks = 0u;
                                    }
                                }
                            }
                        } else if (!preview) {
                            waitDisconnect();
                        }
                    }

                    appendFmt(reportBuf, reportCap, pos,
                              "m3b_end=connect:%u vsync:%u/%u prep:%s stream:%s kick:%s\n",
                              unsigned(connected), vsyncOk, vsyncTicks,
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr));
                    __atomic_store_n(&gDpLiveMode,0u,__ATOMIC_RELEASE);
                    // Let the final CTL flush complete while video is running.
                    const bool sentVideo=serr==GaokunDp::DpStreamError::Ok;
                    if (connected) {
                        stopOk = GaokunDp::nativeDesktopStopFetch();
                    } else {
                        stopOk = dpu.stop() == GaokunDp::DpDpuError::Ok;
                    }
                    appendFmt(reportBuf,reportCap,pos,"fetch_stop=%u dpu=%s rb=%x guard=%u recovered=%u stage=%u value=%x\n",
                              unsigned(stopOk),GaokunDp::dpDpuErrorName(dpu.last().error),
                              dpu.last().failedReadback,unsigned(dpu.last().guardOk),unsigned(dpu.recoveredFlush()),dpu.stopStage(),dpu.stopValue());
                    if (sentVideo) stream.pushIdle();
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                        appendFmt(reportBuf,reportCap,pos,"idle_confirmed=%u\n",unsigned(stream.idleConfirmed()));
                    }
                    if (!dpUsbBusy()) {
                        if (sentVideo && stopOk) {
                            const bool reset=hw.finishVideo();
                            appendFmt(reportBuf,reportCap,pos,"link_soft_reset=%u\n",unsigned(reset));
                            if (!reset) IOLog("GK3DP-EXT: controller reset unconfirmed\n");
                        } else hw.resetLink();
                    }
                    if (connected && stopOk) stopOk=GaokunDp::nativeDesktopFinishDisconnect();
                    sLiveBus = nullptr;
                    if (stopOk) OSSafeReleaseNULL(frontMap);
                    return connected;
                } else if (modeBg == 9u) {
                    // R34 phase 1: 8 MiB system-memory 2560x1440 RGB565 linear
                    // DMA. No DpDesktop / IOMobileFramebufferLegacy / WindowServer.
                    constexpr uint32_t kR34W=2560u, kR34H=1440u;
                    constexpr uint32_t kR34Stride=kR34W*2u;
                    constexpr uint32_t kR34Bytes=kR34Stride*kR34H; // 0x708000
                    constexpr uint32_t kR34Cap=0x00800000u;
                    if (tpgMode.width!=kR34W || tpgMode.height!=kR34H ||
                        tpgMode.pixelClockKHz!=241700u || tpgMode.hTotal!=2720u ||
                        tpgMode.vTotal!=1481u ||
                        lres.trainedRateKbps!=GaokunDp::kDpRateHbrKbps ||
                        lres.trainedLanes!=4u ||
                        !GaokunDp::dpModeFitsLink(tpgMode,lres.trainedRateKbps,4,16)) {
                        appendFmt(reportBuf,reportCap,pos,"r34_abort=link_or_mode\n");
                        stopOk=false;
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    auto *qhdDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                        kernel_task,
                        IOOptionBits(kIODirectionInOut)|IOOptionBits(kIOMemoryPhysicallyContiguous),
                        kR34Cap, 0x00000000fffff000ULL);
                    const bool prepOk = qhdDesc && (qhdDesc->prepare()==kIOReturnSuccess);
                    IOByteCount segLen=0;
                    const uint64_t qhdPa = prepOk ? uint64_t(qhdDesc->getPhysicalSegment(0,&segLen)) : 0ULL;
                    void *qhdVa = prepOk ? qhdDesc->getBytesNoCopy() : nullptr;
                    const bool overlap = qhdPa && (qhdPa < 0xc8600000ULL) &&
                                         (qhdPa + kR34Cap > 0xc6200000ULL);
                    const bool allocOk = prepOk && qhdVa && qhdPa!=0ULL && segLen>=kR34Cap &&
                                         (qhdPa+kR34Cap)<=0x100000000ULL && !overlap;
                    appendFmt(reportBuf,reportCap,pos,
                              "r34_alloc=ok:%u pa:0x%llx seg:0x%llx overlap:%u cap:%u\n",
                              unsigned(allocOk),(unsigned long long)qhdPa,
                              (unsigned long long)segLen,unsigned(overlap),kR34Cap);
                    if (!allocOk) {
                        if (prepOk) qhdDesc->complete();
                        OSSafeReleaseNULL(qhdDesc);
                        stopOk=false;
                        if (!dpUsbBusy()) hw.resetLink();
                        dpPublish(reportBuf);
                        return false;
                    }
                    static const uint16_t kR34Bars[8]={
                        0xffffu,0xffe0u,0x07ffu,0x07e0u,0xf81fu,0xf800u,0x001fu,0x0000u};
                    auto *qcpu=reinterpret_cast<uint16_t *>(qhdVa);
                    for (uint32_t y=0;y<kR34H;++y) {
                        uint16_t *row=qcpu+static_cast<size_t>(y)*kR34W;
                        for (uint32_t x=0;x<kR34W;++x) row[x]=kR34Bars[x/(kR34W/8u)];
                    }
                    flush_dcache64(static_cast<addr64_t>(uintptr_t(qcpu)),
                                   static_cast<unsigned>(kR34Bytes),0);
                    __asm__ volatile("dsb sy" ::: "memory");

                    auto *fsr4Mem=IODeviceMemory::withRange(0x15084000u,0x100u);
                    IOMemoryMap *fsr4Map=fsr4Mem?fsr4Mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
                    if (fsr4Mem) fsr4Mem->release();
                    auto *fsr126Mem=IODeviceMemory::withRange(0x150fe000u,0x100u);
                    IOMemoryMap *fsr126Map=fsr126Mem?fsr126Mem->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
                    if (fsr126Mem) fsr126Mem->release();
                    auto fsrRead=[&](IOMemoryMap *m)->uint32_t {
                        if (!m || !m->getVirtualAddress() || m->getLength()<0x5cu)
                            return GaokunDp::kMmioReadInvalid;
                        const uintptr_t base=static_cast<uintptr_t>(m->getVirtualAddress());
                        uint32_t v=*reinterpret_cast<volatile uint32_t *>(base+0x58u);
                        __asm__ volatile("dsb ld" ::: "memory");
                        return v;
                    };
                    appendFmt(reportBuf,reportCap,pos,"r34_fsr=map:%u/%u base:0x%x/0x%x\n",
                              unsigned(fsr4Map!=nullptr),unsigned(fsr126Map!=nullptr),
                              fsrRead(fsr4Map),fsrRead(fsr126Map));

                    GaokunDp::DpDpuPipe dpu(bus);
                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"r34-dpu-prep");
                    const auto perr=dpu.preparePackedTrial(tpgMode,uint32_t(qhdPa),kR34Stride,dprep);
                    GaokunDp::DpStream stream(bus,GaokunDp::kDpPortC0,hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    auto serr=GaokunDp::DpStreamError::BadMode;
                    auto kerr=GaokunDp::DpDpuError::NotActive;
                    if (perr==GaokunDp::DpDpuError::Ok) {
                        dpPhase(84,"r34-stream");
                        serr=stream.program(tpgMode,lres.trainedRateKbps,lres.trainedLanes,&sres);
                        if (serr==GaokunDp::DpStreamError::Ok) {
                            dpPhase(85,"r34-kick");
                            kerr=dpu.kickoff(&dkick);
                        }
                    }
                    const bool scanOk = kerr==GaokunDp::DpDpuError::Ok;
                    appendFmt(reportBuf,reportCap,pos,
                              "r34_scan=prep:%s stream:%s kick:%s guard:%u rb:0x%x\n",
                              GaokunDp::dpDpuErrorName(perr),GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr),unsigned(dkick.guardOk),
                              dkick.failedReadback);
                    IOLog("GK3DP-R34: pa=0x%llx prep=%s stream=%s kick=%s\n",
                          (unsigned long long)qhdPa,GaokunDp::dpDpuErrorName(perr),
                          GaokunDp::dpStreamErrorName(serr),GaokunDp::dpDpuErrorName(kerr));
                    const bool sentVideo = serr==GaokunDp::DpStreamError::Ok;
                    uint32_t sampleT[4]={0,0,0,0}, sampleFc[4]={0,0,0,0};
                    uint32_t sample4[4]={0,0,0,0}, sample126[4]={0,0,0,0};
                    uint32_t sampleCount=0;
                    if (scanOk) {
                        __atomic_store_n(&gDpLiveMode,9u,__ATOMIC_RELEASE);
                        dpPhase(9,"r34-live");
                        dpPublish(reportBuf);
                        static const uint32_t kSampleMs[4]={1000u,5000u,15000u,30000u};
                        uint32_t t=0,hpdLowTicks=0;
                        for (;;) {
                            IOSleep(250);
                            t+=250;
                            if (!dpMode(gDpPendingRoute) ||
                                __atomic_load_n(&gDpEdgeSeq,__ATOMIC_ACQUIRE)!=startEdgeSeq) break;
                            const uint32_t cur=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
                            if (((cur>>2)&3u)!=2u || (cur&3u)!=req.ec.cc ||
                                ((cur>>4)&15u)!=req.ec.pin) break;
                            if (((cur>>8)&1u)==0u) { if (++hpdLowTicks>=6u) break; }
                            else hpdLowTicks=0u;
                            if (sampleCount<4u && t>=kSampleMs[sampleCount]) {
                                const uint32_t fc=bus.read32(bus.ctx,GaokunDp::kDpDpuIntf0Base+0x0acu);
                                const uint32_t f4=fsrRead(fsr4Map), f126=fsrRead(fsr126Map);
                                sampleT[sampleCount]=t; sampleFc[sampleCount]=fc;
                                sample4[sampleCount]=f4; sample126[sampleCount]=f126;
                                ++sampleCount;
                                const uint32_t keep=pos;
                                appendFmt(reportBuf,reportCap,pos,
                                          "r34_tick=t:%u fc:%u f4:0x%x f126:0x%x\n",
                                          t,fc,f4,f126);
                                dpPublish(reportBuf);
                                pos=keep; reportBuf[pos]=0;
                            }
                            // Keep scanning after the 30s sample so the host
                            // can issue run=0 to exercise the clean stop path.
                            // Bounded safety stop if the host disappears.
                            if (sampleCount>=4u && t>=90000u) break;
                        }
                        appendFmt(reportBuf,reportCap,pos,
                                  "r34_ticks=n:%u t:%u/%u/%u/%u fc:%u/%u/%u/%u f4:%x/%x/%x/%x f126:%x/%x/%x/%x\n",
                                  sampleCount,sampleT[0],sampleT[1],sampleT[2],sampleT[3],
                                  sampleFc[0],sampleFc[1],sampleFc[2],sampleFc[3],
                                  sample4[0],sample4[1],sample4[2],sample4[3],
                                  sample126[0],sample126[1],sample126[2],sample126[3]);
                        IOLog("GK3DP-R34: ticks=%u fc=%u/%u/%u/%u f4=%x/%x/%x/%x f126=%x/%x/%x/%x\n",
                              sampleCount,sampleFc[0],sampleFc[1],sampleFc[2],sampleFc[3],
                              sample4[0],sample4[1],sample4[2],sample4[3],
                              sample126[0],sample126[1],sample126[2],sample126[3]);
                        if (sentVideo) stream.pushIdle();
                    }
                    stopOk = dpu.stop()==GaokunDp::DpDpuError::Ok;
                    appendFmt(reportBuf,reportCap,pos,
                              "fetch_stop=%u dpu=%s rb=%x guard=%u recovered=%u stage=%u value=%x\n",
                              unsigned(stopOk),GaokunDp::dpDpuErrorName(dpu.last().error),
                              dpu.last().failedReadback,unsigned(dpu.last().guardOk),
                              unsigned(dpu.recoveredFlush()),dpu.stopStage(),dpu.stopValue());
                    if (perr==GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                        appendFmt(reportBuf,reportCap,pos,"idle_confirmed=%u\n",
                                  unsigned(stream.idleConfirmed()));
                    }
                    if (!dpUsbBusy()) {
                        if (sentVideo && stopOk) {
                            const bool reset=hw.finishVideo();
                            appendFmt(reportBuf,reportCap,pos,"link_soft_reset=%u\n",unsigned(reset));
                        } else hw.resetLink();
                    }
                    __atomic_store_n(&gDpLiveMode,0u,__ATOMIC_RELEASE);
                    OSSafeReleaseNULL(fsr4Map); OSSafeReleaseNULL(fsr126Map);
                    if (stopOk || !dpu.active()) {
                        if (prepOk) qhdDesc->complete();
                        OSSafeReleaseNULL(qhdDesc);
                    } else appendFmt(reportBuf,reportCap,pos,"r34_buf=kept\n");
                    return scanOk;
                } else {
                    const bool qhd = modeBg == 5u || modeBg == 6u;
                    const bool band = modeBg == 6u;
                    const auto mode = qhd ? tpgMode : GaokunDp::dpMode720p60();
                    if (qhd && (mode.width != 2560u || mode.height != 1440u ||
                                lres.trainedRateKbps != GaokunDp::kDpRateHbrKbps ||
                                lres.trainedLanes != 4u || !GaokunDp::dpModeFitsLink(mode,lres.trainedRateKbps,4,24))) {
                        appendFmt(reportBuf,reportCap,pos,"qhd_abort=link_or_mode\n");
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    constexpr uint32_t kExtBufIova = 0xc8200000u;
                    constexpr uint32_t kExtBytes = 1280u * 720u * 4u;
                    static_assert(kExtBytes == 2560u*360u*4u && kExtBufIova+kExtBytes<=0xc8600000u,
                                  "external plane must fit in the independent slot");
                    const uint32_t kExtStride = mode.width * 4u;
                    uint32_t filled = 0;
                    if (modeBg != 5u) {
                        auto *fbMem = IODeviceMemory::withRange(kExtBufIova, kExtBytes);
                        IOMemoryMap *fbMap = fbMem ? fbMem->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
                        if (fbMem) fbMem->release();
                        if (fbMap && fbMap->getVirtualAddress() && fbMap->getLength() >= kExtBytes) {
                            auto *dst = reinterpret_cast<uint8_t *>(fbMap->getVirtualAddress());
                            filled = GaokunDp::dpFillTestPattern(dst,mode.width,band?360u:720u,kExtStride,
                                                               GaokunDp::DpTestPattern::ColorBars8);
                            __asm__ volatile("dsb sy" ::: "memory");
                        }
                        OSSafeReleaseNULL(fbMap);
                    }
                    if ((band && filled != kExtBytes) || !dpStillConnected(req.ec)) {
                        appendFmt(reportBuf,reportCap,pos,"dpu_abort=fill_or_route\n");
                        if (!dpUsbBusy()) hw.resetLink();
                        return false;
                    }
                    GaokunDp::DpDpuPipe dpu(bus);
                    GaokunDp::DpDpuResult dprep{}, dkick{};
                    dpPhase(83,"dpu-prep");
                    if (qhd) appendFmt(reportBuf,reportCap,pos,"qhd_lm2=2560x1440 plane=%s bytes=%u\n",
                                       band?"2560x360":"solid",filled);
                    const auto perr = qhd ? dpu.prepareQhdProbe(mode,band,dprep)
                        : (filled == kExtBytes ? dpu.prepareLinear(mode,kExtBufIova,kExtStride,&dprep)
                                              : dpu.prepareSolid(mode,0xff00cc44u,&dprep));
                    GaokunDp::DpStream stream(bus, GaokunDp::kDpPortC0, hw.ctrl());
                    GaokunDp::DpStreamResult sres{};
                    auto serr = GaokunDp::DpStreamError::BadMode;
                    auto kerr = GaokunDp::DpDpuError::NotActive;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        dpPhase(84,"dpu-stream");
                        serr = stream.program(mode, lres.trainedRateKbps, lres.trainedLanes, &sres);
                        if (serr == GaokunDp::DpStreamError::Ok) {
                            dpPhase(85,"dpu-kick");
                            kerr = dpu.kickoff(&dkick);
                        }
                    }
                    IOSleep(100);
                    const uint32_t intf0Fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf0Base + 0x0acu);
                    const uint32_t intf1Fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf1Base + 0x0acu);
                    const uint32_t intf2Fc = bus.read32(bus.ctx, GaokunDp::kDpDpuIntf2Base + 0x0acu);
                    appendFmt(reportBuf, reportCap, pos,
                              "m2b_dpu=linear:%u iova:0x%x prep:%s stream:%s kick:%s guard:%u fail_rb:0x%x fc:%u/%u/%u\n",
                              (filled == kExtBytes) ? 1u : 0u, kExtBufIova,
                              GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                              GaokunDp::dpDpuErrorName(kerr), dkick.guardOk ? 1u : 0u,
                              dkick.failedReadback, intf0Fc, intf1Fc, intf2Fc);
                    IOLog("GK3DP-M2B: prep=%s stream=%s kick=%s fc=%u/%u/%u\n",
                          GaokunDp::dpDpuErrorName(perr), GaokunDp::dpStreamErrorName(serr),
                          GaokunDp::dpDpuErrorName(kerr), intf0Fc, intf1Fc, intf2Fc);
                    const bool started = kerr == GaokunDp::DpDpuError::Ok && dpStillConnected(req.ec);
                    if (started) waitDisconnect();
                    // PUSH_IDLE before INTF0 timing off, then pixel clock off.
                    if (serr == GaokunDp::DpStreamError::Ok) stream.pushIdle();
                    stopOk = dpu.stop() == GaokunDp::DpDpuError::Ok;
                    if (perr == GaokunDp::DpDpuError::Ok) {
                        stream.stop();
                    }
                    if (!dpUsbBusy()) hw.resetLink();
                    return started;
                }
            };
            const bool started = runVideo();
            dpPhase(10,"restore");
            bool pcsOk = !pcsChanged;
            bool released = false;
            if (!dpUsbBusy()) {
                if (pcsChanged) {
                    const uint32_t addr = GaokunDp::kQmp0Base + 0x1440u;
                    const uint32_t current = bus.read32(bus.ctx, addr);
                    if (current != GaokunDp::kMmioReadInvalid) {
                        bus.write32(bus.ctx, addr, (current & ~1u) | (savedPcs & 1u));
                        const uint32_t rb = bus.read32(bus.ctx, addr);
                        pcsOk = rb != GaokunDp::kMmioReadInvalid && ((rb ^ savedPcs) & 1u) == 0;
                    }
                }
                released = GaokunDp::gaokunDpProbeRelease(bus, res);
            }
            clean = stopOk && pcsOk && released && res.clocksRestored;
            // Regenerate M1 after release. Preserve M2 diagnostics separately
            // so the terminal report cannot claim the probe is still held.
            static char finalReport[4096] = {};
            const uint32_t finalCap = sizeof(finalReport);
            uint32_t end = GaokunDp::formatDpProbeResult(res, finalReport, finalCap);
            appendFmt(finalReport, finalCap, end,
                      "m2_video=%s stop_ok=%u pcs_ok=%u m1_release=%s errors=%u\n",
                      started ? "ended" : "failed", unsigned(stopOk), unsigned(pcsOk),
                      res.releasePending ? "usb_owned_skip" : released ? "ok" : "failed",
                      res.rollbackErrors);
            if (probeEnd < reportCap)
                appendFmt(finalReport, finalCap, end, "%s", reportBuf + probeEnd);
            memcpy(reportBuf, finalReport, end + 1u);
            pos = end;
        }
        kbus.closeAll();
    }

    char line[256] = {};
    GaokunDp::formatDpProbeLine(res, line, sizeof(line));
    IOLog("GK3DP-M1: %s\n", line);

    const uint32_t copyLen = pos < reportCap ? pos : uint32_t(reportCap - 1u);
    reportBuf[copyLen] = 0;
    clean = clean && (!res.rollbackAttempted || (res.rollbackOk && res.clocksRestored));
    dropLane(clean);
    clean = clean && __atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE)!=kLaneFault;
    appendFmt(reportBuf, reportCap, pos, "route=%u clean=%u\n", gDpPendingRoute, unsigned(clean));
    dpPublish(reportBuf);
    if (modeBg==1 && clean && res.status==GaokunDp::DpProbeStatus::Ok &&
        res.rollbackAttempted && res.rollbackOk && dpStillConnected(req.ec))
        __atomic_store_n(&gDpAuxPassed,gDpPendingRoute,__ATOMIC_RELEASE);
    dpPhase(clean?12:13,clean?"finished":"fault");
    dpFinishThread(gDpPendingRoute, true);
    thread_terminate(current_thread());
}

static int sysctlDpProbe SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    const auto lane = __atomic_load_n(&gDpLane, __ATOMIC_ACQUIRE);
    if (lane == kLaneUsb || lane == kLaneUsbPreparing) {
        char busyMsg[] = "status=usb3_owned\nusb3_owned=1\n";
        return SYSCTL_OUT(req,busyMsg,sizeof(busyMsg));
    }
    if (lane == kLaneFault && __atomic_load_n(&gDpPublished,__ATOMIC_ACQUIRE) >= 3u) {
        char fault[] = "status=phy_recovery_required\n";
        return SYSCTL_OUT(req,fault,sizeof(fault));
    }
    const unsigned index = __atomic_load_n(&gDpPublished, __ATOMIC_ACQUIRE);
    if (index < 3u) {
        auto &slot = gDpReports[index];
        if (!dpPin(slot)) return EBUSY;
        const int rc = SYSCTL_OUT(req, slot.text, strlen(slot.text) + 1u);
        __atomic_store_n(&slot.lock, 0u, __ATOMIC_RELEASE);
        return rc;
    }
    char msg[192] = {};
    const uint32_t route = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
    const bool busy = dpUsbBusy();
    const unsigned mux = (route >> 2) & 3u;
    const char *state = __atomic_load_n(&gDpThreadStarted, __ATOMIC_ACQUIRE) ?
        "pending" : !route ? "idle" : busy ? "usb3_owned" :
        mux != 2u ? "not_dp_only" : "waiting";
    snprintf(msg, sizeof(msg), "status=%s\nec_cc=%u\nec_mux=%u\nec_pin=%u\nec_hpd=%u\nusb3_owned=%u\n",
             state, route & 3u, mux, (route >> 4) & 15u, (route >> 8) & 1u, unsigned(busy));
    return SYSCTL_OUT(req, msg, strlen(msg) + 1u);
}

// 0 cancels, 1 reads EDID and restores, 2 runs the P0 TPG only after a
// verified read/restore on the same attachment, 3 runs the DPU INTF0 path
// (requires boot arg gk-dp-probe>=3). No persisted arming.
static int dpRequest(unsigned mode) {
    const auto r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    if (!mode) { __atomic_store_n(&gDpCommand,0x10u,__ATOMIC_RELEASE); return 0; }
    unsigned bg=0;
    if (mode>9 || !PE_parse_boot_argn(GaokunDp::kDpProbeBootArg,&bg,sizeof(bg)) ||
        bg<1 || bg>4 || (mode<=3 && bg<mode) || (mode>=4 && bg<3)) return EINVAL;
    if ((r&3u)>1 || ((r>>2)&3u)!=2 || !(r&0x100u)) return ENXIO;
    const auto lane=__atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE);
    if (lane==kLaneFault || lane==kLaneUsbPreparing || lane==kLaneVideo ||
        __atomic_load_n(&gDpThreadStarted,__ATOMIC_ACQUIRE)) return EBUSY;
    if ((mode==2 || mode>=5) && __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE)!=r) return EINVAL;
    if (mode==1) __atomic_store_n(&gDpAuxPassed,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpCompleted,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpSubstep,0u,__ATOMIC_RELEASE);
    dpPhase(1,"requested");
    __atomic_store_n(&gDpCommand,(r&~kDpRouteMask)|mode,__ATOMIC_RELEASE);
    __atomic_store_n(&gDpSwitchEnabled,1u,__ATOMIC_RELEASE);
    dpSchedule();
    return 0;
}
static int sysctlDpRun SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    unsigned v=dpMode(__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE));
    int err=SYSCTL_OUT(req,&v,sizeof(v));
    if (err || !req->newptr) return err;
    if (req->newlen!=sizeof(v)) return EINVAL;
    err=SYSCTL_IN(req,&v,sizeof(v));
    return err?err:dpRequest(v);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_run, CTLTYPE_INT | CTLFLAG_RW,
            nullptr,0,sysctlDpRun,"I","DP manual 0 cancel 1 AUX 2 TPG 3 DPU 4 Desktop 5 QHD-solid 6 QHD-band 7 QHD-preview 8 QHD-scaled 9 R34-sysmem8m");
static int sysctlDpSwitch SYSCTL_HANDLER_ARGS {
    (void)oidp; (void)arg1; (void)arg2;
    char msg[256] = {};
    const auto lane=__atomic_load_n(&gDpLane,__ATOMIC_ACQUIRE);
    const char *name=lane==kLaneUsb?"usb":lane==kLaneVideo?"dp":
        lane==kLaneUsbPreparing?"transition":lane==kLaneIdle?"idle":"fault";
    const auto r=__atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE);
    snprintf(msg,sizeof(msg),"R35 step=%u mode=%u phase=%u mux=%u hpd=%u aux_ok=%u enabled=%u lane=%s parked=%u route=%u parks=%u resumes=%u errors=%u live_mode=%u first_dp_ms=%u\n",
             __atomic_load_n(&gDpSubstep,__ATOMIC_ACQUIRE),dpMode(r),__atomic_load_n(&gDpPhase,__ATOMIC_ACQUIRE),(r>>2)&3u,(r>>8)&1u,
             unsigned(r && __atomic_load_n(&gDpAuxPassed,__ATOMIC_ACQUIRE)==r),
             __atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE),name,
             __atomic_load_n(&gDpParked,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gDpLatest,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gDpParks,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpResumes,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpSwitchErrors,__ATOMIC_RELAXED),
             __atomic_load_n(&gDpLiveMode,__ATOMIC_ACQUIRE),__atomic_load_n(&gFirstDpMs,__ATOMIC_ACQUIRE));
    return SYSCTL_OUT(req,msg,strlen(msg)+1u);
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_switch,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDpSwitch, "A", "Gaokun3 C0 DP and USB3 handoff");

SYSCTL_PROC(_kern, OID_AUTO, gaokun_dp_probe,
            CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDpProbe, "A", "Gaokun3 DP0 probe/bring-up result");

static void dpSchedule() {
    const uint32_t route = __atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE);
    const auto completed = __atomic_load_n(&gDpCompleted,__ATOMIC_ACQUIRE);
    if (!dpMode(route) || completed == route) return;
    if (completed) {
        uint32_t bg = 0;
        PE_parse_boot_argn(GaokunDp::kDpProbeBootArg, &bg, sizeof(bg));
        if (bg < 2u || bg > 4u) return;
    }
    GaokunDp::GkDpEcState ec{};
    ec.valid = true;
    ec.cc = route & 3u;
    ec.mux = (route >> 2) & 3u;
    ec.pin = (route >> 4) & 15u;
    ec.hpd = (route >> 8) & 1u;
    ec.irq = __atomic_load_n(&gDpIrq,__ATOMIC_ACQUIRE);
    // DP_ONLY programs all four lanes. A mixed USB/DP mux cannot use it.
    if (ec.mux != 2u || GaokunDp::gaokunDpProbeGate(1u, ec, dpUsbBusy()) !=
        GaokunDp::DpProbeStatus::Ok) return;
    const auto portOwner = gaokun_ext_usb_owner(0u);
    if (portOwner != 0u && portOwner != kGaokunExtUsbCover) return;
    uint32_t expected = 0;
    if (!__atomic_compare_exchange_n(&gDpThreadStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    if (__atomic_load_n(&gDpLatest, __ATOMIC_ACQUIRE) != route ||
        __atomic_load_n(&gDpCompleted, __ATOMIC_ACQUIRE) == route) {
        __atomic_store_n(&gDpThreadStarted,0u,__ATOMIC_RELEASE);
        return;
    }
    gDpPendingEc = ec;
    gDpPendingRoute = route;
    thread_t th = nullptr;
    if (kernel_thread_start(dpProbeThread, nullptr, &th) == KERN_SUCCESS)
        thread_deallocate(th);
    else
        __atomic_store_n(&gDpThreadStarted, 0u, __ATOMIC_RELEASE);
}

} // namespace

// Only after Cover aborts a failed publication and verifies halt. Never on HPD.
extern "C" bool gaokun_dp_usb_aborted(unsigned index, unsigned halted) {
    if (index || !halted || gaokun_ext_usb_owner(0u) != kGaokunExtUsbCover) return false;
    uint32_t expected = kLaneUsb;
    return __atomic_compare_exchange_n(&gDpLane,&expected,kLaneIdle,false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
}

extern "C" void gaokun_dp_ec_update(unsigned port, unsigned cc, unsigned mux,
                                    unsigned pin, unsigned hpd, unsigned irq) {
    if (port != 0u) return;
    uint32_t bg = 0;
    if (!PE_parse_boot_argn(GaokunDp::kDpProbeBootArg, &bg, sizeof(bg)) || bg < 1u || bg > 4u)
        return;
    GaokunDp::GkDpEcState ec{};
    ec.valid = true;
    ec.cc = uint8_t(cc & 3u);
    ec.mux = uint8_t(mux & 3u);
    ec.pin = uint8_t(pin & 15u);
    ec.hpd = uint8_t(hpd & 1u);
    ec.irq = uint8_t(irq & 1u);
    __atomic_store_n(&gDpIrq, unsigned(ec.irq), __ATOMIC_RELEASE);
    const uint32_t route = dpRecordRoute(dpRoute(ec));
    // R35: EC thread is the sole writer. Include attachment generation
    // so a disconnect or transient PD state restarts qualification.
    static uint32_t candidate=0, samples=0;
    if (bg==3u && !__atomic_load_n(&gDpBootRoute,__ATOMIC_ACQUIRE)) {
        if (route!=candidate) { candidate=route; samples=0; }
        if (samples<3u) ++samples;
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        uint32_t zero=0;
        if (ec.hpd && ec.mux==2u) {
            uint32_t unset=0;
            __atomic_compare_exchange_n(&gFirstDpMs,&unset,unsigned(ns/1000000ull),false,
                                        __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
        }
        if (samples==3u && dpEarlyCable(bg,route,ns) && !dpUsbBusy() &&
            !__atomic_load_n(&gDpSwitchEnabled,__ATOMIC_ACQUIRE) &&
            __atomic_compare_exchange_n(&gDpBootRoute,&zero,route,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            uint32_t empty=0;
            if (__atomic_compare_exchange_n(&gDpCommand,&empty,(route&~kDpRouteMask)|8u,false,
                                            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                __atomic_store_n(&gDpSwitchEnabled,1u,__ATOMIC_RELEASE);
                IOLog("GK3DP-R35: boot arm ms=%u route=%u\n",unsigned(ns/1000000ull),route);
            }
        }
    }
    // Only explicit opt-in gk-dp-probe=4 auto-arms M3B (mode=4) once at boot
    // when C0 is already in DP-only mode (mux=2, hpd=1) and USB3 is not busy.
    if (bg == 4u && ec.mux == 2u && ec.hpd == 1u && ec.cc < 2u && !dpUsbBusy()) {
        static uint32_t sAutoArmed = 0;
        uint32_t zero = 0;
        if (__atomic_compare_exchange_n(&sAutoArmed, &zero, 1u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            unsigned empty=0;
            if (!__atomic_compare_exchange_n(&gDpCommand,&empty,(route & ~kDpRouteMask) | 4u,
                                             false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return;
            __atomic_store_n(&gDpSwitchEnabled, 1u, __ATOMIC_RELEASE);
        }
    }
    dpSchedule();
}
