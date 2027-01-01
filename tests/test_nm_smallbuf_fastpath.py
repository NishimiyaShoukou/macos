# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline verification for A690 small-buffer slab view-token cache & lock-free buffer accessors."""

from __future__ import annotations

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import build_nm_a690_plugin as plugin  # noqa: E402
import nm_air_a690 as air  # noqa: E402

CACHE_HDR = ROOT / "gpu/native/GaokunSmallBufViewCache.h"

HOST_TEST_CPP = r'''
#include "GaokunSmallBufViewCache.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <random>
#include <vector>

struct FakeView {
    uint64_t id = 0;
    uint64_t size = 0;
};

int main() {
    using namespace gaokun;

    // 1. Bucket rounding boundaries [1 .. 65536] and out-of-range rejection.
    assert(smallBufViewBucketBytes(0) == 0);
    assert(smallBufViewBucketBytes(1) == 256);
    assert(smallBufViewBucketBytes(255) == 256);
    assert(smallBufViewBucketBytes(256) == 256);
    assert(smallBufViewBucketBytes(257) == 512);
    assert(smallBufViewBucketBytes(512) == 512);
    assert(smallBufViewBucketBytes(513) == 1024);
    assert(smallBufViewBucketBytes(4096) == 4096);
    assert(smallBufViewBucketBytes(4097) == 8192);
    assert(smallBufViewBucketBytes(32769) == 65536);
    assert(smallBufViewBucketBytes(65536) == 65536);
    assert(smallBufViewBucketBytes(65537) == 0);

    assert(smallBufViewBucketIndex(0) == -1);
    assert(smallBufViewBucketIndex(128) == -1);
    assert(smallBufViewBucketIndex(384) == -1);
    assert(smallBufViewBucketIndex(256) == 0);
    assert(smallBufViewBucketIndex(512) == 1);
    assert(smallBufViewBucketIndex(65536) == 8);
    assert(smallBufViewBucketIndex(131072) == -1);

    // 2. MRU pop within bucket + FIFO global eviction on count cap.
    {
        SmallBufViewCache<FakeView> cache(3, 1024 * 1024);
        std::vector<FakeView> evicted;
        assert(cache.push(256, FakeView{1, 256}, evicted) && evicted.empty());
        assert(cache.push(512, FakeView{2, 512}, evicted) && evicted.empty());
        assert(cache.push(256, FakeView{3, 256}, evicted) && evicted.empty());
        assert(cache.count() == 3 && cache.bytes() == 1024);

        // 4th push evicts global oldest (id=1, seq=1).
        assert(cache.push(1024, FakeView{4, 1024}, evicted));
        assert(evicted.size() == 1 && evicted[0].id == 1);
        assert(cache.count() == 3 && cache.bytes() == 512 + 256 + 1024);

        // Pop 256 gets remaining id=3; second pop misses.
        FakeView got{};
        assert(cache.pop(256, got) && got.id == 3);
        assert(!cache.pop(256, got));
        assert(cache.count() == 2 && cache.bytes() == 512 + 1024);

        // Drain clears everything cleanly.
        std::vector<FakeView> drained;
        cache.drainAll(drained);
        assert(drained.size() == 2 && cache.empty() && cache.bytes() == 0);
    }

    // 3. Byte-cap eviction: pushing 64 KiB entries into a 128 KiB byte cap evicts cleanly.
    {
        SmallBufViewCache<FakeView> cache(128, 128 * 1024);
        std::vector<FakeView> evicted;
        assert(cache.push(65536, FakeView{10, 65536}, evicted) && evicted.empty());
        assert(cache.push(65536, FakeView{11, 65536}, evicted) && evicted.empty());
        assert(cache.push(65536, FakeView{12, 65536}, evicted));
        assert(evicted.size() == 1 && evicted[0].id == 10);
        assert(cache.count() == 2 && cache.bytes() == 131072);
        // Oversized entry relative to maxBytes is rejected without mutating cache.
        SmallBufViewCache<FakeView> tiny(128, 1024);
        assert(!tiny.push(2048, FakeView{99, 2048}, evicted));
        assert(tiny.empty());
    }

    // 4. 20,000-op randomized differential fuzz verifying zero leak / exact conservation of tokens.
    {
        SmallBufViewCache<FakeView> cache;
        std::mt19937_64 rng(0x690A690ULL);
        uint64_t nextId = 1;
        uint64_t livePushed = 0;
        uint64_t liveRemoved = 0;
        const uint64_t sizes[kSmallBufViewBucketCount] = {
            256, 512, 1024, 2048, 4096, 8192, 16384, 32768, 65536
        };
        for (int step = 0; step < 20000; ++step) {
            const uint64_t sz = sizes[rng() % kSmallBufViewBucketCount];
            const uint32_t op = static_cast<uint32_t>(rng() % 100);
            if (op < 55) {
                std::vector<FakeView> evicted;
                const uint64_t id = nextId++;
                assert(cache.push(sz, FakeView{id, sz}, evicted));
                livePushed += 1;
                liveRemoved += evicted.size();
            } else if (op < 97) {
                FakeView got{};
                if (cache.pop(sz, got)) {
                    assert(got.size == sz && got.id != 0);
                    liveRemoved += 1;
                }
            } else {
                std::vector<FakeView> drained;
                cache.drainAll(drained);
                liveRemoved += drained.size();
                assert(cache.empty() && cache.bytes() == 0);
            }
            assert(cache.count() <= kSmallBufViewMaxIdleCount);
            assert(cache.bytes() <= kSmallBufViewMaxIdleBytes);
            assert(livePushed - liveRemoved == cache.count());
        }
        std::vector<FakeView> finalDrain;
        cache.drainAll(finalDrain);
        liveRemoved += finalDrain.size();
        assert(livePushed == liveRemoved && cache.empty() && cache.bytes() == 0);
    }

    std::printf("PASS GaokunSmallBufViewCache (C++%ld)\n", __cplusplus);
    return 0;
}
'''


