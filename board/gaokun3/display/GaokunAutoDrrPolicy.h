// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include <stddef.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

// Pure C++17 Auto-DRR (120 <-> 60 Hz) policy state machine for gaokun3.
// Zero XNU headers, zero heap allocations, pure integer math (-mgeneral-regs-only).
//
// Invariants enforced by this policy:
//   - Strictly 120 <-> 60 Hz only (never <60 Hz, never INTF_AVR, never sleep/standby).
//   - Default Mode::Off (100% inert, zero timers, zero requests).
//   - cursorWake defaults to true (pointer movement immediately wakes 60 -> 120 Hz).
//   - BaldurQuiet-aligned Layer-0 sliding window (<= 13 frames / 1000 ms AND never
//     >= 4 consecutive frames with < 72 ms gaps) filters 1 Hz clock ticks, 10-12 fps
//     fading macOS text carets, and 3-frame / 533 ms periodic pointer recycles while
//     waking on real motion; hand-driven motion demotes after idleDemoteMs whereas
//     unsolicited background motion holds selfAnimHoldMs (10 s) to prevent thrash.
//   - M-Pencil activity holds 120 Hz unconditionally through penHoldMs.
//   - Mode::IdleAndVideo demotes passive Iris HW video decode to 60 Hz after
//     videoQuietMs with zero input while keeping instant input/cursor/pen wake.
//   - One-strike FaultDisarmed permanently halts automatic requests on any
//     switch error (code != 0), touch loss, unknown rate, or touch recovery jump
//     until explicit sysctl re-arm (and refuses enable/re-arm whenever live panelHz
//     is Unknown (0) after runtimeReady).
namespace gaokun_drr {

enum class Mode : uint8_t {
    Off          = 0u,
    IdleOnly     = 1u,
    IdleAndVideo = 2u,
};

enum class State : uint8_t {
    Disabled       = 0u,
    ManualPaused   = 1u,
    Active120      = 2u,
    SwitchingTo60  = 3u,
    Quiet60        = 4u,
    SwitchingTo120 = 5u,
    FaultDisarmed  = 6u,
};

enum class Reason : uint8_t {
    None           = 0u,
    BootOff        = 1u,
    ManualOff      = 2u,
    UserCap60      = 3u,
    ManualLock     = 4u,
    NoRuntimeRate  = 5u,
    IdleDemote     = 6u,
    VideoDemote    = 7u,
    InputWake      = 8u,
    CursorWake     = 9u,
    PenWake        = 10u,
    AnimWake       = 11u,
    DisableRestore = 12u,
    CapRestore     = 13u,
    RearmRestore   = 14u,
    SwitchError    = 15u,
    TouchLoss      = 16u,
    TouchRecovery  = 17u,
    RequestBusy    = 18u,
};

inline const char *stateName(State s) {
    switch (s) {
        case State::Disabled:       return "disabled";
        case State::ManualPaused:   return "paused";
        case State::Active120:      return "active120";
        case State::SwitchingTo60:  return "to60";
        case State::Quiet60:        return "quiet60";
        case State::SwitchingTo120: return "to120";
        case State::FaultDisarmed:  return "disarmed";
    }
    return "unknown";
}

inline const char *reasonName(Reason r) {
    switch (r) {
        case Reason::None:           return "none";
        case Reason::BootOff:        return "boot-off";
        case Reason::ManualOff:      return "off";
        case Reason::UserCap60:      return "cap60";
        case Reason::ManualLock:     return "manual-lock";
        case Reason::NoRuntimeRate:  return "no-runtime";
        case Reason::IdleDemote:     return "idle";
        case Reason::VideoDemote:    return "video";
        case Reason::InputWake:      return "input";
        case Reason::CursorWake:     return "cursor";
        case Reason::PenWake:        return "pen";
        case Reason::AnimWake:       return "anim";
        case Reason::DisableRestore: return "off-restore";
        case Reason::CapRestore:     return "cap-restore";
        case Reason::RearmRestore:   return "rearm";
        case Reason::SwitchError:    return "switch-err";
        case Reason::TouchLoss:      return "touch-loss";
        case Reason::TouchRecovery:  return "touch-rec";
        case Reason::RequestBusy:    return "req-busy";
    }
    return "none";
}

struct Config {
    static constexpr uint32_t kIdleMinMs              = 3000u;
    static constexpr uint32_t kIdleMaxMs              = 10000u;
    static constexpr uint32_t kVideoMinMs             = 1500u;
    static constexpr uint32_t kVideoMaxMs             = 10000u;
    static constexpr uint32_t kPenHoldMinMs           = 3000u;
    static constexpr uint32_t kPenHoldMaxMs           = 15000u;
    static constexpr uint32_t kMaxDisableRestoreTries = 20u;

