// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test suite for GaokunAutoDrrPolicy.h (conservative 120 <-> 60 Hz Auto-DRR).
#include "../board/gaokun3/display/GaokunAutoDrrPolicy.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

namespace {

using namespace gaokun_drr;

LiveSignals sig120(bool iris = false, bool pen = false, uint32_t contacts = 0u,
                   uint32_t rec = 0u, uint32_t offRec = 0u) {
    LiveSignals s{};
    s.panelHz = 120u;
    s.contacts = contacts;
    s.touchRecoveries = rec;
    s.offlineRecoveries = offRec;
    s.penActive = pen;
    s.irisActive = iris;
    return s;
}

LiveSignals sig60(bool iris = false, bool pen = false, uint32_t contacts = 0u,
                  uint32_t rec = 0u, uint32_t offRec = 0u) {
    LiveSignals s = sig120(iris, pen, contacts, rec, offRec);
    s.panelHz = 60u;
    return s;
}

void testMode0Inert() {
    Policy p{};
    assert(p.mode == Mode::Off);
    assert(p.state == State::Disabled);
    assert(p.cfg.cursorWake == true); // locked mandatory default

    auto a = p.onRuntimeReady(1000u, sig120());
    assert(a.requestHz == 0u && !a.updateTimer);
    assert(p.state == State::Disabled);

    for (uint64_t t = 1100u; t <= 20000u; t += 100u) {
        a = p.onInput(t, sig120());
        assert(a.requestHz == 0u);
        a = p.onCursor(t, sig120());
        assert(a.requestHz == 0u);
        a = p.onPen(t, sig120());
        assert(a.requestHz == 0u);
        a = p.onDesktopFrame(t, sig120());
        assert(a.requestHz == 0u);
    }
    a = p.onTimerTick(30000u, sig120());
    assert(a.requestHz == 0u && a.timerDelayMs == 0u);
    assert(p.ups == 0u && p.downs == 0u && p.faultCount == 0u);
}

void testIdleDemoteAndBaldurQuietImmunity() {
    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
    assert(p.state == State::Active120);
    assert(act.requestHz == 0u && act.updateTimer && act.timerDelayMs > 0u);

    // Feed 1.2 Hz background clock ticks (every 833 ms) across 5 seconds:
    // MUST NOT block idle demotion to 60 Hz!
    for (uint64_t t = 1833u; t <= 5100u; t += 833u) {
        auto fa = p.onDesktopFrame(t, sig120());
        assert(fa.requestHz == 0u);
    }
    assert(p.l0FramesInWindow(5200u) <= 3u);
    act = p.onTimerTick(5200u, sig120());
    assert(act.requestHz == 60u && act.updateTimer && act.timerDelayMs == 0u);
    assert(p.state == State::SwitchingTo60 && p.lastWhy == Reason::IdleDemote);
    assert(p.downs == 1u && p.videoDowns == 0u);

    // Confirm downshift completed cleanly -> Quiet60 with 0 Hz timer wakeups!
    act = p.onSwitchDone(5240u, 60u, 60u, 0u, false, sig60());
    assert(p.state == State::Quiet60);
    assert(act.requestHz == 0u && act.updateTimer && act.timerDelayMs == 0u);

    // Feed 1 Hz clock ticks and 2 Hz cursor blinks (every 500 ms) in Quiet60:
    // MUST NOT wake 60 -> 120 Hz!
    for (uint64_t t = 6000u; t <= 12000u; t += 500u) {
        act = p.onDesktopFrame(t, sig60());
        assert(act.requestHz == 0u && p.state == State::Quiet60);
    }

    // Isolated 3-frame burst (only 2 gaps < 72 ms, below animBurstCount=3): MUST NOT wake!
    assert(p.onDesktopFrame(13000u, sig60()).requestHz == 0u);
    assert(p.onDesktopFrame(13016u, sig60()).requestHz == 0u);
    assert(p.onDesktopFrame(13032u, sig60()).requestHz == 0u);
    assert(p.state == State::Quiet60);

    // Real 4-frame animation burst (3 consecutive gaps < 72 ms): MUST immediately wake 120 Hz!
    assert(p.onDesktopFrame(14000u, sig60()).requestHz == 0u);
    assert(p.onDesktopFrame(14016u, sig60()).requestHz == 0u);
    assert(p.onDesktopFrame(14032u, sig60()).requestHz == 0u);
    act = p.onDesktopFrame(14048u, sig60());
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120);
    assert(p.lastWhy == Reason::AnimWake && p.ups == 1u);

