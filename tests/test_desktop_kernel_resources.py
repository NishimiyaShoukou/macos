# SPDX-License-Identifier: BSD-2-Clause-Patent
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device  # noqa: E402
import rebuild  # noqa: E402

PATCH = ROOT / "board/gaokun3/patches/xnu/arm64-desktop-kernel-resources.patch"
DEV_NO_ASSERT = ROOT / "board/gaokun3/patches/xnu/dev-no-assertions.patch"
DAILY_ARGS = ROOT / "board/gaokun3/configs/rework-daily.args"
PROFILE_DEF = ROOT / "board/gaokun3/native/GaokunProfile.def"
XNU_WORK = (
    ROOT
    / ".build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/.cache/xnu-work"
)


def _reconstruct_stock_master_bcm(text: str) -> str:
    """Reconstruct unpatched MASTER.arm64.bcm2837 idempotently even if xnu-work is post-build."""
    text = text.replace(
        "#  KERNEL_DEV =     [ KERNEL_BASE development config_xnupost "
        "config_proc_resource_limits config_ext_paniclog ]",
        "#  KERNEL_DEV =     [ KERNEL_BASE development mach_assert config_xnupost "
        "proc_ref_debug config_proc_resource_limits config_ext_paniclog ]",
        1,
    )
    text = text.replace(
        "#  KERNEL_BASE =    [ arm64 medium msgb_large config_embedded "
        "config_code_signature_reconstitution config_requires_u32_munging "
        "config_darkboot ARM_EXTRAS_BASE ]",
        "#  KERNEL_BASE =    [ arm64 xsmall msgb_small config_embedded "
        "config_code_signature_reconstitution config_requires_u32_munging "
        "config_darkboot ARM_EXTRAS_BASE ]",
        1,
    )
    text = text.replace(
        "#  SCHED_BASE =     [ config_sched_timeshare_core config_sched_deferred_ast "
        "config_clutch config_sched_sfi config_taskwatch config_preadopt_tg "
        "config_sched_auto_join ]",
        "#  SCHED_BASE =     [ config_sched_timeshare_core config_sched_deferred_ast "
        "config_clutch config_sched_sfi config_taskwatch config_preadopt_tg ]",
        1,
    )
    return text


def _run_doconf(cfg_dir: pathlib.Path, config_name: str) -> str:
    out_dir = cfg_dir / f"out_{config_name}"
    out_dir.mkdir(exist_ok=True)
    out_path = out_dir / f"config.{config_name}_ARM64"
    if out_path.exists():
        out_path.unlink()
    doconf = XNU_WORK / "SETUP/config/doconf"
    env = dict(os.environ)
    env["OBJROOT"] = str(out_dir)
    env["SRCROOT"] = str(XNU_WORK)
    env["SOURCE"] = str(XNU_WORK)
    subprocess.run(
        [
            str(doconf),
            "-cpu",
            "arm64",
            "-soc",
            "bcm2837",
            "-platform",
            "iPhoneOS",
            "-m",
            str(cfg_dir),
            "-d",
            str(out_dir),
            config_name,
        ],
        env=env,
        check=True,
        capture_output=True,
        text=True,
    )
    return out_path.read_text()