    uint32_t idleDemoteMs     = 4000u;
    uint32_t videoQuietMs     = 2500u;
    uint32_t penHoldMs        = 5000u;
    uint32_t minHighHoldMs    = 2000u;
    uint32_t switchCoolMs     = 1000u;
    uint32_t animGapMaxMs     = 72u;    // < 72 ms (~13.9 fps) fast L0 gap
    uint32_t animBurstCount   = 3u;     // >= 3 consecutive fast gaps (4 frames) = motion
    uint32_t quietWindowMs    = 1000u;  // 1 s sliding window (BaldurQuiet)
    uint32_t quietMaxFrames   = 13u;    // <= 13 frames/s tolerates 10-12 fps fading macOS caret
    uint32_t handAnimWindowMs = 3000u;  // motion within 3 s of input is hand-driven
    uint32_t selfAnimHoldMs   = 10000u; // unsolicited background motion holds 10 s (anti-thrash)
    uint32_t busyRetryMs      = 150u;   // bounded retry if gaokun_request_hz returns busy
    bool     cursorWake       = true;   // mandatory default = 1 (instant pointer wake)
};

struct LiveSignals {
    uint32_t panelHz           = 0u;    // 0 (unknown/unready), 60, or 120
    uint32_t contacts          = 0u;    // active finger contacts on HX83121A
    uint32_t touchRecoveries   = 0u;    // gTouch.recoveries
    uint32_t offlineRecoveries = 0u;    // gTouch.offlineRecoveries
    bool     penActive         = false; // ego_pen::recentForIdleHold()
    bool     irisActive        = false; // gaokun_iris_decode_active()
};

struct Action {
    uint32_t requestHz    = 0u;    // 0 = none, 60 or 120 = call gaokun_request_hz
    bool     updateTimer  = false; // reprogram or cancel one-shot deadline timer
    uint64_t timerDelayMs = 0u;    // 0 = cancel timer (0 Hz wakeups), >0 = arm one-shot
};

// Parse root-only kern.gaokun_drr_cfg updates ("key=val ..." or comma-separated).
// All-or-nothing: modifies `cfg` only if the entire input is well-formed and in range.
inline bool parseConfigUpdate(const char *str, size_t len, Config &cfg) {
    if (!str || len == 0u) return false;
    Config next = cfg;
    bool sawAny = false;

    auto isSep = [](char c) -> bool {
        return c == ' ' || c == '\t' || c == ',' || c == ';' || c == '\n' || c == '\r';
    };
    auto matchKey = [](const char *k, size_t klen, const char *lit) -> bool {
        size_t i = 0u;
        while (lit[i] != '\0' && i < klen) {
            if (k[i] != lit[i]) return false;
            ++i;
        }
        return lit[i] == '\0' && i == klen;
    };

    size_t pos = 0u;
    while (pos < len && str[pos] != '\0') {
        while (pos < len && str[pos] != '\0' && isSep(str[pos])) ++pos;
        if (pos >= len || str[pos] == '\0') break;

        const size_t keyStart = pos;
        while (pos < len && str[pos] != '\0' && str[pos] != '=' && !isSep(str[pos])) ++pos;
        const size_t keyLen = pos - keyStart;
        if (keyLen == 0u || pos >= len || str[pos] != '=') return false;
        ++pos; // skip '='

        const size_t valStart = pos;
        uint64_t val = 0u;
        while (pos < len && str[pos] != '\0' && !isSep(str[pos])) {
            const char c = str[pos];
            if (c < '0' || c > '9') return false;
            val = val * 10u + uint64_t(c - '0');
            if (val > 1000000u) return false;
            ++pos;
        }
        if (pos == valStart) return false;

        const char *key = str + keyStart;
        if (matchKey(key, keyLen, "idle_ms")) {
            if (val < Config::kIdleMinMs || val > Config::kIdleMaxMs) return false;
            next.idleDemoteMs = uint32_t(val);
        } else if (matchKey(key, keyLen, "video_ms")) {
            if (val < Config::kVideoMinMs || val > Config::kVideoMaxMs) return false;
            next.videoQuietMs = uint32_t(val);
        } else if (matchKey(key, keyLen, "cursor_wake")) {
            if (val > 1u) return false;
            next.cursorWake = (val != 0u);
        } else if (matchKey(key, keyLen, "pen_hold_ms")) {
            if (val < Config::kPenHoldMinMs || val > Config::kPenHoldMaxMs) return false;
            next.penHoldMs = uint32_t(val);
        } else {
            return false;
        }
        sawAny = true;
    }

    if (!sawAny) return false;
    cfg = next;
    return true;
}

inline int formatConfig(const Config &cfg, char *buf, size_t cap) {
    if (!buf || cap == 0u) return 0;
    const int n = snprintf(buf, cap,
                           "idle_ms=%u video_ms=%u cursor_wake=%u pen_hold_ms=%u",
                           cfg.idleDemoteMs, cfg.videoQuietMs,
                           unsigned(cfg.cursorWake ? 1u : 0u), cfg.penHoldMs);
    if (n <= 0) return 0;
    return size_t(n) >= cap ? int(cap - 1u) : n;
}

class Policy {
public:
    static constexpr uint8_t kL0RingSize = 16u;