    act = p.onSwitchDone(14090u, 120u, 120u, 0u, false, sig120());
    assert(p.state == State::Active120 && act.updateTimer && act.timerDelayMs >= 2000u);
}

void testBaldurQuiet10FpsCaretAndSelfAnimHold() {
    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
    assert(p.state == State::Active120);

    // Simulate a ~11 fps (90 ms gap) fading macOS text caret for 5 seconds:
    // MUST allow Active120 -> SwitchingTo60 demotion (BaldurQuiet <= 13 fps & gap >= 72 ms)!
    for (uint64_t t = 1090u; t <= 5500u; t += 90u) {
        assert(p.onDesktopFrame(t, sig120()).requestHz == 0u);
    }
    assert(p.l0FramesInWindow(5500u) <= 12u);
    assert(p.lastAnimMs == 0u);
    act = p.onTimerTick(5500u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
    p.onSwitchDone(5540u, 60u, 60u, 0u, false, sig60());
    assert(p.state == State::Quiet60);

    // In Quiet60: 11 fps fading caret AND 3-frame / 533 ms periodic cursor recycle MUST NOT wake!
    for (uint64_t t = 7000u; t <= 10000u; t += 90u) {
        assert(p.onDesktopFrame(t, sig60()).requestHz == 0u && p.state == State::Quiet60);
    }
    for (uint64_t base = 11000u; base <= 14000u; base += 533u) {
        assert(p.onDesktopFrame(base, sig60()).requestHz == 0u);
        assert(p.onDesktopFrame(base + 16u, sig60()).requestHz == 0u);
        assert(p.onDesktopFrame(base + 32u, sig60()).requestHz == 0u);
        assert(p.state == State::Quiet60);
    }

    // Hand-driven motion (within 3 s of input) demotes after idleDemoteMs (4 s),
    // whereas unsolicited self-moving background motion holds selfAnimHoldMs (10 s)!
    assert(p.onInput(15000u, sig60()).requestHz == 120u);
    p.onSwitchDone(15040u, 120u, 120u, 0u, false, sig120());
    // Hand-driven animation burst at t=15500 (500 ms after input < 3000 ms).
    for (uint64_t t = 15500u; t <= 15564u; t += 16u) p.onDesktopFrame(t, sig120());
    assert(p.lastAnimMs == 15564u);
    // At t=19600 (> 4000 ms past 15564): demotes cleanly!
    act = p.onTimerTick(19600u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
    p.onSwitchDone(19640u, 60u, 60u, 0u, false, sig60());

    // Now unsolicited background widget animates at t=22000 (7 s after last input >= 3 s!):
    assert(p.onDesktopFrame(22000u, sig60()).requestHz == 0u);
    assert(p.onDesktopFrame(22016u, sig60()).requestHz == 0u);
    assert(p.onDesktopFrame(22032u, sig60()).requestHz == 0u);
    act = p.onDesktopFrame(22048u, sig60());
    assert(act.requestHz == 120u && p.lastWhy == Reason::AnimWake);
    p.onSwitchDone(22090u, 120u, 120u, 0u, false, sig120());
    // At t=26500 (+4.5 s < 10 s selfAnimHoldMs): MUST hold 120 Hz to prevent widget ping-pong!
    act = p.onTimerTick(26500u, sig120());
    assert(act.requestHz == 0u && p.state == State::Active120);
    // At t=32100 (> 10 s selfAnimHoldMs): demotes cleanly!
    act = p.onTimerTick(32100u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
}

void testUnknownRateFailClosedFromAnyStateAndMonotonicDwell() {
    // 1. Enabling from Disabled when runtimeReady && live panelHz == 0 MUST fail closed!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(!p.setMode(2000u, Mode::IdleOnly, LiveSignals{}, true, act));
        assert(p.mode == Mode::Off && p.state == State::Disabled && p.panelHz == 0u);
    }

    // 2. onTimerTick / onUserCapChanged in FaultDisarmed MUST NOT overwrite panelHz=0!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        p.onSwitchDone(6040u, 60u, 0u, 3u, false, LiveSignals{});
        assert(p.state == State::FaultDisarmed && p.panelHz == 0u);

        (void)p.onTimerTick(7000u, sig120());
        (void)p.onUserCapChanged(7100u, 120u, sig120());
        assert(p.state == State::FaultDisarmed && p.panelHz == 0u);
        assert(!p.setMode(7200u, Mode::IdleOnly, LiveSignals{}, true, act));
    }

    // 3. Monotonic dwell never regresses; touchRecoveryJumped uses strict '>' (ignores stale < base).
    {
        Policy p{};
        p.onRuntimeReady(5000u, sig120(false, false, 0u, 3u, 1u));
        Action act{};
        assert(p.setMode(5000u, Mode::IdleOnly, sig120(false, false, 0u, 3u, 1u), true, act));
        p.accountDwell(8000u);
        assert(p.dwell120Ms == 3000u && p.lastDwellMarkMs == 8000u);
        p.accountDwell(4000u); // out-of-order smaller timestamp must not regress
        assert(p.dwell120Ms == 3000u && p.lastDwellMarkMs == 8000u);
        // Stale lower recovery count (2 < base 3) must NOT spuriously trip FaultDisarmed.
        act = p.onInput(8100u, sig120(false, false, 0u, 2u, 0u));
        assert(p.state == State::Active120);
        // Monotonic jump (4 > base 3) MUST trip FaultDisarmed immediately!
        act = p.onInput(8200u, sig120(false, false, 0u, 4u, 1u));
        assert(p.state == State::FaultDisarmed && p.lastWhy == Reason::TouchRecovery);
    }
}

void testBusyDisableRestoreRetryAndAlreadyAtRateReconcile() {
    // 1. Busy DisableRestore retries cleanly on timer ticks until 120 Hz is restored.
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        p.onSwitchDone(6040u, 60u, 60u, 0u, false, sig60());
        assert(p.state == State::Quiet60);

        assert(p.setMode(7000u, Mode::Off, sig60(), true, act));
        assert(p.state == State::Disabled && p.pendingDisableRestore && act.requestHz == 120u);

        // Request rejected busy -> arms 150 ms retry!
        act = p.onRequestRejected(7000u, 120u, sig60());
        assert(p.state == State::Disabled && p.pendingDisableRestore);
        assert(act.updateTimer && act.timerDelayMs == p.cfg.busyRetryMs);

        // Timer fires at +150 ms -> re-emits requestHz=120!
        act = p.onTimerTick(7150u, sig60());
        assert(act.requestHz == 120u && p.pendingDisableRestore);

        // Reconcile when already at 120 Hz clears pendingDisableRestore!
        act = p.onAlreadyAtRate(7160u, 120u, sig120());
        assert(!p.pendingDisableRestore && act.updateTimer && act.timerDelayMs == 0u);
    }

    // 2. from==target no-op reconciliation prevents SwitchingTo* wedges!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        assert(p.state == State::SwitchingTo60);

        // Cursor moved mid-downshift AND hardware was already at 60 Hz -> bounces straight to 120!
        (void)p.onCursor(6010u, sig60());
        act = p.onAlreadyAtRate(6015u, 60u, sig60());
        assert(act.requestHz == 120u && p.state == State::SwitchingTo120);

        // Hardware already at 120 Hz -> reconciles cleanly to Active120 + arms idle timer!
        act = p.onAlreadyAtRate(6020u, 120u, sig120());
        assert(p.state == State::Active120 && act.updateTimer && act.timerDelayMs >= 2000u);
    }
}

