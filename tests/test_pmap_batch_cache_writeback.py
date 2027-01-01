#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests for pmap-batch-cache-writeback.patch."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
PATCH = ROOT / "board/gaokun3/patches/xnu/pmap-batch-cache-writeback.patch"
PATCHES_DIR = ROOT / "board/gaokun3/patches/xnu"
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
        if (cand / "osfmk/arm/pmap/pmap.c").is_file():
            return cand
    return None


class TestPmapBatchCacheWriteback(unittest.TestCase):
    def test_patch_content_and_invariants(self):
        self.assertTrue(PATCH.is_file())
        text = PATCH.read_text()
        self.assertIn("osfmk/arm/pmap/pmap.c", text)
        self.assertIn("pmap_wimg_needs_sync(unsigned int wimg_bits_prev, unsigned int wimg_bits_new)", text)
        self.assertIn("cache_flush_pass_needed : 1", text)
        self.assertIn("pmap_sync_page_attributes_phys(user_page_list[page_index].phys_addr);", text)
        self.assertIn("if ((cacheattr & VM_WIMG_MASK) == VM_WIMG_RT) {", text)
        self.assertIn("#if defined(APPLE_ARM64_ARCH_FAMILY) && !APPLEVIRTUALPLATFORM", text)
        self.assertNotIn("PREPARE_SLUMBER", text)

    def test_patch_wired_in_both_assertion_modes_and_zero_args_delta(self):
        dev_text = DEVICE.read_text()
        self.assertIn('"pmap-batch-cache-writeback.patch"', dev_text)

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
                "    assert 'pmap-batch-cache-writeback.patch' in patches\n"
                "    assert patches.index('batched-refmod-tlbi.patch') < patches.index('pmap-batch-cache-writeback.patch')\n",
            ],
            env=env,
            check=True,
        )

        # Verify 0 B daily boot-args / profile opt-in delta.
        self.assertNotIn("batch-cache-writeback", DAILY_ARGS.read_text())
        self.assertNotIn("batch-cache-writeback", PROFILE_DEF.read_text())

    def test_wimg_transition_matrix_and_batch_state_machine_asan(self):
        """Host ASan/UBSan truth-table test of pmap_wimg_needs_sync & Pass 1..3."""
        harness = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* Exact XNU osfmk/arm/memory_types.h VM_WIMG_* values. */
#define VM_MEM_COHERENT       0x2u
#define VM_MEM_NOT_CACHEABLE  0x4u
#define VM_MEM_GUARDED        0x1u
#define VM_MEM_WRITE_THROUGH  0x8u
#define VM_MEM_INNER          0x10u
#define VM_MEM_RT             0x10u
#define VM_MEM_EARLY_ACK      0x20u
#define VM_WIMG_MASK          0xffu

#define VM_WIMG_DEFAULT       (VM_MEM_COHERENT)
#define VM_WIMG_COPYBACK      (VM_MEM_COHERENT)
#define VM_WIMG_INNERWBACK    (VM_MEM_COHERENT | VM_MEM_INNER)
#define VM_WIMG_IO            (VM_MEM_COHERENT | VM_MEM_NOT_CACHEABLE | VM_MEM_GUARDED)
#define VM_WIMG_POSTED        (VM_MEM_COHERENT | VM_MEM_NOT_CACHEABLE | VM_MEM_GUARDED | VM_MEM_EARLY_ACK)
#define VM_WIMG_WTHRU         (VM_MEM_WRITE_THROUGH | VM_MEM_COHERENT | VM_MEM_GUARDED)
#define VM_WIMG_WCOMB         (VM_MEM_NOT_CACHEABLE | VM_MEM_COHERENT)
#define VM_WIMG_RT            (VM_WIMG_IO | VM_MEM_RT)

typedef struct {
    uint64_t page_index : 32,
        state : 8,
        tlb_flush_pass_needed : 1,
        cache_flush_pass_needed : 1,
    :0;
} batch_set_cache_attr_state_t;

_Static_assert(sizeof(batch_set_cache_attr_state_t) == sizeof(uint64_t),
               "batch_set_cache_attr_state_t must remain 64 bits");

