// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan cycle-accurate frame-by-frame simulator & unit test suite for
// GaokunDpuRefresh (SC8280XP DPU 8.0 + dual-DSI6G 60 <-> 120 Hz DSC VFP switching).
//
// Proves the hardware timing contract:
//   - INTF_VSYNC_PERIOD_F0 / INTF_PROG_FETCH_START are double-buffered behind
//     CTL_INTF_FLUSH + CTL_FLUSH BIT(31) and latch ONLY at VSync.
//   - DSI0/1 DSI_TOTAL takes effect IMMEDIATELY (unbuffered) on the live frame.
//   - Both 60 -> 120 Hz (shortenAfterLatch) and 120 -> 60 Hz (lengthenAfterLatch)
//     complete with ZERO frames having mismatched active INTF vs live DSI totals,
//     with all ordered DSI writes wrapped inside ops.critical (gShortenLock) in
//     active lines [87, kVactiveEnd], and fail-closed on bus faults or scan stall.
#include "../board/gaokun3/display/GaokunDpuRefresh.h"
#include "../board/gaokun3/native/GaokunTouchStats.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace {

using namespace GaokunDpuProbe;
using namespace GaokunDpuRefresh;

constexpr uint32_t kHt = 427U;
constexpr uint32_t kDsi60Total = ((kVtotal60Hz - 1U) << 16) | (kHt - 1U);
constexpr uint32_t kDsi120Total = ((kVtotal120Hz - 1U) << 16) | (kHt - 1U);
constexpr uint32_t kUefiFetch60 = 2583U * kHt + 1U; // 1102942 (real gaokun3 UEFI)
constexpr uint32_t kLinuxFetch120 = (kVtotal120Hz - 2U) * kHt + 1U; // 1167419

struct PanelSim {
    // Hardware timing state.
    uint32_t activeIntf1Vt = kVtotal60Hz;
    uint32_t activeIntf2Vt = kVtotal60Hz;
    uint32_t shadowIntf1Vs = kHt * kVtotal60Hz;
    uint32_t shadowIntf2Vs = kHt * kVtotal60Hz;
    uint32_t shadowFetch1  = kUefiFetch60;
    uint32_t shadowFetch2  = kUefiFetch60;
    uint32_t activeFetch1  = kUefiFetch60;
    uint32_t activeFetch2  = kUefiFetch60;
    uint32_t intfCfg1      = kIntfCfgProgFetchBit;
    uint32_t intfCfg2      = kIntfCfgProgFetchBit;

    uint32_t dsi0Total = kDsi60Total;
    uint32_t dsi1Total = kDsi60Total;

    uint32_t ctlIntfFlush = 0U;
    uint32_t ctlFlush     = 0U;

    uint32_t frameCount1 = 100U;
    uint32_t frameCount2 = 100U;
    uint32_t lineCount   = 1200U; // start mid-active

    // Fault-injection & synchronization controls.
    bool stallScan            = false;
    bool skipActiveWindow     = false;
    bool failDsi0Write        = false;
    bool failDsi1Write        = false;
    bool slipVfpOnFirstCrit   = false;
    bool vfpSlippedOnce       = false;
    bool stallOnNext25ms      = false;
    unsigned extraFlushDelayFrames = 0U; // hold CTL_FLUSH BIT(31) pending N extra VSyncs
    bool requireCriticalOnDsi = true;

    // Instrumentation / invariants.
    int criticalDepth          = 0;
    unsigned criticalEnters    = 0U;
    unsigned gateAcquires      = 0U;
    unsigned gateReleases      = 0U;
    bool gateHeld              = false;
    bool gateHeldDuring25ms    = false;
    unsigned delay25msCalls    = 0U;
    unsigned delay50msCalls    = 0U;
    unsigned dsiWrites         = 0U;
    unsigned dsiWritesOutsideCrit = 0U;
    unsigned dsiWritesOutsideActive = 0U;
    unsigned dsiWritesWhileFlushPending = 0U;
    unsigned mismatchedFrames  = 0U;
    unsigned completedFrames   = 0U;
    unsigned adoptCalls        = 0U;

    uint32_t dsi0Vt() const { return (dsi0Total >> 16) + 1U; }
    uint32_t dsi1Vt() const { return (dsi1Total >> 16) + 1U; }