void testCursorWakeLockedDefaultAndOptOut() {
    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));

    // Demote to Quiet60 at t=5500.
    act = p.onTimerTick(5500u, sig120());
    assert(act.requestHz == 60u);
    act = p.onSwitchDone(5540u, 60u, 60u, 0u, false, sig60());
    assert(p.state == State::Quiet60);

    // Locked default cursorWake == true: pointer move wakes IMMEDIATELY even 5 ms after demote!
    act = p.onCursor(5545u, sig60());
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120);
    assert(p.lastWhy == Reason::CursorWake);
    act = p.onSwitchDone(5585u, 120u, 120u, 0u, false, sig120());
    assert(p.state == State::Active120);

    // Explicit opt-out cursor_wake=0: cursor moves neither prevent demote nor wake Quiet60.
    assert(parseConfigUpdate("cursor_wake=0", 13u, p.cfg));
    assert(!p.cfg.cursorWake);
    for (uint64_t t = 6000u; t <= 10500u; t += 200u) {
        assert(p.onCursor(t, sig120()).requestHz == 0u);
    }
    act = p.onTimerTick(10500u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
    p.onSwitchDone(10540u, 60u, 60u, 0u, false, sig60());
    assert(p.state == State::Quiet60);

    // Cursor move ignored when cursor_wake=0...
    assert(p.onCursor(11000u, sig60()).requestHz == 0u);
    assert(p.state == State::Quiet60);
    // ...but real click/keyboard input still wakes immediately!
    act = p.onInput(11100u, sig60());
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120 && p.lastWhy == Reason::InputWake);
}