#define PASS_UPDATE     1
#define PASS_TLBFLUSH   2
#define PASS_CACHEFLUSH 3
#define PASS_DONE       4

static bool
pmap_wimg_needs_sync(unsigned int wimg_bits_prev, unsigned int wimg_bits_new)
{
    return (wimg_bits_prev != wimg_bits_new)
           && ((wimg_bits_prev == VM_WIMG_COPYBACK)
           || ((wimg_bits_prev == VM_WIMG_INNERWBACK)
           && (wimg_bits_new != VM_WIMG_COPYBACK))
           || ((wimg_bits_prev == VM_WIMG_WTHRU)
           && ((wimg_bits_new != VM_WIMG_COPYBACK) || (wimg_bits_new != VM_WIMG_INNERWBACK))));
}

typedef struct {
    unsigned int sync_phys_calls;
    unsigned int clean_force_calls;
    unsigned int tlb_flushes;
    bool synced_after_tlb;
} trace_t;

static void
run_batch(unsigned int *page_wimg, unsigned int page_cnt, unsigned int cacheattr,
          bool has_mapped_ptes, trace_t *tr)
{
    *tr = (trace_t){0, 0, 0, true};
    batch_set_cache_attr_state_t st = {
        .page_index = 0,
        .state = PASS_UPDATE,
        .tlb_flush_pass_needed = 0,
        .cache_flush_pass_needed = 0,
    };

    if (st.state == PASS_UPDATE) {
        bool tlb_needed = false;
        bool flush_needed = false;
        for (unsigned int i = 0; i < page_cnt; i++) {
            unsigned int prev = page_wimg[i] ? page_wimg[i] : VM_WIMG_DEFAULT;
            unsigned int next = (cacheattr & VM_WIMG_MASK) ? (cacheattr & VM_WIMG_MASK) : VM_WIMG_DEFAULT;
            if (next != prev) {
                if (has_mapped_ptes) tlb_needed = true;
                page_wimg[i] = cacheattr & VM_WIMG_MASK;
            }
            if (pmap_wimg_needs_sync(prev, next) ||
                (next == VM_WIMG_RT && prev != VM_WIMG_RT)) {
                flush_needed = true;
            }
        }
        st.tlb_flush_pass_needed = tlb_needed ? 1 : 0;
        st.cache_flush_pass_needed = flush_needed ? 1 : 0;
        st.state = tlb_needed ? PASS_TLBFLUSH : (flush_needed ? PASS_CACHEFLUSH : PASS_DONE);
    }

    if (st.state == PASS_TLBFLUSH) {
        tr->tlb_flushes = page_cnt;
        st.state = st.cache_flush_pass_needed ? PASS_CACHEFLUSH : PASS_DONE;
    }

    if (st.state == PASS_CACHEFLUSH) {
        if (st.tlb_flush_pass_needed && tr->tlb_flushes != page_cnt) {
            tr->synced_after_tlb = false;
        }
        for (unsigned int i = 0; i < page_cnt; i++) {
            tr->sync_phys_calls++;
            if ((cacheattr & VM_WIMG_MASK) == VM_WIMG_RT) {
                tr->clean_force_calls++;
            }
        }
        st.state = PASS_DONE;
    }

    assert(st.state == PASS_DONE);
}