    void advanceUs(uint32_t us) {
        if (us == kWarmVerifyUs) {
            ++delay25msCalls;
            if (gateHeld) gateHeldDuring25ms = true;
            if (stallOnNext25ms) {
                stallOnNext25ms = false;
                stallScan = true;
            }
        } else if (us == kColdVerifyUs) {
            ++delay50msCalls;
        }
        if (stallScan) return;
        // SC8280XP dual-DSI DSC line period is ~3.046 us/line (2736 lines = 8333 us).
        // Use 3 us/line (exact enough and deterministic for all windows).
        uint32_t lines = us / 3U;
        if (!lines && us) lines = 1U;
        while (lines > 0U) {
            const uint32_t curVt = activeIntf1Vt;
            const uint32_t rem = (lineCount < curVt) ? (curVt - lineCount) : 1U;
            if (lines < rem) {
                lineCount += lines;
                lines = 0U;
            } else {
                lines -= rem;
                // End-of-frame VSync boundary! Verify live DSI totals match
                // the active INTF period for the frame that just finished.
                ++completedFrames;
                if (dsi0Vt() != activeIntf1Vt || dsi1Vt() != activeIntf2Vt) {
                    ++mismatchedFrames;
                }
                ++frameCount1;
                ++frameCount2;
                lineCount = 0U;
                // Latch shadowed INTF registers if CTL_FLUSH BIT(31) is pending.
                if (ctlFlush & kCtlFlushIntfBit) {
                    if (extraFlushDelayFrames > 0U) {
                        --extraFlushDelayFrames;
                    } else {
                        activeIntf1Vt = shadowIntf1Vs / kHt;
                        activeIntf2Vt = shadowIntf2Vs / kHt;
                        activeFetch1 = shadowFetch1;
                        activeFetch2 = shadowFetch2;
                        ctlFlush &= ~kCtlFlushIntfBit;
                        ctlIntfFlush = 0U;
                    }
                }
            }
        }
        if (skipActiveWindow && lineCount >= 87U && lineCount <= kVactiveEnd) {
            lineCount = kVfpSafeLine + 10U;
        }
    }

    void onDsiWrite(bool isMaster, uint32_t val) {
        ++dsiWrites;
        if (requireCriticalOnDsi && criticalDepth <= 0) ++dsiWritesOutsideCrit;
        if (lineCount < 87U || lineCount > kVactiveEnd) ++dsiWritesOutsideActive;
        if (ctlFlush & kCtlFlushIntfBit) ++dsiWritesWhileFlushPending;
        if (isMaster) {
            if (!failDsi0Write) dsi0Total = val;
        } else {
            if (!failDsi1Write) dsi1Total = val;
        }
    }
};

struct MdssBus {
    PanelSim *sim;
    bool mapped = false;
    bool map(uint32_t addr, uint32_t len) {
        mapped = (addr == kMdss0Base && len == kMdss0Len);
        return mapped;
    }
    uint32_t read(uint32_t off) const {
        if (!mapped) return UINT32_MAX;
        if (off == kMdssHwVersion) return 0x80000000U;
        return 0U;
    }
};

struct SimRwBus {
    PanelSim *sim;
    uint32_t mappedBase = 0U;
    bool map(uint32_t addr, uint32_t len) {
        if ((addr == kDpu0Base && len == kDpu0Len) ||
            ((addr == kDsi0Base || addr == kDsi1Base) && len == kDsiLen)) {
            mappedBase = addr;
            return true;
        }
        mappedBase = 0U;
        return false;
    }
    uint32_t read(uint32_t off) const {
        if (!mappedBase) return UINT32_MAX;
        if (mappedBase == kDsi0Base || mappedBase == kDsi1Base) {
            const bool isMaster = (mappedBase == kDsi0Base);
            switch (off) {
                case kDsi6gHwVerOff: return 0x20060000U;
                case kDsiCtrlOff:    return 0x1f3U;
                case kDsiActiveVOff: return (kVactiveEnd << 16) | 22U;
                case kDsiTotalOff:   return isMaster ? sim->dsi0Total : sim->dsi1Total;
                default:             return 0U;
            }
        }
        if (off == kCtlBase + kCtlIntfActiveOff) return 6U;
        if (off == kCtlBase + kCtlDscActiveOff) return 3U;
        if (off == kCtlBase + kCtlFetchPipeOff) return 0x30008U; // VIG0/1 + optional DMA3 cursor
        if (off == kCtlBase + kCtlFlushOff) return sim->ctlFlush;
        if (off == kCtlBase + kCtlIntfFlushOff) return sim->ctlIntfFlush;

        auto readIntf = [&](uint32_t base, uint32_t vs, uint32_t fetch,
                            uint32_t cfg, uint32_t fc) -> uint32_t {
            const uint32_t r = off - base;
            switch (r) {
                case kIntfTimingEnOff:   return 1U;
                case kIntfCfgOff:        return cfg;
                case kIntfHsyncCtlOff:   return (kHt << 16) | 40U;
                case kIntfVsyncPerF0Off: return vs;
                case kIntfCfg2Off:       return (1U << 12) | 1U; // DSC + widebus
                case kIntfFrameCntOff:   return fc;
                case kIntfLineCntOff:    return sim->lineCount;
                case kIntfProgFetchOff:  return fetch;
                case kIntfStatusOff:     return 1U;
                default:                 return 0U;
            }
        };
        if (off >= kIntf1Base && off < kIntf1Base + 0x300U) {
            return readIntf(kIntf1Base, sim->shadowIntf1Vs, sim->shadowFetch1,
                            sim->intfCfg1, sim->frameCount1);
        }
        if (off >= kIntf2Base && off < kIntf2Base + 0x300U) {
            return readIntf(kIntf2Base, sim->shadowIntf2Vs, sim->shadowFetch2,
                            sim->intfCfg2, sim->frameCount2);
        }
        return 0U;
    }
    void write(uint32_t off, uint32_t val) {
        if (!mappedBase) return;
        if (mappedBase == kDsi0Base || mappedBase == kDsi1Base) {
            assert(off == kDsiTotalOff && "unexpected DSI write offset");
            sim->onDsiWrite(mappedBase == kDsi0Base, val);
            return;
        }
        if (off == kIntf1Base + kIntfVsyncPerF0Off) { sim->shadowIntf1Vs = val; return; }
        if (off == kIntf2Base + kIntfVsyncPerF0Off) { sim->shadowIntf2Vs = val; return; }
        if (off == kIntf1Base + kIntfProgFetchOff)  { sim->shadowFetch1 = val; return; }
        if (off == kIntf2Base + kIntfProgFetchOff)  { sim->shadowFetch2 = val; return; }
        if (off == kCtlBase + kCtlIntfFlushOff)     { sim->ctlIntfFlush = val; return; }
        if (off == kCtlBase + kCtlFlushOff)         { sim->ctlFlush |= val; return; }
        assert(false && "unexpected DPU write offset");
    }
    void delayUs(unsigned us) { sim->advanceUs(us); }
};