void testMidDownshiftWakeBounceAndDisableRestore() {
    // Part A: cursor move arriving mid-downshift (SwitchingTo60) bounces straight back to 120 Hz.
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        act = p.onTimerTick(6000u, sig120());
        assert(act.requestHz == 60u && p.state == State::SwitchingTo60);

        // Mouse moves 10 ms into the 35 ms downshift!
        act = p.onCursor(6010u, sig120());
        assert(act.requestHz == 0u && p.state == State::SwitchingTo60);

        // Downshift lands at 60 Hz -> policy IMMEDIATELY bounces back to 120 Hz!
        act = p.onSwitchDone(6035u, 60u, 60u, 0u, false, sig60());
        assert(act.requestHz == 120u && p.state == State::SwitchingTo120);
        assert(p.lastWhy == Reason::CursorWake);
        act = p.onSwitchDone(6075u, 120u, 120u, 0u, false, sig120());
        assert(p.state == State::Active120);
    }

    // Part B: disabling Auto-DRR from Quiet60 restores 120 Hz cleanly.
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        p.onSwitchDone(6040u, 60u, 60u, 0u, false, sig60());
        assert(p.state == State::Quiet60);

        assert(p.setMode(7000u, Mode::Off, sig60(), true, act));
        assert(p.state == State::Disabled && p.mode == Mode::Off);
        assert(act.requestHz == 120u && act.updateTimer && act.timerDelayMs == 0u);
        assert(p.lastWhy == Reason::DisableRestore);
    }

    // Part C: disabling Auto-DRR mid-downshift (SwitchingTo60) restores 120 Hz upon landing,
    // even when setMode(Off) is written repeatedly before onSwitchDone arrives!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        assert(p.state == State::SwitchingTo60);

        assert(p.setMode(6010u, Mode::Off, sig120(), true, act));
        assert(p.state == State::Disabled && p.restoreOnSwitch60 && act.requestHz == 0u);
        // Repeated setMode(Off) MUST be an idempotent no-op preserving restoreOnSwitch60!
        assert(p.setMode(6020u, Mode::Off, sig120(), true, act));
        assert(p.state == State::Disabled && p.restoreOnSwitch60 && act.requestHz == 0u && !act.updateTimer);

        act = p.onSwitchDone(6035u, 60u, 60u, 0u, false, sig60());
        assert(act.requestHz == 120u && p.pendingDisableRestore && p.lastWhy == Reason::DisableRestore);
    }

    // Part D: repeated setMode(Off) while DisableRestore busy-retry timer is armed MUST NOT
    // clear pendingDisableRestore or cancel the 150 ms retry timer!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        p.onSwitchDone(6040u, 60u, 60u, 0u, false, sig60());
        assert(p.state == State::Quiet60);

        assert(p.setMode(7000u, Mode::Off, sig60(), true, act));
        assert(act.requestHz == 120u && p.pendingDisableRestore);
        act = p.onRequestRejected(7000u, 120u, sig60());
        assert(act.updateTimer && act.timerDelayMs == p.cfg.busyRetryMs && p.timerDeadlineMs == 7150u);

        // Repeated setMode(Off) at 7050 ms MUST be a pure no-op!
        assert(p.setMode(7050u, Mode::Off, sig60(), true, act));
        assert(act.requestHz == 0u && !act.updateTimer && p.pendingDisableRestore && p.timerDeadlineMs == 7150u);

        act = p.onTimerTick(7150u, sig60());
        assert(act.requestHz == 120u && p.pendingDisableRestore && p.lastWhy == Reason::DisableRestore);
    }
}

