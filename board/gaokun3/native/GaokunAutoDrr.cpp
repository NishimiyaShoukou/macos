// SPDX-License-Identifier: BSD-2-Clause-Patent
// Thin kernel integration layer for conservative 120 <-> 60 Hz Auto-DRR.
// All policy state lives in GaokunAutoDrrPolicy.h; all hardware timing changes
// go strictly through the existing single-owner gaokun_request_hz() path.
//
// Locking discipline (strictly deadlock-free & reorder-proof):
//   - Lock order is ALWAYS gDrrDispatchLock (outer) -> gDrrLock (inner).
//   - All nowMs() + sampleSignals() reads happen strictly INSIDE gDrrLock so
//     stale unlocked snapshots can never regress dwell time or trip spurious
//     FaultDisarmed.
//   - applyTimerLocked() runs strictly INSIDE gDrrLock so thread_call arm/cancel
//     can never reorder across threads.
//   - Every policy state transition that emits or supersedes a switch increments
//     monotonic gDispatchEpoch under gDrrLock; dispatchRequest() validates
//     gDispatchEpoch under gDrrDispatchLock -> gDrrLock both before and after
//     gaokun_request_hz(), eliminating stale dispatches, stale rejections, and
//     from==target no-op wedges.
//   - When Mode::Off (boot default), hot-path note_* callbacks bail on a single
//     atomic load with zero locks and zero timer wakeups.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <stddef.h>

#include "GaokunTouchStats.h"
#include "../display/GaokunAutoDrrPolicy.h"

extern "C" {
int gaokun_auto_drr_sysctl_anchor(void);
unsigned gaokun_runtime_hz(void);
int gaokun_request_hz(unsigned target);
__attribute__((weak)) unsigned gaokun_runtime_rate_state(void) { return gaokun_runtime_hz(); }
__attribute__((weak)) bool gaokun_iris_decode_active(void) { return false; }
__attribute__((weak)) bool gaokun_pen_active_for_drr(void) { return false; }
__attribute__((weak)) uint32_t gaokun_touch_active_contacts(void) { return 0u; }

void gaokun_drr_start(void);
void gaokun_drr_on_runtime_ready(void);
void gaokun_drr_note_input(void);
void gaokun_drr_note_cursor(void);
void gaokun_drr_note_pen(void);
void gaokun_drr_note_frame(bool cursorOnly);
void gaokun_drr_set_user_cap(unsigned hz);
void gaokun_drr_set_manual_lock(unsigned hz);
void gaokun_drr_on_switch_done(unsigned targetHz, unsigned appliedHz, unsigned code,
                               bool loss, uint32_t recoveries, uint32_t offlineRecoveries);
void gaokun_drr_on_touch_loss(void);

unsigned gaokun_drr_get_mode(void);
int gaokun_drr_set_mode(unsigned mode);
int gaokun_drr_cfg_read(char *buf, size_t cap);
int gaokun_drr_cfg_write(const char *buf, size_t len);
int gaokun_drr_info_read(char *buf, size_t cap);
}

