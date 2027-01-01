# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline verification for Mesa ir3_sched blur register-spill reduction on A690."""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import nm_air_a690 as air  # noqa: E402
import nm_kernel as nmk  # noqa: E402
import rotate565_tiled as r565t  # noqa: E402

PATCH_SCHED = ROOT / "patches/mesa-ir3-sched-blur-spill.patch"
PATCH_SPILL_OOM = ROOT / "patches/mesa-ir3-spill-oom.patch"
MESA_SRC = ROOT / ".build/.cache/mesa-work"
MESA_HOST_BLD = ROOT / ".build/build/mesa-tu"
MESA_ARM64E_BLD = ROOT / ".build/build/mesa-tu-macos27"

QUARTZCORE_MTLB = Path("/System/Library/Frameworks/QuartzCore.framework/Versions/A/Resources/default.metallib")
SKYLIGHT_MTLB = Path("/System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/SkyLightShaders.air64.metallib")
RENDERBOX_MTLB = Path("/System/Library/PrivateFrameworks/RenderBox.framework/Versions/A/Resources/default.metallib")
COREIMAGE_MTLB = Path("/System/Library/Frameworks/CoreImage.framework/Versions/A/Resources/default.metallib")
MPSIMAGE_MTLB = Path("/System/Library/Frameworks/MetalPerformanceShaders.framework/Versions/A/Frameworks/MPSImage.framework/Versions/A/Resources/default.metallib")

BLUR_KERNELS_ZERO_SPILL = (
    "downsample_8_compute",
    "downsample_8_compute_final",
    "downsample_blur_4_compute",
    "narrow_blur_27_compute",
    "narrow_blur_27_compute_final",
    "narrow_blur_23_compute",
    "variable_blur_downsample_compute",
    "variable_blur_downsample_compute_agx2",
)
# Borderline barrier-capped compute blur whose pre-merge ir3_calc_pressure (67) exceeds
# limit_pressure.full (64) and triggers Pass 2 while staying zero-spill and smaller.
PASS2_BORDERLINE_COMPUTE_BLURS = ("narrow_blur_23_compute_final",)
PASS2_EXPECTED_QUARTZCORE_CHANGED = frozenset(BLUR_KERNELS_ZERO_SPILL) | frozenset(PASS2_BORDERLINE_COMPUTE_BLURS)

PROBE_CPP = r'''
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"
#include <CommonCrypto/CommonDigest.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

struct DisasmStats {
    int spills = 0;
    int sy = 0;
    int ss = 0;
};

static std::string sha256_hex(const uint8_t *data, size_t len) {
    unsigned char digest[CC_SHA256_DIGEST_LENGTH]{};
    CC_SHA256(data, static_cast<CC_LONG>(len), digest);
    static const char kHex[] = "0123456789abcdef";
    std::string out(CC_SHA256_DIGEST_LENGTH * 2, '0');
    for (size_t i = 0; i < CC_SHA256_DIGEST_LENGTH; ++i) {
        out[i * 2] = kHex[(digest[i] >> 4) & 0xFu];
        out[i * 2 + 1] = kHex[digest[i] & 0xFu];
    }
    return out;
}

static DisasmStats parse_disasm(const char *disasm) {
    DisasmStats st{};
    if (!disasm) return st;
    for (const char *p = disasm; *p; ) {
        const char *nl = std::strchr(p, '\n');
        std::string line = nl ? std::string(p, nl - p) : std::string(p);
        if (line.find("stp.") != std::string::npos || line.find("ldp.") != std::string::npos) {
            ++st.spills;
        }
        if (line.find("(sy)") != std::string::npos) ++st.sy;
        if (line.find("(ss)") != std::string::npos) ++st.ss;
        if (!nl) break;
        p = nl + 1;
    }
    return st;
}

int main(int argc, char **argv) {
    if (argc < 2) return 1;
    const char *filter = (argc >= 3 && argv[2][0]) ? argv[2] : nullptr;
    int max_entries = (argc >= 4) ? std::atoi(argv[3]) : 5000;
    uint32_t fc_mode = (argc >= 5) ? static_cast<uint32_t>(std::strtoul(argv[4], nullptr, 0)) : 0u;
    std::ifstream ifs(argv[1], std::ios::binary | std::ios::ate);
    if (!ifs) return 2;
    std::vector<uint8_t> buf(ifs.tellg());
    ifs.seekg(0);
    ifs.read(reinterpret_cast<char *>(buf.data()), buf.size());

    nm::air::MtlbArchive arch;
    std::string err;
    if (!nm::air::parse_mtlb(buf.data(), buf.size(), false, arch, err)) return 3;

    NmAirCompiler *comp = nullptr;
    if (nm_air_compiler_create(0x06090000u, &comp) != NM_AIR_OK || !comp) return 4;

    NmAirFuncConstValue fcs[64]{};
    for (uint32_t k = 0; k < 64; ++k) {
        fcs[k].index = k;
        fcs[k].type = NM_AIR_FC_UINT32;
        fcs[k].size = 16;
        uint32_t v = (fc_mode == 0u) ? 0u : 1u;
        std::memcpy(fcs[k].data, &v, sizeof(v));
    }

    int tried = 0, ok = 0, spill_shaders = 0, total_spills = 0;
    long long total_dw = 0;
    bool first_detail = true;
    std::printf("{\"details\":{");
    for (const auto &fn : arch.functions) {
        if (fn.type > 2) continue;
        if (filter && fn.name.find(filter) == std::string::npos) continue;
        if (tried >= max_entries) break;
        ++tried;
        NmAirCompileRequest req{};
        req.metallib_bytes = buf.data();
        req.metallib_size = buf.size();
        req.function_name = fn.name.c_str();
        req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_BINDLESS |
                    NM_AIR_FLAG_SINGLE_SAMPLE | NM_AIR_FLAG_TIER2_ARGBUF |
                    NM_AIR_FLAG_CAPTURE_DISASM |
                    (fn.type == NM_AIR_STAGE_FRAGMENT ? NM_AIR_FLAG_FS_DESC_SET_1 : 0u);
        if (fc_mode != 0u) {
            req.func_constants = fcs;
            req.func_constant_count = 64u;
        }
        NmAirCompiledShader sh{};
        NmAirStatus st = nm_air_compile(comp, &req, &sh);
        if (st == NM_AIR_ERR_MISSING_REQUIRED_FC) {
            nm_air_shader_free(&sh);
            std::memset(&sh, 0, sizeof(sh));
            req.func_constants = fcs;
            req.func_constant_count = 64u;
            st = nm_air_compile(comp, &req, &sh);
        }
        if (st == NM_AIR_OK) {
            ++ok;
            const DisasmStats ds = parse_disasm(sh.disasm_utf8);
            const std::string code_sha = sha256_hex(sh.ir3_bytes, sh.ir3_byte_count);
            if (ds.spills > 0) ++spill_shaders;
            total_spills += ds.spills;
            total_dw += static_cast<long long>(sh.reflection.sizedwords);
            if (!first_detail) std::printf(",");
            first_detail = false;
            std::printf("\"%s\":{\"t\":%u,\"dw\":%u,\"r\":%d,\"w\":%u,\"pvt\":%u,\"spills\":%d,\"sy\":%d,\"ss\":%d,\"sha\":\"%s\"}",
                        fn.name.c_str(), fn.type, sh.reflection.sizedwords,
                        sh.reflection.max_full_reg, sh.reflection.max_waves,
                        sh.reflection.pvtmem_size_bytes, ds.spills, ds.sy, ds.ss,
                        code_sha.c_str());
        }
        nm_air_shader_free(&sh);
    }
    std::printf("},\"tried\":%d,\"ok\":%d,\"spill_shaders\":%d,\"total_spills\":%d,\"total_dw\":%lld}\n",
                tried, ok, spill_shaders, total_spills, total_dw);
    nm_air_compiler_destroy(comp);
    return 0;
}
'''