void testTouchContactHoldAndStylusLock() {
    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));

    // Active finger on glass prevents demotion even past idleDemoteMs.
    act = p.onTimerTick(8000u, sig120(/*iris=*/false, /*pen=*/false, /*contacts=*/1u));
    assert(act.requestHz == 0u && p.state == State::Active120 && act.timerDelayMs > 0u);

    // M-Pencil active / within penHoldMs (5000 ms) holds 120 Hz unconditionally!
    assert(p.onPen(9000u, sig120(false, true)).requestHz == 0u);
    act = p.onTimerTick(13500u, sig120(false, false)); // 4500 ms < 5000 ms penHoldMs
    assert(act.requestHz == 0u && p.state == State::Active120);
    act = p.onTimerTick(14000u, sig120(false, true)); // pen still active live
    assert(act.requestHz == 0u && p.state == State::Active120);

    // Once pen inactive AND > penHoldMs past lastPenMs: demotes cleanly.
    act = p.onTimerTick(14500u, sig120(false, false));
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
    p.onSwitchDone(14540u, 60u, 60u, 0u, false, sig60());
    assert(p.state == State::Quiet60);

    // M-Pencil hover immediately wakes Quiet60 -> 120 Hz!
    act = p.onPen(14600u, sig60(false, true));
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120 && p.lastWhy == Reason::PenWake);
}

void testMode1VsMode2IrisVideo60Hz() {
    // Mode 1 (IdleOnly): continuous 30 fps video frames MUST keep panel at 120 Hz.
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120(true));
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(true), true, act));
        for (uint64_t t = 1033u; t <= 9000u; t += 33u) {
            p.onDesktopFrame(t, sig120(true));
        }
        act = p.onTimerTick(9000u, sig120(true));
        assert(act.requestHz == 0u && p.state == State::Active120);
    }

    // Mode 2 (IdleAndVideo): passive 30 fps Iris decode demotes after videoQuietMs (2500 ms),
    // stays at 60 Hz during video frames, wakes immediately on cursor/input, and re-demotes!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120(true));
        Action act{};
        assert(p.setMode(1000u, Mode::IdleAndVideo, sig120(true), true, act));
        p.onInput(1000u, sig120(true));
        for (uint64_t t = 1033u; t <= 3600u; t += 33u) {
            assert(p.onDesktopFrame(t, sig120(true)).requestHz == 0u);
        }
        // 2600 ms since input >= videoQuietMs (2500 ms) && >= minHighHoldMs (2000 ms).
        act = p.onTimerTick(3600u, sig120(true));
        assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
        assert(p.lastWhy == Reason::VideoDemote && p.videoDowns == 1u);
        act = p.onSwitchDone(3640u, 60u, 60u, 0u, false, sig60(true));
        assert(p.state == State::Quiet60 && p.videoLocked60 && act.timerDelayMs == 0u);

        // Continuous 30 fps video L0 frames in Quiet60 MUST NOT wake 120 Hz while irisActive!
        for (uint64_t t = 3673u; t <= 8000u; t += 33u) {
            act = p.onDesktopFrame(t, sig60(true));
            assert(act.requestHz == 0u && p.state == State::Quiet60);
        }

        // User moves mouse over video scrubber -> instant 120 Hz wake!
        act = p.onCursor(8100u, sig60(true));
        assert(act.requestHz == 120u && p.state == State::SwitchingTo120 && p.lastWhy == Reason::CursorWake);
        act = p.onSwitchDone(8140u, 120u, 120u, 0u, false, sig120(true));
        assert(p.state == State::Active120 && !p.videoLocked60);

        // After stopping mouse for 2.5 s while video still plays -> re-demotes to 60 Hz!
        for (uint64_t t = 8173u; t <= 10700u; t += 33u) {
            p.onDesktopFrame(t, sig120(true));
        }
        act = p.onTimerTick(10700u, sig120(true));
        assert(act.requestHz == 60u && p.videoDowns == 2u);
        p.onSwitchDone(10740u, 60u, 60u, 0u, false, sig60(true));

        // When Iris decode ends, videoLocked60 clears on next frame so UI animations wake normally!
        assert(p.onDesktopFrame(12000u, sig60(false)).requestHz == 0u);
        assert(!p.videoLocked60);
        assert(p.onDesktopFrame(12016u, sig60(false)).requestHz == 0u);
        assert(p.onDesktopFrame(12032u, sig60(false)).requestHz == 0u);
        act = p.onDesktopFrame(12048u, sig60(false));
        assert(act.requestHz == 120u && p.lastWhy == Reason::AnimWake);
    }
}

