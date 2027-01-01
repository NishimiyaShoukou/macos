// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan unit test suite for SC8280XP DPU 8.0 single-pipe source-split
// SSPP_DMA3 hardware cursor engine (GaokunDpuCursor.h) and DPU coexistence.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>

#include "GaokunDpuCursor.h"
#include "GaokunDpuProbe.h"
#include "GaokunDsiProbe.h"
#include "GaokunDpuPacked.h"
#include "GaokunDpuUbwcRot.h"
#include "GaokunDpuPcc.h"

namespace cur = gaokun::dpu_cursor;

// Compile-time SSoT parity & Stage-2 CB126 proven-mapped carveout checks.
static_assert(cur::kMdss0Base == GaokunDpuProbe::kMdss0Base);
static_assert(cur::kDpu0Base == GaokunDpuProbe::kDpu0Base);
static_assert(cur::kCtl0Base == GaokunDpuProbe::kCtlBase);
static_assert(cur::kCtlFlushOff == GaokunDpuProbe::kCtlFlushRegOff);
static_assert(cur::kCtlFetchPipeOff == GaokunDpuProbe::kCtlFetchPipeOff);
static_assert(cur::kSlotPa[0] == 0xc81c0000U && cur::kSlotPa[1] == 0xc81e0000U);
static_assert(cur::kSlotPa[0] >=
              gaokun::dpu_ubwc_rot::fullUbwcBase(0U) + gaokun::ubwc4::kGaokunLandscapeLayout.totalBytes16K);
static_assert(cur::kSlotPa[0] >=
              gaokun::dpu_ubwc_rot::fullUbwcBase(1U) + gaokun::ubwc4::kGaokunLandscapeLayout.totalBytes16K);
static_assert(cur::kSlotPa[0] >=
              gaokun::dpu_ubwc_rot::fullUbwcBase(1U) + gaokun::ubwc4::kGaokunPortraitLayout.totalBytes16K);
static_assert(cur::kSlotPa[0] >= gaokun::packed::plane(2U));
static_assert(cur::kSlotPa[0] >= GaokunDsiProbe::kCarveoutBase + 1600U * 2560U * 4U);
static_assert(cur::kSlotPa[1] + cur::kSlotBytes == 0xc8200000U &&
              cur::kSlotPa[1] + cur::kSlotBytes <= GaokunDsiProbe::kCarveoutEnd);
static_assert((cur::kAllowedFlushMask & gaokun::dpu_pcc::kCtlFlushDsppBit) == 0U);
static_assert((cur::kAllowedFlushMask & (0x3U | (1U << 24) | (1U << 31))) == 0U);

struct FakeMdss {
    uint32_t hwVer = cur::kExpectedMdssVer;
    bool map(uint32_t, uint32_t) { return true; }
    uint32_t read(uint32_t off) const { return off == 0U ? hwVer : 0U; }
};

struct FakeDpu {
    std::map<uint32_t, uint32_t> regs;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    uint32_t deniedWrites = 0U;
    uint32_t barriers = 0U;
    bool enforceAllowlist = true;

    FakeDpu() { resetBoot(); }

    void resetBoot() {
        regs.clear();
        writes.clear();
        deniedWrites = 0U;
        barriers = 0U;

        // Exact Batch 84 live SC8280XP UEFI boot register snapshot.
        regs[cur::kCtl0Base + cur::kCtlTopOff]          = 0xf0000000U;
        regs[cur::kCtl0Base + cur::kCtlIntfActiveOff]   = cur::kExpectedIntfActive;
        regs[cur::kCtl0Base + cur::kCtlDscActiveOff]    = cur::kExpectedDscActive;
        regs[cur::kCtl0Base + cur::kCtlFetchPipeOff]    = cur::kExpectedVigFetch;
        regs[cur::kCtl0Base + cur::kCtlLayer0Off]       = 0x01000005U;
        regs[cur::kCtl0Base + cur::kCtlLayer1Off]       = 0x01000028U;
        regs[cur::kCtl0Base + cur::kCtlLayerExt2Off[0]] = 0x00000000U;
        regs[cur::kCtl0Base + cur::kCtlLayerExt2Off[1]] = 0x00000000U;
        regs[cur::kCtl0Base + cur::kCtlFlushOff]        = 0x00000000U;

        // MDP_TOP INTR_STATUS: normal vsync + PP done (BIT 29|27|9|8), zero underruns (BIT 26|28 = 0).
        regs[cur::kMdpIntrStatusOff]  = 0x28000300U;
        regs[cur::kMdpIntr2StatusOff] = 0x00000200U;

        // LM_0 left (op=0), LM_1 right (op=0x80000000 SPLIT_LEFT_RIGHT), 800x2560 each,
        // UEFI pre-initialized BLEND3..5 = 0x400 / 0x00ff0000.
        regs[cur::kLmBase[0] + cur::kLmOpModeOff]  = 0x00000000U;
        regs[cur::kLmBase[1] + cur::kLmOpModeOff]  = 0x80000000U;
        regs[cur::kLmBase[0] + cur::kLmOutSizeOff] = cur::kExpectedLmOutSize;
        regs[cur::kLmBase[1] + cur::kLmOutSizeOff] = cur::kExpectedLmOutSize;
        for (unsigned s = 0U; s < 2U; ++s) {
            regs[cur::kLmBase[s] + cur::kLmBlendOpOff]    = cur::kBlendOpOpaqueBoot;
            regs[cur::kLmBase[s] + cur::kLmBlendConstOff] = cur::kConstAlphaOpaque;
        }

        // VIG0 (OUT_XY=0) & VIG1 (OUT_XY=0x320=800) boot desktop scanout registers.
        constexpr uint32_t half = (2560U << 16) | 800U;
        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = GaokunDpuProbe::kVigBase + i * GaokunDpuProbe::kSsppStride;
            regs[b + GaokunDpuProbe::kSsppSrc0AddrOff] = 0xc6200000U;
            regs[b + GaokunDpuProbe::kSsppSrcXyOff]    = i * 800U;
            regs[b + GaokunDpuProbe::kSsppOutXyOff]    = i * 800U;
            regs[b + GaokunDpuProbe::kSsppSrcSizeOff]  = half;
            regs[b + GaokunDpuProbe::kSsppOutSizeOff]  = half;
            regs[b + GaokunDpuProbe::kSsppYStride0Off] = 1600U * 4U;
            regs[b + GaokunDpuProbe::kSsppSrcFmtOff]   = 0x000237ffU;
            regs[b + GaokunDpuProbe::kSsppUnpackOff]   = 0x03020001U;
            regs[b + GaokunDpuProbe::kSsppOpModeOff]   = 0x80000000U;
            regs[b + cur::kSsppFetchCfgOff]            = 0x00000087U;
            regs[b + cur::kSsppQosCtrlOff]             = 0x00000001U;
        }

        // UEFI boot SSPP_DMA3 RT QoS registers (observed verbatim on Batch 84 silicon).
        regs[cur::kCursorPipeBase + cur::kSsppUbwcStaticOff] = 0xc0000101U;
        regs[cur::kCursorPipeBase + cur::kSsppFetchCfgOff]   = 0x00000087U;
        regs[cur::kCursorPipeBase + cur::kSsppDangerLutOff]  = 0x0055aaffU;
        regs[cur::kCursorPipeBase + cur::kSsppSafeLutOff]    = 0x0000f000U;
        regs[cur::kCursorPipeBase + cur::kSsppQosCtrlOff]    = 0x00000001U;
        regs[cur::kCursorPipeBase + cur::kSsppCreqLut0Off]   = 0x44556677U;
        regs[cur::kCursorPipeBase + cur::kSsppCreqLut1Off]   = 0x00112233U;
        regs[cur::kCursorPipeBase + cur::kSsppCdpCntlOff]    = 0x00000000U;

        // INTF_1 & INTF_2 active scan state (for GaokunDpuProbe::survey).
        regs[GaokunDpuProbe::kIntf1Base + GaokunDpuProbe::kIntfStatusOff] = 1U;
        regs[GaokunDpuProbe::kIntf2Base + GaokunDpuProbe::kIntfStatusOff] = 1U;
        // DSPP_0 & DSPP_1 PCC OP (for GaokunDpuPcc coexistence).
        regs[gaokun::dpu_pcc::dsppPccBase(0U)] = 0U;
        regs[gaokun::dpu_pcc::dsppPccBase(1U)] = 0U;
    }

    bool map(uint32_t, uint32_t) { return true; }

    uint32_t read(uint32_t off) const {
        auto it = regs.find(off);
        return it == regs.end() ? 0U : it->second;
    }

    void write(uint32_t off, uint32_t val) {
        if (enforceAllowlist && !cur::cursorWriteAllowed(off, val)) {
            ++deniedWrites;
            return;
        }
        writes.push_back({off, val});
        if (off == cur::kCtl0Base + cur::kCtlFlushOff) {
            regs[off] |= val; // W1S hardware semantics
        } else {
            regs[off] = val;
        }
    }

    void barrier() { ++barriers; }
    void simulateVsyncLatch() { regs[cur::kCtl0Base + cur::kCtlFlushOff] = 0U; }
};