struct GateCtx {
    PanelSim *sim;
    bool busy = false;
};

bool simGate(bool acquire, void *ctx) {
    auto &g = *static_cast<GateCtx *>(ctx);
    if (acquire) {
        if (g.busy) return false;
        assert(!g.sim->gateHeld && "double gate acquire");
        g.sim->gateHeld = true;
        ++g.sim->gateAcquires;
        return true;
    }
    assert(g.sim->gateHeld && "gate release without acquire");
    g.sim->gateHeld = false;
    ++g.sim->gateReleases;
    return true;
}

bool simAdopt(void *ctx) {
    auto &sim = *static_cast<PanelSim *>(ctx);
    ++sim.adoptCalls;
    return true;
}

bool simAdoptFail(void *ctx) {
    auto &sim = *static_cast<PanelSim *>(ctx);
    ++sim.adoptCalls;
    return false;
}

void simCritical(void *ctx, bool enter) {
    auto &sim = *static_cast<PanelSim *>(ctx);
    if (enter) {
        assert(sim.criticalDepth == 0 && "nested critical enter");
        ++sim.criticalDepth;
        ++sim.criticalEnters;
        if (sim.slipVfpOnFirstCrit && !sim.vfpSlippedOnce &&
            sim.lineCount >= kVfpSafeLine && sim.lineCount < kVtotal120Hz - 32U) {
            sim.vfpSlippedOnce = true;
            sim.lineCount = kVtotal120Hz - 20U; // slipped past VFP safe window before writes
        }
    } else {
        assert(sim.criticalDepth == 1 && "unbalanced critical exit");
        --sim.criticalDepth;
    }
}

bool postScanOk(void *) { return true; }
bool postScanLost(void *) { return false; }