void testIrisVideoShortensSelfAnimTimerAndIgnoresBriefProbe() {
    // 1. Live edge case: unsolicited animation arms a 10 s selfAnimHoldMs timer, then
    //    Iris HW video starts 0.4 s later -> onDesktopFrame MUST immediately shorten
    //    the sleeping one-shot timer ONCE down to videoQuietMs (2.5 s) with zero churn!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120(false));
        Action act{};
        assert(p.setMode(1000u, Mode::IdleAndVideo, sig120(false), true, act));

        // Unsolicited desktop window open/close burst at t=5000 (no prior input -> selfAnimHoldMs=10 s).
        for (uint64_t t = 5000u; t <= 5064u; t += 16u) {
            (void)p.onDesktopFrame(t, sig120(false));
        }
        assert(p.lastAnimMs == 5064u);
        // Timer fires while iris==false -> arms sleeping ~10 s timer (deadline 15064).
        act = p.onTimerTick(5100u, sig120(false));
        assert(act.requestHz == 0u && act.updateTimer && act.timerDelayMs >= 9900u);
        assert(p.timerDeadlineMs >= 15000u);

        // 400 ms later (t=5500), Iris HW video begins decoding!
        // First frame MUST shorten the sleeping 10 s timer ONCE down to videoQuietMs (2500 ms)!
        act = p.onDesktopFrame(5500u, sig120(true));
        assert(act.requestHz == 0u && act.updateTimer && act.timerDelayMs == p.cfg.videoQuietMs);
        assert(p.timerDeadlineMs == 5500u + p.cfg.videoQuietMs);

        // Subsequent 24 fps video frames across the 2.5 s settle window MUST NOT churn timer!
        unsigned extraArms = 0u;
        for (uint64_t t = 5542u; t < 8000u; t += 42u) {
            act = p.onDesktopFrame(t, sig120(true));
            assert(act.requestHz == 0u);
            if (act.updateTimer) ++extraArms;
        }
        assert(extraArms == 0u);

        // Timer fires at t=8000 (vid + 2.5 s) -> cleanly demotes to 60 Hz (VideoDemote)!
        act = p.onTimerTick(8000u, sig120(true));
        assert(act.requestHz == 60u && p.state == State::SwitchingTo60 && p.lastWhy == Reason::VideoDemote);
        assert(p.videoDowns == 1u);
    }

    // 2. Brief 150 ms Iris thumbnail probe (e.g. QuickLook) MUST NOT falsely demote early!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120(false));
        Action act{};
        assert(p.setMode(1000u, Mode::IdleAndVideo, sig120(false), true, act));
        (void)p.onInput(1000u, sig120(false));

        // 3.0 s after input (> videoQuietMs=2.5 s, < idleDemoteMs=4.0 s), a 150 ms Iris probe runs.
        (void)p.onDesktopFrame(4000u, sig120(true));
        act = p.onTimerTick(4100u, sig120(true));
        assert(act.requestHz == 0u && p.state == State::Active120); // iris only active 100 ms < 2500 ms!

        // Probe finishes at t=4150 -> irisObserved clears cleanly.
        (void)p.onDesktopFrame(4150u, sig120(false));
        assert(!p.irisObserved && p.irisSinceMs == 0u);
    }
}

void testManualOverrideCoherence() {
    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
    assert(p.state == State::Active120);

    // System Settings selects 60 Hz -> ManualPaused (never upshifts above userCapHz=60).
    act = p.onUserCapChanged(2000u, 60u, sig60());
    assert(p.state == State::ManualPaused && p.userCapHz == 60u && act.timerDelayMs == 0u);
    assert(p.onInput(2100u, sig60()).requestHz == 0u);
    assert(p.onCursor(2200u, sig60()).requestHz == 0u);

    // System Settings selects back to 120 Hz -> resumes cleanly!
    act = p.onUserCapChanged(3000u, 120u, sig120());
    assert(p.state == State::Active120 && p.userCapHz == 120u && act.timerDelayMs > 0u);

    // Explicit sysctl kern.gaokun_hz=60 locks manualLockHz=60 -> ManualPaused, zero fighting!
    act = p.onManualLock(4000u, 60u);
    assert(p.state == State::ManualPaused && p.manualLockHz == 60u && act.timerDelayMs == 0u);
    assert(p.onInput(4100u, sig60()).requestHz == 0u);
    assert(p.onCursor(4200u, sig60()).requestHz == 0u);

    // Re-writing kern.gaokun_drr=1 explicitly clears manualLockHz and resumes!
    assert(p.setMode(5000u, Mode::IdleOnly, sig60(), true, act));
    assert(p.manualLockHz == 0u && p.state == State::Quiet60);
    act = p.onCursor(5100u, sig60());
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120);
}