static uint32_t tagPixel(uint32_t x, uint32_t y, uint8_t alpha = 0xffU) {
    return (uint32_t(alpha) << 24) | ((y & 0xffU) << 16) | ((x & 0xffU) << 8) | (((x ^ y) & 0xffU));
}

static void testRotationAndPixelExactness() {
    // Non-square, non-multiple-of-16 glyph with padded stride.
    const uint32_t srcW = 53U, srcH = 37U;
    const uint64_t srcStride = 256U; // padded > 53*4=212
    std::vector<uint8_t> src(srcStride * srcH, 0U);
    for (uint32_t y = 0U; y < srcH; ++y) {
        for (uint32_t x = 0U; x < srcW; ++x) {
            const uint32_t px = tagPixel(x, y, 0x80U + ((x + y) & 0x7fU));
            memcpy(src.data() + y * srcStride + x * 4U, &px, 4U);
        }
    }

    std::vector<uint8_t> slot(cur::kSlotBytes, 0xaaU);
    uint32_t rotStride = 0U;
    const uint32_t gx = 7U, gy = 5U, gw = 29U, gh = 23U;
    assert(cur::rotate90CwBgra(slot.data(), slot.size(), rotStride,
                               src.data(), src.size(), srcStride,
                               srcW, srcH, gx, gy, gw, gh));
    assert(rotStride == cur::alignStride(gh));
    assert((rotStride & 63U) == 0U);

    // Check every rotated pixel (rx, ry) matches landscape (gx + ry, gy + gh - 1 - rx).
    for (uint32_t ry = 0U; ry < gw; ++ry) {
        for (uint32_t rx = 0U; rx < gh; ++rx) {
            uint32_t got = 0U;
            memcpy(&got, slot.data() + ry * rotStride + rx * 4U, 4U);
            const uint32_t sx = gx + ry;
            const uint32_t sy = gy + (gh - 1U - rx);
            uint32_t want = 0U;
            memcpy(&want, src.data() + sy * srcStride + sx * 4U, 4U);
            assert(got == want);
        }
    }

    // Verify max 160x160 exact fit inside 128 KiB slot.
    std::vector<uint32_t> big(cur::kMaxDim * cur::kMaxDim, 0xff112233U);
    big[0] = 0xff010203U;                                             // landscape top-left (0, 0)
    big[cur::kMaxDim - 1U] = 0xff040506U;                             // landscape top-right
    big[(cur::kMaxDim - 1U) * cur::kMaxDim] = 0xff070809U;            // landscape bottom-left
    big[(cur::kMaxDim - 1U) * cur::kMaxDim + cur::kMaxDim - 1U] = 0xff0a0b0cU; // bottom-right
    uint32_t bigStride = 0U;
    assert(cur::rotate90CwBgra(slot.data(), slot.size(), bigStride,
                               big.data(), big.size() * 4ULL, cur::kMaxDim * 4ULL,
                               cur::kMaxDim, cur::kMaxDim, 0U, 0U, cur::kMaxDim, cur::kMaxDim));
    assert(bigStride == cur::kMaxStride);
    auto rdRot = [&](uint32_t rx, uint32_t ry) {
        uint32_t v = 0U;
        memcpy(&v, slot.data() + ry * bigStride + rx * 4U, 4U);
        return v;
    };
    assert(rdRot(cur::kMaxDim - 1U, 0U) == 0xff010203U);
    assert(rdRot(cur::kMaxDim - 1U, cur::kMaxDim - 1U) == 0xff040506U);
    assert(rdRot(0U, 0U) == 0xff070809U);
    assert(rdRot(0U, cur::kMaxDim - 1U) == 0xff0a0b0cU);
}

static void testScanGlyphAndTransparentHide() {
    const uint32_t w = 128U, h = 128U;
    std::vector<uint32_t> surf(w * h, 0x00ffffffU); // alpha=0 everywhere (invisible)
    cur::GlyphBounds gb{};
    assert(cur::scanGlyphAndHash(surf.data(), surf.size() * 4ULL, w * 4ULL, w, h, gb));
    assert(gb.empty());

    // Paint a sparse 23x31 glyph at (19, 41) including straight-alpha shadow pixels like 0x06555555.
    for (uint32_t y = 41U; y < 72U; ++y) {
        for (uint32_t x = 19U; x < 42U; ++x) {
            surf[y * w + x] = (x == 19U && y == 41U) ? 0x06555555U : tagPixel(x, y, 0x2aU);
        }
    }
    cur::GlyphBounds gb2{};
    assert(cur::scanGlyphAndHash(surf.data(), surf.size() * 4ULL, w * 4ULL, w, h, gb2));
    assert(!gb2.empty());
    assert(gb2.x == 19U && gb2.y == 41U && gb2.w == 23U && gb2.h == 31U);

    // Mutate one pixel in place -> hash must change.
    surf[50U * w + 25U] ^= 1U;
    cur::GlyphBounds gb3{};
    assert(cur::scanGlyphAndHash(surf.data(), surf.size() * 4ULL, w * 4ULL, w, h, gb3));
    assert(gb3.hash != gb2.hash);
}

static void testGeometryPairGlobalEdgesAndSeamReconstruction() {
    // 1. Top-left landscape (0, 0) -> pair-global portrait px in [1536, 1600) (NO -800 subtraction!).
    auto t = cur::planLandscape(cur::kSlotPa[0], 256U, 0, 0, 0U, 0U, 64U, 64U);
    assert(t.active && !t.crossesSeam());
    assert(t.outX == 1536U && t.outY == 0U && t.w == 64U && t.h == 64U);
    assert(t.srcX == 0U && t.srcY == 0U);

    // 2. Batch 81a firstCall reproduction: r1d=(10, 10, 128, 128) -> px in [1462, 1590), py in [10, 138).
    t = cur::planLandscape(cur::kSlotPa[0], 512U, 10, 10, 0U, 0U, 128U, 128U);
    assert(t.active && t.outX == 1462U && t.outY == 10U && t.w == 128U && t.h == 128U);
    assert(t.outX >= cur::kPanelHalfW && t.outX + t.w <= cur::kPanelWidth);

    // 3. Bottom-left landscape (0, 1536) -> pair-global portrait px in [0, 64), py in [0, 64).
    t = cur::planLandscape(cur::kSlotPa[0], 256U, 0, 1536, 0U, 0U, 64U, 64U);
    assert(t.active && !t.crossesSeam());
    assert(t.outX == 0U && t.outY == 0U && t.w == 64U && t.h == 64U);
    assert(t.srcX == 0U && t.srcY == 0U);

    // 4. Negative top-left clip (-12, -8), 64x64 -> visible lx in [0, 52), ly in [0, 56) -> px in [1544, 1600).
    t = cur::planLandscape(cur::kSlotPa[0], 256U, -12, -8, 0U, 0U, 64U, 64U);
    assert(t.active && !t.crossesSeam());
    assert(t.outX == 1544U && t.outY == 0U && t.w == 56U && t.h == 52U);
    assert(t.srcX == 0U && t.srcY == 12U);

    // 5. Bottom-right clip (2540, 1580), 64x64 -> visible lx in [2540, 2560), ly in [1580, 1600).
    t = cur::planLandscape(cur::kSlotPa[0], 256U, 2540, 1580, 0U, 0U, 64U, 64U);
    assert(t.active && !t.crossesSeam());
    assert(t.outX == 0U && t.outY == 2540U && t.w == 20U && t.h == 20U);
    assert(t.srcX == 44U && t.srcY == 0U);

    // 6. Completely off-screen at all 4 edges -> hidden, zero 0-size pipes.
    assert(!cur::planLandscape(cur::kSlotPa[0], 256U, -64, 100, 0U, 0U, 64U, 64U).visible());
    assert(!cur::planLandscape(cur::kSlotPa[0], 256U, 2560, 100, 0U, 0U, 64U, 64U).visible());
    assert(!cur::planLandscape(cur::kSlotPa[0], 256U, 100, -64, 0U, 0U, 64U, 64U).visible());
    assert(!cur::planLandscape(cur::kSlotPa[0], 256U, 100, 1600, 0U, 0U, 64U, 64U).visible());

    // 7. Full end-to-end hardware source-split reconstruction across seam px=800 with non-zero glyph & negative X clip!
    const uint32_t surfW = 80U, surfH = 80U;
    std::vector<uint32_t> surf(surfW * surfH, 0U);
    const uint32_t gx = 10U, gy = 12U, gw = 40U, gh = 50U;
    for (uint32_t y = gy; y < gy + gh; ++y) {
        for (uint32_t x = gx; x < gx + gw; ++x) {
            surf[y * surfW + x] = tagPixel(x, y, 0xffU);
        }
    }
    std::vector<uint8_t> slot(cur::kSlotBytes, 0U);
    uint32_t rotStride = 0U;
    assert(cur::rotate90CwBgra(slot.data(), slot.size(), rotStride,
                               surf.data(), surf.size() * 4ULL, surfW * 4ULL,
                               surfW, surfH, gx, gy, gw, gh));

    // Place surface at panelX = -15 (clips left of glyph!), panelY = 768 (glyph ly in [780, 830) crosses seam 800!).
    const int32_t panelX = -15, panelY = 768;
    t = cur::planLandscape(cur::kSlotPa[0], rotStride, panelX, panelY, gx, gy, gw, gh);
    assert(t.active && t.crossesSeam());
    assert(t.outX == 770U && t.w == 50U && t.outY == 0U && t.h == 35U);

    // Simulate LM_0 [0, 800) + LM_1 [800, 1600) hardware source-split clipping of single SSPP_DMA3 pipe!
    uint32_t lm0Hits = 0U, lm1Hits = 0U;
    for (uint32_t dy = 0U; dy < t.h; ++dy) {
        for (uint32_t dx = 0U; dx < t.w; ++dx) {
            const uint32_t px = t.outX + dx; // pair-global X in [0, 1600)
            const uint32_t py = t.outY + dy;
            if (px < cur::kPanelHalfW) ++lm0Hits;
            else ++lm1Hits; // LM_1 renders local x = px - 800
            const uint32_t rx = t.srcX + dx;
            const uint32_t ry = t.srcY + dy;
            uint32_t scanned = 0U;
            memcpy(&scanned, slot.data() + ry * rotStride + rx * 4U, 4U);
            // Invert GaokunLandscape (px, py) = (1599 - ly, lx):
            const int32_t lx = int32_t(py);
            const int32_t ly = 1599 - int32_t(px);
            const uint32_t sx = uint32_t(lx - panelX);
            const uint32_t sy = uint32_t(ly - panelY);
            assert(scanned == surf[sy * surfW + sx]);
        }
    }
    assert(lm0Hits == 30U * 35U && lm1Hits == 20U * 35U);
}

