# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage bounded power-of-2 NMV2SmallBufferSlab view-token reuse into the A690 Metal plugin."""

from __future__ import annotations

from pathlib import Path
import shutil

from paths import ROOT


def _must_replace(text: str, old: str, new: str, label: str) -> str:
    n = text.count(old)
    if n != 1:
        raise RuntimeError(f"nm_smallbuf_a690: expected 1 match for {label}, found {n}")
    return text.replace(old, new, 1)


def stage_ffi(ffi_txt: str) -> str:
    """Allow retired non-GpuDirty linear Buffer view tokens in nm_v2_resource_try_retire_for_reuse.

    Keeps nm_v2_resource_redescribe_for_reuse strictly rejecting view tokens.
    """
    old_retire = """            if g.is_view_token(token_id) {
                false
            } else {
                let tok = token_from_raw(token_id, token_gen, token_kind, token_flags);
                if g.pending_bo_free_retries.iter().any(|t| *t == tok) {
                    false
                } else {
                    let cur_gen = g.backend.address_space_generation();
                    match g.registry.get_live(tok) {
                        Ok(entry) => {
                            entry.descriptor.gpu_addr.address_space_generation == cur_gen
                                && entry.active_leases == 0
                                && entry.state == metal_plan::ResourceLifecycleState::Live
                        }
                        Err(_) => false,
                    }
                }
            }"""
    new_retire = """            let tok = token_from_raw(token_id, token_gen, token_kind, token_flags);
            if g.is_view_token(token_id) {
                // Allow bounded small-slab linear Buffer view reuse ONLY when the view has zero
                // active leases, is Live in the current AS generation, is not GpuDirty, and its
                // parent root BO is not pending free. `nm_v2_resource_redescribe_for_reuse` still
                // strictly rejects view tokens.
                let root_tok = g.root_bo_token(tok);
                if g.pending_bo_free_retries.iter().any(|t| *t == tok || *t == root_tok) {
                    false
                } else {
                    let cur_gen = g.backend.address_space_generation();
                    let root_live = g.registry.get_live(root_tok).is_ok_and(|re| {
                        re.descriptor.gpu_addr.address_space_generation == cur_gen
                            && re.state == metal_plan::ResourceLifecycleState::Live
                    });
                    if !root_live || g.cache.owner(tok) == metal_plan::CacheOwner::GpuDirty {
                        false
                    } else {
                        let ok = match g.registry.get_live(tok) {
                            Ok(entry) => {
                                entry.descriptor.token.kind == ResourceKind::Buffer as u16
                                    && entry.descriptor.layout == ImageLayout::Linear as u16
                                    && entry.descriptor.gpu_addr.address_space_generation == cur_gen
                                    && entry.active_leases == 0
                                    && entry.state == metal_plan::ResourceLifecycleState::Live
                            }
                            Err(_) => false,
                        };
                        if ok && d.pending_cpu_writes.lock().is_ok_and(|pw| pw.len() >= 64) {
                            d.drain_pending_cpu_writes(&mut g);
                        }
                        ok
                    }
                }
            } else if g.pending_bo_free_retries.iter().any(|t| *t == tok) {
                false
            } else {
                let cur_gen = g.backend.address_space_generation();
                match g.registry.get_live(tok) {
                    Ok(entry) => {
                        entry.descriptor.gpu_addr.address_space_generation == cur_gen
                            && entry.active_leases == 0
                            && entry.state == metal_plan::ResourceLifecycleState::Live
                    }
                    Err(_) => false,
                }
            }"""
    ffi_txt = _must_replace(ffi_txt, old_retire, new_retire, "Rust try_retire_for_reuse buffer view reuse")

    old_mark = """        let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
        pw.push((tok, None));
        NM_V2_OK"""
    new_mark = """        let tok = token_from_raw(token_id, token_generation, token_kind, token_flags);
        if pw.last() != Some(&(tok, None)) {
            pw.push((tok, None));
        }
        NM_V2_OK"""
    return _must_replace(ffi_txt, old_mark, new_mark, "Rust mark_cpu_written O(1) tail dedup")


