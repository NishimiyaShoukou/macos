#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for arm64-inner-shareable-normal-memory.patch."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/arm64-inner-shareable-normal-memory.patch"
DEVICE = ROOT / "tools/_lib/device.py"
DAILY_ARGS = ROOT / "board/gaokun3/configs/rework-daily.args"
PROFILE_DEF = ROOT / "board/gaokun3/native/GaokunProfile.def"


def _find_xnu_work():
    env_dir = os.environ.get("GK3_XNU_WORK")
    candidates = []
    if env_dir:
        candidates.append(Path(env_dir))
    candidates.extend([
        ROOT / ".build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/.cache/xnu-work",
        ROOT.parents[1] / "gaokun3-macos/.build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/.cache/xnu-work",
    ])
    for cand in candidates:
        if (cand / "osfmk/arm64/proc_reg.h").is_file():
            return cand
    return None


class TestInnerShareableNormalMemory(unittest.TestCase):
    def test_patch_content_and_invariants(self):
        self.assertTrue(PATCH.is_file())
        text = PATCH.read_text()
        self.assertIn("diff --git ", text)
        diff_body = text.split("diff --git ", 1)[1]
        self.assertIn("osfmk/arm64/proc_reg.h", diff_body)
        self.assertIn("TCR_SH0_INNER", diff_body)
        self.assertIn("TCR_SH1_INNER", diff_body)
        self.assertIn("#define SH_OUTER_MEMORY 0x3", diff_body)
        # Must never alter SH_DEVICE / SH_NONE or MAIR cache encodings.
        self.assertNotIn("-#define SH_DEVICE", diff_body)
        self.assertNotIn("-#define SH_NONE", diff_body)
        self.assertNotIn("MAIR_WRITECOMB", diff_body)
        self.assertNotIn("MAIR_DISABLE", diff_body)
        # No sleep/standby scope (#913).
        self.assertNotIn("PREPARE_SLUMBER", text)

    def test_patch_wired_in_both_assertion_modes_and_zero_args_delta(self):
        dev_text = DEVICE.read_text()
        self.assertIn('"arm64-inner-shareable-normal-memory.patch"', dev_text)

        env = dict(os.environ)
        if not (ROOT / ".build/26C62/layout.json").is_file():
            env.setdefault("GK3_OS", "26C5035r")
        subprocess.run(
            [
                sys.executable,
                "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import device\n"
                "for assertions in (False, True):\n"
                "    patches = device.xnu_base_patches(assertions=assertions)\n"
                "    assert 'arm64-inner-shareable-normal-memory.patch' in patches\n",
            ],
            env=env,
            check=True,
        )

        # Verify 0 B daily boot-args / profile opt-in delta.
        self.assertNotIn("inner-shareable", DAILY_ARGS.read_text())
        self.assertNotIn("inner-shareable", PROFILE_DEF.read_text())

    def test_patch_applies_zero_fuzz_and_evaluates_arm64_tcr_and_pte_macros(self):
        xnu_work = _find_xnu_work()
        if xnu_work is None:
            self.skipTest("xnu-work checkout not staged")

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            rel = Path("osfmk/arm64/proc_reg.h")
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text((xnu_work / rel).read_text())

            # Verify zero-fuzz apply (or reverse-check if already applied in xnu-work).
            rev = subprocess.run(
                ["git", "apply", "--reverse", "--unidiff-zero", "--check", str(PATCH)],
                cwd=work,
                capture_output=True,
                text=True,
            )
            if rev.returncode != 0:
                subprocess.run(
                    ["git", "apply", "--unidiff-zero", "--check", str(PATCH)],
                    cwd=work,
                    check=True,
                    capture_output=True,
                    text=True,
                )
                subprocess.run(
                    ["git", "apply", "--unidiff-zero", str(PATCH)],
                    cwd=work,
                    check=True,
                )

            # Evaluate the patched proc_reg.h macros under gaokun3's exact BCM2837 config.
            probe = work / "probe.c"
            probe.write_text(
                "#include <stdint.h>\n"
                "#define KERNEL_PRIVATE 1\n"
                "#define XNU_KERNEL_PRIVATE 1\n"
                "#define ARM64_BOARD_CONFIG_BCM2837 1\n"
                "#define CONFIG_SPTM 0\n"
                "#define CONFIG_KERNEL_TBI 0\n"
                '#include "arm64/proc_reg.h"\n'
                "_Static_assert(SH_NONE == 0x0, \"SH_NONE must stay 0\");\n"
                "_Static_assert(SH_DEVICE == 0x2, \"SH_DEVICE must stay 0x2\");\n"
                "_Static_assert(SH_OUTER_MEMORY == 0x3, \"SH_OUTER_MEMORY must map to Inner Shareable (0x3)\");\n"
                "_Static_assert(SH_INNER_MEMORY == 0x3, \"SH_INNER_MEMORY must remain 0x3\");\n"
                "_Static_assert(SH_OUTER_MEMORY == SH_INNER_MEMORY, \"Normal memory must use Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_BASE >> TCR_SH0_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_BASE SH0 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_BASE >> TCR_SH1_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_BASE SH1 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_BOOT >> TCR_SH0_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_BOOT SH0 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_BOOT >> TCR_SH1_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_BOOT SH1 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_16KB >> TCR_SH0_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_16KB SH0 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_16KB >> TCR_SH1_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_16KB SH1 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_4KB >> TCR_SH0_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_4KB SH0 must be Inner Shareable\");\n"
                "_Static_assert(((TCR_EL1_4KB >> TCR_SH1_SHIFT) & 3ULL) == 3ULL, \"TCR_EL1_4KB SH1 must be Inner Shareable\");\n"
                "_Static_assert(ARM_PTE_SH(SH_OUTER_MEMORY) == ARM_PTE_SH(SH_INNER_MEMORY), \"PTE SH must be Inner Shareable\");\n"
                "_Static_assert(ARM_TTE_BLOCK_SH(SH_OUTER_MEMORY) == ARM_TTE_BLOCK_SH(SH_INNER_MEMORY), \"Block TTE SH must be Inner Shareable\");\n"
                "_Static_assert(MAIR_WRITECOMB == 0x44, \"MAIR_WRITECOMB must stay Normal NC (0x44, architecturally Outer Shareable)\");\n"
                "_Static_assert(MAIR_DISABLE == 0x00, \"MAIR_DISABLE must stay Device-nGnRnE (0x00, architecturally Outer Shareable)\");\n"
                "int main(void) { return 0; }\n"
            )
            subprocess.run(
                [
                    "clang",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    str(work / "osfmk"),
                    "-I",
                    str(xnu_work / "osfmk"),
                    "-I",
                    str(xnu_work / "pexpert"),
                    "-fsyntax-only",
                    str(probe),
                ],
                check=True,
                capture_output=True,
                text=True,
            )


if __name__ == "__main__":
    unittest.main()