static void testAllowlistAndDpu8Registers() {
    // Allowlist rejections: DPU 12.0 regs, VIG0, DMA2, LM_OP_MODE, LM BLEND6, DSPP, INTF, bad addr/flush.
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + 0x12cU, 0x30008U)); // DPU12 CTL_PIPE_ACTIVE forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + 0x130U, 0x3U));     // DPU12 CTL_LAYER_ACTIVE forbidden
    assert(!cur::cursorWriteAllowed(GaokunDpuProbe::kVigBase + 0x14U, cur::kSlotPa[0])); // VIG0 forbidden
    assert(!cur::cursorWriteAllowed(cur::kDma2Base + cur::kSsppSrc0AddrOff, cur::kSlotPa[0])); // DMA2 forbidden in v5!
    assert(!cur::cursorWriteAllowed(gaokun::dpu_pcc::dsppPccBase(0U), 1U)); // DSPP forbidden
    assert(!cur::cursorWriteAllowed(GaokunDpuProbe::kIntf1Base, 1U)); // INTF forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFlushOff, 0x3U)); // VIG0/1 flush forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFlushOff, 1U << 24)); // DMA2 flush forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFlushOff, 1U << 29)); // DSPP flush forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFlushOff, 1U << 31)); // INTF flush forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFlushOff, 0U)); // zero flush forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFetchPipeOff, 0x00008U)); // clearing VIG0/1 forbidden
    assert(!cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFetchPipeOff, 0x30004U)); // enabling DMA2 forbidden
    assert(!cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff, 0xc6200000U)); // GOP/UBWC addr forbidden
    assert(!cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff, 0xc8200000U)); // >= 32 MiB boundary forbidden!
    assert(!cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppSrcSizeOff, 0U)); // 0x0 size forbidden
    assert(!cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppOutXyOff, 1600U)); // outX >= 1600 forbidden
    assert(!cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppUbwcStaticOff, 0xc0000101U)); // non-zero UBWC static forbidden
    assert(!cur::cursorWriteAllowed(cur::kLmBase[0] + cur::kLmOpModeOff, 0U)); // LM_OP_MODE strictly read-only!
    assert(!cur::cursorWriteAllowed(cur::kLmBase[1] + cur::kLmOpModeOff, 0x80000000U)); // LM_OP_MODE strictly read-only!
    assert(!cur::cursorWriteAllowed(cur::kLmBase[0] + 0x0b0U, cur::kBlendOpCoverage)); // BLEND6 forbidden (v5 uses BLEND4 +0x80)
    assert(!cur::cursorWriteAllowed(cur::kLmBase[0] + cur::kLmBlendOpOff, 0x40000602U)); // DPU12 BIT(30) blend_op forbidden
    assert(!cur::cursorWriteAllowed(cur::kLmBase[0] + cur::kLmBlendConstOff, 0x03ff0000U)); // DPU12 10-bit alpha forbidden

    // Valid DPU 8.0 v5 writes accepted.
    assert(cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff, cur::kSlotPa[0]));
    assert(cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff, cur::kSlotPa[1]));
    assert(cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppOutXyOff, 1536U)); // pair-global x >= 800 allowed!
    assert(cur::cursorWriteAllowed(cur::kCursorPipeBase + cur::kSsppUbwcStaticOff, 0U));
    assert(cur::cursorWriteAllowed(cur::kLmBase[0] + cur::kLmBlendOpOff, cur::kBlendOpCoverage));
    assert(cur::cursorWriteAllowed(cur::kLmBase[1] + cur::kLmBlendOpOff, cur::kBlendOpOpaqueBoot));
    assert(cur::cursorWriteAllowed(cur::kLmBase[0] + cur::kLmBlendConstOff, cur::kConstAlphaOpaque));
    assert(cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlLayerExt2Off[0], 0x60U));
    assert(cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlLayerExt2Off[1], 0x60U));
    assert(cur::cursorWriteAllowed(cur::kCtl0Base + cur::kCtlFlushOff, cur::kAllowedFlushMask));
}