void testOneStrikeFaultDisarmedAndRearmGuard() {
    // 1. Switch error (code=7 rsc-floor-err) trips FaultDisarmed permanently until explicit re-arm.
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        p.onSwitchDone(6040u, 60u, 60u, 0u, false, sig60());
        assert(p.onCursor(6100u, sig60()).requestHz == 120u);

        act = p.onSwitchDone(6120u, 120u, 60u, 7u, false, sig60());
        assert(p.state == State::FaultDisarmed && p.faultCount == 1u && p.lastWhy == Reason::SwitchError);
        assert(act.requestHz == 0u && act.timerDelayMs == 0u);

        // Permanent for all automatic events!
        assert(p.onCursor(7000u, sig60()).requestHz == 0u);
        assert(p.onInput(8000u, sig60()).requestHz == 0u);
        assert(p.onPen(9000u, sig60()).requestHz == 0u);
        assert(p.onTimerTick(20000u, sig60()).requestHz == 0u);
        assert(p.state == State::FaultDisarmed);

        // Explicit sysctl re-arm succeeds when panelHz is valid (60).
        assert(p.setMode(21000u, Mode::IdleOnly, sig60(), true, act));
        assert(p.state == State::Quiet60 && p.lastWhy == Reason::RearmRestore);
    }

    // 2. appliedHz=0 (Unknown) trips FaultDisarmed AND refuses explicit re-arm!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
        act = p.onSwitchDone(6040u, 60u, 0u, 3u, false, LiveSignals{});
        assert(p.state == State::FaultDisarmed && p.panelHz == 0u);
        assert(!p.setMode(7000u, Mode::IdleOnly, LiveSignals{}, true, act)); // EBUSY fail-closed!
        assert(p.state == State::FaultDisarmed);
    }

    // 3. Touch loss callback trips FaultDisarmed immediately.
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120());
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
        act = p.onTouchLoss(2000u);
        assert(p.state == State::FaultDisarmed && p.lastWhy == Reason::TouchLoss && act.timerDelayMs == 0u);
    }

    // 4. Touch recovery counter jump trips FaultDisarmed fail-closed!
    {
        Policy p{};
        p.onRuntimeReady(1000u, sig120(false, false, 0u, 2u, 0u));
        Action act{};
        assert(p.setMode(1000u, Mode::IdleOnly, sig120(false, false, 0u, 2u, 0u), true, act));
        act = p.onTimerTick(6000u, sig120(false, false, 0u, 3u, 0u));
        assert(p.state == State::FaultDisarmed && p.lastWhy == Reason::TouchRecovery);
        assert(act.requestHz == 0u && act.timerDelayMs == 0u);
    }
}