void testCleanUpAndDown() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, down{};
    TimingReceipt receipt{};

    const char *rUp = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                    postScanOk, nullptr, &receipt,
                                    simGate, &gate, &ops);
    assert(strcmp(rUp, "latched") == 0);
    assert(receipt.armed && receipt.ordered);
    assert(up.writesMask == 0x3fU);
    assert(up.activeLine >= 87U && up.activeLine <= kVactiveEnd);
    assert(sim.activeIntf1Vt == kVtotal120Hz && sim.activeIntf2Vt == kVtotal120Hz);
    assert(sim.dsi0Total == kDsi120Total && sim.dsi1Total == kDsi120Total);
    assert(sim.dsi0Vt() == kVtotal120Hz && sim.dsi1Vt() == kVtotal120Hz);
    assert(sim.activeFetch1 == kLinuxFetch120 && sim.activeFetch2 == kLinuxFetch120);
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(sim.dsiWritesOutsideActive == 0U);
    assert(sim.dsiWritesWhileFlushPending == 0U);
    assert(!sim.gateHeld && sim.gateAcquires == 1U && sim.gateReleases == 1U);
    assert(sim.criticalDepth == 0);

    // Now execute ordered 120 -> 60 Hz downshift via restoreOnTouchLoss + lengthenAfterLatch.
    const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                           simGate, &gate, &ops);
    assert(strcmp(rDown, "restored") == 0);
    assert(!receipt.armed);
    assert(down.safeWindowHit);
    assert(down.rolledBack && down.rollbackVerified);
    assert(!down.lengthenFallback);
    assert(down.writesMask == 0x3fU);
    assert(down.activeLine >= 87U && down.activeLine <= kVactiveEnd);
    assert(down.vtotalAfter == kVtotal60Hz && down.intf2VtotalAfter == kVtotal60Hz);
    assert(down.dsi0.vtotal == kVtotal60Hz && down.dsi1.vtotal == kVtotal60Hz);
    assert(sim.activeIntf1Vt == kVtotal60Hz && sim.activeIntf2Vt == kVtotal60Hz);
    assert(sim.dsi0Vt() == kVtotal60Hz && sim.dsi1Vt() == kVtotal60Hz);
    assert(sim.activeFetch1 == kUefiFetch60 && sim.activeFetch2 == kUefiFetch60);
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(sim.dsiWritesOutsideActive == 0U);
    assert(sim.dsiWritesWhileFlushPending == 0U);
    assert(!sim.gateHeld && sim.gateAcquires == 2U && sim.gateReleases == 2U);
    assert(!sim.gateHeldDuring25ms);
    assert(sim.criticalDepth == 0);
    assert(down.fcDelta > 0U);
}

void testFiveRoundTripsZeroCollisions() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    TimingReceipt receipt{};

    for (unsigned round = 0U; round < 5U; ++round) {
        Survey s{};
        SwitchReport up{}, down{};
        const char *rUp = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                        postScanOk, nullptr, &receipt,
                                        simGate, &gate, &ops);
        assert(strcmp(rUp, "latched") == 0);
        assert(receipt.armed && up.activeLine >= 87U && up.activeLine <= kVactiveEnd);

        const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                               simGate, &gate, &ops);
        assert(strcmp(rDown, "restored") == 0);
        assert(!receipt.armed && down.rollbackVerified && !down.lengthenFallback);
        assert(down.activeLine >= 87U && down.activeLine <= kVactiveEnd);
    }
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(sim.dsiWritesOutsideActive == 0U);
    assert(sim.dsiWritesWhileFlushPending == 0U);
    assert(!sim.gateHeld && sim.gateAcquires == 10U && sim.gateReleases == 10U);
    assert(sim.criticalDepth == 0);
}

void testVfpSlipRetryZeroWrites() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, down{};
    TimingReceipt receipt{};

    assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                postScanOk, nullptr, &receipt,
                                simGate, &gate, &ops), "latched") == 0);
    sim.slipVfpOnFirstCrit = true;

    const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                           simGate, &gate, &ops);
    assert(sim.vfpSlippedOnce);
    assert(strcmp(rDown, "restored") == 0);
    assert(!down.lengthenFallback && down.rollbackVerified);
    assert(down.activeLine >= 87U && down.activeLine <= kVactiveEnd);
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(sim.dsiWritesOutsideActive == 0U);
    assert(!sim.gateHeld && sim.criticalDepth == 0);
}

void testDelayedFlushLatchWaitsForRetire() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, down{};
    TimingReceipt receipt{};

    assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                postScanOk, nullptr, &receipt,
                                simGate, &gate, &ops), "latched") == 0);
    // Hold CTL_FLUSH BIT(31) pending across 1 extra 120 Hz VSync before INTF latches 5472.
    sim.extraFlushDelayFrames = 1U;

    const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                           simGate, &gate, &ops);
    assert(strcmp(rDown, "restored") == 0);
    assert(!down.lengthenFallback && down.rollbackVerified);
    assert(down.activeLine >= 87U && down.activeLine <= kVactiveEnd);
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesWhileFlushPending == 0U);
    assert(!sim.gateHeld && sim.criticalDepth == 0);
}

void testStalledScanFallbackFailClosed() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, down{};
    TimingReceipt receipt{};

    assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                postScanOk, nullptr, &receipt,
                                simGate, &gate, &ops), "latched") == 0);

    // Park panel cleanly inside 120 Hz VFP and freeze scan progression so
    // INTF=5472 queues cleanly, then lengthenAfterLatch times out.
    sim.lineCount = kVfpSafeLine + 20U;
    sim.stallScan = true;
    const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                           simGate, &gate, &ops);
    assert(strcmp(rDown, "unverified") == 0);
    assert(!receipt.armed);
    assert(down.rolledBack && !down.rollbackVerified);
    assert(down.lengthenFallback);
    assert(down.activeLine == 0U);
    // Critical invariant: INTF=5472 must NEVER be left stranded with DSI=2736!
    assert(sim.shadowIntf1Vs == kHt * kVtotal60Hz && sim.shadowIntf2Vs == kHt * kVtotal60Hz);
    assert(sim.dsi0Total == kDsi60Total && sim.dsi1Total == kDsi60Total);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(!sim.gateHeld && sim.gateAcquires == 2U && sim.gateReleases == 2U);
    assert(!sim.gateHeldDuring25ms);
    assert(sim.criticalDepth == 0);
}