static void testControllerLifecycleDoubleBufferUnderrunAndCoexistence() {
    FakeMdss mdss;
    FakeDpu dpu;
    cur::ProbeSnapshot snap{};
    assert(cur::probeHardware(mdss, dpu, snap) && snap.capable);
    assert(snap.defaults.dangerLut == 0x0055aaffU && snap.defaults.safeLut == 0x0000f000U);
    assert(snap.defaults.creqLut0 == 0x44556677U && snap.defaults.creqLut1 == 0x00112233U);
    assert(snap.defaults.cdpCntl == 0U && snap.defaults.fetchConfig == 0x87U);
    assert(snap.defaults.savedBlendOp[0] == cur::kBlendOpOpaqueBoot &&
           snap.defaults.savedBlendOp[1] == cur::kBlendOpOpaqueBoot);
    assert(snap.defaults.bootUnderrunBits == 0U);

    // Negative probe tests: wrong MDSS ver, DMA3 busy, VIG1.OUT_XY != 800.
    mdss.hwVer = 0x90000000U;
    assert(!cur::probeHardware(mdss, dpu, snap));
    mdss.hwVer = cur::kExpectedMdssVer;
    dpu.regs[cur::kCtl0Base + cur::kCtlFetchPipeOff] = 0x30008U;
    assert(!cur::probeHardware(mdss, dpu, snap));
    dpu.resetBoot();
    dpu.regs[cur::kVig1Base + cur::kSsppOutXyOff] = 0U; // non-source-split VIG1 must fail closed!
    assert(!cur::probeHardware(mdss, dpu, snap));
    dpu.resetBoot();
    assert(cur::probeHardware(mdss, dpu, snap) && snap.capable);

    std::vector<uint8_t> slot0(cur::kSlotBytes, 0U), slot1(cur::kSlotBytes, 0U);
    volatile void *slots[2] = {slot0.data(), slot1.data()};

    cur::Controller ctrl{};
    ctrl.defaults = snap.defaults;

    std::vector<uint32_t> arrow(64U * 64U, 0U);
    for (uint32_t i = 0U; i < 32U; ++i) arrow[i * 64U + i] = 0xffffffffU;
    const int surfTokenA = 1;

    // 1. Show in top-left landscape (100, 100) -> pair-global px=1468 (LM_1 half!), symmetric LM_0/LM_1 EXT2!
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 100, 100) == cur::UpdateStatus::Ok);
    assert(dpu.deniedWrites == 0U);
    assert(ctrl.shows == 1U && ctrl.rots == 1U && ctrl.moves == 0U && ctrl.queuedSlot == 0U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFetchPipeOff) == (0x30000U | cur::kCursorFetchBit));
    // Symmetric CTL_LAYER_EXT2 on BOTH LM_0 and LM_1 (DMA3 bits [7:4] = 6 -> 0x60)!
    assert((dpu.read(cur::kCtl0Base + cur::kCtlLayerExt2Off[0]) & cur::kCtlExt2Mask) == 0x60U);
    assert((dpu.read(cur::kCtl0Base + cur::kCtlLayerExt2Off[1]) & cur::kCtlExt2Mask) == 0x60U);
    // Both LM_0 & LM_1 BLEND4 (+0x80) programmed for straight-alpha coverage; LM_OP_MODE untouched!
    assert(dpu.read(cur::kLmBase[0] + cur::kLmBlendOpOff) == cur::kBlendOpCoverage);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmBlendOpOff) == cur::kBlendOpCoverage);
    assert(dpu.read(cur::kLmBase[0] + cur::kLmBlendConstOff) == cur::kConstAlphaOpaque);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmBlendConstOff) == cur::kConstAlphaOpaque);
    assert(dpu.read(cur::kLmBase[0] + cur::kLmOpModeOff) == 0x00000000U);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmOpModeOff) == 0x80000000U);
    // SSPP_DMA3 pair-global OUT_XY, cleared UBWC_STATIC, preserved UEFI QoS!
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppOutXyOff) == ((100U << 16) | 1468U));
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppUbwcStaticOff) == 0U);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppDangerLutOff) == 0x0055aaffU);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppCreqLut0Off) == 0x44556677U);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppCreqLut1Off) == 0x00112233U);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppCdpCntlOff) == 0U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kStageFlush);
    dpu.simulateVsyncLatch();

    // 2. Pure move -> ZERO re-rotation, ONLY OUT_XY + SSPP_DMA3 pipe flush (no LM/CTL flush!).
    dpu.writes.clear();
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 200, 120) == cur::UpdateStatus::Ok);
    assert(ctrl.rots == 1U && ctrl.moves == 1U && ctrl.queuedSlot == 0U);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppOutXyOff) == ((200U << 16) | 1448U));
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kPipeFlushBit);
    assert(dpu.writes.size() == 2U); // OUT_XY + CTL_FLUSH only!
    dpu.simulateVsyncLatch();

    // 3. Move across center seam (panelY = 785 -> px in [783, 815)): STILL ONLY OUT_XY + pipe flush!
    dpu.writes.clear();
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 200, 785) == cur::UpdateStatus::Ok);
    assert(ctrl.splitHits == 1U && ctrl.rots == 1U);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppOutXyOff) == ((200U << 16) | 783U));
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFetchPipeOff) == 0x30008U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kPipeFlushBit);
    assert(dpu.writes.size() == 2U); // Hardware source-split crosses seam with ZERO LM/CTL reprogramming!
    dpu.simulateVsyncLatch();

    // 4. COEXISTENCE CHECK while SSPP_DMA3 is active (CTL_FETCH_PIPE_ACTIVE == 0x30008)!
    GaokunDpuProbe::Survey probeSurvey{};
    const char *probeRes = GaokunDpuProbe::survey(mdss, dpu, probeSurvey);
    assert(strcmp(probeRes, "ready") == 0 && probeSurvey.splitValid);
    gaokun::dpu_pcc::ProbeSnapshot pccSnap{};
    assert(gaokun::dpu_pcc::probeHardware(mdss, dpu, pccSnap) && pccSnap.topologyOk);
    assert(gaokun::dpu_pcc::Controller::topologyMatches(dpu));
    // Verify DMA0 (bit 0) or VIG2 (bit 18) is STILL strictly rejected!
    dpu.regs[cur::kCtl0Base + cur::kCtlFetchPipeOff] = 0x30001U;
    assert(!gaokun::dpu_pcc::Controller::topologyMatches(dpu));
    GaokunDpuProbe::Survey badSurvey{};
    (void)GaokunDpuProbe::survey(mdss, dpu, badSurvey);
    assert(!badSurvey.splitValid);
    dpu.regs[cur::kCtl0Base + cur::kCtlFetchPipeOff] = 0x30008U;

    // 5. In-place glyph redraw into SAME surface pointer after VSync latched -> switches slot 0 -> slot 1!
    arrow[10U * 64U + 5U] = 0xff00ff00U;
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 200, 785) == cur::UpdateStatus::Ok);
    assert(ctrl.rots == 2U && ctrl.scannedSlot == 0U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff) == cur::kSlotPa[1]);
    // CTL_FLUSH still pending with scannedSlot=0 AND queuedSlot=1 -> BOTH slots busy!
    // MUST return DeferredBusy without overwriting either slot or hiding the cursor!
    const auto slot0Snap = slot0;
    const auto slot1Snap = slot1;
    arrow[10U * 64U + 6U] = 0xffff0000U;
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 200, 785) == cur::UpdateStatus::DeferredBusy);
    assert(ctrl.rots == 2U && ctrl.busyDefers == 1U && ctrl.current.visible());
    assert(ctrl.scannedSlot == 0U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
    assert(slot0 == slot0Snap && slot1 == slot1Snap);
    // Simulate VSync latch -> next glyph change advances scannedSlot=1 and writes slot 0!
    dpu.simulateVsyncLatch();
    arrow[10U * 64U + 7U] = 0xff0000ffU;
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 200, 785) == cur::UpdateStatus::Ok);
    assert(ctrl.rots == 3U && ctrl.scannedSlot == 1U && ctrl.queuedSlot == 0U);
    assert(dpu.read(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff) == cur::kSlotPa[0]);
    dpu.simulateVsyncLatch();

    // 6. Hide -> cleanly detaches SSPP_DMA3 and restores exact UEFI boot BLEND4 (0x400/0x00ff0000)!
    assert(ctrl.hide(dpu));
    assert(ctrl.hides == 1U && !ctrl.current.visible());
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFetchPipeOff) == 0x30000U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlLayerExt2Off[0]) == 0U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlLayerExt2Off[1]) == 0U);
    assert(dpu.read(cur::kLmBase[0] + cur::kLmBlendOpOff) == cur::kBlendOpOpaqueBoot);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmBlendOpOff) == cur::kBlendOpOpaqueBoot);
    assert(dpu.read(cur::kLmBase[0] + cur::kLmBlendConstOff) == cur::kConstAlphaOpaque);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmBlendConstOff) == cur::kConstAlphaOpaque);
    assert(dpu.read(cur::kLmBase[0] + cur::kLmOpModeOff) == 0x00000000U);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmOpModeOff) == 0x80000000U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kStageFlush);
    dpu.simulateVsyncLatch();

    // 7. Re-show same glyph after hide -> zero re-rotation, re-attaches cleanly.
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 100, 1400) == cur::UpdateStatus::Ok);
    assert(ctrl.rots == 3U && ctrl.shows == 2U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFetchPipeOff) == 0x30008U);
    dpu.simulateVsyncLatch();

    // 8. Fail-safe INTF_2 underrun guard (MDP_INTR_STATUS BIT(28)): MUST auto-detach DMA3,
    //    restore UEFI BLEND4 + EXT2 + FETCH_PIPE_ACTIVE, flush kStageFlush, and latch faultLatched!
    dpu.regs[cur::kMdpIntrStatusOff] |= (1U << 28);
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 150, 1400) == cur::UpdateStatus::Failed);
    assert(ctrl.faultLatched && ctrl.underrunFaults == 1U && ctrl.errs == 1U && ctrl.fallbacks == 1U);
    assert((ctrl.lastUnderrunIntr & (1U << 28)) != 0U);
    assert(!ctrl.current.visible());
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFetchPipeOff) == 0x30000U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlLayerExt2Off[0]) == 0U);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlLayerExt2Off[1]) == 0U);
    assert(dpu.read(cur::kLmBase[0] + cur::kLmBlendOpOff) == cur::kBlendOpOpaqueBoot);
    assert(dpu.read(cur::kLmBase[1] + cur::kLmBlendOpOff) == cur::kBlendOpOpaqueBoot);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kStageFlush);
    // Subsequent update remains latched with zero MMIO writes; post-fault hide is idempotent no-op.
    dpu.writes.clear();
    assert(ctrl.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                       64U, 64U, 160, 1400) == cur::UpdateStatus::Failed);
    const uint32_t fbBeforeHide = ctrl.fallbacks;
    assert(ctrl.hide(dpu));
    assert(ctrl.fallbacks == fbBeforeHide && dpu.writes.empty() && dpu.deniedWrites == 0U);

    // 9. Runtime topology fault latch: corrupt CTL_INTF_ACTIVE -> refuses writes cleanly.
    dpu.resetBoot();
    cur::Controller ctrl2{};
    assert(cur::probeHardware(mdss, dpu, snap) && snap.capable);
    ctrl2.defaults = snap.defaults;
    dpu.writes.clear();
    dpu.regs[cur::kCtl0Base + cur::kCtlIntfActiveOff] = 0U;
    assert(ctrl2.update(dpu, slots, &surfTokenA, arrow.data(), arrow.size() * 4ULL, 64U * 4ULL,
                        64U, 64U, 150, 1400) == cur::UpdateStatus::Failed);
    assert(ctrl2.faultLatched && ctrl2.errs == 1U && ctrl2.fallbacks == 1U && dpu.writes.empty());
}

