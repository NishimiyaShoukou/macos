# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integration and host-sanitizer checks for ordered 120 -> 60 Hz DPU refresh downshift."""
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
REFRESH_H = ROOT / "board/gaokun3/display/GaokunDpuRefresh.h"
SESSION_CPP = ROOT / "board/gaokun3/native/GaokunSession.cpp"
TOUCH_CPP = ROOT / "board/gaokun3/native/GaokunTouch.cpp"
HOST_CPP = ROOT / "tests/gaokun_dpu_refresh_host.cpp"


class TestDpuRefreshOrderedDownshift(unittest.TestCase):
    def test_host_simulator_asan_ubsan_cpp17_and_cpp20(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            for std in ("c++17", "c++20"):
                out = work / f"gaokun_dpu_refresh_host_{std}"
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
                        "-I",
                        str(ROOT / "board/gaokun3/native"),
                        str(HOST_CPP),
                        "-o",
                        str(out),
                    ],
                    check=True,
                )
                res = sp.run([str(out)], capture_output=True, text=True, check=True)
                self.assertIn("PASS gaokun_dpu_refresh_host", res.stdout)

    def test_session_wires_critical_ops_into_restore_and_keeps_rsc_order(self):
        src = SESSION_CPP.read_text(encoding="utf-8")
        start = src.index("static bool applyRuntimeRate(")
        end = src.index("void gaokun_refresh_idle(", start)
        body = src[start:end]

        self.assertIn("gShortenLock", body)
        self.assertIn("IOSimpleLockLockDisableInterrupt(gShortenLock)", body)
        self.assertIn("IOSimpleLockUnlockEnableInterrupt(gShortenLock,old)", body)
        self.assertIn(
            "GaokunDpuRefresh::restoreOnTouchLoss(mdss,dpu,dsi0,dsi1,gPanelTiming,rep,\n"
            "                                                        timingGate,nullptr,gAdoptPanel?&ops:nullptr);",
            body,
        )
        self.assertIn("rep.activeLine,unsigned(rep.lengthenFallback),unsigned(usedWarm)", body)

        # Preserve MC0/SH0 bandwidth raise BEFORE 60->120 and lower strictly AFTER applied==60.
        self.assertLess(
            body.index("gaokun_rsc_notify_panel_hz(120u)"),
            body.index("GaokunDpuRefresh::switchTo120Hz("),
        )
        self.assertLess(
            body.index("GaokunDpuRefresh::restoreOnTouchLoss("),
            body.index("if(applied==60)(void)gaokun_rsc_notify_panel_hz(60u);"),
        )

        # Warm upshift wiring + fail-closed invalidation on errors and touch loss.
        self.assertIn("gRuntimeRate.canWarmUpshift(", body)
        self.assertIn("ops.warm = usedWarm;", body)
        self.assertIn("usedWarm ? nullptr : measure", body)
        self.assertIn("gRuntimeRate.noteUpshift(gAdoptPanel, usedWarm, applied, code,", body)
        self.assertIn("if(loss || !restored || applied!=60 || code!=0) gRuntimeRate.invalidateWarm();", body)
        self.assertIn('PE_parse_boot_argn("gk-warm-rate",&warmRateOpt,sizeof(warmRateOpt));', src)
        self.assertIn("gRuntimeRate.setWarmAllowed(warmRateOpt!=0u);", src)
        self.assertIn("DRATE hz=%u state=%u epoch=%u rc=%u warm=%u/%u/%u", src)
        lost_start = src.index("bool gaokun_refresh_lost_touch()")
        lost_body = src[lost_start:lost_start + 400]
        self.assertIn("gRuntimeRate.invalidateWarm();", lost_body)

    def test_touch_skips_exit_idle_only_on_warm_upshift_and_arms_recovery(self):
        src = TOUCH_CPP.read_text(encoding="utf-8")
        start = src.index("auto tryRateHandoff=[&]() -> HandoffResult {")
        end = src.index("// Invariant: SPI is open", start)
        body = src[start:end]

        self.assertIn("const bool warmReady=liveRate && gRuntimeRate.canWarmUpshift(", body)
        self.assertIn("const bool warmUpshift=warmReady && gRuntimeRate.hz()==60u;", body)
        self.assertIn("if(hxIdle.cascadeIdle() && !hxIdle.transportLocked && !warmReady)", body)
        self.assertIn("((next.read && next.rc==0) || (!next.read && warmUpshift));", body)
        self.assertIn("recovery.arm(armed120);", body)
        self.assertIn("gRuntimeRate.invalidateWarm();", body)
        # Back-to-back rate switches during waitIcIdle loop directly without re-entering observeFrame().
        self.assertIn("if(hr==HandoffResult::None || !hxIdle.cascadeIdle()) break;", src)
        # Fail-closed invalidation on FallBack, ScanRecovery reprobe, kSpiResync, and closeSpi.
        self.assertGreaterEqual(src.count("gRuntimeRate.invalidateWarm();"), 5)

    def test_header_has_symmetric_lengthen_after_latch_and_warm_verify(self):
        hdr = REFRESH_H.read_text(encoding="utf-8")
        self.assertIn("inline bool lengthenAfterLatch(", hdr)
        self.assertIn("inline void finishOrderedRestore(", hdr)
        self.assertIn("out.lengthenFallback = true;", hdr)
        self.assertIn("!(rb1.flush & kCtlFlushIntfBit) &&", hdr)
        self.assertIn("!(after.flush & kCtlFlushIntfBit) &&", hdr)
        self.assertIn("progressed(verifyStart, after);", hdr)
        self.assertIn("constexpr uint32_t kWarmVerifyUs            = 25000U;", hdr)
        self.assertIn("bool warm = false;", hdr)
        self.assertIn("(!postScan && !ops->warm)", hdr)
        self.assertIn("dpu.delayUs((ops && ops->warm) ? kWarmVerifyUs : kColdVerifyUs);", hdr)
        # Ordered restore writes INTF first and delays DSI_TOTAL lengthening until Frame K+1 active lines.
        self.assertIn("writeIntfRestoreAndFlush(dpu, r, out);", hdr)
        self.assertIn("finishOrderedRestore(dpu, dsi0, dsi1, scan, r, *ops, out, gate, gateCtx);", hdr)

    def test_device_package_whitelists_warm_rate_rollback_switch(self):
        import os
        import sys
        env = dict(os.environ)
        if not (ROOT / ".build/26C62/layout.json").is_file():
            env.setdefault("GK3_OS", "26C5035r")
        sp.run(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import device_package as dp\n"
                "from pathlib import Path\n"
                "assert dp.WARM_RATE == 'gk-warm-rate'\n"
                "daily = (Path('board/gaokun3/configs/rework-daily.args')).read_text().strip()\n"
                "assert 'gk-warm-rate' not in daily\n"
                "for v in ('0', '1'):\n"
                "    assert dp.effective(f'gk-warm-rate={v}').get('gk-warm-rate') == v\n"
                "for bad in ('gk-warm-rate=2', 'gk-warm-rate=-1', 'gk-warm-rate=abc'):\n"
                "    try:\n"
                "        dp.effective(bad)\n"
                "    except ValueError:\n"
                "        pass\n"
                "    else:\n"
                "        raise AssertionError(f'expected rejection for {bad}')\n"
                "import tempfile\n"
                "with tempfile.TemporaryDirectory() as td:\n"
                "    old_img = Path(td) / 'old.bin'\n"
                "    old_img.write_bytes(b'old kernel without warm rate markers')\n"
                "    for val in ('0', '1'):\n"
                "        try:\n"
                "            dp.validate_gpu_options(dp.effective(f'gk-warm-rate={val}'), old_img)\n"
                "        except ValueError as exc:\n"
                "            assert 'warm 60->120 Hz' in str(exc)\n"
                "        else:\n"
                "            raise AssertionError('old kernel must be rejected when gk-warm-rate is set')\n"
                "    new_img = Path(td) / 'new.bin'\n"
                "    new_img.write_bytes(b'prefix gk-warm-rate\\0 mid warm=%u suffix')\n"
                "    dp.validate_gpu_options(dp.effective('gk-warm-rate=0'), new_img)\n"
                "    dp.validate_gpu_options(dp.effective('gk-warm-rate=1'), new_img)\n",
            ],
            cwd=ROOT,
            env=env,
            check=True,
        )


if __name__ == "__main__":
    unittest.main()