void testSkippedActiveWindowFallbackRecoversLiveScan() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, down{};
    TimingReceipt receipt{};

    assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                postScanOk, nullptr, &receipt,
                                simGate, &gate, &ops), "latched") == 0);

    sim.skipActiveWindow = true;
    const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                           simGate, &gate, &ops);
    assert(strcmp(rDown, "restored") == 0);
    assert(down.rolledBack && down.rollbackVerified);
    assert(down.lengthenFallback);
    assert(down.activeLine == 0U);
    assert(sim.activeIntf1Vt == kVtotal60Hz && sim.activeIntf2Vt == kVtotal60Hz);
    assert(sim.dsi0Vt() == kVtotal60Hz && sim.dsi1Vt() == kVtotal60Hz);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(!sim.gateHeld && !sim.gateHeldDuring25ms && sim.criticalDepth == 0);
}

void testDsiWriteFaultFailClosed() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, down{};
    TimingReceipt receipt{};

    assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                postScanOk, nullptr, &receipt,
                                simGate, &gate, &ops), "latched") == 0);

    sim.failDsi0Write = true;
    const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                           simGate, &gate, &ops);
    assert(strcmp(rDown, "unverified") == 0);
    assert(down.rolledBack && !down.rollbackVerified);
    assert(down.lengthenFallback);
    assert(down.dsi0.vtotal == kVtotal120Hz);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(!sim.gateHeld && !sim.gateHeldDuring25ms && sim.criticalDepth == 0);
}

void testSwitchTo120LostTouchUsesOrderedLengthen() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport rep{};
    TimingReceipt receipt{};

    const char *res = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, rep,
                                    postScanLost, nullptr, &receipt,
                                    simGate, &gate, &ops);
    assert(strcmp(res, "touch-rollback") == 0);
    assert(!receipt.armed);
    assert(rep.rolledBack && rep.rollbackVerified);
    assert(!rep.lengthenFallback);
    assert(rep.activeLine >= 87U && rep.activeLine <= kVactiveEnd);
    assert(sim.activeIntf1Vt == kVtotal60Hz && sim.activeIntf2Vt == kVtotal60Hz);
    assert(sim.dsi0Vt() == kVtotal60Hz && sim.dsi1Vt() == kVtotal60Hz);
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(sim.dsiWritesOutsideActive == 0U);
    assert(!sim.gateHeld && sim.gateAcquires == 2U && sim.gateReleases == 2U);
    assert(!sim.gateHeldDuring25ms && sim.criticalDepth == 0);
}

void testLegacyNonOrderedAndErrorGuards() {
    // Legacy non-ordered path (ops == nullptr, e.g. gaokun-dpu-hz=120 boot trial).
    {
        PanelSim sim{};
        sim.requireCriticalOnDsi = false;
        MdssBus mdss{&sim};
        SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
        Survey s{};
        SwitchReport up{}, down{};
        TimingReceipt receipt{};

        assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                    postScanOk, nullptr, &receipt), "latched") == 0);
        assert(receipt.armed && !receipt.ordered);
        const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down);
        assert(strcmp(rDown, "restored") == 0);
        assert(!receipt.armed && down.rollbackVerified);
        assert(sim.dsi0Vt() == kVtotal60Hz && sim.dsi1Vt() == kVtotal60Hz);
    }

    // gate-busy, no-window, and drift guards must perform ZERO writes and keep receipt armed.
    {
        PanelSim sim{};
        MdssBus mdss{&sim};
        SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
        GateCtx gate{&sim};
        Retiming ops{&sim, simAdopt, simCritical};
        Survey s{};
        SwitchReport up{}, down{};
        TimingReceipt receipt{};

        assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                    postScanOk, nullptr, &receipt,
                                    simGate, &gate, &ops), "latched") == 0);
        const unsigned writesBefore = sim.dsiWrites;

        // gate-busy
        gate.busy = true;
        assert(strcmp(restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                         simGate, &gate, &ops), "gate-busy") == 0);
        assert(receipt.armed && sim.dsiWrites == writesBefore && !sim.gateHeld);
        gate.busy = false;

        // no-window (stalled in active scan)
        sim.lineCount = 500U;
        sim.stallScan = true;
        assert(strcmp(restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                         simGate, &gate, &ops), "no-window") == 0);
        assert(receipt.armed && sim.dsiWrites == writesBefore && !sim.gateHeld);
        sim.stallScan = false;

        // drift
        sim.dsi0Total = kDsi60Total;
        assert(strcmp(restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                         simGate, &gate, &ops), "drift") == 0);
        assert(receipt.armed && sim.dsiWrites == writesBefore && !sim.gateHeld);
    }
}