static void testSwapClassifierAndLayer1Validation() {
    using SK = cur::SwapKind;

    // Legacy 1-layer mode / post-fault-latch (hwCursorEnabled = false):
    assert(cur::classifySwap(1U, 0U, 0U, true, false, false, false, false) == SK::Layer0Only);
    assert(cur::classifySwap(3U, 0U, 0U, true, true, false, false, false) == SK::Reject);
    assert(cur::classifySwap(2U, 0U, 0U, false, true, false, false, false) == SK::Reject);
    assert(!cur::swapIsBlank(cur::classifySwap(2U, 0U, 0U, false, true, false, false, false)));
    assert(cur::classifySwap(2U, 2U, 0U, false, false, false, false, false) == SK::Reject);
    assert(!cur::swapIsBlank(cur::classifySwap(2U, 2U, 0U, false, false, false, false, false)));
    assert(cur::classifySwap(0x80000002U, 0x80000002U, 0xff000000U, false, false, false, false, false) == SK::Reject);
    assert(cur::classifySwap(1U, 1U, 0U, false, false, false, false, false) == SK::Blank);
    assert(cur::classifySwap(3U, 3U, 0U, false, false, false, false, false) == SK::Blank);
    assert(cur::classifySwap(0x80000001U, 0x80000001U, 0xff000000U, false, false, false, false, false) == SK::Blank);
    assert(cur::classifySwap(0x80000000U, 0x80000000U, 0xff000000U, false, false, false, false, false) == SK::Blank);

    // 2-layer HW cursor mode (hwCursorEnabled = true):
    assert(cur::classifySwap(1U, 0U, 0U, true, false, false, false, true) == SK::Layer0Only);
    assert(cur::classifySwap(3U, 0U, 0U, true, true, false, false, true) == SK::Layer0AndCursorShow);
    assert(cur::classifySwap(3U, 2U, 0U, true, false, false, false, true) == SK::Layer0AndCursorHide);
    assert(cur::classifySwap(2U, 0U, 0U, false, true, false, false, true) == SK::CursorOnlyShow);
    assert(cur::classifySwap(2U, 2U, 0U, false, false, false, false, true) == SK::CursorOnlyHide);
    assert(!cur::swapIsBlank(SK::CursorOnlyHide));
    assert(cur::swapIsCursorOnly(SK::CursorOnlyHide));
    assert(cur::classifySwap(1U, 1U, 0U, false, false, false, false, true) == SK::Blank);
    assert(cur::classifySwap(3U, 3U, 0U, false, false, false, false, true) == SK::Blank);
    assert(cur::classifySwap(3U, 1U, 0U, false, true, false, false, true) == SK::BlankAndCursorShow);
    assert(cur::classifySwap(0x80000003U, 0x80000000U, 0xff000000U, true, true, false, false, true) == SK::Layer0AndCursorShow);
    assert(cur::classifySwap(0x80000003U, 0x80000000U, 0xff112233U, true, true, false, false, true) == SK::Reject);
    assert(cur::classifySwap(7U, 0U, 0U, true, true, true, false, true) == SK::Reject);
    assert(cur::classifySwap(2U, 0U, 0U, false, false, false, false, true) == SK::CursorOnlyHide);
    assert(cur::classifySwap(3U, 0U, 0U, true, false, false, false, true) == SK::Layer0AndCursorHide);
    assert(cur::classifySwap(3U, 1U, 0U, false, false, false, false, true) == SK::Blank);
    assert(cur::classifySwap(2U, 2U, 0U, false, true, false, false, true) == SK::Reject);
    assert(cur::classifySwap(1U, 0U, 0U, true, true, false, false, true) == SK::Reject);

    // Layer 1 surface & geometry validation (max kMaxDim = 160x160).
    assert(cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                       0, 0, 0, 0, -12, -8, 0, 0));
    assert(cur::validateLayer1Geometry(160, 160, 640, 102400, 102400, cur::kFourccBgra, 0,
                                       0, 0, 160, 160, 100, 200, 160, 160));
    assert(cur::validateLayer1Geometry(128, 128, 512, 65536, 65536, cur::kFourccBgra, 0,
                                       10, 0, 118, 128, 0, 20, 118, 128));
    assert(cur::validateLayer1Geometry(128, 128, 512, 65536, 65536, cur::kFourccBgra, 0,
                                       0, 16, 128, 112, 200, 0, 128, 112));
    assert(cur::validateLayer1Geometry(128, 128, 512, 65536, 65536, cur::kFourccBgra, 0,
                                       0, 0, 48, 60, 2512, 1540, 48, 60));
    // Reject >160, non-BGRA, planar, scaled, out-of-bounds crop, negative extents, excessive stride.
    assert(!cur::validateLayer1Geometry(161, 64, 161 * 4, 161 * 4 * 64, 161 * 4 * 64, cur::kFourccBgra, 0,
                                        0, 0, 0, 0, 0, 0, 0, 0)); // >160
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, 0x52476841U, 0,
                                        0, 0, 64, 64, 0, 0, 64, 64)); // RGhA rejected
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, 0x26424741U, 1,
                                        0, 0, 64, 64, 0, 0, 64, 64)); // &BGA rejected
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 1,
                                        0, 0, 64, 64, 0, 0, 64, 64)); // planar rejected
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        0, 0, 64, 64, 0, 0, 128, 128)); // scaled rejected
    assert(!cur::validateLayer1Geometry(64, 64, 65536, 65536ULL * 64, 65536ULL * 64, cur::kFourccBgra, 0,
                                        0, 0, 64, 64, 0, 0, 64, 64)); // excessive stride
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        1, 0, 64, 64, 0, 0, 64, 64)); // srcX+srcW > surfW
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        0, 4, 64, 64, 0, 0, 64, 64)); // srcY+srcH > surfH
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        0, 0, 0, 0, 0, 0, -64, 64)); // negative dstW
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        0, 0, 0, 0, 0, 0, 64, -1)); // negative dstH
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        0, 0, 0, 0, 0, 0, 64, 64)); // srcW=0 with dstW!=0
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        0, 0, 32, 64, 0, 0, 64, 64)); // mismatched srcW/dstW
    assert(!cur::validateLayer1Geometry(64, 64, 256, 16384, 16384, cur::kFourccBgra, 0,
                                        1, 0, 0, 0, 0, 0, 0, 0)); // non-zero origin on zeroed rect

    // Batch 72a hard safety invariant: guard Layer 0 up to 512x512!
    assert(!cur::layer0RectSafeForCursorMode(128, 128, 128, 128, 2560, 1600, 0));
    assert(!cur::layer0RectSafeForCursorMode(512, 512, 512, 512, 2560, 1600, 0));
    assert(!cur::layer0RectSafeForCursorMode(640, 480, 640, 480, 2560, 1600, 0));
    assert(cur::layer0RectSafeForCursorMode(2560, 1600, 2560, 1600, 2560, 1600, 1));
    assert(cur::layer0RectSafeForCursorMode(5120, 3200, 2560, 1600, 2560, 1600, 2));
    assert(cur::layer0RectSafeForCursorMode(1920, 1200, 2560, 1600, 2560, 1600, 0));
    assert(cur::layer0RectSafeForCursorMode(1920, 1080, 2560, 1440, 2560, 1600, 0));
}

static void testEdgeCroppedAndSameVblankCoalescing() {
    FakeDpu dpu;
    cur::Controller ctrl;
    std::vector<uint8_t> slot0(cur::kSlotBytes, 0U), slot1(cur::kSlotBytes, 0U);
    volatile void *slots[2] = {slot0.data(), slot1.data()};

    // 128x128 surface with opaque glyph in [4, 24) x [6, 36).
    std::vector<uint32_t> surf(128U * 128U, 0U);
    for (uint32_t y = 6U; y < 36U; ++y)
        for (uint32_t x = 4U; x < 24U; ++x)
            surf[y * 128U + x] = (0xffU << 24) | ((y & 0xffU) << 16) | ((x & 0xffU) << 8) | 0x5aU;
    int tok = 7;

    // 1. Edge-clipped cursor at left edge: surface (0,0) at panel (-10, 20),
    //    kern_SwapSetLayer passes r1s=(10,0,118,128), r1d=(0,20,118,128).
    assert(ctrl.updateCropped(dpu, slots, &tok, surf.data(), surf.size() * 4ULL, 128U * 4ULL,
                              128U, 128U, 10U, 0U, 118U, 128U, -10, 20, /*deferFlush=*/true) ==
           cur::UpdateStatus::Ok);
    assert(ctrl.rots == 1U && ctrl.shows == 1U);
    // Deferred flush: SSPP_DMA3 programmed, NO CTL_FLUSH written yet!
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == 0U);
    assert(ctrl.pendingFlush == cur::kStageFlush);
    assert(ctrl.current.active);
    assert(ctrl.current.outX == 1544U && ctrl.current.outY == 0U); // pair-global X (NO -800!)
    assert(ctrl.current.w == 30U && ctrl.current.h == 14U);
    assert(ctrl.current.srcX == 0U && ctrl.current.srcY == 6U);

    // Layer 0 takes pending cursor flush and coalesces into ONE single CTL_FLUSH = 0x3 | curMask!
    const uint32_t coalMask = ctrl.takePendingFlush();
    assert(coalMask == cur::kStageFlush && ctrl.pendingFlush == 0U && ctrl.coalesced == 1U);
    dpu.writes.clear();
    assert(ctrl.flushPending(dpu));
    assert(dpu.writes.empty());

    // 2. Move along screen edge with same glyph -> zero re-rotation!
    dpu.writes.clear();
    assert(ctrl.updateCropped(dpu, slots, &tok, surf.data(), surf.size() * 4ULL, 128U * 4ULL,
                              128U, 128U, 0U, 0U, 128U, 128U, 100, 200, /*deferFlush=*/true) ==
           cur::UpdateStatus::Ok);
    assert(ctrl.rots == 1U && ctrl.moves == 1U);
    assert(ctrl.pendingFlush == cur::kPipeFlushBit);
    assert(ctrl.flushPending(dpu));
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kPipeFlushBit);
    assert(ctrl.pendingFlush == 0U && ctrl.coalesced == 1U);
    dpu.simulateVsyncLatch();

    // 3. Zeroed off-screen crop (cropW==0, cropH==0) with deferFlush=true stages hide cleanly.
    assert(ctrl.updateCropped(dpu, slots, &tok, surf.data(), surf.size() * 4ULL, 128U * 4ULL,
                              128U, 128U, 0U, 0U, 0U, 0U, -200, -200, /*deferFlush=*/true) ==
           cur::UpdateStatus::Ok);
    assert(ctrl.hides == 1U && ctrl.cropZeros == 1U && !ctrl.current.visible());
    assert(ctrl.pendingFlush == cur::kStageFlush);
    assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == 0U);
    const uint32_t hideCoal = ctrl.takePendingFlush();
    assert(hideCoal == cur::kStageFlush && ctrl.coalesced == 2U);

    // 4. All-transparent surface (alpha=0 everywhere) records emptyGlyphs and hides cleanly.
    std::vector<uint32_t> emptySurf(128U * 128U, 0x00123456U);
    int emptyTok = 8;
    assert(ctrl.updateCropped(dpu, slots, &emptyTok, emptySurf.data(), emptySurf.size() * 4ULL, 128U * 4ULL,
                              128U, 128U, 0U, 0U, 128U, 128U, 100, 200, /*deferFlush=*/false) ==
           cur::UpdateStatus::Ok);
    assert(ctrl.emptyGlyphs == 1U && !ctrl.current.visible());
    assert(dpu.deniedWrites == 0U);
}