def stage_mm(mm_txt: str, mm_dir: Path) -> str:
    """Wire GaokunSmallBufViewCache.h and bounded small-slab view-token reuse into NativeAdrenoMetalV2.mm."""
    shutil.copyfile(ROOT / "gpu/native/GaokunSmallBufViewCache.h", mm_dir / "GaokunSmallBufViewCache.h")

    # 1. Include GaokunSmallBufViewCache.h right beside GaokunAirCache.h.
    mm_txt = _must_replace(
        mm_txt,
        '#include "GaokunAirCache.h"\n',
        '#include "GaokunAirCache.h"\n#include "GaokunSmallBufViewCache.h"\n',
        "include GaokunSmallBufViewCache.h",
    )

    # 2. Add runtime kill-switch NM_V2_SMALL_VIEW_CACHE=0 (default ON) next to nm_v2_fast_ro_dealloc_enabled.
    old_toggle = """static inline BOOL nm_v2_fast_ro_dealloc_enabled(void) {
    static BOOL sEn = YES;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        const char *e = getenv("NM_V2_FAST_RO_DEALLOC");
        if (e && e[0] == '0') sEn = NO;
    });
    return sEn;
}"""
    new_toggle = old_toggle + """
static inline BOOL nm_v2_small_view_cache_enabled(void) {
    static BOOL sEn = YES;
    static dispatch_once_t sOnce;
    dispatch_once(&sOnce, ^{
        const char *e = getenv("NM_V2_SMALL_VIEW_CACHE");
        if (e && e[0] == '0') sEn = NO;
    });
    return sEn;
}"""
    mm_txt = _must_replace(mm_txt, old_toggle, new_toggle, "nm_v2_small_view_cache_enabled toggle")

    # 3. Add bounded idle small-buffer view cache ivar and helper declarations on NMV2DeviceState.
    mm_txt = _must_replace(
        mm_txt,
        "    std::vector<NMV2PendingSmallSlice> _pendingSmallBufSlices;\n"
        "    std::atomic<bool> _hasPendingSmallSlices;\n",
        "    std::vector<NMV2PendingSmallSlice> _pendingSmallBufSlices;\n"
        "    gaokun::SmallBufViewCache<NMV2PendingSmallSlice> _idleSmallBufViews;\n"
        "    std::atomic<bool> _hasPendingSmallSlices;\n",
        "NMV2DeviceState _idleSmallBufViews ivar",
    )
    mm_txt = _must_replace(
        mm_txt,
        "- (void)_purgeSmallBufferSlabsForFault:(BOOL)faulted;\n",
        "- (BOOL)_popIdleSmallBufViewBytes:(uint64_t)bucketBytes\n"
        "                          outSlab:(NMV2SmallBufferSlab *__autoreleasing *)outSlab\n"
        "                           outRes:(NmV2ResourceInfo *)outRes\n"
        "                        outOffset:(uint64_t *)outOffset;\n"
        "- (BOOL)_tryCacheSmallBufView:(NMV2SmallBufferSlab *)slab\n"
        "                          res:(const NmV2ResourceInfo &)res\n"
        "                       offset:(uint64_t)offset\n"
        "                         size:(uint64_t)size;\n"
        "- (void)_purgeSmallBufferSlabsForFault:(BOOL)faulted;\n",
        "NMV2DeviceState idle small-buf view method decls",
    )

    # 4. Implement _popIdleSmallBufViewBytes:, _tryCacheSmallBufView:, and drain in _purgeSmallBufferSlabsForFault:.
    old_purge = """- (void)_purgeSmallBufferSlabsForFault:(BOOL)faulted {
    __attribute__((objc_precise_lifetime)) NSArray<NMV2SmallBufferSlab *> *evicted = nil;
    __attribute__((objc_precise_lifetime)) NMV2ShaderBinarySlab *oldShaderSlab = nil;
    __attribute__((objc_precise_lifetime)) NMV2StateSegmentSlab *oldSdsSlab = nil;
    std::unordered_multimap<uint64_t, NMV2SdsCacheEntry> oldSdsDedup;
    NMV2_LOCK_RAW(_smallBufLock) {
        if (faulted) {
            _smallBufEpoch += 1ULL;
            _smallBufEpochAtomic.store(_smallBufEpoch, std::memory_order_release);
            oldShaderSlab = _curShaderSlab;
            _curShaderSlab = nil;
            oldSdsSlab = _curSdsSlab;
            _curSdsSlab = nil;
            oldSdsDedup.swap(_sdsDedup);
        }
        if (_idleSmallBufSlabs.count > 0) {
            evicted = [_idleSmallBufSlabs copy];
            [_idleSmallBufSlabs removeAllObjects];
        }
    }
    oldSdsDedup.clear();
    oldSdsSlab = nil;
    evicted = nil;
    oldShaderSlab = nil;
}"""
    new_purge = """- (BOOL)_popIdleSmallBufViewBytes:(uint64_t)bucketBytes
                          outSlab:(NMV2SmallBufferSlab *__autoreleasing *)outSlab
                           outRes:(NmV2ResourceInfo *)outRes
                        outOffset:(uint64_t *)outOffset {
    if (outSlab) *outSlab = nil;
    if (outRes) *outRes = NmV2ResourceInfo{};
    if (outOffset) *outOffset = 0ULL;
    if (!_dev || !nm_v2_small_view_cache_enabled()) return NO;
    std::vector<NMV2PendingSmallSlice> stale;
    NMV2PendingSmallSlice hit{};
    BOOL found = NO;
    NMV2_LOCK_RAW(_smallBufLock) {
        while (!_smallBufClosing && _idleSmallBufViews.pop(bucketBytes, hit)) {
            if (hit.slab && hit.slab->_epoch == _smallBufEpoch &&
                hit.res.token_id != 0 && hit.res.cpu_ptr != nullptr) {
                found = YES;
                break;
            }
            stale.push_back(std::move(hit));
            hit = NMV2PendingSmallSlice{};
        }
    }
    for (const NMV2PendingSmallSlice &s : stale) {
        if (s.res.token_id != 0) {
            uint32_t stCode = NM_V2_DESTROY_FREED;
            (void)nm_v2_resource_destroy_ex(_dev, s.res.token_id, s.res.token_generation,
                                            s.res.token_kind, s.res.token_flags, &stCode);
            if (s.slab) {
                if (stCode == NM_V2_DESTROY_FREED) {
                    [self _returnSmallBufferSliceToSlab:s.slab offset:s.offset size:s.size];
                } else {
                    [self _deferSmallBufferSliceRetireSlab:s.slab res:s.res offset:s.offset size:s.size];
                }
            }
        }
    }
    stale.clear();
    if (!found) return NO;
    if (outSlab) *outSlab = hit.slab;
    if (outRes) *outRes = hit.res;
    if (outOffset) *outOffset = hit.offset;
    return YES;
}

- (BOOL)_tryCacheSmallBufView:(NMV2SmallBufferSlab *)slab
                          res:(const NmV2ResourceInfo &)res
                       offset:(uint64_t)offset
                         size:(uint64_t)size {
    if (!_dev || !slab || res.token_id == 0 || !res.cpu_ptr ||
        !nm_v2_small_view_cache_enabled() ||
        gaokun::smallBufViewBucketIndex(size) < 0) {
        return NO;
    }
    // 0-trap retired-lease check strictly OUTSIDE `_smallBufLock`.
    uint32_t reusable = 0u;
    const int32_t rc = nm_v2_resource_try_retire_for_reuse(
        _dev, res.token_id, res.token_generation, res.token_kind, res.token_flags, &reusable);
    if (rc != NM_V2_OK || reusable == 0u) return NO;

    std::vector<NMV2PendingSmallSlice> evictedViews;
    BOOL cached = NO;
    NMV2_LOCK_RAW(_smallBufLock) {
        if (!_smallBufClosing && slab->_epoch == _smallBufEpoch) {
            cached = _idleSmallBufViews.push(size, NMV2PendingSmallSlice{slab, res, offset, size}, evictedViews)
                ? YES : NO;
        }
    }
    for (const NMV2PendingSmallSlice &v : evictedViews) {
        if (v.res.token_id != 0) {
            uint32_t stCode = NM_V2_DESTROY_FREED;
            (void)nm_v2_resource_destroy_ex(_dev, v.res.token_id, v.res.token_generation,
                                            v.res.token_kind, v.res.token_flags, &stCode);
            if (v.slab) {
                if (stCode == NM_V2_DESTROY_FREED) {
                    [self _returnSmallBufferSliceToSlab:v.slab offset:v.offset size:v.size];
                } else {
                    [self _deferSmallBufferSliceRetireSlab:v.slab res:v.res offset:v.offset size:v.size];
                }
            }
        }
    }
    evictedViews.clear();
    return cached;
}

- (void)_purgeSmallBufferSlabsForFault:(BOOL)faulted {
    std::vector<NMV2PendingSmallSlice> droppedViews;
    __attribute__((objc_precise_lifetime)) NSMutableArray<NMV2SmallBufferSlab *> *evicted = nil;
    __attribute__((objc_precise_lifetime)) NMV2ShaderBinarySlab *oldShaderSlab = nil;
    __attribute__((objc_precise_lifetime)) NMV2StateSegmentSlab *oldSdsSlab = nil;
    std::unordered_multimap<uint64_t, NMV2SdsCacheEntry> oldSdsDedup;
    NMV2_LOCK_RAW(_smallBufLock) {
        _idleSmallBufViews.drainAll(droppedViews);
        if (faulted) {
            _smallBufEpoch += 1ULL;
            _smallBufEpochAtomic.store(_smallBufEpoch, std::memory_order_release);
            oldShaderSlab = _curShaderSlab;
            _curShaderSlab = nil;
            oldSdsSlab = _curSdsSlab;
            _curSdsSlab = nil;
            oldSdsDedup.swap(_sdsDedup);
        }
    }
    // Destroy cached view tokens strictly OUTSIDE `_smallBufLock` and return their slices so
    // any newly-empty slabs are also reclaimed below.
    for (const NMV2PendingSmallSlice &v : droppedViews) {
        uint32_t stCode = NM_V2_DESTROY_FREED;
        if (_dev && v.res.token_id != 0) {
            (void)nm_v2_resource_destroy_ex(_dev, v.res.token_id, v.res.token_generation,
                                            v.res.token_kind, v.res.token_flags, &stCode);
        }
        if (v.slab) {
            if (stCode == NM_V2_DESTROY_FREED) {
                [self _returnSmallBufferSliceToSlab:v.slab offset:v.offset size:v.size];
            } else {
                [self _deferSmallBufferSliceRetireSlab:v.slab res:v.res offset:v.offset size:v.size];
            }
        }
    }
    droppedViews.clear();
    NMV2_LOCK_RAW(_smallBufLock) {
        if (_idleSmallBufSlabs.count > 0) {
            evicted = [_idleSmallBufSlabs mutableCopy];
            [_idleSmallBufSlabs removeAllObjects];
        }
    }
    oldSdsDedup.clear();
    oldSdsSlab = nil;
    evicted = nil;
    oldShaderSlab = nil;
}"""
    mm_txt = _must_replace(mm_txt, old_purge, new_purge, "NMV2DeviceState idle small-buf view methods & purge")

    # 5. Drain _idleSmallBufViews in -[NMV2DeviceState dealloc] BEFORE dropping slabs.
    old_dealloc_drain = """        pendingSmall.swap(_pendingSmallBufSlices);
        _hasPendingSmallSlices.store(false, std::memory_order_release);"""
    new_dealloc_drain = """        pendingSmall.swap(_pendingSmallBufSlices);
        _idleSmallBufViews.drainAll(pendingSmall);
        _hasPendingSmallSlices.store(false, std::memory_order_release);"""
    mm_txt = _must_replace(mm_txt, old_dealloc_drain, new_dealloc_drain, "NMV2DeviceState dealloc drain _idleSmallBufViews")

    # 6. Wire small-slab view-token reuse into -[NMV2Buffer dealloc].
    old_buf_dealloc = """    if (_smallSlab) {
        // nm03 P0-3: Dual-gate small-buffer slab slice teardown (ObjC dealloc + 0-trap status-page retire).
        const NmV2ResourceInfo savedRes = _res;
        uint32_t sliceDestroyStatus = NM_V2_DESTROY_FREED;
        if (dev && _res.token_id != 0) {
            (void)nm_v2_resource_destroy_ex(dev, _res.token_id, _res.token_generation,
                                            _res.token_kind, _res.token_flags, &sliceDestroyStatus);
            _res.token_id = 0;
        }
        if (st) {
            if (sliceDestroyStatus == NM_V2_DESTROY_FREED) {
                [st _returnSmallBufferSliceToSlab:_smallSlab
                                           offset:_smallSliceOffset
                                             size:_smallSliceAllocSize];
            } else {
                [st _deferSmallBufferSliceRetireSlab:_smallSlab
                                                 res:savedRes
                                              offset:_smallSliceOffset
                                                size:_smallSliceAllocSize];
            }
        }
        _smallSlab = nil;
    }"""
    new_buf_dealloc = """    if (_smallSlab) {
        // nm03 P0-3 + view-token reuse: Try caching retired non-GPU-written power-of-2 buffer
        // views so subsequent <=64 KiB newBuffer calls avoid Rust `d.inner.lock()` create_view.
        BOOL reusedView = NO;
        if (st && dev && _res.token_id != 0 && _res.token_kind == NM_RES_BUFFER &&
            _res.cpu_ptr != nullptr && _childViewPinCount == 0u &&
            !_gpuEverWritten.load(std::memory_order_acquire)) {
            reusedView = [st _tryCacheSmallBufView:_smallSlab
                                               res:_res
                                            offset:_smallSliceOffset
                                              size:_smallSliceAllocSize];
            if (reusedView) {
                _res.token_id = 0;
            }
        }
        if (!reusedView) {
            const NmV2ResourceInfo savedRes = _res;
            uint32_t sliceDestroyStatus = NM_V2_DESTROY_FREED;
            if (dev && _res.token_id != 0) {
                (void)nm_v2_resource_destroy_ex(dev, _res.token_id, _res.token_generation,
                                                _res.token_kind, _res.token_flags, &sliceDestroyStatus);
                _res.token_id = 0;
            }
            if (st) {
                if (sliceDestroyStatus == NM_V2_DESTROY_FREED) {
                    [st _returnSmallBufferSliceToSlab:_smallSlab
                                               offset:_smallSliceOffset
                                                 size:_smallSliceAllocSize];
                } else {
                    [st _deferSmallBufferSliceRetireSlab:_smallSlab
                                                     res:savedRes
                                                  offset:_smallSliceOffset
                                                    size:_smallSliceAllocSize];
                }
            }
        }
        _smallSlab = nil;
    }"""
    mm_txt = _must_replace(mm_txt, old_buf_dealloc, new_buf_dealloc, "NMV2Buffer dealloc small-slab view-token caching")

    # 7. Wire power-of-2 idle view cache pop into _newOwnedBufferWithLength: (<= 64 KiB).
    old_new_small = """    if ((uint64_t)length <= kNMV2SmallBufMaxAllocBytes) {
        const uint64_t allocBytes =
            ((uint64_t)length + (kNMV2SmallBufAlign - 1ULL)) & ~(kNMV2SmallBufAlign - 1ULL);
        uint64_t sliceOff = 0ULL;
        BOOL isFresh = NO;
        NMV2SmallBufferSlab *slab = [st _allocSmallBufferSliceBytes:allocBytes
                                                          outOffset:&sliceOff
                                                           outFresh:&isFresh];
        if (slab && slab->_res.token_id != 0) {
            NmV2ResourceInfo viewInfo{};
            const int32_t vrc = nm_v2_resource_create_view(
                st->_dev, slab->_res.token_id, slab->_res.token_generation,
                slab->_res.token_kind, slab->_res.token_flags,
                NM_RES_BUFFER, sliceOff, allocBytes,
                NM_FMT_NONE, (uint32_t)allocBytes, 1u, (uint32_t)allocBytes, &viewInfo);"""
    new_new_small = """    if ((uint64_t)length <= kNMV2SmallBufMaxAllocBytes) {
        const uint64_t allocBytes = nm_v2_small_view_cache_enabled()
            ? gaokun::smallBufViewBucketBytes((uint64_t)length)
            : (((uint64_t)length + (kNMV2SmallBufAlign - 1ULL)) & ~(kNMV2SmallBufAlign - 1ULL));
        uint64_t sliceOff = 0ULL;
        BOOL isFresh = NO;
        NMV2SmallBufferSlab *slab = nil;
        NmV2ResourceInfo viewInfo{};
        if ([st _popIdleSmallBufViewBytes:allocBytes outSlab:&slab outRes:&viewInfo outOffset:&sliceOff] &&
            slab && viewInfo.token_id != 0 && viewInfo.cpu_ptr) {
            if (pointer) {
                memcpy(viewInfo.cpu_ptr, pointer, length);
            } else {
                memset(viewInfo.cpu_ptr, 0, length);
            }
            nm_v2_resource_mark_cpu_written(st->_dev, viewInfo.token_id, viewInfo.token_generation,
                                            viewInfo.token_kind, viewInfo.token_flags);
            NMV2Buffer *buf = [[NMV2Buffer alloc] init];
            buf->_device = (id<MTLDevice>)self;
            buf->_backendBox = st->_backendBox;
            buf->_res = viewInfo;
            buf->_smallSlab = slab;
            buf->_smallSliceOffset = sliceOff;
            buf->_smallSliceAllocSize = allocBytes;
            buf->_length = length;
            buf->_options = options;
            nm_v2_buf_arm_fast_getters_init(buf);
            [st _registerBufferVa:viewInfo.gpu_va length:length res:viewInfo owner:buf];
            return buf;
        }
        slab = [st _allocSmallBufferSliceBytes:allocBytes
                                     outOffset:&sliceOff
                                      outFresh:&isFresh];
        if (slab && slab->_res.token_id != 0) {
            viewInfo = NmV2ResourceInfo{};
            const int32_t vrc = nm_v2_resource_create_view(
                st->_dev, slab->_res.token_id, slab->_res.token_generation,
                slab->_res.token_kind, slab->_res.token_flags,
                NM_RES_BUFFER, sliceOff, allocBytes,
                NM_FMT_NONE, (uint32_t)allocBytes, 1u, (uint32_t)allocBytes, &viewInfo);"""
    mm_txt = _must_replace(mm_txt, old_new_small, new_new_small, "_newOwnedBufferWithLength small-slab view-token cache pop")

    return mm_txt