void testBusyRequestRetryAndAntiThrashCooldown() {
    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    assert(p.setMode(1000u, Mode::IdleOnly, sig120(), true, act));
    assert(p.onTimerTick(6000u, sig120()).requestHz == 60u);
    p.onSwitchDone(6040u, 60u, 60u, 0u, false, sig60());

    // Unsolicited AnimWake right inside switchCoolMs (1000 ms) is suppressed to prevent thrash.
    for (uint64_t t = 6100u; t <= 6200u; t += 16u) {
        assert(p.onDesktopFrame(t, sig60()).requestHz == 0u);
    }
    assert(p.state == State::Quiet60);

    // Cursor wake rejected (gaokun_request_hz returned busy) -> rolls back & schedules 150 ms retry.
    act = p.onCursor(6300u, sig60());
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120);
    act = p.onRequestRejected(6300u, 120u, sig60());
    assert(p.state == State::Quiet60 && act.updateTimer && act.timerDelayMs == p.cfg.busyRetryMs);
    assert(p.busyRetries == 1u);

    // Timer tick fires at +150 ms -> retries 120 Hz cleanly!
    act = p.onTimerTick(6450u, sig60());
    assert(act.requestHz == 120u && p.state == State::SwitchingTo120);
    p.onSwitchDone(6490u, 120u, 120u, 0u, false, sig120());
    assert(p.state == State::Active120);

    // Busy rejection on 120 -> 60 demote rolls back to Active120 with 150 ms timer retry
    // (NEVER synchronously re-emits requestHz=60, eliminating SwitchingTo60 double-busy wedges).
    act = p.onTimerTick(12000u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
    const uint32_t downsBeforeReject = p.downs;
    act = p.onRequestRejected(12000u, 60u, sig120());
    assert(act.requestHz == 0u && act.updateTimer && act.timerDelayMs == p.cfg.busyRetryMs);
    assert(p.state == State::Active120 && p.lastWhy == Reason::RequestBusy);
    assert(p.downs == downsBeforeReject);
    // Second busy rejection at +150 ms also returns cleanly to Active120 + 150 ms timer.
    act = p.onTimerTick(12150u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
    act = p.onRequestRejected(12150u, 60u, sig120());
    assert(act.requestHz == 0u && act.updateTimer && act.timerDelayMs == p.cfg.busyRetryMs);
    assert(p.state == State::Active120);
    // Third attempt at +300 ms succeeds!
    act = p.onTimerTick(12300u, sig120());
    assert(act.requestHz == 60u && p.state == State::SwitchingTo60);
}

void testConfigParserAndInfoFormatterBounds() {
    Config cfg{};
    assert(parseConfigUpdate("idle_ms=3500, video_ms=2000 cursor_wake=0 pen_hold_ms=6000", 58u, cfg));
    assert(cfg.idleDemoteMs == 3500u && cfg.videoQuietMs == 2000u &&
           !cfg.cursorWake && cfg.penHoldMs == 6000u);

    // All-or-nothing atomicity: invalid 2nd token MUST NOT mutate idleDemoteMs!
    assert(!parseConfigUpdate("idle_ms=5000 cursor_wake=2", 26u, cfg));
    assert(cfg.idleDemoteMs == 3500u && !cfg.cursorWake);

    // Reject out-of-range, negative, empty, overflow, and unknown keys.
    const char *badInputs[] = {
        "", "   ", "idle_ms=2999", "idle_ms=10001", "video_ms=1499", "video_ms=10001",
        "pen_hold_ms=2999", "pen_hold_ms=15001", "cursor_wake=2", "cursor_wake=-1",
        "idle_ms=", "idle_ms=abc", "unknown=1", "idle_ms=999999999", "idle_ms",
    };
    for (const char *bad : badInputs) {
        assert(!parseConfigUpdate(bad, strlen(bad), cfg));
    }
    assert(cfg.idleDemoteMs == 3500u);

    char cbuf[128]{};
    const int cn = formatConfig(cfg, cbuf, sizeof(cbuf));
    assert(cn > 0 && strcmp(cbuf, "idle_ms=3500 video_ms=2000 cursor_wake=0 pen_hold_ms=6000") == 0);

    Policy p{};
    p.onRuntimeReady(1000u, sig120());
    Action act{};
    p.setMode(1000u, Mode::IdleAndVideo, sig120(), true, act);
    p.onTimerTick(6000u, sig120());
    p.onSwitchDone(6040u, 60u, 60u, 0u, false, sig60());

    char info[512]{};
    const int in = p.formatInfo(16040u, sig60(true), info, sizeof(info));
    assert(in > 0 && size_t(in) < sizeof(info));
    assert(strstr(info, "mode=2 state=quiet60 hz=60 cap=120 lock=0 disarm=0") != nullptr);
    assert(strstr(info, "curWake=1") != nullptr);
    assert(strstr(info, "dwell60s=10") != nullptr);
    assert(strstr(info, "dwell120s=5") != nullptr);

    // Small-buffer truncation safety under ASan.
    char tiny[16]{};
    const int tn = p.formatInfo(16040u, sig60(), tiny, sizeof(tiny));
    assert(tn == 15 && tiny[15] == '\0');
}

} // namespace

int main() {
    testMode0Inert();
    testIdleDemoteAndBaldurQuietImmunity();
    testBaldurQuiet10FpsCaretAndSelfAnimHold();
    testUnknownRateFailClosedFromAnyStateAndMonotonicDwell();
    testBusyDisableRestoreRetryAndAlreadyAtRateReconcile();
    testCursorWakeLockedDefaultAndOptOut();
    testMidDownshiftWakeBounceAndDisableRestore();
    testTouchContactHoldAndStylusLock();
    testMode1VsMode2IrisVideo60Hz();
    testIrisVideoShortensSelfAnimTimerAndIgnoresBriefProbe();
    testManualOverrideCoherence();
    testOneStrikeFaultDisarmedAndRearmGuard();
    testBusyRequestRetryAndAntiThrashCooldown();
    testConfigParserAndInfoFormatterBounds();
    printf("PASS gaokun_auto_drr_host (14 scenarios, BaldurQuiet 10-12fps caret, cursor_wake=1, Iris video60 timer-shorten, FaultDisarmed)\n");
    return 0;
}