void testDirectRestoreCausesMismatchDiscriminatingControl() {
    // Discriminating control: proves this simulator catches the exact 1-frame
    // INTF (2736) vs DSI (5472) collision produced when direct restoreTiming()
    // writes unbuffered DSI_TOTAL=5472 BEFORE shadowed INTF=5472 latches at VSync.
    PanelSim sim{};
    sim.requireCriticalOnDsi = false;
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical};
    Survey s{};
    SwitchReport up{}, direct{};
    TimingReceipt receipt{};

    assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                postScanOk, nullptr, &receipt,
                                simGate, &gate, &ops), "latched") == 0);
    assert(sim.mismatchedFrames == 0U);

    // Park in Frame K's 120 Hz VFP and invoke legacy direct restoreTiming() directly.
    sim.lineCount = kVfpSafeLine + 20U;
    assert(simGate(true, &gate));
    restoreTiming(dpu, dsi0, dsi1, receipt, direct, simGate, &gate);
    assert(direct.rollbackVerified);
    assert(sim.mismatchedFrames >= 1U && "simulator must catch pre-latch DSI lengthen collision");
    assert(!sim.gateHeld);
}

void testUnretiredIntfFlushFailsClosedAcrossDelaySweep() {
    // Regression: when CTL_FLUSH BIT(31) (kCtlFlushIntfBit) has not retired by
    // the end of verifyRestore's 25 ms window (e.g., extraFlushDelayFrames = 8
    // -> ~66.7 ms > 25 ms lengthen + 25 ms verify), verifyRestore() MUST NOT
    // report "restored" / rollbackVerified=true while active INTF hardware is
    // still latched at 2736 lines.
    bool sawRetiredRestored = false;
    bool sawFallbackRetiredRestored = false;
    bool sawUnretiredRejected = false;

    for (unsigned delayFrames = 0U; delayFrames <= 12U; ++delayFrames) {
        PanelSim sim{};
        MdssBus mdss{&sim};
        SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
        GateCtx gate{&sim};
        Retiming ops{&sim, simAdopt, simCritical};
        Survey s{};
        SwitchReport up{}, down{};
        TimingReceipt receipt{};

        assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                    postScanOk, nullptr, &receipt,
                                    simGate, &gate, &ops), "latched") == 0);
        sim.extraFlushDelayFrames = delayFrames;

        const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                               simGate, &gate, &ops);
        assert(!receipt.armed && down.rolledBack);
        assert(sim.dsiWritesOutsideCrit == 0U);
        assert(!sim.gateHeld && !sim.gateHeldDuring25ms && sim.criticalDepth == 0);

        const bool flushStillPending = (sim.ctlFlush & kCtlFlushIntfBit) != 0U;
        if (flushStillPending) {
            // Active INTF hardware has NOT latched 5472 yet: MUST fail closed!
            assert(strcmp(rDown, "unverified") == 0);
            assert(!down.rollbackVerified);
            assert(down.lengthenFallback);
            assert(sim.activeIntf1Vt == kVtotal120Hz && sim.activeIntf2Vt == kVtotal120Hz);
            sawUnretiredRejected = true;
        } else {
            // Flush retired cleanly and active INTF hardware is truly at 5472.
            assert(strcmp(rDown, "restored") == 0);
            assert(down.rollbackVerified);
            assert(sim.activeIntf1Vt == kVtotal60Hz && sim.activeIntf2Vt == kVtotal60Hz);
            assert(sim.dsi0Vt() == kVtotal60Hz && sim.dsi1Vt() == kVtotal60Hz);
            if (down.lengthenFallback) sawFallbackRetiredRestored = true;
            else sawRetiredRestored = true;
        }

        // Exact P1 review reproducer: extraFlushDelayFrames == 8 MUST reject.
        if (delayFrames == 8U) {
            assert(flushStillPending);
            assert(strcmp(rDown, "unverified") == 0);
            assert(!down.rollbackVerified && down.lengthenFallback);
        }
    }

    assert(sawRetiredRestored);
    assert(sawFallbackRetiredRestored);
    assert(sawUnretiredRejected);

    // Orthogonal CTL_FLUSH bits (e.g., resident DSPP/PCC BIT(29)) must NOT cause
    // a false "unverified" once BIT(31) (kCtlFlushIntfBit) has retired cleanly.
    {
        PanelSim sim{};
        MdssBus mdss{&sim};
        SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
        GateCtx gate{&sim};
        Retiming ops{&sim, simAdopt, simCritical};
        Survey s{};
        SwitchReport up{}, down{};
        TimingReceipt receipt{};

        assert(strcmp(switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                    postScanOk, nullptr, &receipt,
                                    simGate, &gate, &ops), "latched") == 0);
        sim.ctlFlush = (1U << 29); // resident DSPP/PCC flush bit, BIT(31) clear
        const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                               simGate, &gate, &ops);
        assert(strcmp(rDown, "restored") == 0);
        assert(down.rollbackVerified && !down.lengthenFallback);
        assert(!sim.gateHeld && sim.criticalDepth == 0);
    }
}