    Config   cfg{};
    Mode     mode                  = Mode::Off;
    State    state                 = State::Disabled;
    Reason   lastWhy               = Reason::BootOff;
    bool     runtimeReady          = false;
    bool     demotedByDrr          = false;
    bool     videoLocked60         = false;
    bool     restoreOnSwitch60     = false;
    bool     pendingDisableRestore = false;
    uint32_t disableRestoreRetries = 0u;
    uint32_t panelHz               = 0u;
    uint32_t userCapHz             = 120u;
    uint32_t manualLockHz          = 0u;
    uint32_t baseRecoveries        = 0u;
    uint32_t baseOfflineRecoveries = 0u;

    // Pending wake latched if input/cursor/pen/anim arrives mid-downshift (SwitchingTo60).
    Reason   wakePendingReason     = Reason::None;

    // Timestamps (monotonic milliseconds).
    uint64_t lastInputMs           = 0u;
    uint64_t lastCursorMs          = 0u;
    uint64_t lastPenMs             = 0u;
    uint64_t lastL0Ms              = 0u;
    uint64_t lastAnimMs            = 0u;
    uint64_t entered120Ms          = 0u;
    uint64_t lastSwitchDoneMs      = 0u;

    // Iris HW video tracking & currently armed one-shot timer deadline.
    bool     irisObserved          = false;
    uint64_t irisSinceMs           = 0u;
    uint64_t timerDeadlineMs       = 0u;

    // BaldurQuiet Layer-0 sliding window ring.
    uint64_t l0RingMs[kL0RingSize]{};
    uint8_t  l0Head                = 0u;
    uint8_t  l0Count               = 0u;
    uint32_t fastGapStreak         = 0u;

    // Dwell accounting (strictly monotonic).
    uint64_t lastDwellMarkMs       = 0u;
    uint64_t dwell60Ms             = 0u;
    uint64_t dwell120Ms            = 0u;

    // Counters.
    uint32_t ups                   = 0u;
    uint32_t downs                 = 0u;
    uint32_t videoDowns            = 0u;
    uint32_t faultCount            = 0u;
    uint32_t busyRetries           = 0u;

    bool isActive() const {
        return state == State::Active120 || state == State::SwitchingTo60 ||
               state == State::Quiet60 || state == State::SwitchingTo120;
    }

    uint32_t l0FramesInWindow(uint64_t nowMs) const {
        uint32_t count = 0u;
        for (uint8_t i = 0u; i < l0Count; ++i) {
            const uint64_t t = l0RingMs[i];
            if (nowMs >= t && (nowMs - t) < cfg.quietWindowMs) ++count;
        }
        return count;
    }

    uint32_t l0FpsApprox(uint64_t nowMs) const {
        const uint32_t frames = l0FramesInWindow(nowMs);
        if (cfg.quietWindowMs == 0u) return frames;
        return uint32_t((uint64_t(frames) * 1000u + (cfg.quietWindowMs / 2u)) / cfg.quietWindowMs);
    }

    void accountDwell(uint64_t nowMs) {
        if (lastDwellMarkMs == 0u) {
            lastDwellMarkMs = nowMs;
            return;
        }
        if (nowMs > lastDwellMarkMs) {
            const uint64_t dt = nowMs - lastDwellMarkMs;
            if (panelHz == 60u) dwell60Ms += dt;
            else if (panelHz == 120u) dwell120Ms += dt;
            lastDwellMarkMs = nowMs;
        }
    }

    Action onRuntimeReady(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        runtimeReady = true;
        panelHz = (sig.panelHz == 60u || sig.panelHz == 120u) ? sig.panelHz : 0u;
        baseRecoveries = sig.touchRecoveries;
        baseOfflineRecoveries = sig.offlineRecoveries;
        if (panelHz == 120u && entered120Ms == 0u) entered120Ms = nowMs;
        if (mode == Mode::Off || state == State::FaultDisarmed) {
            return Action{};
        }
        observeIris(nowMs, sig.irisActive);
        return enterOperationalState(nowMs, sig, Reason::None);
    }

