# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integration and host-sanitizer checks for ordered 120 -> 60 Hz DPU refresh downshift."""
from pathlib import Path
import subprocess as sp
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
REFRESH_H = ROOT / "board/gaokun3/display/GaokunDpuRefresh.h"
SESSION_CPP = ROOT / "board/gaokun3/native/GaokunSession.cpp"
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
        self.assertIn("rep.activeLine,unsigned(rep.lengthenFallback)", body)

        # Preserve MC0/SH0 bandwidth raise BEFORE 60->120 and lower strictly AFTER applied==60.
        self.assertLess(
            body.index("gaokun_rsc_notify_panel_hz(120u)"),
            body.index("GaokunDpuRefresh::switchTo120Hz("),
        )
        self.assertLess(
            body.index("GaokunDpuRefresh::restoreOnTouchLoss("),
            body.index("if(applied==60)(void)gaokun_rsc_notify_panel_hz(60u);"),
        )

    def test_header_has_symmetric_lengthen_after_latch_and_fallback(self):
        hdr = REFRESH_H.read_text(encoding="utf-8")
        self.assertIn("inline bool lengthenAfterLatch(", hdr)
        self.assertIn("inline void finishOrderedRestore(", hdr)
        self.assertIn("out.lengthenFallback = true;", hdr)
        self.assertIn("!(rb1.flush & kCtlFlushIntfBit) &&", hdr)
        # Ordered restore writes INTF first and delays DSI_TOTAL lengthening until Frame K+1 active lines.
        self.assertIn("writeIntfRestoreAndFlush(dpu, r, out);", hdr)
        self.assertIn("finishOrderedRestore(dpu, dsi0, dsi1, scan, r, *ops, out, gate, gateCtx);", hdr)


if __name__ == "__main__":
    unittest.main()