int main(void)
{
    /* 1. Direct pmap_wimg_needs_sync truth table (exact parity with pmap_sync_wimg). */
    assert(pmap_wimg_needs_sync(VM_WIMG_COPYBACK, VM_WIMG_WCOMB));
    assert(pmap_wimg_needs_sync(VM_WIMG_COPYBACK, VM_WIMG_IO));
    assert(pmap_wimg_needs_sync(VM_WIMG_COPYBACK, VM_WIMG_POSTED));
    assert(pmap_wimg_needs_sync(VM_WIMG_COPYBACK, VM_WIMG_RT));
    assert(pmap_wimg_needs_sync(VM_WIMG_COPYBACK, VM_WIMG_INNERWBACK));
    assert(!pmap_wimg_needs_sync(VM_WIMG_COPYBACK, VM_WIMG_COPYBACK));

    assert(pmap_wimg_needs_sync(VM_WIMG_INNERWBACK, VM_WIMG_WCOMB));
    assert(pmap_wimg_needs_sync(VM_WIMG_INNERWBACK, VM_WIMG_IO));
    assert(!pmap_wimg_needs_sync(VM_WIMG_INNERWBACK, VM_WIMG_COPYBACK));
    assert(!pmap_wimg_needs_sync(VM_WIMG_INNERWBACK, VM_WIMG_INNERWBACK));

    assert(pmap_wimg_needs_sync(VM_WIMG_WTHRU, VM_WIMG_WCOMB));
    assert(pmap_wimg_needs_sync(VM_WIMG_WTHRU, VM_WIMG_IO));
    assert(!pmap_wimg_needs_sync(VM_WIMG_WTHRU, VM_WIMG_WTHRU));

    /* Restoring non-cacheable pages back to cacheable does NOT flush. */
    assert(!pmap_wimg_needs_sync(VM_WIMG_WCOMB, VM_WIMG_COPYBACK));
    assert(!pmap_wimg_needs_sync(VM_WIMG_IO, VM_WIMG_COPYBACK));
    assert(!pmap_wimg_needs_sync(VM_WIMG_POSTED, VM_WIMG_COPYBACK));
    assert(!pmap_wimg_needs_sync(VM_WIMG_RT, VM_WIMG_COPYBACK));
    assert(!pmap_wimg_needs_sync(VM_WIMG_WCOMB, VM_WIMG_WCOMB));

    trace_t tr;

    /* 2. Batch COPYBACK -> WCOMB (GPU/Iris/CDSP/DPU IOBufferMemoryDescriptor). */
    unsigned int p1[4] = {0, 0, 0, 0}; /* 0 == VM_WIMG_DEFAULT == COPYBACK */
    run_batch(p1, 4, VM_WIMG_WCOMB, true, &tr);
    assert(tr.tlb_flushes == 4 && tr.sync_phys_calls == 4 && tr.clean_force_calls == 0 && tr.synced_after_tlb);

    /* 3. Batch COPYBACK -> WCOMB with no mapped PTEs still flushes physmap/D-cache. */
    unsigned int p2[3] = {VM_WIMG_COPYBACK, VM_WIMG_COPYBACK, VM_WIMG_COPYBACK};
    run_batch(p2, 3, VM_WIMG_WCOMB, false, &tr);
    assert(tr.tlb_flushes == 0 && tr.sync_phys_calls == 3 && tr.clean_force_calls == 0);

    /* 4. Batch COPYBACK -> IO. */
    unsigned int p3[2] = {VM_WIMG_COPYBACK, VM_WIMG_COPYBACK};
    run_batch(p3, 2, VM_WIMG_IO, true, &tr);
    assert(tr.tlb_flushes == 2 && tr.sync_phys_calls == 2 && tr.clean_force_calls == 0);

    /* 5. Batch COPYBACK -> RT invokes both sync_phys and CleanPoC_Force. */
    unsigned int p4[2] = {VM_WIMG_COPYBACK, VM_WIMG_COPYBACK};
    run_batch(p4, 2, VM_WIMG_RT, true, &tr);
    assert(tr.tlb_flushes == 2 && tr.sync_phys_calls == 2 && tr.clean_force_calls == 2);

    /* 6. Batch WCOMB -> RT still invokes Pass 3 via RT transition rule. */
    unsigned int p5[2] = {VM_WIMG_WCOMB, VM_WIMG_WCOMB};
    run_batch(p5, 2, VM_WIMG_RT, true, &tr);
    assert(tr.tlb_flushes == 2 && tr.sync_phys_calls == 2 && tr.clean_force_calls == 2);

    /* 7. Batch WCOMB -> 0 (default/COPYBACK on vm_object reap) skips Pass 3. */
    unsigned int p6[4] = {VM_WIMG_WCOMB, VM_WIMG_WCOMB, VM_WIMG_WCOMB, VM_WIMG_WCOMB};
    run_batch(p6, 4, 0, true, &tr);
    assert(tr.tlb_flushes == 4 && tr.sync_phys_calls == 0 && tr.clean_force_calls == 0);

    /* 8. Idempotent WCOMB -> WCOMB skips both Pass 2 and Pass 3. */
    unsigned int p7[2] = {VM_WIMG_WCOMB, VM_WIMG_WCOMB};
    run_batch(p7, 2, VM_WIMG_WCOMB, true, &tr);
    assert(tr.tlb_flushes == 0 && tr.sync_phys_calls == 0 && tr.clean_force_calls == 0);

    /* 9. Mixed batch (one WCOMB, one COPYBACK -> WCOMB) flushes the batch. */
    unsigned int p8[2] = {VM_WIMG_WCOMB, VM_WIMG_COPYBACK};
    run_batch(p8, 2, VM_WIMG_WCOMB, true, &tr);
    assert(tr.tlb_flushes == 2 && tr.sync_phys_calls == 2 && tr.clean_force_calls == 0);

    puts("PASS");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            src = Path(td) / "test_wimg.c"
            exe = Path(td) / "test_wimg"
            src.write_text(harness)
            subprocess.run(
                [
                    "clang",
                    "-std=c11",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all",
                    str(src),
                    "-o",
                    str(exe),
                ],
                check=True,
                capture_output=True,
                text=True,
            )
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PASS", res.stdout)

    def test_patch_applies_zero_fuzz_in_full_series_and_has_64bit_pa_sync(self):
        xnu_work = _find_xnu_work()
        if xnu_work is None:
            self.skipTest("xnu-work checkout not staged")

        rel = Path("osfmk/arm/pmap/pmap.c")
        xnu_pmap = (xnu_work / rel).read_text()
        # Verify zzx-pmap-sync-64bit-pa.patch is present so >4 GiB PA sync is safe.
        self.assertIn("flush_dcache((vm_offset_t) ptoa(pp), PAGE_SIZE, TRUE);", xnu_pmap)

        # 1. Verify zero-fuzz apply at exact series position (before gaokun3-16g-fullmem,
        #    scanout, pmap-slice) AND verify all subsequent pmap.c patches still apply cleanly.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(xnu_pmap)

            rev_self = subprocess.run(
                ["git", "apply", "--reverse", "--unidiff-zero", "--check", str(PATCH)],
                cwd=work,
                capture_output=True,
                text=True,
            )
            if rev_self.returncode != 0:
                later = ("pmap-slice.patch", "scanout.patch", "gaokun3-16g-fullmem.patch")
                for name in later:
                    subprocess.run(
                        ["git", "apply", "--reverse", f"--include={rel.as_posix()}", str(PATCHES_DIR / name)],
                        cwd=work,
                        check=True,
                        capture_output=True,
                        text=True,
                    )
                subprocess.run(
                    ["git", "apply", "--unidiff-zero", "--check", str(PATCH)],
                    cwd=work,
                    check=True,
                    capture_output=True,
                    text=True,
                )
                subprocess.run(["git", "apply", "--unidiff-zero", str(PATCH)], cwd=work, check=True)
                for name in reversed(later):
                    subprocess.run(
                        ["git", "apply", "--unidiff-zero", f"--include={rel.as_posix()}", str(PATCHES_DIR / name)],
                        cwd=work,
                        check=True,
                        capture_output=True,
                        text=True,
                    )
                patched = dst.read_text()
                self.assertNotIn("rt_cache_flush_pass_needed", patched)
                self.assertIn("pmap_wimg_needs_sync(", patched)
                self.assertIn("pmap_sync_page_attributes_phys(user_page_list[page_index].phys_addr);", patched)

        # 2. Verify zero-fuzz apply directly onto the fully-patched xnu-work pmap.c as well.
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            dst = work / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(xnu_pmap)
            rev_self = subprocess.run(
                ["git", "apply", "--reverse", "--unidiff-zero", "--check", str(PATCH)],
                cwd=work,
                capture_output=True,
                text=True,
            )
            if rev_self.returncode != 0:
                subprocess.run(
                    ["git", "apply", "--unidiff-zero", "--check", str(PATCH)],
                    cwd=work,
                    check=True,
                    capture_output=True,
                    text=True,
                )


if __name__ == "__main__":
    unittest.main()