namespace {

static const char kDrrImageMarker[] __attribute__((used)) = "GaokunAutoDrr";

IOLock             *gDrrDispatchLock = nullptr; // outer lock serializing gaokun_request_hz()
IOLock             *gDrrLock         = nullptr; // inner leaf lock serializing gPolicy + timer
thread_call_t       gDrrCall         = nullptr;
uint32_t            gDrrInit         = 0u;
uint32_t            gDrrModeAtom     = 0u; // Fast lock-free bail when Mode::Off (default)
uint32_t            gEarlyUserCapHz  = 0u; // Captures early setDigitalOutMode(60|120) before start()
uint64_t            gDispatchEpoch   = 0u; // Monotonic generation under gDrrLock
uint32_t            gPendingReqHz    = 0u; // Pending switch target under gDrrLock
gaokun_drr::Policy  gPolicy{};

struct DispatchTicket {
    uint64_t epoch = 0u;
    uint32_t hz    = 0u;
};

inline uint64_t nowMs() {
    uint64_t ns = 0u;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

inline gaokun_drr::LiveSignals sampleSignals() {
    gaokun_drr::LiveSignals sig{};
#if GK3_MAIN
    sig.panelHz = gaokun_runtime_hz();
    sig.contacts = gaokun_touch_active_contacts();
#if GK3_NATIVE_TOUCH
    sig.touchRecoveries = GaokunTouchStats::get(gTouch.recoveries);
    sig.offlineRecoveries = GaokunTouchStats::get(gTouch.offlineRecoveries);
#endif
    sig.penActive = gaokun_pen_active_for_drr();
    sig.irisActive = gaokun_iris_decode_active();
#endif
    return sig;
}

// Always called under gDrrLock so arm/cancel stays strictly ordered with gPolicy state.
inline void applyTimerLocked(const gaokun_drr::Action &act) {
    if (!act.updateTimer || !gDrrCall) return;
    if (act.timerDelayMs == 0u) {
        (void)thread_call_cancel(gDrrCall);
        return;
    }
    uint64_t deltaAbs = 0u;
    nanoseconds_to_absolutetime(act.timerDelayMs * 1000000ULL, &deltaAbs);
    const uint64_t nowAbs = mach_absolute_time();
    const uint64_t deadline = (nowAbs <= UINT64_MAX - deltaAbs) ? (nowAbs + deltaAbs) : UINT64_MAX;
    (void)thread_call_enter_delayed(gDrrCall, deadline);
}

// Always called under gDrrLock. Supersedes any stale un-dispatched request whenever
// invalidatePending is true or act emits a new requestHz.
inline DispatchTicket commitActionLocked(const gaokun_drr::Action &act, bool invalidatePending) {
    applyTimerLocked(act);
    if (act.requestHz == 60u || act.requestHz == 120u) {
        ++gDispatchEpoch;
        gPendingReqHz = act.requestHz;
        return DispatchTicket{gDispatchEpoch, act.requestHz};
    }
    if (invalidatePending) {
        ++gDispatchEpoch;
        gPendingReqHz = 0u;
    }
    return DispatchTicket{};
}

// Invoked strictly OUTSIDE gDrrLock (acquires gDrrDispatchLock -> gDrrLock).
inline void dispatchTicket(DispatchTicket ticket) {
    if ((ticket.hz != 60u && ticket.hz != 120u) || !gDrrDispatchLock || !gDrrLock) return;
#if GK3_MAIN
    IOLockLock(gDrrDispatchLock);
    for (unsigned step = 0u; step < 2u && (ticket.hz == 60u || ticket.hz == 120u); ++step) {
        IOLockLock(gDrrLock);
        const bool current = (gDispatchEpoch == ticket.epoch && gPendingReqHz == ticket.hz);
        IOLockUnlock(gDrrLock);
        if (!current) break; // Superseded by mode off / manual lock / newer switch!

        const int ok = gaokun_request_hz(ticket.hz);
        const unsigned rstate = ok ? gaokun_runtime_rate_state() : 0u;

        DispatchTicket nextTicket{};
        IOLockLock(gDrrLock);
        if (gDispatchEpoch == ticket.epoch && gPendingReqHz == ticket.hz) {
            gPendingReqHz = 0u;
            const uint64_t t = nowMs();
            const auto sig = sampleSignals();
            if (!ok) {
                const auto retryAct = gPolicy.onRequestRejected(t, ticket.hz, sig);
                nextTicket = commitActionLocked(retryAct, false);
            } else if (rstate == ticket.hz) {
                // Hardware was already at ticket.hz (from == target no-op: neither
                // Pending nor Switching is set, so onSwitchDone will not fire).
                const auto recAct = gPolicy.onAlreadyAtRate(t, ticket.hz, sig);
                nextTicket = commitActionLocked(recAct, false);
            }
        }
        IOLockUnlock(gDrrLock);
        ticket = nextTicket;
    }
    IOLockUnlock(gDrrDispatchLock);
#else
    (void)ticket;
#endif
}

void drrTimerCallback(thread_call_param_t, thread_call_param_t) {
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = gPolicy.onTimerTick(t, sig);
    const auto ticket = commitActionLocked(act, false);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

} // namespace

extern "C" void gaokun_drr_start(void) {
    (void)gaokun_auto_drr_sysctl_anchor();
    (void)kDrrImageMarker;
    if (__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE)) return;

    gDrrDispatchLock = IOLockAlloc();
    if (!gDrrDispatchLock) return;
    gDrrLock = IOLockAlloc();
    if (!gDrrLock) {
        IOLockFree(gDrrDispatchLock);
        gDrrDispatchLock = nullptr;
        return;
    }
    gDrrCall = thread_call_allocate(drrTimerCallback, nullptr);
    if (!gDrrCall) {
        IOLockFree(gDrrLock);
        IOLockFree(gDrrDispatchLock);
        gDrrLock = nullptr;
        gDrrDispatchLock = nullptr;
        return;
    }

    unsigned bootMode = 0u;
    (void)PE_parse_boot_argn("gk-drr", &bootMode, sizeof(bootMode));
    if (bootMode > 2u) bootMode = 0u;

    DispatchTicket ticket{};
    uint32_t earlyCap = 0u;
    IOLockLock(gDrrLock);
    earlyCap = __atomic_load_n(&gEarlyUserCapHz, __ATOMIC_ACQUIRE);
    if (earlyCap == 60u || earlyCap == 120u) gPolicy.userCapHz = earlyCap;
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    gaokun_drr::Action act{};
    if (gPolicy.setMode(t, static_cast<gaokun_drr::Mode>(bootMode), sig, false, act)) {
        __atomic_store_n(&gDrrModeAtom, bootMode, __ATOMIC_RELEASE);
        ticket = commitActionLocked(act, true);
    }
    IOLockUnlock(gDrrLock);
    __atomic_store_n(&gDrrInit, 1u, __ATOMIC_RELEASE);
    dispatchTicket(ticket);

    // Dekker re-check: if setDigitalOutMode raced right before gDrrInit=1, apply it now.
    const uint32_t postCap = __atomic_load_n(&gEarlyUserCapHz, __ATOMIC_ACQUIRE);
    if (postCap != earlyCap && (postCap == 60u || postCap == 120u)) {
        gaokun_drr_set_user_cap(postCap);
    }
}

extern "C" void gaokun_drr_on_runtime_ready(void) {
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = gPolicy.onRuntimeReady(t, sig);
    const auto ticket = commitActionLocked(act, false);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_note_input(void) {
    if (__atomic_load_n(&gDrrModeAtom, __ATOMIC_ACQUIRE) == 0u) return;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = gPolicy.onInput(t, sig);
    const auto ticket = commitActionLocked(act, false);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_note_cursor(void) {
    if (__atomic_load_n(&gDrrModeAtom, __ATOMIC_ACQUIRE) == 0u) return;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = gPolicy.onCursor(t, sig);
    const auto ticket = commitActionLocked(act, false);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_note_pen(void) {
    if (__atomic_load_n(&gDrrModeAtom, __ATOMIC_ACQUIRE) == 0u) return;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = gPolicy.onPen(t, sig);
    const auto ticket = commitActionLocked(act, false);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_note_frame(bool cursorOnly) {
    if (__atomic_load_n(&gDrrModeAtom, __ATOMIC_ACQUIRE) == 0u) return;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = cursorOnly ? gPolicy.onCursor(t, sig) : gPolicy.onDesktopFrame(t, sig);
    const auto ticket = commitActionLocked(act, false);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_set_user_cap(unsigned hz) {
    if (hz != 60u && hz != 120u) return;
    __atomic_store_n(&gEarlyUserCapHz, hz, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint32_t latestCap = __atomic_load_n(&gEarlyUserCapHz, __ATOMIC_ACQUIRE);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const auto act = gPolicy.onUserCapChanged(t, latestCap, sig);
    const auto ticket = commitActionLocked(act, latestCap == 60u);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_set_manual_lock(unsigned hz) {
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto act = gPolicy.onManualLock(t, hz);
    const auto ticket = commitActionLocked(act, true);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_on_switch_done(unsigned targetHz, unsigned appliedHz, unsigned code,
                                          bool loss, uint32_t recoveries, uint32_t offlineRecoveries) {
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    auto sig = sampleSignals();
    sig.touchRecoveries = recoveries;
    sig.offlineRecoveries = offlineRecoveries;
    const auto act = gPolicy.onSwitchDone(t, targetHz, appliedHz, code, loss, sig);
    const bool preserveDisableRestore = (gPolicy.state == gaokun_drr::State::Disabled &&
                                         gPolicy.pendingDisableRestore &&
                                         act.requestHz == 0u);
    const auto ticket = commitActionLocked(act, !preserveDisableRestore);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" void gaokun_drr_on_touch_loss(void) {
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return;
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto act = gPolicy.onTouchLoss(t);
    const auto ticket = commitActionLocked(act, true);
    IOLockUnlock(gDrrLock);
    dispatchTicket(ticket);
}

extern "C" unsigned gaokun_drr_get_mode(void) {
    return __atomic_load_n(&gDrrModeAtom, __ATOMIC_ACQUIRE);
}

extern "C" int gaokun_drr_set_mode(unsigned mode) {
    if (mode > 2u) return -22; // EINVAL
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return -19; // ENODEV
    gaokun_drr::Action act{};
    DispatchTicket ticket{};
    IOLockLock(gDrrLock);
    const bool wasAlreadyOff = (gPolicy.mode == gaokun_drr::Mode::Off &&
                                gPolicy.state == gaokun_drr::State::Disabled);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const bool ok = gPolicy.setMode(t, static_cast<gaokun_drr::Mode>(mode), sig, true, act);
    if (ok) {
        __atomic_store_n(&gDrrModeAtom, mode, __ATOMIC_RELEASE);
        const bool invalidatePending = !(mode == 0u && wasAlreadyOff);
        ticket = commitActionLocked(act, invalidatePending);
    }
    IOLockUnlock(gDrrLock);
    if (!ok) return -16; // EBUSY
    dispatchTicket(ticket);
    return 0;
}

extern "C" int gaokun_drr_cfg_read(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) {
        gaokun_drr::Config def{};
        return gaokun_drr::formatConfig(def, buf, cap);
    }
    IOLockLock(gDrrLock);
    const gaokun_drr::Config copy = gPolicy.cfg;
    IOLockUnlock(gDrrLock);
    return gaokun_drr::formatConfig(copy, buf, cap);
}

extern "C" int gaokun_drr_cfg_write(const char *buf, size_t len) {
    if (!buf || len == 0u) return -22;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) return -19;
    gaokun_drr::Action act{};
    DispatchTicket ticket{};
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const bool ok = gaokun_drr::parseConfigUpdate(buf, len, gPolicy.cfg);
    if (ok) {
        act = gPolicy.onConfigUpdated(t, sig);
        ticket = commitActionLocked(act, false);
    }
    IOLockUnlock(gDrrLock);
    if (!ok) return -22;
    dispatchTicket(ticket);
    return 0;
}

extern "C" int gaokun_drr_info_read(char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    if (!__atomic_load_n(&gDrrInit, __ATOMIC_ACQUIRE) || !gDrrLock) {
        gaokun_drr::Policy empty{};
        gaokun_drr::LiveSignals sig{};
        return empty.formatInfo(0u, sig, buf, cap);
    }
    IOLockLock(gDrrLock);
    const uint64_t t = nowMs();
    const auto sig = sampleSignals();
    const int n = gPolicy.formatInfo(t, sig, buf, cap);
    IOLockUnlock(gDrrLock);
    return n;
}