    // Set operating mode (0=Off, 1=IdleOnly, 2=IdleAndVideo).
    // Fails closed (returns false -> EBUSY, leaving mode unchanged) if enabling
    // or re-arming while runtimeReady && live panelHz is Unknown (0).
    bool setMode(uint64_t nowMs, Mode nextMode, const LiveSignals &sig,
                 bool explicitSysctl, Action &out) {
        out = Action{};
        accountDwell(nowMs);

        if (nextMode == Mode::Off) {
            if (mode == Mode::Off && state == State::Disabled) {
                return true; // Idempotent: preserve any in-flight/retrying DisableRestore.
            }
            const bool inFlightTo60 = (state == State::SwitchingTo60);
            const bool restore120 = demotedByDrr && runtimeReady &&
                                    panelHz == 60u && userCapHz == 120u &&
                                    manualLockHz == 0u && state != State::FaultDisarmed;
            restoreOnSwitch60 = inFlightTo60 && runtimeReady &&
                                userCapHz == 120u && manualLockHz == 0u;
            pendingDisableRestore = restore120;
            disableRestoreRetries = 0u;
            mode = Mode::Off;
            demotedByDrr = false;
            videoLocked60 = false;
            wakePendingReason = Reason::None;
            resetIris();
            state = State::Disabled;
            lastWhy = (restore120 || restoreOnSwitch60) ? Reason::DisableRestore : Reason::ManualOff;
            out = cancelTimer(restore120 ? 120u : 0u);
            if (restore120) {
                ++ups;
            }
            return true;
        }

        // Enabling Mode::IdleOnly or Mode::IdleAndVideo.
        if (state == State::FaultDisarmed && !explicitSysctl) return false;

        if (runtimeReady) {
            // Always verify LIVE panelHz from hardware before enabling or re-arming!
            const uint32_t liveHz = (sig.panelHz == 60u || sig.panelHz == 120u) ? sig.panelHz : 0u;
            panelHz = liveHz;
            if (liveHz == 0u) return false; // Unknown timing state -> fail closed (EBUSY)
        }

        restoreOnSwitch60 = false;
        pendingDisableRestore = false;
        disableRestoreRetries = 0u;

        if (state == State::FaultDisarmed) {
            baseRecoveries = sig.touchRecoveries;
            baseOfflineRecoveries = sig.offlineRecoveries;
            state = State::Disabled;
            lastWhy = Reason::RearmRestore;
        }

        mode = nextMode;
        if (explicitSysctl) {
            manualLockHz = 0u; // Explicit kern.gaokun_drr=1|2 clears manual kern.gaokun_hz lock.
        }
        if (mode != Mode::IdleAndVideo) videoLocked60 = false;
        if (!runtimeReady) {
            resetIris();
            state = State::Disabled;
            lastWhy = Reason::NoRuntimeRate;
            out = cancelTimer(0u);
            return true;
        }
        baseRecoveries = sig.touchRecoveries;
        baseOfflineRecoveries = sig.offlineRecoveries;
        observeIris(nowMs, sig.irisActive);
        out = enterOperationalState(nowMs, sig, explicitSysctl ? Reason::RearmRestore : Reason::None);
        return true;
    }

    Action onConfigUpdated(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        if (state == State::Active120) {
            return evaluateActive120(nowMs, sig);
        }
        return Action{};
    }

    // System Settings -> Displays selection (setDigitalOutMode 60 or 120).
    Action onUserCapChanged(uint64_t nowMs, uint32_t capHz, const LiveSignals &sig) {
        accountDwell(nowMs);
        if (capHz != 60u && capHz != 120u) return Action{};
        if (state != State::FaultDisarmed && (sig.panelHz == 60u || sig.panelHz == 120u)) {
            panelHz = sig.panelHz;
        }
        userCapHz = capHz;
        if (capHz == 60u) {
            demotedByDrr = false;
            videoLocked60 = false;
            restoreOnSwitch60 = false;
            pendingDisableRestore = false;
            wakePendingReason = Reason::None;
            resetIris();
            if (mode == Mode::Off || state == State::FaultDisarmed) {
                return cancelTimer(0u);
            }
            state = State::ManualPaused;
            lastWhy = Reason::UserCap60;
            return cancelTimer(0u);
        }
        if (mode == Mode::Off || state == State::FaultDisarmed) return Action{};
        observeIris(nowMs, sig.irisActive);
        // capHz == 120: resume Auto-DRR if paused solely by UserCap60.
        if (state == State::ManualPaused && manualLockHz == 0u && runtimeReady) {
            return enterOperationalState(nowMs, sig, Reason::CapRestore);
        }
        return Action{};
    }

    // Explicit `sysctl -w kern.gaokun_hz=60|120` pauses Auto-DRR so benchmark/manual
    // overrides never fight Auto-DRR. Writing kern.gaokun_drr=1|2 clears manualLockHz.
    Action onManualLock(uint64_t nowMs, uint32_t targetHz) {
        accountDwell(nowMs);
        if (targetHz != 60u && targetHz != 120u) return Action{};
        manualLockHz = targetHz;
        demotedByDrr = false;
        videoLocked60 = false;
        restoreOnSwitch60 = false;
        pendingDisableRestore = false;
        wakePendingReason = Reason::None;
        resetIris();
        if (mode != Mode::Off && state != State::FaultDisarmed) {
            state = State::ManualPaused;
            lastWhy = Reason::ManualLock;
            return cancelTimer(0u);
        }
        return cancelTimer(0u);
    }

    Action onInput(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        lastInputMs = nowMs;
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        const Action act = handleWakeEvent(nowMs, sig, Reason::InputWake);
        if (act.requestHz != 0u || act.updateTimer) return act;
        return maybeShortenTimer(nowMs, sig);
    }

    Action onCursor(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        lastCursorMs = nowMs;
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        if (!cfg.cursorWake) return maybeShortenTimer(nowMs, sig);
        const Action act = handleWakeEvent(nowMs, sig, Reason::CursorWake);
        if (act.requestHz != 0u || act.updateTimer) return act;
        return maybeShortenTimer(nowMs, sig);
    }