void testRuntimeRateWarmStateMachine() {
    GaokunRuntimeRate rr{};
    rr.enable();
    assert(rr.isWarmAllowed());
    assert(!rr.isWarmProven());
    assert(!rr.canWarmUpshift(false, 0U, 0U));

    // Must NOT latch warmProven without panel adoption, or on any error/reprobe/arm.
    rr.noteUpshift(false, false, 120U, 0U, 0U, 0U);
    assert(!rr.isWarmProven() && rr.coldUps == 0U && rr.warmUps == 0U);

    rr.noteUpshift(true, false, 120U, 0U, 1U, 0U); // reprobeScan120 ran
    assert(!rr.isWarmProven() && rr.coldUps == 0U);

    rr.noteUpshift(true, false, 120U, 0U, 0U, 1U); // armRawScan120 ran
    assert(!rr.isWarmProven() && rr.coldUps == 0U);

    rr.noteUpshift(true, false, 60U, 2U, 0U, 0U);  // touch rollback
    assert(!rr.isWarmProven() && rr.coldUps == 0U);

    rr.noteUpshift(true, false, 120U, 5U, 0U, 0U); // rollbackBlocked
    assert(!rr.isWarmProven() && rr.coldUps == 0U);

    // First clean cold proof latches warmProven and increments coldUps.
    rr.noteUpshift(true, false, 120U, 0U, 0U, 0U);
    assert(rr.isWarmProven() && rr.coldUps == 1U && rr.warmUps == 0U);
    assert(rr.canWarmUpshift(false, 0U, 0U));
    assert(!rr.canWarmUpshift(true, 0U, 0U));  // loss=true never uses warm
    assert(!rr.canWarmUpshift(false, 1U, 0U)); // prior reprobe disqualifies warm
    assert(!rr.canWarmUpshift(false, 0U, 1U)); // prior raw arm disqualifies warm

    // Clean warm upshift preserves warmProven and increments warmUps.
    rr.noteUpshift(true, true, 120U, 0U, 0U, 0U);
    assert(rr.isWarmProven() && rr.coldUps == 1U && rr.warmUps == 1U);

    // gk-warm-rate=0 rollback immediately clears warmProven and blocks re-latching.
    rr.setWarmAllowed(false);
    assert(!rr.isWarmAllowed() && !rr.isWarmProven());
    assert(!rr.canWarmUpshift(false, 0U, 0U));
    rr.noteUpshift(true, false, 120U, 0U, 0U, 0U);
    assert(!rr.isWarmProven() && rr.coldUps == 2U && rr.warmUps == 1U);

    // Re-enabling allows cold proof again; invalidateWarm() clears fail-closed.
    rr.setWarmAllowed(true);
    rr.noteUpshift(true, false, 120U, 0U, 0U, 0U);
    assert(rr.isWarmProven() && rr.coldUps == 3U);
    rr.invalidateWarm();
    assert(!rr.isWarmProven() && !rr.canWarmUpshift(false, 0U, 0U));
}