class SmallBufFastPathTests(unittest.TestCase):
    def test_small_buf_view_cache_cpp17_and_cpp20_asan_ubsan(self):
        self.assertTrue(CACHE_HDR.is_file())
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "host_test.cpp"
            src.write_text(HOST_TEST_CPP, encoding="utf-8")
            for std in ("c++17", "c++20"):
                exe = Path(td) / f"host_test_{std}"
                subprocess.run(
                    [
                        "/usr/bin/clang++", f"-std={std}", "-O1", "-g",
                        "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(ROOT / "gpu/native"),
                        str(src), "-o", str(exe),
                    ],
                    check=True,
                )
                out = subprocess.check_output([str(exe)], text=True)
                self.assertIn("PASS GaokunSmallBufViewCache", out)

    @unittest.skipUnless(
        (air.NM / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm").is_file()
        and (air.NM / "rust/native-metal-v2-ffi/src/lib.rs").is_file(),
        "requires pinned NativeMetal sources",
    )
    def test_stage_tree_safety_invariants_and_arm64e_syntax(self):
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            src, _ = plugin.stage_full_a690_tree(work, ws_compute_blur=False)
            mm_path = src / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
            ffi_path = src / "rust/native-metal-v2-ffi/src/lib.rs"
            self.assertTrue((mm_path.parent / "GaokunSmallBufViewCache.h").is_file())
            mm = mm_path.read_text(encoding="utf-8")
            ffi = ffi_path.read_text(encoding="utf-8")

            # 1. Verify our staged fast paths + runtime kill-switch + lock-free getter arming exist.
            for marker in (
                '#include "GaokunSmallBufViewCache.h"',
                'getenv("NM_V2_SMALL_VIEW_CACHE")',
                "gaokun::SmallBufViewCache<NMV2PendingSmallSlice> _idleSmallBufViews;",
                "nm_v2_buf_arm_fast_getters_init(buf);",
                "[st _popIdleSmallBufViewBytes:allocBytes",
                "[st _tryCacheSmallBufView:_smallSlab",
                "_idleSmallBufViews.drainAll(droppedViews);",
                "_idleSmallBufViews.drainAll(pendingSmall);",
            ):
                self.assertIn(marker, mm, marker)

            # 2. Verify Rust try_retire_for_reuse allows only non-GpuDirty linear Buffer views,
            #    bounds pending_cpu_writes via O(1) tail dedup + threshold drain, and
            #    redescribe_for_reuse STILL strictly rejects view tokens.
            self.assertIn("entry.descriptor.token.kind == ResourceKind::Buffer as u16", ffi)
            self.assertIn("entry.descriptor.layout == ImageLayout::Linear as u16", ffi)
            self.assertIn("g.cache.owner(tok) == metal_plan::CacheOwner::GpuDirty", ffi)
            self.assertIn("if pw.last() != Some(&(tok, None))", ffi)
            self.assertIn("d.pending_cpu_writes.lock().is_ok_and(|pw| pw.len() >= 64)", ffi)
            self.assertIn("d.drain_pending_cpu_writes(&mut g);", ffi)
            redesc_idx = ffi.index("pub extern \"C\" fn nm_v2_resource_redescribe_for_reuse")
            self.assertIn("if g.is_view_token(token_id) {\n            return NM_V2_ERR_INVALID_ARG;\n        }",
                          ffi[redesc_idx:redesc_idx + 1200])

            # 3. Safety invariants explicitly preserved (omitted hazards):
            #    - WindowServer stays excluded from big_slab_arena / fast_bo_pool (RSS cap).
            #    - _acquireNoCopyRootForDevice retains mach_vm_region_recurse identity verification (ABA safety).
            big_idx = mm.index("nm_v2_big_slab_arena_enabled(void)")
            self.assertIn("return sEn && !nm_v2_is_window_server_proc();", mm[big_idx:big_idx + 400])
            fast_idx = mm.index("nm_v2_fast_bo_pool_enabled(void)")
            self.assertIn("return sEn && !nm_v2_is_window_server_proc();", mm[fast_idx:fast_idx + 400])
            nc_idx = mm.rindex("- (NMV2NoCopyImportRoot *)_acquireNoCopyRootForDevice:")
            self.assertIn("BOOL reqVerified = nm_v2_query_vm_range_identity(pageBase, pinBytes, &reqSubranges, &reqImmutableRo);",
                          mm[nc_idx:nc_idx + 1200])

            # 4. Real arm64e-apple-macos27.0 syntax/type check of staged NativeAdrenoMetalV2.mm
            #    (catches any ObjC++ type, ARC, or header mismatch against the real macOS 27 SDK).
            sdk = subprocess.check_output(
                ["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True
            ).strip()
            res_mm = subprocess.run(
                [
                    "xcrun", "clang++", "-x", "objective-c++", "-std=c++20", "-fobjc-arc",
                    "-fsyntax-only", "-target", "arm64e-apple-macos27.0", "-isysroot", sdk,
                    "-Wno-unused-function", "-Wno-deprecated-declarations",
                    "-I", str(mm_path.parent),
                    "-I", str(src / "cpp/air-to-nir/include"),
                    "-I", str(src / "cpp/pm4-a740/include"),
                    "-I", str(src / "schema/include"),
                    str(mm_path),
                ],
                capture_output=True, text=True,
            )
            self.assertEqual(res_mm.returncode, 0, res_mm.stderr[-2000:])

            # 5. Real Rust compiler check + 100k no-submit view-reuse host-mock regression test.
            #    Verifies BOTH single-view tail dedup (len <= 1) AND 8-view ping-pong bounded
            #    drain (len < 64, capacity <= 128) across 100,000 cycles without GPU submits.
            rust_test = r'''
#[cfg(test)]
mod gk_smallbuf_reuse_regression {
    use super::*;

    #[test]
    fn ffi_small_buf_view_100k_no_submit_pending_cpu_writes_bounded() {
        let mut dev: *mut NmV2Device = core::ptr::null_mut();
        assert_eq!(nm_v2_device_create(0, &mut dev), NM_V2_OK);
        let mut root = NmV2ResourceInfo::default();
        assert_eq!(
            nm_v2_resource_alloc(
                dev,
                ResourceKind::Buffer as u16,
                256 * 1024,
                4096,
                PixelFormat::None as u16,
                256 * 1024,
                1,
                256 * 1024,
                0,
                &mut root,
            ),
            NM_V2_OK
        );

        let mut views = [NmV2ResourceInfo::default(); 8];
        for (i, v) in views.iter_mut().enumerate() {
            assert_eq!(
                nm_v2_resource_create_view(
                    dev,
                    root.token_id,
                    root.token_generation,
                    root.token_kind,
                    root.token_flags,
                    ResourceKind::Buffer as u16,
                    (i as u64) * 256,
                    256,
                    PixelFormat::None as u16,
                    256,
                    1,
                    256,
                    v,
                ),
                NM_V2_OK
            );
        }

        // Case 1: 100,000 no-submit cycles on a single view -> O(1) tail dedup holds len <= 1.
        let v0 = views[0];
        let mut reusable_hits = 0usize;
        for _ in 0..100_000usize {
            assert_eq!(
                nm_v2_resource_mark_cpu_written(
                    dev, v0.token_id, v0.token_generation, v0.token_kind, v0.token_flags
                ),
                NM_V2_OK
            );
            let mut reusable = 0u32;
            assert_eq!(
                nm_v2_resource_try_retire_for_reuse(
                    dev, v0.token_id, v0.token_generation, v0.token_kind, v0.token_flags,
                    &mut reusable
                ),
                NM_V2_OK
            );
            if reusable != 0 {
                reusable_hits += 1;
            }
        }
        assert_eq!(reusable_hits, 100_000);
        {
            let d = unsafe { &*dev };
            let pw = d.pending_cpu_writes.lock().unwrap();
            assert!(pw.len() <= 1, "single-view pending_cpu_writes len={}", pw.len());
            assert!(pw.capacity() <= 128, "single-view capacity={}", pw.capacity());
        }

        // Case 2: 100,000 no-submit cycles ping-ponging across 8 distinct views -> threshold drain
        // keeps pending_cpu_writes strictly bounded (< 64 entries, capacity <= 128).
        let mut pp_hits = 0usize;
        for i in 0..100_000usize {
            let v = views[i & 7];
            assert_eq!(
                nm_v2_resource_mark_cpu_written(
                    dev, v.token_id, v.token_generation, v.token_kind, v.token_flags
                ),
                NM_V2_OK
            );
            let mut reusable = 0u32;
            assert_eq!(
                nm_v2_resource_try_retire_for_reuse(
                    dev, v.token_id, v.token_generation, v.token_kind, v.token_flags,
                    &mut reusable
                ),
                NM_V2_OK
            );
            if reusable != 0 {
                pp_hits += 1;
            }
        }
        assert_eq!(pp_hits, 100_000);
        {
            let d = unsafe { &*dev };
            let pw = d.pending_cpu_writes.lock().unwrap();
            assert!(pw.len() < 64, "ping-pong pending_cpu_writes len={}", pw.len());
            assert!(pw.capacity() <= 128, "ping-pong capacity={}", pw.capacity());
        }

        for v in &views {
            assert_eq!(
                nm_v2_resource_destroy(dev, v.token_id, v.token_generation, v.token_kind, v.token_flags),
                NM_V2_OK
            );
        }
        assert_eq!(
            nm_v2_resource_destroy(
                dev, root.token_id, root.token_generation, root.token_kind, root.token_flags
            ),
            NM_V2_OK
        );
        nm_v2_device_destroy(dev);
    }
}
'''
            ffi_path.write_text(ffi + rust_test, encoding="utf-8")
            env_rs = {**__import__("os").environ, "CARGO_TARGET_DIR": str(work / "cargo-target")}
            res_rs = subprocess.run(
                [
                    "cargo", "test", "--offline", "--release", "--features", "host-mock",
                    "-p", "native-metal-v2-ffi", "--lib",
                    "ffi_small_buf_view_100k_no_submit_pending_cpu_writes_bounded",
                ],
                cwd=src / "rust",
                env=env_rs,
                capture_output=True, text=True,
            )
            self.assertEqual(res_rs.returncode, 0, res_rs.stdout[-1500:] + res_rs.stderr[-2000:])
            self.assertIn("1 passed; 0 failed", res_rs.stdout)


if __name__ == "__main__":
    unittest.main()