    Action onPen(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        lastPenMs = nowMs;
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        const Action act = handleWakeEvent(nowMs, sig, Reason::PenWake);
        if (act.requestHz != 0u || act.updateTimer) return act;
        return maybeShortenTimer(nowMs, sig);
    }

    Action onDesktopFrame(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        if (lastL0Ms != 0u && nowMs >= lastL0Ms) {
            const uint64_t gap = nowMs - lastL0Ms;
            if (gap < cfg.animGapMaxMs) {
                if (fastGapStreak < 1000u) ++fastGapStreak;
            } else {
                fastGapStreak = 0u;
            }
        } else {
            fastGapStreak = 0u;
        }
        lastL0Ms = nowMs;
        l0RingMs[l0Head] = nowMs;
        l0Head = uint8_t((l0Head + 1u) % kL0RingSize);
        if (l0Count < kL0RingSize) ++l0Count;

        if (state == State::Quiet60 && videoLocked60 && !sig.irisActive) {
            videoLocked60 = false;
        }

        // BaldurQuiet motion trigger: >= 4 consecutive fast frames (< 72 ms gaps)
        // OR > 13 frames in the last 1000 ms (filtering 10-12 fps fading macOS carets
        // and 3-frame / 533 ms periodic cursor recycles).
        const bool fastBurst = (fastGapStreak >= cfg.animBurstCount);
        const bool highRate  = (l0FramesInWindow(nowMs) > cfg.quietMaxFrames);
        if (fastBurst || highRate) {
            lastAnimMs = nowMs;
            if (mode == Mode::IdleAndVideo && sig.irisActive && videoLocked60) {
                // Passive video playback frames stay locked at 60 Hz until user input/cursor/pen.
                return Action{};
            }
            const Action act = handleWakeEvent(nowMs, sig, Reason::AnimWake);
            if (act.requestHz != 0u || act.updateTimer) return act;
            return maybeShortenTimer(nowMs, sig);
        }
        return maybeShortenTimer(nowMs, sig);
    }

    Action onTimerTick(uint64_t nowMs, const LiveSignals &sig) {
        accountDwell(nowMs);
        timerDeadlineMs = 0u; // One-shot timer has fired.
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        // Bounded DisableRestore retry when kern.gaokun_drr=0 hit busy gaokun_request_hz(120).
        if (state == State::Disabled && pendingDisableRestore) {
            if (userCapHz != 120u || manualLockHz != 0u) {
                pendingDisableRestore = false;
                return cancelTimer(0u);
            }
            if (sig.panelHz == 120u) {
                panelHz = 120u;
                pendingDisableRestore = false;
                return cancelTimer(0u);
            }
            if (sig.panelHz == 60u && disableRestoreRetries < Config::kMaxDisableRestoreTries) {
                panelHz = 60u;
                lastWhy = Reason::DisableRestore;
                return cancelTimer(120u);
            }
            pendingDisableRestore = false;
            return cancelTimer(0u);
        }

        if (mode == Mode::Off || state == State::Disabled ||
            state == State::ManualPaused || state == State::FaultDisarmed) {
            return cancelTimer(0u);
        }
        if (sig.panelHz == 60u || sig.panelHz == 120u) {
            panelHz = sig.panelHz;
        }
        if (touchRecoveryJumped(sig)) {
            return tripFault(Reason::TouchRecovery);
        }
        if (state == State::Active120) {
            return evaluateActive120(nowMs, sig);
        }
        if (state == State::Quiet60 && wakePendingReason != Reason::None) {
            const Reason why = wakePendingReason;
            wakePendingReason = Reason::None;
            return requestUpshift(why);
        }
        return cancelTimer(0u);
    }

    Action onSwitchDone(uint64_t nowMs, uint32_t targetHz, uint32_t appliedHz,
                        uint32_t code, bool loss, const LiveSignals &sig) {
        (void)targetHz;
        accountDwell(nowMs);
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        panelHz = (appliedHz == 60u || appliedHz == 120u) ? appliedHz : 0u;
        lastSwitchDoneMs = nowMs;
        if (panelHz == 120u) {
            entered120Ms = nowMs;
            pendingDisableRestore = false;
        }

        const bool recJump = runtimeReady && isActive() && touchRecoveryJumped(sig);

        if (!isActive()) {
            // If user disabled Auto-DRR while a 120 -> 60 downshift was already in flight,
            // immediately restore 120 Hz once the downshift lands cleanly at 60 Hz.
            if (restoreOnSwitch60) {
                restoreOnSwitch60 = false;
                if (!loss && code == 0u && panelHz == 60u && userCapHz == 120u && manualLockHz == 0u) {
                    pendingDisableRestore = true;
                    disableRestoreRetries = 0u;
                    lastWhy = Reason::DisableRestore;
                    ++ups;
                    return cancelTimer(120u);
                }
            }
            if (panelHz == 0u) {
                pendingDisableRestore = false;
                if (mode != Mode::Off) return tripFault(Reason::SwitchError);
            }
            if (state == State::ManualPaused && panelHz == 120u) {
                entered120Ms = nowMs;
            }
            return Action{};
        }

        if (loss || code != 0u || panelHz == 0u || recJump) {
            const Reason why = loss ? Reason::TouchLoss
                             : (code != 0u || panelHz == 0u) ? Reason::SwitchError
                                                             : Reason::TouchRecovery;
            return tripFault(why);
        }

        if (panelHz == 60u) {
            state = State::Quiet60;
            // If user moved cursor / pressed key / hovered pen during the ~35 ms
            // downshift window, bounce straight back to 120 Hz immediately!
            if (wakePendingReason != Reason::None) {
                const Reason why = wakePendingReason;
                wakePendingReason = Reason::None;
                return requestUpshift(why);
            }
            return cancelTimer(0u); // Cancel timer in Quiet60 (0 Hz wakeups!)
        }

        // Confirmed at 120 Hz!
        state = State::Active120;
        demotedByDrr = false;
        videoLocked60 = false;
        wakePendingReason = Reason::None;
        entered120Ms = nowMs;
        return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
    }