void testWarmUpshift25msVerifyAndFiveRoundTrips() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical, false};
    TimingReceipt receipt{};

    // Cold proof uses 50 ms verify and postScan callback.
    {
        Survey s{};
        SwitchReport up{}, down{};
        const char *rUp = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                        postScanOk, nullptr, &receipt,
                                        simGate, &gate, &ops);
        assert(strcmp(rUp, "latched") == 0);
        assert(sim.delay50msCalls == 1U && sim.delay25msCalls == 0U);
        assert(up.fcDelta >= 5U);
        const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                               simGate, &gate, &ops);
        assert(strcmp(rDown, "restored") == 0);
        assert(sim.delay25msCalls == 1U);
    }

    // Five warm round trips: postScan==nullptr, 25 ms warm verify, zero 50 ms waits,
    // zero mismatched frames, zero gate held during 25 ms verify.
    ops.warm = true;
    for (unsigned round = 0U; round < 5U; ++round) {
        Survey s{};
        SwitchReport up{}, down{};
        const unsigned d25Before = sim.delay25msCalls;
        const char *rUp = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, up,
                                        nullptr, nullptr, &receipt,
                                        simGate, &gate, &ops);
        assert(strcmp(rUp, "latched") == 0);
        assert(receipt.armed && receipt.ordered);
        assert(up.writesMask == 0x3fU);
        assert(up.activeLine >= 87U && up.activeLine <= kVactiveEnd);
        assert(up.fcDelta >= 2U);
        assert(sim.delay50msCalls == 1U);
        assert(sim.delay25msCalls == d25Before + 1U);
        assert(sim.activeIntf1Vt == kVtotal120Hz && sim.dsi0Total == kDsi120Total);

        const char *rDown = restoreOnTouchLoss(mdss, dpu, dsi0, dsi1, receipt, down,
                                               simGate, &gate, &ops);
        assert(strcmp(rDown, "restored") == 0);
        assert(!receipt.armed && down.rollbackVerified && !down.lengthenFallback);
        assert(sim.delay25msCalls == d25Before + 2U);
    }
    assert(sim.mismatchedFrames == 0U);
    assert(sim.dsiWritesOutsideCrit == 0U);
    assert(sim.dsiWritesOutsideActive == 0U);
    assert(sim.dsiWritesWhileFlushPending == 0U);
    assert(!sim.gateHeld && !sim.gateHeldDuring25ms && sim.criticalDepth == 0);
}

void testColdOpsRejectsNullPostScanFailClosed() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical, false}; // warm == false!
    Survey s{};
    SwitchReport rep{};
    TimingReceipt receipt{};

    const char *res = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, rep,
                                    nullptr, nullptr, &receipt,
                                    simGate, &gate, &ops);
    assert(strcmp(res, "panel-geometry") == 0);
    assert(!receipt.armed && rep.writesMask == 0U && sim.dsiWrites == 0U);
    assert(sim.adoptCalls == 0U && !sim.gateHeld && sim.criticalDepth == 0);
}

void testWarmUpshiftStallRollsBackFailClosed() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdopt, simCritical, true};
    Survey s{};
    SwitchReport rep{};
    TimingReceipt receipt{};

    // Freeze scan progression right as the 25 ms warm verify window begins.
    sim.stallOnNext25ms = true;
    const char *res = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, rep,
                                    nullptr, nullptr, &receipt,
                                    simGate, &gate, &ops);
    assert(strcmp(res, "stalled-rollback") == 0);
    assert(!receipt.armed && rep.rolledBack && !rep.rollbackVerified);
    assert(sim.delay25msCalls >= 1U && sim.delay50msCalls == 0U);
    assert(sim.shadowIntf1Vs == kHt * kVtotal60Hz && sim.shadowIntf2Vs == kHt * kVtotal60Hz);
    assert(sim.dsi0Total == kDsi60Total && sim.dsi1Total == kDsi60Total);
    assert(!sim.gateHeld && sim.criticalDepth == 0);
}

void testWarmUpshiftAdoptFailureRejectsBeforeWrites() {
    PanelSim sim{};
    MdssBus mdss{&sim};
    SimRwBus dpu{&sim}, dsi0{&sim}, dsi1{&sim};
    GateCtx gate{&sim};
    Retiming ops{&sim, simAdoptFail, simCritical, true};
    Survey s{};
    SwitchReport rep{};
    TimingReceipt receipt{};

    const char *res = switchTo120Hz(mdss, dpu, dsi0, dsi1, s, rep,
                                    nullptr, nullptr, &receipt,
                                    simGate, &gate, &ops);
    assert(strcmp(res, "panel-dcs") == 0);
    assert(!receipt.armed && rep.writesMask == 0U && sim.dsiWrites == 0U);
    assert(sim.adoptCalls == 1U && !sim.gateHeld && sim.criticalDepth == 0);
}

} // namespace

int main() {
    testCleanUpAndDown();
    testFiveRoundTripsZeroCollisions();
    testVfpSlipRetryZeroWrites();
    testDelayedFlushLatchWaitsForRetire();
    testStalledScanFallbackFailClosed();
    testSkippedActiveWindowFallbackRecoversLiveScan();
    testDsiWriteFaultFailClosed();
    testSwitchTo120LostTouchUsesOrderedLengthen();
    testLegacyNonOrderedAndErrorGuards();
    testDirectRestoreCausesMismatchDiscriminatingControl();
    testUnretiredIntfFlushFailsClosedAcrossDelaySweep();
    testRuntimeRateWarmStateMachine();
    testWarmUpshift25msVerifyAndFiveRoundTrips();
    testColdOpsRejectsNullPostScanFailClosed();
    testWarmUpshiftStallRollsBackFailClosed();
    testWarmUpshiftAdoptFailureRejectsBeforeWrites();
    printf("PASS gaokun_dpu_refresh_host (16 scenarios, 0 ordered INTF/DSI mismatches)\n");
    return 0;
}