class TestDesktopKernelResources(unittest.TestCase):
    def test_patch_content_and_safety_invariants(self):
        text = PATCH.read_text()
        self.assertIn("--- a/config/MASTER.arm64.bcm2837", text)
        self.assertIn("+++ b/config/MASTER.arm64.bcm2837", text)
        diff_body = text.split("--- a/", 1)[1]
        self.assertIn(
            "-#  KERNEL_BASE =    [ arm64 xsmall msgb_small config_embedded",
            diff_body,
        )
        self.assertIn(
            "+#  KERNEL_BASE =    [ arm64 medium msgb_large config_embedded",
            diff_body,
        )
        self.assertIn(
            "+#  SCHED_BASE =     [ config_sched_timeshare_core config_sched_deferred_ast "
            "config_clutch config_sched_sfi config_taskwatch config_preadopt_tg config_sched_auto_join ]",
            diff_body,
        )
        # Preserve embedded/PPL/non-Apple flags and exclude sleep/ABI-altering options.
        self.assertIn("config_embedded", diff_body)
        self.assertIn("config_pmap_ppl nos_arm_asm nos_arm_pmap", diff_body)
        for forbidden in (
            "config_delay_idle_sleep",
            "config_proc_udata_storage",
            "config_user_notification",
            "config_voucher_deprecated",
            "PREPARE_SLUMBER",
        ):
            self.assertNotIn(forbidden, diff_body)
        # Hunk 1 must stop before KERNEL_DEV so assertions=False and assertions=True both apply cleanly.
        self.assertNotIn("KERNEL_DEV", diff_body)

    def test_wired_in_both_assertion_modes_and_zero_args_delta(self):
        p_no_assert = device.xnu_base_patches(assertions=False)
        p_assert = device.xnu_base_patches(assertions=True)
        self.assertIn("arm64-desktop-kernel-resources.patch", p_no_assert)
        self.assertIn("arm64-desktop-kernel-resources.patch", p_assert)
        self.assertGreater(
            p_no_assert.index("arm64-desktop-kernel-resources.patch"),
            p_no_assert.index("dev-no-assertions.patch"),
        )
        # Zero daily boot-args or profile changes required.
        self.assertTrue(DAILY_ARGS.exists())
        self.assertTrue(PROFILE_DEF.exists())
        self.assertNotIn("maxvnodes", DAILY_ARGS.read_text())

    def test_zero_fuzz_apply_both_modes_and_doconf_exact_diff(self):
        self.assertTrue(
            (XNU_WORK / "config/MASTER").is_file(),
            f"missing XNU config/MASTER at {XNU_WORK}",
        )
        self.assertTrue(
            (XNU_WORK / "SETUP/config/doconf").is_file(),
            f"missing XNU doconf at {XNU_WORK}",
        )
        stock_master_bcm = _reconstruct_stock_master_bcm(
            (XNU_WORK / "config/MASTER.arm64.bcm2837").read_text()
        )
        self.assertIn("mach_assert", stock_master_bcm)
        self.assertIn("xsmall msgb_small", stock_master_bcm)
        self.assertNotIn("config_sched_auto_join", stock_master_bcm)

        for assertions in (False, True):
            with tempfile.TemporaryDirectory() as td:
                tdp = pathlib.Path(td)
                cfg = tdp / "config"
                cfg.mkdir()
                shutil.copy2(XNU_WORK / "config/MASTER", cfg / "MASTER")
                (cfg / "MASTER.arm64.bcm2837").write_text(stock_master_bcm)

                if not assertions:
                    # Apply only the MASTER.arm64.bcm2837 hunk of dev-no-assertions.patch.
                    dev_master_hunk = DEV_NO_ASSERT.read_text().split(
                        "--- a/iokit/", 1
                    )[0]
                    subprocess.run(
                        ["git", "apply", "--unidiff-zero", "--unsafe-paths", "-"],
                        input=dev_master_hunk,
                        cwd=tdp,
                        text=True,
                        check=True,
                    )

                before_dev = _run_doconf(cfg, "DEVELOPMENT")
                before_rel = _run_doconf(cfg, "RELEASE")

                # Apply our patch strictly with --unidiff-zero (zero fuzz).
                subprocess.run(
                    [
                        "git",
                        "apply",
                        "--unidiff-zero",
                        "--unsafe-paths",
                        str(PATCH),
                    ],
                    cwd=tdp,
                    check=True,
                )

                after_dev = _run_doconf(cfg, "DEVELOPMENT")
                after_rel = _run_doconf(cfg, "RELEASE")

                # Verify exact before -> after resource upgrades in generated DEVELOPMENT config.
                self.assertIn("CONFIG_VNODES=1024", before_dev)
                self.assertIn("CONFIG_VNODES=263168", after_dev)
                self.assertNotIn("CONFIG_VNODES=1024", after_dev)

                expected_medium_options = (
                    "CONFIG_KN_HASHSIZE=64",
                    "CONFIG_VNODES=263168",
                    "CONFIG_NC_HASH=4096",
                    "CONFIG_VFS_NAMES=4096",
                    "CONFIG_MAX_CLUSTERS=8",
                    "CONFIG_MIN_NBUF=256",
                    "CONFIG_MIN_NIOBUF=128",
                    'CONFIG_NMBCLUSTERS="((1024 * 512) / MCLBYTES)"',
                    "CONFIG_TCBHASHSIZE=4096",
                    "CONFIG_AIO_MAX=90",
                    "CONFIG_AIO_PROCESS_MAX=16",
                    "CONFIG_AIO_THREAD_COUNT=4",
                    "CONFIG_MAXVIFS=32",
                    "CONFIG_MFCTBLSIZ=256",
                    "CONFIG_MSG_BSIZE_REL=131072",
                    "CONFIG_MSG_BSIZE_DEV=131072",
                    "CONFIG_IPC_TABLE_ENTRIES_SIZE_MAX=7340032",
                    "CONFIG_IPC_TABLE_REQUEST_SIZE_MAX=2097152",
                    "CONFIG_IPC_KERNEL_MAP_SIZE=64",
                    "CONFIG_THREAD_MAX=2560",
                    "CONFIG_TASK_MAX=1024",
                    "CONFIG_SCHED_AUTO_JOIN",
                )
                for opt in expected_medium_options:
                    self.assertIn(opt, after_dev, f"missing {opt} in DEVELOPMENT (assertions={assertions})")
                    self.assertIn(opt, after_rel, f"missing {opt} in RELEASE (assertions={assertions})")

                self.assertRegex(before_dev, r"pseudo-device\s+pty\s+16\b")
                self.assertRegex(after_dev, r"pseudo-device\s+pty\s+128\b")
                self.assertRegex(after_rel, r"pseudo-device\s+pty\s+128\b")
                self.assertIn("CONFIG_MSG_BSIZE_REL=16384", before_rel)
                self.assertIn("CONFIG_MSG_BSIZE_REL=131072", after_rel)

                # Confirm excluded options stay absent.
                for absent in (
                    "CONFIG_DELAY_IDLE_SLEEP",
                    "CONFIG_PROC_UDATA_STORAGE",
                    "CONFIG_USER_NOTIFICATION",
                    "CONFIG_VOUCHER_DEPRECATED",
                ):
                    self.assertNotIn(absent, after_dev)
                    self.assertNotIn(absent, after_rel)

                # Verify assertion mode fidelity was untouched.
                if assertions:
                    self.assertIn("MACH_ASSERT", after_dev)
                else:
                    self.assertNotIn("MACH_ASSERT", after_dev)

    def test_vnodes_dynamic_scaling_8gb_and_16gb_skus(self):
        # Verify unix_startup.c keeps dynamic sane_size scaling capped at CONFIG_VNODES=263168.
        startup = (XNU_WORK / "bsd/dev/unix_startup.c").read_text()
        self.assertIn("desiredvnodes  = (int)(sane_size / 65536) + 1024;", startup)
        self.assertIn("if (desiredvnodes > CONFIG_VNODES)", startup)

        def desired_vnodes(ram_gb: int, cap: int = 263168) -> int:
            return min((ram_gb * 1024 * 1024 * 1024) // 65536 + 1024, cap)

        self.assertEqual(desired_vnodes(8), 132096)
        self.assertEqual(desired_vnodes(16), 263168)
        self.assertEqual(desired_vnodes(32), 263168)

    def test_rebuild_desktop_resource_sync_and_verify(self):
        def populate(xnu_build: pathlib.Path, *, desktop: bool, with_stamp: bool = True):
            ios_obj = xnu_build / "ios-obj/DEVELOPMENT_ARM64_BCM2837"
            host_obj = xnu_build / "obj/DEVELOPMENT_ARM64_BCM2837"
            flags = (
                "clang -O2 -DCONFIG_VNODES=263168 -DCONFIG_TASK_MAX=1024 "
                "-DCONFIG_THREAD_MAX=2560 -DCONFIG_TCBHASHSIZE=4096 "
                "-DCONFIG_SCHED_AUTO_JOIN -mkernel\n"
                if desktop
                else "clang -O2 -DCONFIG_VNODES=1024 -DCONFIG_TASK_MAX=512 "
                "-DCONFIG_THREAD_MAX=1536 -DCONFIG_TCBHASHSIZE=128 -mkernel\n"
            )
            for rel in (rebuild.XNU_BSD_CFLAGS, rebuild.XNU_OSFMK_CFLAGS):
                p = ios_obj / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(flags)
            pty = ios_obj / rebuild.XNU_PTY_HEADER
            pty.parent.mkdir(parents=True, exist_ok=True)
            pty.write_text(f"#define NPTY {128 if desktop else 16}\n")
            host_obj.mkdir(parents=True, exist_ok=True)
            (host_obj / "dummy.o").write_bytes(b"host")
            (xnu_build / "ios-obj/.mach_kernel.timestamp").write_bytes(b"")
            (xnu_build / "ios-obj/.symbolset.timestamp").write_bytes(b"")
            if with_stamp:
                (ios_obj / rebuild.XNU_DESKTOP_RESOURCES_STAMP).write_text(
                    "1\n" if desktop else "0\n"
                )
            return ios_obj, host_obj

        with tempfile.TemporaryDirectory() as tmp:
            xnu_build = pathlib.Path(tmp) / "build/xnu"

            # Legacy xsmall cache without stamp -> purged when enabling desktop resources.
            ios_obj, host_obj = populate(xnu_build, desktop=False, with_stamp=False)
            self.assertIsNone(rebuild.detected_xnu_desktop_resource_mode(ios_obj))
            self.assertTrue(
                rebuild.sync_xnu_desktop_resource_mode(xnu_build, desktop_resources=True)
            )
            self.assertFalse(ios_obj.exists())
            self.assertFalse(host_obj.exists())
            self.assertFalse((xnu_build / "ios-obj/.mach_kernel.timestamp").exists())

            # Matching desktop cache -> preserved for fast incremental builds.
            ios_obj, _ = populate(xnu_build, desktop=True, with_stamp=True)
            self.assertEqual(rebuild.detected_xnu_desktop_resource_mode(ios_obj), "1")
            self.assertFalse(
                rebuild.sync_xnu_desktop_resource_mode(xnu_build, desktop_resources=True)
            )
            meta = rebuild.verify_xnu_desktop_resource_artifacts(
                ios_obj, desktop_resources=True
            )
            self.assertTrue(meta["xnu_desktop_resources"])
            self.assertEqual(meta["xnu_desktop_resource_flags"]["vnodes_cap"], 263168)
            self.assertEqual(meta["xnu_desktop_resource_flags"]["npty"], 128)
            self.assertTrue(meta["xnu_desktop_resource_flags"]["sched_auto_join"])

            # Switching desktop (1) -> legacy xsmall (0) purges stale cache cleanly.
            self.assertTrue(
                rebuild.sync_xnu_desktop_resource_mode(xnu_build, desktop_resources=False)
            )
            self.assertFalse(ios_obj.exists())

            # Mixed cache (bsd desktop + osfmk xsmall) is rejected and purged.
            ios_obj, _ = populate(xnu_build, desktop=True, with_stamp=True)
            (ios_obj / rebuild.XNU_OSFMK_CFLAGS).write_text(
                "clang -DCONFIG_VNODES=1024 -DCONFIG_TASK_MAX=512 "
                "-DCONFIG_THREAD_MAX=1536 -DCONFIG_TCBHASHSIZE=128\n"
            )
            self.assertIsNone(rebuild.detected_xnu_desktop_resource_mode(ios_obj))
            with self.assertRaises(Exception):
                rebuild.verify_xnu_desktop_resource_artifacts(
                    ios_obj, desktop_resources=True
                )
            self.assertTrue(
                rebuild.sync_xnu_desktop_resource_mode(xnu_build, desktop_resources=True)
            )
            self.assertFalse(ios_obj.exists())

            # Series helper check.
            s = pathlib.Path(tmp) / "series"
            s.write_text("user-va47.patch\nedge-scheduler.patch\n")
            self.assertFalse(rebuild.desktop_resources_enabled_for_series(s))
            s.write_text("user-va47.patch\narm64-desktop-kernel-resources.patch\n")
            self.assertTrue(rebuild.desktop_resources_enabled_for_series(s))


if __name__ == "__main__":
    unittest.main()