    // Reconcile when gaokun_request_hz(targetHz) returned 1 as a no-op because
    // hardware was already at targetHz (from == target -> no onSwitchDone will fire).
    Action onAlreadyAtRate(uint64_t nowMs, uint32_t targetHz, const LiveSignals &sig) {
        accountDwell(nowMs);
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        if (targetHz != 60u && targetHz != 120u) return Action{};
        panelHz = targetHz;
        if (state == State::Disabled && pendingDisableRestore && targetHz == 120u) {
            pendingDisableRestore = false;
            return cancelTimer(0u);
        }
        if (state == State::SwitchingTo120 && targetHz == 120u) {
            state = State::Active120;
            demotedByDrr = false;
            videoLocked60 = false;
            wakePendingReason = Reason::None;
            entered120Ms = nowMs;
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }
        if (state == State::SwitchingTo60 && targetHz == 60u) {
            state = State::Quiet60;
            if (wakePendingReason != Reason::None) {
                const Reason why = wakePendingReason;
                wakePendingReason = Reason::None;
                return requestUpshift(why);
            }
            return cancelTimer(0u);
        }
        return Action{};
    }

    Action onRequestRejected(uint64_t nowMs, uint32_t targetHz, const LiveSignals &sig) {
        accountDwell(nowMs);
        if (mode != Mode::Off) observeIris(nowMs, sig.irisActive);
        ++busyRetries;
        if (state == State::Disabled && pendingDisableRestore && targetHz == 120u) {
            if (disableRestoreRetries < Config::kMaxDisableRestoreTries) {
                ++disableRestoreRetries;
                lastWhy = Reason::RequestBusy;
                return armTimer(nowMs, cfg.busyRetryMs);
            }
            pendingDisableRestore = false;
            return cancelTimer(0u);
        }
        if (state == State::SwitchingTo120 && targetHz == 120u) {
            state = State::Quiet60;
            if (wakePendingReason == Reason::None) wakePendingReason = lastWhy;
            lastWhy = Reason::RequestBusy;
            return armTimer(nowMs, cfg.busyRetryMs);
        }
        if (state == State::SwitchingTo60 && targetHz == 60u) {
            state = State::Active120;
            demotedByDrr = false;
            videoLocked60 = false;
            wakePendingReason = Reason::None;
            lastWhy = Reason::RequestBusy;
            return armTimer(nowMs, cfg.busyRetryMs);
        }
        return Action{};
    }

    Action onTouchLoss(uint64_t nowMs) {
        accountDwell(nowMs);
        restoreOnSwitch60 = false;
        pendingDisableRestore = false;
        resetIris();
        if (mode == Mode::Off) return cancelTimer(0u);
        return tripFault(Reason::TouchLoss);
    }

    int formatInfo(uint64_t nowMs, const LiveSignals &sig, char *buf, size_t cap) {
        if (!buf || cap == 0u) return 0;
        accountDwell(nowMs);
        const uint32_t shownHz = (state == State::FaultDisarmed)
                                     ? panelHz
                                     : ((sig.panelHz == 60u || sig.panelHz == 120u) ? sig.panelHz : panelHz);
        const bool penNow = sig.penActive ||
                            (lastPenMs != 0u && nowMs >= lastPenMs && (nowMs - lastPenMs) < cfg.penHoldMs);
        const uint32_t l0Fps = l0FpsApprox(nowMs);
        const unsigned long long d60s = (unsigned long long)(dwell60Ms / 1000u);
        const unsigned long long d120s = (unsigned long long)(dwell120Ms / 1000u);
        const int n = snprintf(
            buf, cap,
            "mode=%u state=%s hz=%u cap=%u lock=%u disarm=%u up=%u down=%u videoDown=%u "
            "idleMs=%u curWake=%u pen=%u iris=%u l0Fps=%u lastWhy=%s dwell60s=%llu dwell120s=%llu",
            unsigned(mode), stateName(state), shownHz, userCapHz, manualLockHz,
            unsigned(state == State::FaultDisarmed ? 1u : 0u),
            ups, downs, videoDowns, cfg.idleDemoteMs,
            unsigned(cfg.cursorWake ? 1u : 0u),
            unsigned(penNow ? 1u : 0u),
            unsigned(sig.irisActive ? 1u : 0u),
            l0Fps, reasonName(lastWhy), d60s, d120s);
        if (n <= 0) return 0;
        return size_t(n) >= cap ? int(cap - 1u) : n;
    }

private:
    Action armTimer(uint64_t nowMs, uint64_t delayMs) {
        timerDeadlineMs = (delayMs > 0u) ? (nowMs + delayMs) : 0u;
        return Action{0u, true, delayMs};
    }