static void testDoubleBufferSlotInFlightAndBusyDefer() {
    auto makeGlyph = [](uint32_t color) {
        std::vector<uint32_t> g(64U * 64U, 0U);
        for (uint32_t y = 4U; y < 24U; ++y)
            for (uint32_t x = 4U; x < 24U; ++x)
                g[y * 64U + x] = color;
        return g;
    };
    const auto glyphA = makeGlyph(0xff112233U);
    const auto glyphB = makeGlyph(0xff445566U);
    const auto glyphC = makeGlyph(0xff778899U);
    const auto glyphD = makeGlyph(0xffaabbccU);
    int tokA = 1, tokB = 2, tokC = 3, tokD = 4;

    // Part 1: Direct CTL_FLUSH path (exact P1 #1 sequence: A -> latch 0 -> B -> latch 1 ->
    // Move B (no VSync!) -> C before VSync -> D before VSync -> VSync -> D).
    {
        FakeMdss mdss;
        FakeDpu dpu;
        cur::ProbeSnapshot snap{};
        assert(cur::probeHardware(mdss, dpu, snap) && snap.capable);
        cur::Controller ctrl{};
        ctrl.defaults = snap.defaults;
        std::vector<uint8_t> slot0(cur::kSlotBytes, 0U), slot1(cur::kSlotBytes, 0U);
        volatile void *slots[2] = {slot0.data(), slot1.data()};

        // Show A -> lands in slot[0], latch at VSync.
        assert(ctrl.update(dpu, slots, &tokA, glyphA.data(), glyphA.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 100, 200) == cur::UpdateStatus::Ok);
        assert(ctrl.queuedSlot == 0U && ctrl.scannedSlot == 0U && ctrl.slotInFlight);
        dpu.simulateVsyncLatch();

        // Glyph B -> lands in slot[1], latch at VSync (HW now actively scans slot[1]!).
        assert(ctrl.update(dpu, slots, &tokB, glyphB.data(), glyphB.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 100, 200) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 0U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
        assert(dpu.read(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff) == cur::kSlotPa[1]);
        const auto slot1GlyphB = slot1;
        dpu.simulateVsyncLatch();

        // Move B once (sameGlyph=true, NO VSync after -> CTL_FLUSH stays 0x02000000!).
        // syncSlotState MUST advance scannedSlot to 1 BEFORE arming CTL_FLUSH!
        assert(ctrl.update(dpu, slots, &tokB, glyphB.data(), glyphB.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 120, 210) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 1U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
        assert(dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kPipeFlushBit);

        // Glyph C BEFORE VSync -> MUST land in slot[0], keeping active slot[1] bit-identical to B!
        assert(ctrl.update(dpu, slots, &tokC, glyphC.data(), glyphC.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 120, 210) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 1U && ctrl.queuedSlot == 0U && ctrl.slotInFlight);
        assert(dpu.read(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff) == cur::kSlotPa[0]);
        assert(slot1 == slot1GlyphB); // Active scanning slot[1] NEVER corrupted!
        const auto slot0GlyphC = slot0;

        // Glyph D BEFORE VSync -> BOTH slot[1] (scanning B) and slot[0] (queued C) are busy!
        // MUST return DeferredBusy with ZERO slot writes, ZERO MMIO writes, cursor still visible!
        dpu.writes.clear();
        assert(ctrl.update(dpu, slots, &tokD, glyphD.data(), glyphD.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 120, 210) == cur::UpdateStatus::DeferredBusy);
        assert(ctrl.busyDefers == 1U && ctrl.current.visible());
        assert(ctrl.scannedSlot == 1U && ctrl.queuedSlot == 0U && ctrl.slotInFlight);
        assert(ctrl.cachedSurface == &tokC);
        assert(slot0 == slot0GlyphC && slot1 == slot1GlyphB);
        assert(dpu.writes.empty());

        // VSync clears CTL_FLUSH (HW now scans slot[0] = C) -> D now lands cleanly in slot[1]!
        dpu.simulateVsyncLatch();
        assert(ctrl.update(dpu, slots, &tokD, glyphD.data(), glyphD.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 120, 210) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 0U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
        assert(dpu.read(cur::kCursorPipeBase + cur::kSsppSrc0AddrOff) == cur::kSlotPa[1]);
        assert(slot0 == slot0GlyphC); // Active scanning slot[0] stays bit-identical to C!
        assert(slot1 != slot1GlyphB); // slot[1] now holds D!
        assert(dpu.deniedWrites == 0U);
    }

    // Part 2: Coalesced stage (deferFlush=true) + takePendingFlush / flushPending path!
    {
        FakeMdss mdss;
        FakeDpu dpu;
        cur::ProbeSnapshot snap{};
        assert(cur::probeHardware(mdss, dpu, snap) && snap.capable);
        cur::Controller ctrl{};
        ctrl.defaults = snap.defaults;
        std::vector<uint8_t> slot0(cur::kSlotBytes, 0U), slot1(cur::kSlotBytes, 0U);
        volatile void *slots[2] = {slot0.data(), slot1.data()};

        // Stage A -> takePendingFlush -> Layer-0 writes CTL_FLUSH -> VSync latches slot[0].
        assert(ctrl.update(dpu, slots, &tokA, glyphA.data(), glyphA.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 100, 200, /*deferFlush=*/true) == cur::UpdateStatus::Ok);
        const uint32_t m0 = ctrl.takePendingFlush();
        assert(m0 == cur::kStageFlush && ctrl.slotInFlight);
        dpu.write(cur::kCtl0Base + cur::kCtlFlushOff, m0);
        dpu.simulateVsyncLatch();

        // Stage B -> lands in slot[1], pendingFlush armed (NOT yet written to CTL_FLUSH!).
        assert(ctrl.update(dpu, slots, &tokB, glyphB.data(), glyphB.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 100, 200, /*deferFlush=*/true) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 0U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
        assert(ctrl.pendingFlush == cur::kPipeFlushBit);
        const auto slot0GlyphA = slot0;
        const auto slot1GlyphB = slot1;

        // Stage C BEFORE takePendingFlush -> pendingFlush protects both slots -> DeferredBusy!
        assert(ctrl.update(dpu, slots, &tokC, glyphC.data(), glyphC.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 100, 200, /*deferFlush=*/true) == cur::UpdateStatus::DeferredBusy);
        assert(ctrl.busyDefers == 1U && ctrl.pendingFlush == cur::kPipeFlushBit);
        assert(slot0 == slot0GlyphA && slot1 == slot1GlyphB);

        // Coalesced takePendingFlush -> Layer-0 writes CTL_FLUSH -> BEFORE VSync, still DeferredBusy!
        const uint32_t m1 = ctrl.takePendingFlush();
        assert(m1 == cur::kPipeFlushBit && ctrl.slotInFlight);
        dpu.write(cur::kCtl0Base + cur::kCtlFlushOff, m1);
        assert(ctrl.update(dpu, slots, &tokC, glyphC.data(), glyphC.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 100, 200, /*deferFlush=*/true) == cur::UpdateStatus::DeferredBusy);
        assert(ctrl.busyDefers == 2U && slot0 == slot0GlyphA && slot1 == slot1GlyphB);

        // VSync latches B (slot[1] active) -> Stage Move B (advances scannedSlot=1 BEFORE pendingFlush!)
        dpu.simulateVsyncLatch();
        assert(ctrl.update(dpu, slots, &tokB, glyphB.data(), glyphB.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 140, 220, /*deferFlush=*/true) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 1U && ctrl.queuedSlot == 1U && ctrl.slotInFlight);
        assert(ctrl.pendingFlush == cur::kPipeFlushBit);

        // Stage C while Move B's pendingFlush is still un-taken -> slot[0] is FREE, slot[1] untouched!
        assert(ctrl.update(dpu, slots, &tokC, glyphC.data(), glyphC.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 140, 220, /*deferFlush=*/true) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 1U && ctrl.queuedSlot == 0U && ctrl.slotInFlight);
        assert(slot1 == slot1GlyphB);
        const auto slot0GlyphC = slot0;

        // Stage D before flushPending -> DeferredBusy!
        assert(ctrl.update(dpu, slots, &tokD, glyphD.data(), glyphD.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 140, 220, /*deferFlush=*/true) == cur::UpdateStatus::DeferredBusy);
        assert(ctrl.busyDefers == 3U && slot0 == slot0GlyphC && slot1 == slot1GlyphB);

        // flushPending writes CTL_FLUSH while preserving slotInFlight; VSync clears -> D lands in slot[1]!
        assert(ctrl.flushPending(dpu));
        assert(ctrl.slotInFlight && dpu.read(cur::kCtl0Base + cur::kCtlFlushOff) == cur::kPipeFlushBit);
        dpu.simulateVsyncLatch();
        assert(ctrl.update(dpu, slots, &tokD, glyphD.data(), glyphD.size() * 4ULL, 64U * 4ULL,
                           64U, 64U, 140, 220, /*deferFlush=*/false) == cur::UpdateStatus::Ok);
        assert(ctrl.scannedSlot == 0U && ctrl.queuedSlot == 1U && slot0 == slot0GlyphC);
        assert(dpu.deniedWrites == 0U);
    }
}

static void testPostFaultClosedLoopClassification() {
    using SK = cur::SwapKind;

    // Regime 1: Never published at boot (hwCursorEnabled=false, cursorPublished=false) -> strict legacy 1-layer.
    assert(cur::classifySwap(2U, 2U, 0U, false, false, false, false, false, false, false) == SK::Reject);
    assert(cur::classifySwap(3U, 0U, 0U, true, true, false, false, false, false, true) == SK::Reject);
    assert(!cur::isPostFaultL0L1ProbeReject(3U, 0U, 0U, true, true, false, false, false, false));

    // Regime 2: Published at boot, NOW FAULT-LATCHED (hwCursorEnabled=false, cursorPublished=true):
    //   - Layer0Only, Layer0AndCursorHide, CursorOnlyHide, Blank MUST be accepted!
    assert(cur::classifySwap(1U, 0U, 0U, true, false, false, false, false, true, false) == SK::Layer0Only);
    assert(cur::classifySwap(3U, 2U, 0U, true, false, false, false, false, true, false) == SK::Layer0AndCursorHide);
    assert(cur::classifySwap(3U, 0U, 0U, true, false, false, false, false, true, false) == SK::Layer0AndCursorHide);
    assert(cur::classifySwap(2U, 2U, 0U, false, false, false, false, false, true, false) == SK::CursorOnlyHide);
    assert(cur::classifySwap(2U, 0U, 0U, false, false, false, false, false, true, false) == SK::CursorOnlyHide);
    assert(cur::classifySwap(1U, 1U, 0U, false, false, false, false, false, true, false) == SK::Blank);
    assert(cur::classifySwap(3U, 3U, 0U, false, false, false, false, false, true, false) == SK::Blank);
    //   - CursorOnlyShow & BlankAndCursorShow are ALWAYS rejected (drives WindowServer to SW cursor)!
    assert(cur::classifySwap(2U, 0U, 0U, false, true, false, false, false, true, false) == SK::Reject);
    assert(cur::classifySwap(2U, 0U, 0U, false, true, false, false, false, true, true) == SK::Reject);
    assert(cur::classifySwap(3U, 1U, 0U, false, true, false, false, false, true, false) == SK::Reject);
    assert(cur::classifySwap(3U, 1U, 0U, false, true, false, false, false, true, true) == SK::Reject);
    //   - Layer0AndCursorShow: rejected during initial probe (allowPostFaultL0Downgrade=false) to
    //     force SW cursor takeover even during video/animation, then safely downgraded to
    //     Layer0AndCursorHide (allowPostFaultL0Downgrade=true) so desktop Layer-0 can never stall!
    assert(cur::classifySwap(3U, 0U, 0U, true, true, false, false, false, true, false) == SK::Reject);
    assert(cur::isPostFaultL0L1ProbeReject(3U, 0U, 0U, true, true, false, false, false, true));
    assert(!cur::isPostFaultL0L1ProbeReject(2U, 0U, 0U, false, true, false, false, false, true));
    assert(cur::classifySwap(3U, 0U, 0U, true, true, false, false, false, true, true) == SK::Layer0AndCursorHide);
}

static void testFaultHotplugBounceStateMachine() {
    using FBS = cur::FaultBounceState;

    // 1. Healthy boot / Idle: ticking does nothing; missing timer keeps Idle for later attach.
    {
        uint8_t st = uint8_t(FBS::Idle);
        auto a0 = cur::faultBounceTick(st, true);
        assert(!a0.notifyDisconnect && !a0.notifyReconnect && !a0.armReconnectTimer && !a0.completed);
        assert(st == uint8_t(FBS::Idle));
        assert(!cur::faultBounceBegin(st, /*timerAvailable=*/false));
        assert(st == uint8_t(FBS::Idle));
        assert(!cur::faultBounceRecoverRearmFailure(st));
    }

    // 2. Normal fault bounce: Idle -> ArmDisconnect -> hotplug(0) + 100 ms -> hotplug(1) -> Done (one-shot).
    {
        uint8_t st = uint8_t(FBS::Idle);
        assert(cur::faultBounceBegin(st, true));
        assert(st == uint8_t(FBS::ArmDisconnect));
        assert(!cur::faultBounceBegin(st, true)); // strictly one-shot

        auto a1 = cur::faultBounceTick(st, /*displayActive=*/true);
        assert(a1.notifyDisconnect && a1.armReconnectTimer && !a1.notifyReconnect && !a1.completed);
        assert(st == uint8_t(FBS::ArmReconnect));

        auto a2 = cur::faultBounceTick(st, /*displayActive=*/true);
        assert(!a2.notifyDisconnect && !a2.armReconnectTimer && a2.notifyReconnect && a2.completed);
        assert(st == uint8_t(FBS::Done));

        // Subsequent ticks & begin calls are strict no-ops.
        assert(!cur::faultBounceBegin(st, true));
        auto a3 = cur::faultBounceTick(st, true);
        assert(!a3.notifyDisconnect && !a3.notifyReconnect && !a3.armReconnectTimer && !a3.completed);
        assert(!cur::faultBounceRecoverRearmFailure(st));
    }

    // 3. Re-arm failure fail-safe after hotplug(0): must immediately restore hotplug(1) and latch Done.
    {
        uint8_t st = uint8_t(FBS::Idle);
        assert(cur::faultBounceBegin(st, true));
        auto a1 = cur::faultBounceTick(st, true);
        assert(a1.notifyDisconnect && a1.armReconnectTimer && st == uint8_t(FBS::ArmReconnect));
        assert(cur::faultBounceRecoverRearmFailure(st));
        assert(st == uint8_t(FBS::Done));
        assert(!cur::faultBounceRecoverRearmFailure(st));
        auto a2 = cur::faultBounceTick(st, true);
        assert(!a2.notifyDisconnect && !a2.notifyReconnect);
    }

    // 4. First timer arm failure / stop() cancellation in ArmDisconnect or ArmReconnect.
    {
        uint8_t st = uint8_t(FBS::Idle);
        assert(cur::faultBounceBegin(st, true));
        cur::faultBounceCancel(st);
        assert(st == uint8_t(FBS::Done));
        auto a = cur::faultBounceTick(st, true);
        assert(!a.notifyDisconnect && !a.notifyReconnect);
        assert(!cur::faultBounceBegin(st, true));
    }
    {
        uint8_t st = uint8_t(FBS::Idle);
        assert(cur::faultBounceBegin(st, true));
        (void)cur::faultBounceTick(st, true);
        assert(st == uint8_t(FBS::ArmReconnect));
        cur::faultBounceCancel(st);
        assert(st == uint8_t(FBS::Done));
        assert(!cur::faultBounceRecoverRearmFailure(st));
        auto a = cur::faultBounceTick(st, true);
        assert(!a.notifyDisconnect && !a.notifyReconnect);
    }

    // 5. Inactive / unmapped display during tick transitions cleanly to Done with zero notifications.
    for (uint8_t initSt : {uint8_t(FBS::ArmDisconnect), uint8_t(FBS::ArmReconnect)}) {
        uint8_t st = initSt;
        auto a = cur::faultBounceTick(st, /*displayActive=*/false);
        assert(!a.notifyDisconnect && !a.notifyReconnect && !a.armReconnectTimer && !a.completed);
        assert(st == uint8_t(FBS::Done));
    }
}

struct FakeVbifRo {
    std::map<uint32_t, uint32_t> regs;
    uint32_t read(uint32_t off) const {
        assert((off & 3U) == 0U && off + 4U <= cur::kVbifRtLen);
        auto it = regs.find(off);
        return it == regs.end() ? 0U : it->second;
    }
};

static void testReadOnlyDiagProbeAndFormat() {
    FakeMdss mdss{};
    FakeDpu dpu{};
    FakeVbifRo vbif{};

    dpu.regs[cur::kCtl0Base + cur::kCtlTopOff]         = 0xf0000000U;
    dpu.regs[cur::kCtl0Base + cur::kCtlLayer0Off]      = 0x01000005U;
    dpu.regs[cur::kCtl0Base + cur::kCtlLayer1Off]      = 0x01000028U;
    dpu.regs[cur::kCtl0Base + cur::kCtlLayerExtOff[0]] = 0x00000000U;
    dpu.regs[cur::kCtl0Base + cur::kCtlLayerExtOff[1]] = 0x00000000U;
    dpu.regs[cur::kCtl0Base + cur::kCtlFlushOff]       = 0x20000000U;

    dpu.regs[cur::kMdpSplitDispEnOff]    = 0x00000000U;
    dpu.regs[cur::kMdpClkCtrlOffs[0]]    = 0x00000404U;
    dpu.regs[cur::kMdpClkCtrlOffs[1]]    = 0x00000404U;
    dpu.regs[cur::kMdpClkCtrlOffs[2]]    = 0x04440004U;
    dpu.regs[cur::kMdpClkCtrlOffs[3]]    = 0x00004404U;
    dpu.regs[cur::kMdpDangerStatusOff]   = 0x00000000U;
    dpu.regs[cur::kMdpSafeStatusOff]     = 0x00000000U;
    dpu.regs[cur::kMdpIntrStatusOff]     = 0x28000300U;
    dpu.regs[cur::kMdpIntr2StatusOff]    = 0x00000200U;
    dpu.regs[cur::kIntfIntrStatusOff[0]] = 0x00000a00U;
    dpu.regs[cur::kIntfIntrStatusOff[1]] = 0x00000a00U;

    dpu.regs[cur::kVig0Base + cur::kSsppUbwcStaticOff] = 0xc0000101U;
    dpu.regs[cur::kVig0Base + cur::kSsppDangerLutOff]  = 0x000fffffU;
    dpu.regs[cur::kVig0Base + cur::kSsppSafeLutOff]    = 0x0000fff0U;
    dpu.regs[cur::kVig0Base + cur::kSsppCreqLut0Off]   = 0x45566777U;
    dpu.regs[cur::kVig0Base + cur::kSsppCreqLut1Off]   = 0x00112234U;
    dpu.regs[cur::kVig0Base + cur::kSsppCdpCntlOff]    = 0x00000000U;
    dpu.regs[cur::kDma2Base + cur::kSsppExclRecCtlOff] = 0x00000001U;
    dpu.regs[cur::kDma2Base + cur::kSsppDecimCfgOff]   = 0x00000202U;
    dpu.regs[cur::kDma3Base + cur::kSsppMultirectOff]  = 0x00000003U;

    dpu.regs[cur::kLmBase[0] + cur::kLmBorder0Off] = 0x00000000U;
    dpu.regs[cur::kLmBase[0] + cur::kLmBorder1Off] = 0x00000000U;
    dpu.regs[cur::kLmBase[0] + cur::kLmDiagBlendOffs[0]]      = 0x00000400U;
    dpu.regs[cur::kLmBase[0] + cur::kLmDiagBlendOffs[0] + 4U] = 0x00ff0000U;
    dpu.regs[cur::kLmBase[1] + cur::kLmDiagBlendOffs[3]]      = 0x00000000U;
    dpu.regs[cur::kLmBase[1] + cur::kLmDiagBlendOffs[3] + 4U] = 0x00000000U;

    vbif.regs[cur::kVbifVerOff]         = 0x10000000U;
    vbif.regs[cur::kVbifAmemtypeOff[0]] = 0x33333333U;
    vbif.regs[cur::kVbifAmemtypeOff[1]] = 0x00333333U;
    vbif.regs[cur::kVbifInRdLim0Off + 0U]  = 0x00002020U;
    vbif.regs[cur::kVbifInRdLim0Off + 4U]  = 0x20202020U;
    vbif.regs[cur::kVbifInRdLim0Off + 8U]  = 0x00002020U;
    vbif.regs[cur::kVbifInRdLim0Off + 12U] = 0x00002020U;
    vbif.regs[cur::kVbifXinHaltOff[0]]  = 0x00000000U;
    vbif.regs[cur::kVbifXinHaltOff[1]]  = 0x3ffe0000U;
    vbif.regs[cur::kVbifXinPndErrOff]   = 0x00000000U;
    vbif.regs[cur::kVbifXinSrcErrOff]   = 0x00000000U;
    static constexpr uint32_t kPri[8] = {3, 3, 4, 4, 5, 5, 6, 6};
    for (uint32_t lvl = 0U; lvl < 8U; ++lvl) {
        const uint32_t w0 = (kPri[lvl] << 0) | (kPri[lvl] << 16); // xin 0 & xin 4
        const uint32_t w1 = (kPri[lvl] << 4) | (kPri[lvl] << 20); // xin 9 & xin 13
        vbif.regs[cur::kVbifQosRpBaseOff + lvl * 8U]       = w0;
        vbif.regs[cur::kVbifQosRpBaseOff + 4U + lvl * 8U]  = w1;
        vbif.regs[cur::kVbifQosLvlBaseOff + lvl * 8U]      = w0;
        vbif.regs[cur::kVbifQosLvlBaseOff + 4U + lvl * 8U] = w1;
    }

    cur::DiagSnapshot diag{};
    assert(cur::probeDiag(mdss, dpu, &vbif, diag));
    assert(dpu.writes.empty() && dpu.barriers == 0U && dpu.deniedWrites == 0U);
    assert(diag.valid && diag.capable);
    assert(diag.ctlTop == 0xf0000000U && diag.ctlLayer[0] == 0x01000005U && diag.ctlLayer[1] == 0x01000028U);
    assert(diag.ctlFlush == 0x20000000U && diag.splitDispEn == 0U);
    assert(diag.clkCtrl[2] == 0x04440004U && diag.clkCtrl[3] == 0x00004404U);
    assert(diag.pipe[1].outXy == 0x320U);
    assert(diag.pipe[2].exclRec == 1U && diag.pipe[2].decim == 0x202U);
    assert(diag.pipe[3].multirect == 3U);
    assert(diag.vbif.valid && diag.vbif.qosRp[0] == 0x66554433U && diag.vbif.qosRp[3] == 0x66554433U);

    char out[2048]{};
    const size_t n = cur::formatDiagSummary(
        diag,
        "DPU5 end=stable hit=f dup=0 tr=f bp=0 ft=0 s1=f s2=f share=0 banks=1",
        "DPU5B end=ready cb=4 s2=126 va=1/1 s1m=0 st=1 tcr=0/60 fsr=400 tt0=0 s2m=1/400",
        out, sizeof(out));
    assert(n > 0U && n < sizeof(out) - 1U);
    assert(strstr(out, "en=0 ok=0 rc=6 mode=diag hw=80000000 cap=1 valid=1") != nullptr);
    assert(strstr(out, "CTL top=f0000000 l=1000005/1000028") != nullptr);
    assert(strstr(out, "TOP split=0 clk=404/404/4440004/4404") != nullptr);
    assert(strstr(out, "VIG1 xy=320 ") != nullptr);
    assert(strstr(out, "DMA2 ") != nullptr && strstr(out, "DMA3 ") != nullptr);
    assert(strstr(out, "VBIF ok=1 ver=10000000") != nullptr);
    assert(strstr(out, "SMMU DPU5 end=stable") != nullptr && strstr(out, "DPU5B end=ready cb=4 s2=126") != nullptr);

    cur::DiagSnapshot noVbif{};
    assert(cur::probeDiag(mdss, dpu, static_cast<const FakeVbifRo *>(nullptr), noVbif));
    assert(noVbif.valid && !noVbif.vbif.valid);
    (void)cur::formatDiagSummary(noVbif, "", "", out, sizeof(out));
    assert(strstr(out, "VBIF ok=0") != nullptr);

    mdss.hwVer = 0x70000000U;
    cur::DiagSnapshot badVer{};
    assert(!cur::probeDiag(mdss, dpu, &vbif, badVer));
    assert(!badVer.valid && badVer.mdssHwVer == 0x70000000U);
}

int main() {
    testRotationAndPixelExactness();
    testScanGlyphAndTransparentHide();
    testGeometryPairGlobalEdgesAndSeamReconstruction();
    testAllowlistAndDpu8Registers();
    testControllerLifecycleDoubleBufferUnderrunAndCoexistence();
    testSwapClassifierAndLayer1Validation();
    testEdgeCroppedAndSameVblankCoalescing();
    testDoubleBufferSlotInFlightAndBusyDefer();
    testPostFaultClosedLoopClassification();
    testFaultHotplugBounceStateMachine();
    testReadOnlyDiagProbeAndFormat();
    printf("PASS gaokun_dpu_cursor_host\n");
    return 0;
}
