# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integration, sanitizer, concurrency (TSan), and patch-stack tests for Phase D1 Auto-DRR."""
from pathlib import Path
import os
import shutil
import subprocess as sp
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
POLICY_H = ROOT / "board/gaokun3/display/GaokunAutoDrrPolicy.h"
DRR_CPP = ROOT / "board/gaokun3/native/GaokunAutoDrr.cpp"
DRR_SYSCTL_C = ROOT / "board/gaokun3/native/GaokunAutoDrrSysctl.c"
SESSION_CPP = ROOT / "board/gaokun3/native/GaokunSession.cpp"
TOUCH_CPP = ROOT / "board/gaokun3/native/GaokunTouch.cpp"
PEN_INC = ROOT / "board/gaokun3/native/GaokunPen.inc"
PERF_CPP = ROOT / "board/gaokun3/native/GaokunPerf.cpp"
BOARD_HID_CPP = ROOT / "board/gaokun3/native/GaokunBoardHid.cpp"
BL_SYSCTL_C = ROOT / "board/gaokun3/native/GaokunBacklightSysctl.c"
HOST_CPP = ROOT / "tests/gaokun_auto_drr_host.cpp"


class TestAutoDrrIntegration(unittest.TestCase):
    def test_policy_host_suite_asan_ubsan_cpp17_and_cpp20(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            for std in ("c++17", "c++20"):
                out = work / f"gaokun_auto_drr_host_{std}"
                sp.run(
                    [
                        "clang++",
                        f"-std={std}",
                        "-O1",
                        "-g",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all",
                        str(HOST_CPP),
                        "-o",
                        str(out),
                    ],
                    check=True,
                )
                res = sp.run([str(out)], capture_output=True, text=True, check=True)
                self.assertIn("PASS gaokun_auto_drr_host", res.stdout)

    def test_real_gaokun_auto_drr_cpp_asan_and_tsan_concurrency(self):
        """Compile real GaokunAutoDrr.cpp against minimal kernel stubs and stress under ASan/UBSan + TSan."""
        stubs = {
            "IOKit/IOLib.h": "#pragma once\n#include <stdint.h>\n#include <stddef.h>\n#include <stdio.h>\n",
            "IOKit/IOLocks.h": (
                "#pragma once\n"
                "#include <pthread.h>\n"
                "struct IOLock { pthread_mutex_t m; };\n"
                "static inline IOLock *IOLockAlloc(void) {\n"
                "    IOLock *l = new IOLock{}; pthread_mutex_init(&l->m, nullptr); return l;\n"
                "}\n"
                "static inline void IOLockFree(IOLock *l) {\n"
                "    if (!l) return; pthread_mutex_destroy(&l->m); delete l;\n"
                "}\n"
                "static inline void IOLockLock(IOLock *l) { pthread_mutex_lock(&l->m); }\n"
                "static inline void IOLockUnlock(IOLock *l) { pthread_mutex_unlock(&l->m); }\n"
            ),
            "kern/clock.h": (
                "#pragma once\n"
                "#include <stdint.h>\n"
                "extern uint64_t mock_now_ns(void);\n"
                "static inline uint64_t mach_absolute_time(void) { return mock_now_ns(); }\n"
                "static inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }\n"
                "static inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *t) { *t = ns; }\n"
            ),
            "kern/thread_call.h": (
                "#pragma once\n"
                "#include <stdint.h>\n"
                "typedef void *thread_call_param_t;\n"
                "typedef void (*thread_call_func_t)(thread_call_param_t, thread_call_param_t);\n"
                "struct mock_thread_call { thread_call_func_t fn; thread_call_param_t p0; };\n"
                "typedef mock_thread_call *thread_call_t;\n"
                "typedef int boolean_t;\n"
                "extern thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0);\n"
                "extern boolean_t thread_call_enter_delayed(thread_call_t call, uint64_t deadline);\n"
                "extern boolean_t thread_call_cancel(thread_call_t call);\n"
            ),
            "pexpert/pexpert.h": (
                "#pragma once\n"
                "extern \"C\" bool PE_parse_boot_argn(const char *arg, void *out, int len);\n"
            ),
        }
        driver = r"""
#include <assert.h>
#include <atomic>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "GaokunTouchStats.h"
#include "kern/thread_call.h"

GaokunTouchStats gTouch{};

static std::atomic<uint64_t> gNowMs{1000};
static std::atomic<unsigned> gHz{120};
static std::atomic<unsigned> gRateState{120};
static std::atomic<unsigned> gReqCount{0};
static std::atomic<unsigned> gLastReq{0};
static std::atomic<unsigned> gFailNextReq{0};
static std::atomic<bool> gSimulateNoOpState{false};
static std::atomic<bool> gPauseNextReq{false};
static std::atomic<bool> gInPausedReq{false};
static std::atomic<bool> gReleasePausedReq{false};
static std::atomic<unsigned> gTimerArms{0};
static std::atomic<unsigned> gTimerCancels{0};
static std::atomic<uint64_t> gLastTimerDeadlineNs{0};
static std::atomic<bool> gTimerArmed{false};
static std::atomic<bool> gIrisActive{false};
static std::atomic<bool> gPenActive{false};
static std::atomic<uint32_t> gContacts{0};
static std::atomic<unsigned> gBootDrr{0};
static mock_thread_call gCallSlot{};

uint64_t mock_now_ns(void) { return gNowMs.load(std::memory_order_acquire) * 1000000ULL; }

thread_call_t thread_call_allocate(thread_call_func_t fn, thread_call_param_t p0) {
    gCallSlot.fn = fn;
    gCallSlot.p0 = p0;
    return &gCallSlot;
}
boolean_t thread_call_enter_delayed(thread_call_t, uint64_t deadline) {
    gTimerArms.fetch_add(1u, std::memory_order_relaxed);
    gLastTimerDeadlineNs.store(deadline, std::memory_order_release);
    gTimerArmed.store(true, std::memory_order_release);
    return 1;
}
boolean_t thread_call_cancel(thread_call_t) {
    gTimerCancels.fetch_add(1u, std::memory_order_relaxed);
    gTimerArmed.store(false, std::memory_order_release);
    return 1;
}

extern "C" {
bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!arg || !out || len < 4) return false;
    if (!strcmp(arg, "gk-drr")) {
        *static_cast<unsigned *>(out) = gBootDrr.load(std::memory_order_acquire);
        return true;
    }
    return false;
}
int gaokun_auto_drr_sysctl_anchor(void) { return 0; }
unsigned gaokun_runtime_hz(void) { return gHz.load(std::memory_order_acquire); }
unsigned gaokun_runtime_rate_state(void) { return gRateState.load(std::memory_order_acquire); }
int gaokun_request_hz(unsigned target) {
    unsigned fail = gFailNextReq.load(std::memory_order_acquire);
    if (fail > 0u) {
        gFailNextReq.fetch_sub(1u, std::memory_order_acq_rel);
        return 0;
    }
    gLastReq.store(target, std::memory_order_release);
    gReqCount.fetch_add(1u, std::memory_order_relaxed);
    if (gPauseNextReq.exchange(false, std::memory_order_acq_rel)) {
        gInPausedReq.store(true, std::memory_order_release);
        while (!gReleasePausedReq.load(std::memory_order_acquire)) {
            sched_yield();
        }
        gInPausedReq.store(false, std::memory_order_release);
    }
    if (gSimulateNoOpState.load(std::memory_order_acquire)) {
        gHz.store(target, std::memory_order_release);
        gRateState.store(target, std::memory_order_release); // from == target no-op!
    } else {
        const unsigned cur = gHz.load(std::memory_order_acquire);
        gRateState.store((cur == target) ? target : (cur | 256u), std::memory_order_release);
    }
    return 1;
}
bool gaokun_iris_decode_active(void) { return gIrisActive.load(std::memory_order_acquire); }
bool gaokun_pen_active_for_drr(void) { return gPenActive.load(std::memory_order_acquire); }
uint32_t gaokun_touch_active_contacts(void) { return gContacts.load(std::memory_order_acquire); }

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

static void *workerThread(void *arg) {
    const int id = *static_cast<int *>(arg);
    for (int i = 0; i < 400; ++i) {
        gNowMs.fetch_add(7u, std::memory_order_acq_rel);
        if (id == 0) {
            gaokun_drr_note_frame((i % 5) == 0);
            if ((i % 25) == 0 && gCallSlot.fn) gCallSlot.fn(gCallSlot.p0, nullptr);
        } else if (id == 1) {
            if ((i % 3) == 0) gaokun_drr_note_cursor();
            else gaokun_drr_note_input();
            if ((i % 40) == 0) gaokun_drr_note_pen();
        } else if (id == 2) {
            const unsigned target = gLastReq.load(std::memory_order_acquire);
            if (target == 60u || target == 120u) {
                gHz.store(target, std::memory_order_release);
                gRateState.store(target, std::memory_order_release);
                gaokun_drr_on_switch_done(target, target, 0u, false, 0u, 0u);
            }
        } else {
            char buf[512];
            const int n = gaokun_drr_info_read(buf, sizeof(buf));
            assert(n > 0 && size_t(n) < sizeof(buf));
            if ((i % 50) == 0) (void)gaokun_drr_cfg_write("idle_ms=3500 cursor_wake=1", 26u);
            if ((i % 80) == 0) (void)gaokun_drr_set_mode((i / 80) % 2 ? 2u : 1u);
        }
    }
    return nullptr;
}

int main() {
    // Regression #3: early setDigitalOutMode(60) BEFORE gaokun_drr_start() MUST NOT be dropped!
    gaokun_drr_set_user_cap(60u);
    gaokun_drr_start();
    assert(gaokun_drr_get_mode() == 0u);
    assert(gTimerArms.load() == 0u);

    gaokun_drr_on_runtime_ready();
    assert(gReqCount.load() == 0u && gTimerArms.load() == 0u);

    // Enable mode=1 while early userCapHz=60 -> must enter paused (cap=60), NOT active120!
    assert(gaokun_drr_set_mode(1u) == 0);
    {
        char info[512];
        assert(gaokun_drr_info_read(info, sizeof(info)) > 0);
        assert(strstr(info, "state=paused") != nullptr && strstr(info, "cap=60") != nullptr);
    }
    // User switches System Settings back to 120 Hz -> resumes Active120 + arms timer!
    gaokun_drr_set_user_cap(120u);
    assert(gTimerArmed.load());

    // Advance 5 seconds and fire timer -> requests 60 Hz, cancels timer.
    gNowMs.store(6000u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr);
    assert(gLastReq.load() == 60u);
    gHz.store(60u, std::memory_order_release);
    gRateState.store(60u, std::memory_order_release);
    gaokun_drr_on_switch_done(60u, 60u, 0u, false, 0u, 0u);
    assert(!gTimerArmed.load()); // 0 Hz wakeups in Quiet60!

    // Regression #2C: busy DisableRestore from Quiet60 retries cleanly on timer tick,
    // AND repeated gaokun_drr_set_mode(0) during busy retry MUST NOT cancel the 150 ms timer!
    gFailNextReq.store(1u, std::memory_order_release);
    assert(gaokun_drr_set_mode(0u) == 0);
    assert(gaokun_drr_get_mode() == 0u);
    assert(gTimerArmed.load()); // retry timer armed despite mode==0!
    const unsigned cancelsBeforeRepeatOff = gTimerCancels.load(std::memory_order_relaxed);
    assert(gaokun_drr_set_mode(0u) == 0); // repeated kern.gaokun_drr=0 -> idempotent no-op!
    assert(gTimerArmed.load());
    assert(gTimerCancels.load(std::memory_order_relaxed) == cancelsBeforeRepeatOff);
    gNowMs.store(6150u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr); // retries gaokun_request_hz(120) -> succeeds!
    assert(gLastReq.load() == 120u);
    gHz.store(120u, std::memory_order_release);
    gRateState.store(120u, std::memory_order_release);
    gaokun_drr_on_switch_done(120u, 120u, 0u, false, 0u, 0u);
    assert(!gTimerArmed.load());

    // Regression #1B: enabling from Disabled while hardware panelHz is Unknown (0) -> EBUSY!
    gHz.store(0u, std::memory_order_release);
    gRateState.store(1024u, std::memory_order_release);
    assert(gaokun_drr_set_mode(1u) == -16);
    assert(gaokun_drr_get_mode() == 0u);
    gHz.store(60u, std::memory_order_release);
    gRateState.store(60u, std::memory_order_release);

    // Regression #2D: from == target no-op reconciliation (cursor wake when HW already 120 Hz)
    // immediately reconciles SwitchingTo120 -> Active120 + arms idle timer (zero wedge)!
    assert(gaokun_drr_set_mode(1u) == 0);
    gSimulateNoOpState.store(true, std::memory_order_release);
    gNowMs.store(6200u, std::memory_order_release);
    gaokun_drr_note_cursor();
    assert(gLastReq.load() == 120u && gTimerArmed.load());
    {
        char info[512];
        assert(gaokun_drr_info_read(info, sizeof(info)) > 0);
        assert(strstr(info, "state=active120") != nullptr && strstr(info, "lastWhy=cursor") != nullptr);
    }
    gSimulateNoOpState.store(false, std::memory_order_release);

    // Regression #5: Mode 2 Iris HW video starting while a 10 s selfAnimHoldMs timer is sleeping
    // MUST shorten thread_call_enter_delayed ONCE to ~2.5 s with zero churn across 30 video frames!
    assert(gaokun_drr_set_mode(2u) == 0);
    gIrisActive.store(false, std::memory_order_release);
    gNowMs.store(12000u, std::memory_order_release);
    for (uint64_t dt = 0u; dt <= 64u; dt += 16u) {
        gNowMs.store(12000u + dt, std::memory_order_release);
        gaokun_drr_note_frame(false);
    }
    gNowMs.store(12100u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr); // Arms ~10 s selfAnimHoldMs deadline (~22064 ms)!
    assert(gTimerArmed.load());
    assert(gLastTimerDeadlineNs.load(std::memory_order_acquire) >= 22000ULL * 1000000ULL);
    const unsigned armsBeforeVideo = gTimerArms.load(std::memory_order_relaxed);
    gIrisActive.store(true, std::memory_order_release);
    gNowMs.store(12500u, std::memory_order_release);
    gaokun_drr_note_frame(false); // Rising Iris edge shortens deadline ONCE to 15000 ms!
    assert(gTimerArms.load(std::memory_order_relaxed) == armsBeforeVideo + 1u);
    assert(gLastTimerDeadlineNs.load(std::memory_order_acquire) == 15000ULL * 1000000ULL);
    for (uint64_t i = 1u; i <= 30u; ++i) {
        gNowMs.store(12500u + i * 42u, std::memory_order_release);
        gaokun_drr_note_frame(false);
    }
    assert(gTimerArms.load(std::memory_order_relaxed) == armsBeforeVideo + 1u); // ZERO extra churn!
    gNowMs.store(15000u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr);
    assert(gLastReq.load(std::memory_order_acquire) == 60u);
    gHz.store(60u, std::memory_order_release);
    gRateState.store(60u, std::memory_order_release);
    gaokun_drr_on_switch_done(60u, 60u, 0u, false, 0u, 0u);
    gIrisActive.store(false, std::memory_order_release);
    gHz.store(120u, std::memory_order_release);
    gRateState.store(120u, std::memory_order_release);
    gaokun_drr_on_switch_done(120u, 120u, 0u, false, 0u, 0u);

    // Regression #6: double-busy rejection (gFailNextReq=2) on 120 -> 60 demote MUST NOT
    // wedge SwitchingTo60 — rolls back to Active120 with 150 ms retry timer and succeeds once free!
    assert(gaokun_drr_set_mode(1u) == 0);
    gFailNextReq.store(2u, std::memory_order_release);
    gNowMs.store(30000u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr); // 1st busy failure -> Active120 + 150 ms timer!
    assert(gFailNextReq.load(std::memory_order_acquire) == 1u);
    assert(gTimerArmed.load());
    {
        char info[512];
        assert(gaokun_drr_info_read(info, sizeof(info)) > 0);
        assert(strstr(info, "state=active120") != nullptr && strstr(info, "lastWhy=req-busy") != nullptr);
    }
    gNowMs.store(30150u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr); // 2nd busy failure -> STILL Active120 + 150 ms timer (zero wedge)!
    assert(gFailNextReq.load(std::memory_order_acquire) == 0u);
    assert(gTimerArmed.load());
    {
        char info[512];
        assert(gaokun_drr_info_read(info, sizeof(info)) > 0);
        assert(strstr(info, "state=active120") != nullptr && strstr(info, "lastWhy=req-busy") != nullptr);
    }
    gNowMs.store(30300u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr); // 3rd attempt succeeds cleanly!
    assert(gLastReq.load(std::memory_order_acquire) == 60u);
    gHz.store(60u, std::memory_order_release);
    gRateState.store(60u, std::memory_order_release);
    gaokun_drr_on_switch_done(60u, 60u, 0u, false, 0u, 0u);
    gHz.store(120u, std::memory_order_release);
    gRateState.store(120u, std::memory_order_release);
    gaokun_drr_on_switch_done(120u, 120u, 0u, false, 0u, 0u);

    // Regression #7A: mid-downshift repeated gaokun_drr_set_mode(0) preserves restoreOnSwitch60!
    assert(gaokun_drr_set_mode(1u) == 0);
    gNowMs.store(40000u, std::memory_order_release);
    gCallSlot.fn(gCallSlot.p0, nullptr); // enters SwitchingTo60
    assert(gLastReq.load() == 60u);
    assert(gaokun_drr_set_mode(0u) == 0); // first off while SwitchingTo60
    assert(gaokun_drr_set_mode(0u) == 0); // repeated off MUST NOT clear restoreOnSwitch60!
    gHz.store(60u, std::memory_order_release);
    gRateState.store(60u, std::memory_order_release);
    gNowMs.store(40035u, std::memory_order_release);
    gaokun_drr_on_switch_done(60u, 60u, 0u, false, 0u, 0u); // MUST dispatch 120 Hz restore!
    assert(gLastReq.load() == 120u);
    gHz.store(120u, std::memory_order_release);
    gRateState.store(120u, std::memory_order_release);
    gaokun_drr_on_switch_done(120u, 120u, 0u, false, 0u, 0u);

    // Regression #7B: concurrent repeated set_mode(0) + unrelated on_switch_done(60) while a
    // DisableRestore(120) ticket is queued on gDrrDispatchLock MUST NOT wipe gPendingReqHz=120!
    assert(gaokun_drr_set_mode(1u) == 0);
    gNowMs.store(50000u, std::memory_order_release);
    gPauseNextReq.store(true, std::memory_order_release);
    gInPausedReq.store(false, std::memory_order_release);
    gReleasePausedReq.store(false, std::memory_order_release);
    pthread_t holderTh{};
    assert(pthread_create(&holderTh, nullptr, [](void *) -> void * {
        gCallSlot.fn(gCallSlot.p0, nullptr); // enters SwitchingTo60 & pauses holding gDrrDispatchLock!
        return nullptr;
    }, nullptr) == 0);
    while (!gInPausedReq.load(std::memory_order_acquire)) sched_yield();
    // Mark hardware already landed at 60 Hz (Quiet60) while holderTh still holds gDrrDispatchLock.
    gHz.store(60u, std::memory_order_release);
    gRateState.store(60u, std::memory_order_release);
    gNowMs.store(50035u, std::memory_order_release);
    gaokun_drr_on_switch_done(60u, 60u, 0u, false, 0u, 0u);
    const unsigned reqCountBeforeRestore = gReqCount.load(std::memory_order_relaxed);
    // Start Thread 2 calling set_mode(0) from Quiet60 -> emits pending {epoch, 120} and blocks on gDrrDispatchLock.
    pthread_t restoreTh{};
    assert(pthread_create(&restoreTh, nullptr, [](void *) -> void * {
        assert(gaokun_drr_set_mode(0u) == 0);
        return nullptr;
    }, nullptr) == 0);
    while (gaokun_drr_get_mode() != 0u) sched_yield();
    // Now fire BOTH a repeated set_mode(0) AND a spurious on_switch_done(60, 60) BEFORE holderTh releases!
    assert(gaokun_drr_set_mode(0u) == 0);
    gaokun_drr_on_switch_done(60u, 60u, 0u, false, 0u, 0u);
    // Release holderTh -> restoreTh MUST still dispatch gaokun_request_hz(120)!
    gReleasePausedReq.store(true, std::memory_order_release);
    assert(pthread_join(holderTh, nullptr) == 0);
    assert(pthread_join(restoreTh, nullptr) == 0);
    assert(gReqCount.load(std::memory_order_relaxed) == reqCountBeforeRestore + 1u);
    assert(gLastReq.load(std::memory_order_acquire) == 120u);
    gHz.store(120u, std::memory_order_release);
    gRateState.store(120u, std::memory_order_release);
    gaokun_drr_on_switch_done(120u, 120u, 0u, false, 0u, 0u);

    // 4-thread concurrent stress under ASan/UBSan & TSan.
    pthread_t th[4];
    int ids[4] = {0, 1, 2, 3};
    for (int i = 0; i < 4; ++i) assert(pthread_create(&th[i], nullptr, workerThread, &ids[i]) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(th[i], nullptr) == 0);

    // Cleanly disable -> timer cancelled (set panelHz=120 first so no busy retry pending).
    gHz.store(120u, std::memory_order_release);
    gRateState.store(120u, std::memory_order_release);
    gaokun_drr_on_switch_done(120u, 120u, 0u, false, 0u, 0u);
    assert(gaokun_drr_set_mode(0u) == 0);
    assert(gaokun_drr_get_mode() == 0u);
    assert(!gTimerArmed.load());

    // Touch loss while enabled trips FaultDisarmed cleanly.
    assert(gaokun_drr_set_mode(1u) == 0);
    gaokun_drr_on_touch_loss();
    char info[512];
    const int n = gaokun_drr_info_read(info, sizeof(info));
    assert(n > 0 && strstr(info, "state=disarmed") != nullptr && strstr(info, "disarm=1") != nullptr);

    printf("PASS real GaokunAutoDrr.cpp lifecycle + 4-thread concurrency + early-cap/no-op/busy-restore/Unknown\n");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            inc = work / "stubs"
            for rel, body in stubs.items():
                p = inc / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(body, encoding="utf-8")
            drv = work / "driver.cpp"
            drv.write_text(driver, encoding="utf-8")
            for mode_name, san in (("asan", "address,undefined"), ("tsan", "thread")):
                exe = work / f"drr_real_{mode_name}"
                sp.run(
                    [
                        "clang++",
                        "-std=c++17",
                        "-O1",
                        "-g",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        "-Wno-unused-parameter",
                        "-DGK3_MAIN=1",
                        "-DGK3_NATIVE_TOUCH=1",
                        f"-fsanitize={san}",
                        "-fno-sanitize-recover=all",
                        "-pthread",
                        "-I",
                        str(inc),
                        "-I",
                        str(ROOT / "board/gaokun3/native"),
                        "-I",
                        str(ROOT / "board/gaokun3/display"),
                        str(DRR_CPP),
                        str(drv),
                        "-o",
                        str(exe),
                    ],
                    check=True,
                )
                res = sp.run([str(exe)], capture_output=True, text=True, check=True)
                self.assertIn("PASS real GaokunAutoDrr.cpp", res.stdout)

    def test_kernel_wiring_and_root_only_sysctl_contracts(self):
        sess = SESSION_CPP.read_text(encoding="utf-8")
        self.assertIn("gaokun_drr_start();", sess)
        self.assertIn("gaokun_runtime_rate_state(void)", sess)
        self.assertIn("gaokun_drr_on_runtime_ready();", sess)
        self.assertIn("gaokun_drr_on_switch_done(", sess)
        self.assertIn("gaokun_drr_on_touch_loss();", sess)
        # gaokun_drr_start() must initialize early in gaokun_session_start().
        self.assertGreater(sess.index("gaokun_drr_start();"), sess.index("void gaokun_session_start(void)"))

        touch = TOUCH_CPP.read_text(encoding="utf-8")
        self.assertIn("bool gaokun_pen_active_for_drr(void)", touch)
        self.assertIn("uint32_t gaokun_touch_active_contacts(void)", touch)

        pen = PEN_INC.read_text(encoding="utf-8")
        self.assertIn("gaokun_pen_activity();", pen)

        perf = PERF_CPP.read_text(encoding="utf-8")
        self.assertIn("gaokun_drr_note_input();", perf)
        self.assertIn("void gaokun_pointer_activity(void)", perf)
        self.assertIn("gaokun_drr_note_cursor();", perf)
        self.assertIn("void gaokun_pen_activity(void)", perf)
        self.assertIn("gaokun_drr_note_pen();", perf)

        hid = BOARD_HID_CPP.read_text(encoding="utf-8")
        self.assertIn("gaokun_pointer_activity();", hid)
        self.assertIn("if(anyKey) gaokun_input_activity();", hid)

        bl = BL_SYSCTL_C.read_text(encoding="utf-8")
        self.assertIn("gaokun_drr_set_manual_lock((unsigned)value);", bl)

        sys_c = DRR_SYSCTL_C.read_text(encoding="utf-8")
        self.assertIn("SYSCTL_PROC(_kern, OID_AUTO, gaokun_drr,", sys_c)
        self.assertIn("SYSCTL_PROC(_kern, OID_AUTO, gaokun_drr_cfg,", sys_c)
        self.assertIn("SYSCTL_PROC(_kern, OID_AUTO, gaokun_drr_info,", sys_c)
        self.assertEqual(sys_c.count("kauth_cred_getuid(kauth_cred_get()) != 0"), 2)
        self.assertIn("if (req->newptr) return EPERM;", sys_c)

    def test_device_package_and_install_gate_gk_drr(self):
        env = dict(os.environ)
        if not (ROOT / ".build/26C62/layout.json").is_file():
            env.setdefault("GK3_OS", "26C5035r")
        sp.run(
            [
                sys.executable,
                "-c",
                f"import sys, tempfile; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "from pathlib import Path\n"
                "import device_package as dp\n"
                "assert dp.AUTO_DRR == 'gk-drr'\n"
                "daily = Path('board/gaokun3/configs/rework-daily.args').read_text().strip()\n"
                "assert 'gk-drr' not in daily\n"
                "for v in ('0', '1', '2'):\n"
                "    assert dp.effective(f'gk-drr={v}').get('gk-drr') == v\n"
                "for bad in ('gk-drr=3', 'gk-drr=-1', 'gk-drr=abc', 'gk-drr=0 gk-drr=1'):\n"
                "    try:\n"
                "        dp.effective(bad)\n"
                "    except ValueError:\n"
                "        pass\n"
                "    else:\n"
                "        raise AssertionError(f'expected rejection for {bad}')\n"
                "with tempfile.TemporaryDirectory() as td:\n"
                "    old_img = Path(td) / 'old.bin'\n"
                "    old_img.write_bytes(b'old kernel without drr markers')\n"
                "    for val in ('0', '1', '2'):\n"
                "        try:\n"
                "            dp.validate_gpu_options(dp.effective(f'gk-drr={val}'), old_img)\n"
                "        except ValueError as exc:\n"
                "            assert 'Auto-DRR' in str(exc)\n"
                "        else:\n"
                "            raise AssertionError('old kernel must be rejected when gk-drr is set')\n"
                "    new_img = Path(td) / 'new.bin'\n"
                "    new_img.write_bytes(b'prefix gk-drr\\0 mid GaokunAutoDrr\\0 suffix')\n"
                "    for val in ('0', '1', '2'):\n"
                "        dp.validate_gpu_options(dp.effective(f'gk-drr={val}'), new_img)\n",
            ],
            cwd=ROOT,
            env=env,
            check=True,
        )

    def test_display_patch_stack_applies_cleanly_with_zero_fuzz(self):
        gop_src = ROOT / ".build/src/GopFramebuffer"
        if not gop_src.is_dir():
            self.skipTest(".build/src/GopFramebuffer not present in worktree")
        patches = (
            "scale.patch",
            "landscape.patch",
            "producer-fence.patch",
            "hw-color.patch",
            "parallel-present.patch",
            "gpu-fence.patch",
            "frame-trace.patch",
            "interrupt-wake.patch",
            "live-rotate.patch",
            "swap-dispatch.patch",
            "dcvs-fence-complete.patch",
            "hw-cursor.patch",
        )
        with tempfile.TemporaryDirectory() as td:
            stage = Path(td) / "GopFramebuffer"
            shutil.copytree(gop_src, stage, ignore=shutil.ignore_patterns(".git", "__pycache__"))
            for name in patches:
                sp.run(
                    ["git", "apply", "--no-index", "--unidiff-zero", str(ROOT / "board/gaokun3/display" / name)],
                    cwd=stage,
                    check=True,
                )
            patched = (stage / "NativeLegacyDisplay.cpp").read_text(encoding="utf-8")
            self.assertIn("if(primary && drrKind!=2u)gaokun_drr_note_frame(drrKind==1u);", patched)
            self.assertIn(
                "finishTransfer(request,false,mach_absolute_time(),swapKind==gaokun::dpu_cursor::SwapKind::CursorOnlyShow ? 1u : 2u);",
                patched,
            )
            self.assertIn("finishTransfer(request,false,mach_absolute_time(),2u);", patched)
            self.assertIn("gaokun_drr_set_user_cap(hz);", patched)


if __name__ == "__main__":
    unittest.main()