    Action cancelTimer(uint32_t requestHz = 0u) {
        timerDeadlineMs = 0u;
        return Action{requestHz, true, 0u};
    }

    void observeIris(uint64_t nowMs, bool irisActive) {
        if (irisActive) {
            if (!irisObserved) irisSinceMs = nowMs;
            irisObserved = true;
        } else {
            irisObserved = false;
            irisSinceMs = 0u;
        }
    }

    void resetIris() {
        irisObserved = false;
        irisSinceMs = 0u;
    }

    bool touchRecoveryJumped(const LiveSignals &sig) const {
        return sig.touchRecoveries > baseRecoveries ||
               sig.offlineRecoveries > baseOfflineRecoveries;
    }

    uint64_t lastWakeInputMs() const {
        uint64_t t = lastInputMs;
        if (cfg.cursorWake && lastCursorMs > t) t = lastCursorMs;
        if (lastPenMs > t) t = lastPenMs;
        return t;
    }

    // BaldurQuiet hysteresis: motion triggered within 3 s of user input demotes after
    // idleDemoteMs (4 s); unsolicited background motion holds selfAnimHoldMs (10 s).
    uint32_t effectiveAnimHoldMs() const {
        if (lastAnimMs == 0u) return 0u;
        const uint64_t wakeIn = lastWakeInputMs();
        const bool handDriven = (wakeIn != 0u && lastAnimMs < wakeIn + cfg.handAnimWindowMs);
        return handDriven ? cfg.idleDemoteMs : cfg.selfAnimHoldMs;
    }

    Action tripFault(Reason why) {
        if (state != State::FaultDisarmed) ++faultCount;
        state = State::FaultDisarmed;
        demotedByDrr = false;
        videoLocked60 = false;
        restoreOnSwitch60 = false;
        pendingDisableRestore = false;
        wakePendingReason = Reason::None;
        resetIris();
        lastWhy = why;
        return cancelTimer(0u);
    }

    Action enterOperationalState(uint64_t nowMs, const LiveSignals &sig, Reason note) {
        if (userCapHz == 60u) {
            state = State::ManualPaused;
            lastWhy = Reason::UserCap60;
            return cancelTimer(0u);
        }
        if (manualLockHz != 0u) {
            state = State::ManualPaused;
            lastWhy = Reason::ManualLock;
            return cancelTimer(0u);
        }
        if (panelHz == 120u) {
            state = State::Active120;
            entered120Ms = nowMs;
            if (note != Reason::None) lastWhy = note;
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }
        if (panelHz == 60u) {
            state = State::Quiet60;
            if (note != Reason::None) lastWhy = note;
            return cancelTimer(0u);
        }
        state = State::Disabled;
        lastWhy = Reason::NoRuntimeRate;
        return cancelTimer(0u);
    }

    Action requestUpshift(Reason why) {
        state = State::SwitchingTo120;
        videoLocked60 = false;
        lastWhy = why;
        ++ups;
        return cancelTimer(120u);
    }

    // Shorten an overly-long sleeping one-shot timer (e.g. 10 s selfAnimHoldMs) when
    // conditions change to allow a meaningfully earlier check (e.g. Iris HW video
    // starting in Mode::IdleAndVideo -> 2.5 s videoQuietMs, or user input superseding
    // an older unsolicited animation). Never churns on steady frames or pointer moves.
    Action maybeShortenTimer(uint64_t nowMs, const LiveSignals &sig) {
        if (state != State::Active120) return Action{};
        if (touchRecoveryJumped(sig)) return tripFault(Reason::TouchRecovery);
        const uint64_t delayMs = nextCheckDelayMs(nowMs, sig);
        const uint64_t wantDeadline = nowMs + delayMs;
        if (timerDeadlineMs == 0u ||
            (wantDeadline < timerDeadlineMs && (timerDeadlineMs - wantDeadline) >= 250u)) {
            return armTimer(nowMs, delayMs);
        }
        return Action{};
    }