class MesaIr3SchedBlurSpillTests(unittest.TestCase):
    def test_patch_scope_and_invariants(self):
        self.assertTrue(PATCH_SCHED.is_file(), "missing patches/mesa-ir3-sched-blur-spill.patch")
        text = PATCH_SCHED.read_text(encoding="utf-8")
        touched = [
            line.split(" b/", 1)[1]
            for line in text.splitlines()
            if line.startswith("diff --git a/")
        ]
        self.assertEqual(
            touched,
            [
                "src/freedreno/ir3/ir3.h",
                "src/freedreno/ir3/ir3_compiler_nir.c",
                "src/freedreno/ir3/ir3_sched.c",
            ],
        )
        for marker in (
            '#include "ir3_ra.h"',
            "#undef d",
            "#undef di",
            "bool reduce_pressure;",
            "int live, live_limit;",
            "if (ctx->reduce_pressure)",
            "ctx->live += live_effect(ctx, instr);",
            "elems *= (dst->flags & IR3_REG_HALF) ? 1u : 2u;",
            "nearest_end(struct ir3_instruction *instr, bool past_fetch)",
            "if (!ctx->reduce_pressure || ctx->live < ctx->live_limit)",
            "ir3_sched_pass(struct ir3 *ir, bool reduce_pressure, int live_limit)",
            "ir3_exceeds_reg_limits(struct ir3 *ir, struct ir3_shader_variant *v,",
            "ir3_calc_liveness(NULL, ir)",
            "ir3_calc_pressure(v, live, &max_pressure)",
            "ret = ir3_sched_pass(ir, true, limit_pressure.full / 2);",
        ):
            self.assertIn(marker, text)
        self.assertNotIn("first_outstanding_ss_index = ctx->ss_index;", text)
        self.assertNotIn("first_outstanding_sy_index = ctx->sy_index;", text)

    @unittest.skipUnless(
        (MESA_SRC / "src/freedreno/ir3/ir3_sched.c").is_file(),
        "bootstrap pinned Mesa sources via make mesa",
    )
    def test_clean_apply_unidiff_zero_and_idempotent_helper(self):
        with tempfile.TemporaryDirectory() as td:
            repo = Path(td)
            dst_dir = repo / "src/freedreno/ir3"
            dst_dir.mkdir(parents=True)
            for fn in ("ir3.h", "ir3_compiler_nir.c", "ir3_sched.c", "ir3_spill.c"):
                shutil.copy2(MESA_SRC / "src/freedreno/ir3" / fn, dst_dir / fn)
            subprocess.run(["git", "-C", str(repo), "init", "-q"], check=True)
            # Normalize temp copy to pre-patch baseline if shared mesa-work already has it applied.
            already = subprocess.run(
                ["git", "-C", str(repo), "apply", "--reverse", "--check", str(PATCH_SCHED)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if already.returncode == 0:
                subprocess.run(["git", "-C", str(repo), "apply", "--reverse", str(PATCH_SCHED)], check=True)
            # Check clean --unidiff-zero apply & idempotent ensure_mesa_ir3_patches + reverse.
            subprocess.run(
                ["git", "-C", str(repo), "apply", "--check", "--unidiff-zero", str(PATCH_SCHED)],
                check=True,
            )
            self.assertTrue(air.ensure_mesa_ir3_patches(repo))
            self.assertFalse(air.ensure_mesa_ir3_patches(repo))
            subprocess.run(
                ["git", "-C", str(repo), "apply", "--reverse", "--check", str(PATCH_SCHED)],
                check=True,
            )
            subprocess.run(
                ["git", "-C", str(repo), "apply", "--reverse", str(PATCH_SCHED)],
                check=True,
            )

            # 1. Exact v1 (2a8a830) patched tree migrates cleanly to v2 without errors.
            subprocess.run(
                ["git", "-C", str(repo), "apply", str(PATCH_SCHED)],
                check=True,
            )
            subprocess.run(
                ["git", "-C", str(repo), "apply", "--reverse", "-"],
                input=air._LEGACY_IR3_SCHED_V1_TO_V2_DIFF.encode("utf-8"),
                check=True,
            )
            for rel, expected_sha in air._LEGACY_IR3_SCHED_V1_SHA256.items():
                self.assertEqual(hashlib.sha256((repo / rel).read_bytes()).hexdigest(), expected_sha)
            self.assertTrue(air.ensure_mesa_ir3_patches(repo))
            self.assertFalse(air.ensure_mesa_ir3_patches(repo))
            subprocess.run(
                ["git", "-C", str(repo), "apply", "--reverse", "--check", str(PATCH_SCHED)],
                check=True,
            )

            # 2. Unknown local edit on top of v1 (or any dirty conflicting tree) MUST NOT be
            #    overwritten; must raise RuntimeError with recovery instructions.
            subprocess.run(
                ["git", "-C", str(repo), "apply", "--reverse", "-"],
                input=air._LEGACY_IR3_SCHED_V1_TO_V2_DIFF.encode("utf-8"),
                check=True,
            )
            sched_c = dst_dir / "ir3_sched.c"
            dirty_text = sched_c.read_text(encoding="utf-8") + "\n/* unrelated local edit */\n"
            sched_c.write_text(dirty_text, encoding="utf-8")
            with self.assertRaises(RuntimeError) as ctx:
                air.ensure_mesa_ir3_patches(repo)
            self.assertIn("make mesa", str(ctx.exception))
            self.assertIn("refusing to overwrite", str(ctx.exception))
            self.assertEqual(sched_c.read_text(encoding="utf-8"), dirty_text)

    def test_builder_wiring_revision_bump_and_zero_bootargs_delta(self):
        self.assertEqual(
            air.MESA_IR3_PATCHES,
            (
                ("patches/mesa-ir3-spill-oom.patch", "src/freedreno/ir3/ir3_spill.c"),
                ("patches/mesa-ir3-sched-blur-spill.patch", "src/freedreno/ir3/ir3_sched.c"),
            ),
        )
        plugin_py = (ROOT / "tools/_lib/build_nm_a690_plugin.py").read_text(encoding="utf-8")
        self.assertIn("air_a690.ensure_mesa_ir3_patches(", plugin_py)
        self.assertIn('BUILD / "build/mesa-tu-macos27"', plugin_py)
        self.assertIn('BUILD / "build/mesa-tu"', plugin_py)

        nm_air_py = (ROOT / "tools/_lib/nm_air_a690.py").read_text(encoding="utf-8")
        self.assertIn('"gk3-ir3-a690-cp-s2-" if direct_constants else "gk3-ir3-a690-s2-"', nm_air_py)
        self.assertIn("ensure_mesa_ir3_patches(", nm_air_py)
        self.assertTrue(PATCH_SPILL_OOM.is_file())

        nm_kernel_py = (ROOT / "tools/_lib/nm_kernel.py").read_text(encoding="utf-8")
        self.assertIn("air.ensure_mesa_ir3_patches(", nm_kernel_py)
        self.assertIn("def _stale(name: str) -> bool:", nm_kernel_py)
        rotate_tiled_py = (ROOT / "tools/_lib/rotate565_tiled.py").read_text(encoding="utf-8")
        self.assertIn("air.ensure_mesa_ir3_patches(", rotate_tiled_py)

        # Missing declared patch must fail loudly rather than silently continuing.
        with tempfile.TemporaryDirectory() as td:
            with patch.object(air, "MESA_IR3_PATCHES", (("patches/nonexistent-mesa.patch", "x"),)):
                with self.assertRaises(FileNotFoundError):
                    air.ensure_mesa_ir3_patches(Path(td))

    def test_mesa_ninja_env_sdkroot_host_only(self):
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            host_dir = root / "mesa-tu"
            host_dir.mkdir()
            (host_dir / "build.ninja").write_text("rule c\n command = clang $ARGS\n", encoding="utf-8")

            cross_dir = root / "mesa-tu-macos27"
            cross_dir.mkdir()
            (cross_dir / "build.ninja").write_text(
                "rule c\n command = clang -target arm64e-apple-macos27.0 -isysroot /sdk/27.3\n",
                encoding="utf-8",
            )

            # 1. Host mesa-tu with SDKROOT unset injects real macOS SDK path.
            host_env = air._mesa_ninja_env(host_dir, base_env={"PATH": "/usr/bin"})
            self.assertIn("SDKROOT", host_env)
            self.assertTrue(Path(host_env["SDKROOT"]).is_dir(), host_env["SDKROOT"])

            # 2. Host mesa-tu preserves caller's explicit SDKROOT without calling xcrun.
            with patch.object(air.subprocess, "check_output", side_effect=AssertionError("unexpected xcrun")):
                preserved = air._mesa_ninja_env(host_dir, base_env={"SDKROOT": "/custom/sdk"})
            self.assertEqual(preserved["SDKROOT"], "/custom/sdk")

            # 3. Cross mesa-tu-macos27 NEVER injects host SDKROOT or calls xcrun.
            with patch.object(air.subprocess, "check_output", side_effect=AssertionError("unexpected xcrun")):
                cross_env = air._mesa_ninja_env(cross_dir, base_env={"PATH": "/usr/bin"})
                cross_none = air._mesa_ninja_env(cross_dir)
            self.assertNotIn("SDKROOT", cross_env)
            self.assertIsNone(cross_none)

            # 4. Host build.ninja that already embeds -isysroot does not call xcrun.
            host_isys = root / "already_sysroot" / "mesa-tu"
            host_isys.mkdir(parents=True)
            (host_isys / "build.ninja").write_text("ARGS = -isysroot /explicit/sdk\n", encoding="utf-8")
            with patch.object(air.subprocess, "check_output", side_effect=AssertionError("unexpected xcrun")):
                isys_env = air._mesa_ninja_env(host_isys, base_env={"PATH": "/usr/bin"})
            self.assertNotIn("SDKROOT", isys_env)

            # 5. End-to-end ensure_mesa_ir3_patches passes SDKROOT ONLY to host mesa-tu.
            calls = []

            def fake_run(cmd, **kwargs):
                calls.append((cmd, kwargs.get("env")))
                return subprocess.CompletedProcess(cmd, 0)

            clean_env = {k: v for k, v in os.environ.items() if k != "SDKROOT"}
            with (
                patch.dict(os.environ, clean_env, clear=True),
                patch.object(air.subprocess, "check_output", return_value="/fake/MacOSX.sdk\n"),
                patch.object(air.subprocess, "run", side_effect=fake_run),
            ):
                air.ensure_mesa_ir3_patches(root / "empty_src", (cross_dir, host_dir))

            self.assertEqual(len(calls), 2)
            self.assertEqual(calls[0][0][1:3], ["-C", str(cross_dir)])
            self.assertIsNone(calls[0][1])
            self.assertEqual(calls[1][0][1:3], ["-C", str(host_dir)])
            self.assertEqual(calls[1][1].get("SDKROOT"), "/fake/MacOSX.sdk")

    @unittest.skipUnless(
        (MESA_SRC / "src/freedreno/ir3/ir3_sched.c").is_file()
        and (MESA_HOST_BLD / "src/freedreno/ir3/libfreedreno_ir3.a").is_file()
        and (MESA_ARM64E_BLD / "src/freedreno/ir3").is_dir()
        and QUARTZCORE_MTLB.is_file()
        and SKYLIGHT_MTLB.is_file()
        and RENDERBOX_MTLB.is_file()
        and COREIMAGE_MTLB.is_file(),
        "requires local pinned Mesa build (make mesa) and macOS system metallibs",
    )
    def test_arm64e_and_host_asan_compile_plus_quartzcore_blur_ab(self):

        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            base_tree = work / "mesa_base_tree"
            base_ir3 = base_tree / "src/freedreno/ir3"
            base_ir3.mkdir(parents=True)
            for fn in ("ir3.h", "ir3_compiler_nir.c", "ir3_sched.c"):
                shutil.copy2(MESA_SRC / "src/freedreno/ir3" / fn, base_ir3 / fn)
            subprocess.run(["git", "-C", str(base_tree), "init", "-q"], check=True)
            already = subprocess.run(
                ["git", "-C", str(base_tree), "apply", "--reverse", "--check", str(PATCH_SCHED)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if already.returncode == 0:
                subprocess.run(
                    ["git", "-C", str(base_tree), "apply", "--reverse", str(PATCH_SCHED)],
                    check=True,
                )

            patched_tree = work / "mesa_patch_tree"
            patched_ir3 = patched_tree / "src/freedreno/ir3"
            shutil.copytree(base_tree, patched_tree)
            subprocess.run(
                ["git", "-C", str(patched_tree), "apply", "--unidiff-zero", str(PATCH_SCHED)],
                check=True,
            )

            # 1. Cross-compile patched ir3_sched.c for real arm64e-apple-macos27.0 with 0 warnings.
            sdk = subprocess.check_output(
                ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
            ).strip()
            arm_incs = (
                patched_ir3,
                MESA_ARM64E_BLD / "src/freedreno/ir3",
                MESA_SRC / "src/freedreno/ir3",
                MESA_ARM64E_BLD / "src/freedreno",
                MESA_SRC / "src/freedreno",
                MESA_ARM64E_BLD / "src/freedreno/registers",
                MESA_SRC / "src/freedreno/registers",
                MESA_ARM64E_BLD / "src/freedreno/registers/adreno",
                MESA_SRC / "src/freedreno/registers/adreno",
                MESA_ARM64E_BLD / "src/freedreno/common",
                MESA_SRC / "src/freedreno/common",
                MESA_ARM64E_BLD / "include",
                MESA_SRC / "include",
                MESA_ARM64E_BLD / "src",
                MESA_SRC / "src",
                MESA_ARM64E_BLD / "src/freedreno/isa",
                MESA_SRC / "src/freedreno/isa",
                MESA_ARM64E_BLD / "src/compiler/isaspec",
                MESA_SRC / "src/compiler/isaspec",
                MESA_ARM64E_BLD / "src/compiler/nir",
                MESA_SRC / "src/compiler/nir",
                MESA_ARM64E_BLD / "src/compiler",
                MESA_SRC / "src/compiler",
                MESA_SRC / "src/util",
            )
            arm_obj = work / "ir3_sched_arm64e.o"
            arm_cmd = [
                "xcrun", "clang", "-std=c11", "-O3", "-DNDEBUG",
                "-target", "arm64e-apple-macos27.0", "-isysroot", sdk,
                "-Wall", "-Werror=implicit-function-declaration", "-Werror=missing-prototypes",
                "-Werror=return-type", "-Werror=incompatible-pointer-types",
                "-Werror=int-conversion", "-Werror=macro-redefined", "-Werror",
                "-Wno-unused-function", "-Wno-unused-variable", "-Wno-unused-but-set-variable",
                "-include", str(patched_ir3 / "ir3.h"),
                "-DMESA_DEBUG=0", "-DBUILDING_MESA", "-DHAVE_MACOS_PLATFORM",
                "-DHAVE_PTHREAD=1", "-DHAVE_STRUCT_TIMESPEC=1", "-DHAVE_FUNC_ATTRIBUTE_PACKED=1",
                "-DHAVE_FUNC_ATTRIBUTE_CONST", "-DHAVE_FUNC_ATTRIBUTE_PURE",
                "-DHAVE_FUNC_ATTRIBUTE_MALLOC", "-DHAVE_FUNC_ATTRIBUTE_FORMAT",
                "-DHAVE___BUILTIN_CLZ", "-DHAVE___BUILTIN_CLZLL", "-DHAVE___BUILTIN_CTZ",
                "-DHAVE___BUILTIN_POPCOUNT", "-DHAVE___BUILTIN_POPCOUNTLL",
                "-DHAVE___BUILTIN_FFS", "-DHAVE___BUILTIN_FFSLL", "-DHAVE___BUILTIN_BSWAP32",
                "-DHAVE___BUILTIN_UNREACHABLE",
                "-DUTIL_ARCH_LITTLE_ENDIAN=1", "-DUTIL_ARCH_BIG_ENDIAN=0",
            ]
            for inc in arm_incs:
                arm_cmd.extend(["-I", str(inc)])
            arm_cmd.extend(["-c", str(patched_ir3 / "ir3_sched.c"), "-o", str(arm_obj)])
            res_arm = subprocess.run(arm_cmd, capture_output=True, text=True)
            self.assertEqual(res_arm.returncode, 0, res_arm.stderr)
            self.assertEqual(res_arm.stderr.strip(), "", f"unexpected arm64e warnings: {res_arm.stderr}")
            subprocess.run(["xcrun", "lipo", str(arm_obj), "-verify_arch", "arm64e"], check=True)

            # 2. Build isolated host libair_to_nir.a (zero mutation to .build/) + baseline/patched probes.
            air_work = work / "air"
            air_work.mkdir()
            air.build(air_work, ensure_mesa_patches=False)
            flags, link = air.a690_compiler_flags()
            common_c = [
                "/usr/bin/clang", "-std=c11", "-O2", "-g",
                "-DHAVE___BUILTIN_UNREACHABLE",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            ]
            for i, tok in enumerate(flags):
                if tok == "-isystem":
                    common_c.extend(["-isystem", flags[i + 1]])
                elif tok.startswith("-D"):
                    common_c.append(tok)

            def compile_ir3_pair(ir3_dir: Path, tag: str) -> tuple[Path, Path]:
                c_flags = [
                    *common_c,
                    "-include", str(ir3_dir / "ir3.h"),
                    "-I", str(ir3_dir),
                    "-I", str(MESA_SRC / "src/freedreno/ir3"),
                    "-I", str(MESA_HOST_BLD / "src/freedreno/ir3"),
                ]
                s_o = work / f"ir3_sched_{tag}.o"
                c_o = work / f"ir3_compiler_nir_{tag}.o"
                res_s = subprocess.run(
                    [
                        *c_flags, "-Wall", "-Werror=macro-redefined",
                        "-Werror=incompatible-pointer-types",
                        "-Werror=implicit-function-declaration", "-Werror=missing-prototypes",
                        "-Werror", "-Wno-unused-function", "-Wno-unused-variable",
                        "-Wno-unused-but-set-variable",
                        "-c", str(ir3_dir / "ir3_sched.c"), "-o", str(s_o),
                    ],
                    capture_output=True, text=True,
                )
                self.assertEqual(res_s.returncode, 0, res_s.stderr)
                subprocess.run(
                    [*c_flags, "-c", str(ir3_dir / "ir3_compiler_nir.c"), "-o", str(c_o)],
                    check=True,
                )
                return s_o, c_o

            base_sched_o, base_cnir_o = compile_ir3_pair(base_ir3, "base")
            pat_sched_o, pat_cnir_o = compile_ir3_pair(patched_ir3, "patched")

            probe_cpp = work / "probe.cpp"
            probe_cpp.write_text(PROBE_CPP, encoding="utf-8")
            probe_base = work / "probe_base"
            probe_patched = work / "probe_patched"
            subprocess.run(
                [*flags, "-I", str(air.AIR / "include"), str(probe_cpp),
                 str(air_work / "libair_to_nir.a"), str(base_sched_o), str(base_cnir_o),
                 *link, "-o", str(probe_base)],
                check=True,
            )
            subprocess.run(
                [*flags, "-I", str(air.AIR / "include"), str(probe_cpp),
                 str(air_work / "libair_to_nir.a"), str(pat_sched_o), str(pat_cnir_o),
                 *link, "-o", str(probe_patched)],
                check=True,
            )

            env = air.compiler_env()

            def run_probe(exe: Path, mtlb: Path, flt: str = "", limit: int = 5000, fc: int = 0) -> dict:
                out = subprocess.check_output(
                    [str(exe), str(mtlb), flt, str(limit), str(fc)], env=env, text=True
                )
                return json.loads(out)

            # 3. Verify QuartzCore A/B: 8/8 spilling shaders -> 0 spills (-100%),
            #    and ZERO regressions across ALL fragment shaders and key non-spilling CS.
            qc_base = run_probe(probe_base, QUARTZCORE_MTLB)
            qc_pat = run_probe(probe_patched, QUARTZCORE_MTLB)
            self.assertEqual(qc_pat["ok"], qc_base["ok"])
            self.assertGreaterEqual(qc_base["spill_shaders"], 8)
            self.assertEqual(qc_pat["spill_shaders"], 0)
            self.assertEqual(qc_pat["total_spills"], 0)
            self.assertLess(qc_pat["total_dw"], qc_base["total_dw"])
            for fn in BLUR_KERNELS_ZERO_SPILL:
                self.assertIn(fn, qc_base["details"])
                self.assertIn(fn, qc_pat["details"])
                self.assertGreater(qc_base["details"][fn]["spills"], 0, fn)
                self.assertGreater(qc_base["details"][fn]["pvt"], 0, fn)
                self.assertEqual(qc_pat["details"][fn]["spills"], 0, fn)
                self.assertEqual(qc_pat["details"][fn]["pvt"], 0, fn)
                self.assertLessEqual(qc_pat["details"][fn]["r"], 7, fn)
                self.assertGreaterEqual(qc_pat["details"][fn]["w"], 8, fn)

            # Exact ir3_bytes SHA-256 verification across ALL 225 QuartzCore shaders:
            # only the 8 spilling compute blurs + borderline narrow_blur_23_compute_final
            # (pre-merge pressure 67 > 64) may change; ALL fragment shaders and the other
            # 216/225 shaders must remain byte-for-byte identical to stock Mesa.
            changed_qc = {
                fn for fn, bv in qc_base["details"].items()
                if qc_pat["details"][fn]["sha"] != bv["sha"]
            }
            self.assertEqual(changed_qc, PASS2_EXPECTED_QUARTZCORE_CHANGED)
            for fn, bv in qc_base["details"].items():
                if fn not in PASS2_EXPECTED_QUARTZCORE_CHANGED:
                    self.assertEqual(qc_pat["details"][fn], bv, f"unexpected byte diff on {fn}")
                else:
                    self.assertEqual(bv["t"], 2, f"Pass 2 must not alter fragment shader {fn}")
            for fn in PASS2_BORDERLINE_COMPUTE_BLURS:
                bv, pv = qc_base["details"][fn], qc_pat["details"][fn]
                self.assertEqual(pv["spills"], 0, fn)
                self.assertEqual(pv["pvt"], 0, fn)
                self.assertLess(pv["dw"], bv["dw"], fn)

            # Extreme fixed_frag_lph (fc=1) must not regress in (sy) waits or spills.
            ff_base = run_probe(probe_base, QUARTZCORE_MTLB, "fixed_frag_lph", 10, 1)
            ff_pat = run_probe(probe_patched, QUARTZCORE_MTLB, "fixed_frag_lph", 10, 1)
            for fn, bv in ff_base["details"].items():
                pv = ff_pat["details"][fn]
                self.assertEqual(pv["sha"], bv["sha"], fn)
                self.assertLessEqual(pv["sy"], bv["sy"], fn)
                self.assertLessEqual(pv["spills"], bv["spills"], fn)

            # 4. Verify 100% ir3_bytes SHA-256 identity across SkyLight, RenderBox, CoreImage.
            for mtlb in (SKYLIGHT_MTLB, RENDERBOX_MTLB, COREIMAGE_MTLB):
                b = run_probe(probe_base, mtlb)
                p = run_probe(probe_patched, mtlb)
                self.assertEqual(p["ok"], b["ok"], mtlb.name)
                self.assertEqual(p["spill_shaders"], 0, mtlb.name)
                self.assertEqual(p["total_spills"], 0, mtlb.name)
                self.assertEqual(p["details"], b["details"], mtlb.name)

            # 5. Verify MPSImage kUpsample kernels drop to 0 spills (10->0, 170->0)
            #    with exact ir3_bytes SHA-256 identity on all 90 non-spilling kernels.
            if MPSIMAGE_MTLB.is_file():
                mps_base = run_probe(probe_base, MPSIMAGE_MTLB, "Upsample", 100)
                mps_pat = run_probe(probe_patched, MPSIMAGE_MTLB, "Upsample", 100)
                self.assertEqual(mps_pat["ok"], mps_base["ok"])
                self.assertGreaterEqual(mps_base["spill_shaders"], 10)
                self.assertEqual(mps_pat["spill_shaders"], 0)
                self.assertEqual(mps_pat["total_spills"], 0)
                self.assertLess(mps_pat["total_dw"], mps_base["total_dw"])
                for fn, bv in mps_base["details"].items():
                    if bv["spills"] == 0:
                        self.assertEqual(mps_pat["details"][fn], bv, fn)

    @unittest.skipUnless(
        (MESA_SRC / "src/freedreno/ir3/ir3_sched.c").is_file()
        and (MESA_HOST_BLD / "src/freedreno/ir3/libfreedreno_ir3.a").is_file()
        and (ROOT / ".build/native/rotate/GaokunRotateAir.inc").is_file()
        and (ROOT / ".build/native/rotate565/GaokunRotateAir.inc").is_file()
        and Path("/opt/homebrew/opt/llvm/bin/llvm-as").is_file(),
        "requires local pinned Mesa host build, rotation AIR headers, and Homebrew llvm-as",
    )
    def test_rotate_inputs_match_patched_ir3_sched(self):
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            pat_tree = work / "mesa_pat"
            pat_ir3 = pat_tree / "src/freedreno/ir3"
            pat_ir3.mkdir(parents=True)
            for fn in ("ir3.h", "ir3_compiler_nir.c", "ir3_sched.c"):
                shutil.copy2(MESA_SRC / "src/freedreno/ir3" / fn, pat_ir3 / fn)
            subprocess.run(["git", "-C", str(pat_tree), "init", "-q"], check=True)
            already = subprocess.run(
                ["git", "-C", str(pat_tree), "apply", "--reverse", "--check", str(PATCH_SCHED)],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            if already.returncode != 0:
                subprocess.run(
                    ["git", "-C", str(pat_tree), "apply", "--unidiff-zero", str(PATCH_SCHED)],
                    check=True,
                )

            air_cp = work / "air_cp"
            air_cp.mkdir()
            air.build(air_cp, direct_constants=True, ensure_mesa_patches=False)
            flags, link = air.a690_compiler_flags()
            c_flags = [
                "/usr/bin/clang", "-std=c11", "-O2", "-g",
                "-DHAVE___BUILTIN_UNREACHABLE",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-include", str(pat_ir3 / "ir3.h"),
                "-I", str(pat_ir3),
                "-I", str(MESA_SRC / "src/freedreno/ir3"),
                "-I", str(MESA_HOST_BLD / "src/freedreno/ir3"),
            ]
            for i, tok in enumerate(flags):
                if tok == "-isystem":
                    c_flags.extend(["-isystem", flags[i + 1]])
                elif tok.startswith("-D"):
                    c_flags.append(tok)
            sched_o = work / "ir3_sched.o"
            cnir_o = work / "ir3_compiler_nir.o"
            subprocess.run([*c_flags, "-c", str(pat_ir3 / "ir3_sched.c"), "-o", str(sched_o)], check=True)
            subprocess.run([*c_flags, "-c", str(pat_ir3 / "ir3_compiler_nir.c"), "-o", str(cnir_o)], check=True)
            pat_link = [str(sched_o), str(cnir_o), *link]
            lib = air_cp / "libair_to_nir.a"
            env = air.compiler_env()

            def assert_matches_rotate_input(name: str, generated: Path) -> None:
                got = hashlib.sha256(generated.read_bytes()).hexdigest()
                self.assertEqual(got, nmk.ROTATE_INPUTS[name][1], f"ROTATE_INPUTS mismatch for {name}")

            # 1. GaokunRotateIR3.inc
            rot_dir = work / "rot"
            rot_dir.mkdir()
            rot_exe = rot_dir / "rot"
            subprocess.run(
                [*flags, "-UNDEBUG", "-I", str(air.AIR / "include"), "-I", str(ROOT / "gpu"),
                 "-I", str(ROOT / ".build/native/rotate"), str(ROOT / "tests/nm_air_rotate_host.cpp"),
                 str(lib), *pat_link, "-o", str(rot_exe)],
                check=True,
            )
            subprocess.run([str(rot_exe), str(rot_dir / "GaokunRotateIR3.inc")], check=True, env=env)
            assert_matches_rotate_input("GaokunRotateIR3.inc", rot_dir / "GaokunRotateIR3.inc")

            # 2. GaokunPackedIR3.inc
            p565_dir = work / "p565"
            p565_dir.mkdir()
            shutil.copy2(ROOT / ".build/native/rotate565/GaokunRotateAir.inc", p565_dir / "GaokunRotateAir.inc")
            p565_exe = p565_dir / "p565"
            subprocess.run(
                [*flags, "-UNDEBUG", "-DGK_PACKED=1", "-I", str(air.AIR / "include"), "-I", str(ROOT / "gpu"),
                 "-I", str(p565_dir), str(ROOT / "tests/nm_air_rotate_host.cpp"),
                 str(lib), *pat_link, "-o", str(p565_exe)],
                check=True,
            )
            subprocess.run([str(p565_exe), str(p565_dir / "GaokunPackedIR3.inc")], check=True, env=env)
            assert_matches_rotate_input("GaokunPackedIR3.inc", p565_dir / "GaokunPackedIR3.inc")

            # 3 & 4. GaokunPackedTiledIR3.inc & GaokunPackedBgraIR3.inc
            for bgra, fname in ((False, "GaokunPackedTiledIR3.inc"), (True, "GaokunPackedBgraIR3.inc")):
                t_dir = work / ("bgra" if bgra else "tiled")
                t_dir.mkdir()
                ll = r565t.LL_SRC
                if bgra:
                    ll = t_dir / "bgra.ll"
                    ll.write_text(r565t.bgra_specialization(r565t.LL_SRC.read_text()), encoding="utf-8")
                bc = subprocess.check_output(["/opt/homebrew/opt/llvm/bin/llvm-as", str(ll), "-o", "-"])
                (t_dir / "GaokunRotate565TiledAir.inc").write_text(
                    "alignas(16) static const unsigned char gkRotate565TiledAir[]={"
                    + ",".join(map(str, bc)) + "};\n",
                    encoding="utf-8",
                )
                t_exe = t_dir / "tiled_host"
                subprocess.run(
                    [*flags, "-UNDEBUG", "-I", str(air.AIR / "include"), "-I", str(ROOT / "gpu"),
                     "-I", str(r565t.HALF_HDR_DIR), "-I", str(t_dir),
                     *(["-DGK3_BGRA"] if bgra else []),
                     str(r565t.HOST_TEST), str(lib), *pat_link, "-o", str(t_exe)],
                    check=True,
                )
                inc = t_dir / fname
                subprocess.run([str(t_exe), str(inc)], check=True, env=env)
                if bgra:
                    inc.write_text(inc.read_text(encoding="utf-8").replace("packedTiled", "packedBgra"),
                                   encoding="utf-8")
                assert_matches_rotate_input(fname, inc)

            # 5. GaokunUbwc4IR3.inc
            u4_dir = work / "ubwc4"
            u4_dir.mkdir()
            u4_src = ROOT / "gpu/display/GaokunUbwc4Pack.ll"
            bc = subprocess.check_output(["/opt/homebrew/opt/llvm/bin/llvm-as", str(u4_src), "-o", "-"])
            (u4_dir / "GaokunUbwc4PackAir.inc").write_text(
                "alignas(16) static const unsigned char gkUbwc4PackAir[]={"
                + ",".join(map(str, bc)) + "};\n",
                encoding="utf-8",
            )
            oracle = u4_dir / "ubwc-air.o"
            subprocess.run(["xcrun", "clang", "-O2", "-Wno-override-module", "-c", str(u4_src), "-o", str(oracle)],
                           check=True)
            for tname in ("ubwc4_dpu8_rot_host", "ubwc4_pack_a690_host"):
                u4_exe = u4_dir / tname
                subprocess.run(
                    [*flags, "-UNDEBUG", "-I", str(air.AIR / "include"), "-I", str(ROOT / "gpu"),
                     "-I", str(ROOT / ".build/src/GopFramebuffer"), "-I", str(u4_dir),
                     str(ROOT / "tests" / (tname + ".cpp")), str(oracle), str(lib),
                     *pat_link, "-o", str(u4_exe)],
                    check=True,
                )
                args = [str(u4_dir / "GaokunUbwc4IR3.inc")] if tname == "ubwc4_pack_a690_host" else []
                subprocess.run([str(u4_exe), *args], check=True, env=env)
            assert_matches_rotate_input("GaokunUbwc4IR3.inc", u4_dir / "GaokunUbwc4IR3.inc")


if __name__ == "__main__":
    unittest.main()