    Action handleWakeEvent(uint64_t nowMs, const LiveSignals &sig, Reason why) {
        if (mode == Mode::Off || state == State::Disabled ||
            state == State::ManualPaused || state == State::FaultDisarmed) {
            return Action{};
        }
        if (touchRecoveryJumped(sig)) {
            return tripFault(Reason::TouchRecovery);
        }
        if (state == State::SwitchingTo60) {
            if (why != Reason::AnimWake || wakePendingReason == Reason::None) {
                wakePendingReason = why;
            }
            return Action{};
        }
        if (state == State::Quiet60) {
            // User input, pointer movement (cursorWake=1), and M-Pencil ALWAYS wake
            // immediately with 0 ms cooldown. Unsolicited background animation obeys
            // switchCoolMs anti-thrash right after demoting.
            if (why == Reason::AnimWake && lastSwitchDoneMs != 0u &&
                nowMs < lastSwitchDoneMs + cfg.switchCoolMs) {
                return Action{};
            }
            return requestUpshift(why);
        }
        return Action{};
    }

    uint64_t nextCheckDelayMs(uint64_t nowMs, const LiveSignals &sig) const {
        auto rem = [nowMs](uint64_t base, uint32_t dur) -> uint64_t {
            if (base == 0u || dur == 0u) return 0u;
            const uint64_t target = base + uint64_t(dur);
            return target > nowMs ? (target - nowMs) : 0u;
        };

        uint64_t waitMs = 0u;
        auto bump = [&](uint64_t r) { if (r > waitMs) waitMs = r; };

        bump(rem(entered120Ms, cfg.minHighHoldMs));
        bump(rem(lastSwitchDoneMs, cfg.switchCoolMs));
        if (sig.contacts > 0u) bump(1000u);
        if (sig.penActive) bump(cfg.penHoldMs);
        bump(rem(lastPenMs, cfg.penHoldMs));

        const uint64_t wakeIn = lastWakeInputMs();
        if (mode == Mode::IdleAndVideo && sig.irisActive) {
            bump(rem(wakeIn, cfg.videoQuietMs));
            if (irisObserved) bump(rem(irisSinceMs, cfg.videoQuietMs));
        } else {
            bump(rem(wakeIn, cfg.idleDemoteMs));
            bump(rem(lastAnimMs, effectiveAnimHoldMs()));
            if (l0FramesInWindow(nowMs) > cfg.quietMaxFrames) {
                bump(500u);
            }
        }

        if (waitMs < 250u) waitMs = 250u;
        const uint64_t capWait = (mode == Mode::IdleAndVideo && sig.irisActive)
                                     ? uint64_t(cfg.videoQuietMs)
                                     : uint64_t(cfg.selfAnimHoldMs > cfg.idleDemoteMs
                                                    ? cfg.selfAnimHoldMs
                                                    : cfg.idleDemoteMs);
        if (waitMs > capWait && !sig.penActive) waitMs = capWait;
        return waitMs;
    }

    Action evaluateActive120(uint64_t nowMs, const LiveSignals &sig) {
        if (userCapHz == 60u) {
            state = State::ManualPaused;
            lastWhy = Reason::UserCap60;
            return cancelTimer(0u);
        }
        if (manualLockHz != 0u) {
            state = State::ManualPaused;
            lastWhy = Reason::ManualLock;
            return cancelTimer(0u);
        }
        if (sig.contacts > 0u || sig.penActive) {
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }
        if (lastPenMs != 0u && nowMs < lastPenMs + cfg.penHoldMs) {
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }
        if (entered120Ms != 0u && nowMs < entered120Ms + cfg.minHighHoldMs) {
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }
        if (lastSwitchDoneMs != 0u && nowMs < lastSwitchDoneMs + cfg.switchCoolMs) {
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }

        const uint64_t wakeIn = lastWakeInputMs();

        // Path A: Mode::IdleAndVideo passive HW video playback -> 60 Hz.
        if (mode == Mode::IdleAndVideo && sig.irisActive) {
            const bool inputQuiet = (wakeIn == 0u) || (nowMs >= wakeIn + cfg.videoQuietMs);
            const bool irisStable = irisObserved && nowMs >= irisSinceMs &&
                                    (nowMs - irisSinceMs) >= cfg.videoQuietMs;
            if (inputQuiet && irisStable) {
                state = State::SwitchingTo60;
                demotedByDrr = true;
                videoLocked60 = true;
                wakePendingReason = Reason::None;
                lastWhy = Reason::VideoDemote;
                ++downs;
                ++videoDowns;
                return cancelTimer(60u);
            }
            return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
        }

        // Path B: Idle demote (BaldurQuiet <= 13 fps caret/cursor immunity + self-anim hold).
        const uint32_t animHold = effectiveAnimHoldMs();
        const bool inputQuiet = (wakeIn == 0u) || (nowMs >= wakeIn + cfg.idleDemoteMs);
        const bool animQuiet  = (lastAnimMs == 0u) || (nowMs >= lastAnimMs + animHold);
        const bool l0Quiet    = l0FramesInWindow(nowMs) <= cfg.quietMaxFrames;
        if (inputQuiet && animQuiet && l0Quiet) {
            state = State::SwitchingTo60;
            demotedByDrr = true;
            videoLocked60 = false;
            wakePendingReason = Reason::None;
            lastWhy = Reason::IdleDemote;
            ++downs;
            return cancelTimer(60u);
        }

        return armTimer(nowMs, nextCheckDelayMs(nowMs, sig));
    }
};

} // namespace gaokun_drr
