// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpuCursor.h: Pure-header, host-testable SC8280XP DPU 8.0 (0x80000000)
// hardware source-split SSPP_DMA3 cursor overlay engine for macOS 27.3 Layer 1 swaps.
//
// Grounded strictly in gaokun3-linux (DPU 8.0 SC8280XP) & live Batch 84 RO silicon readout:
//   - drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_0_sc8280xp.h:
//       SSPP_DMA3 = 0x2a000 (DMA_CURSOR_SDM845_MASK_SDMA, xin_id=13, CLK_CTRL 0x2c4=0x4404)
//       LM_0      = 0x44000 (OP_MODE=0x0), LM_1 = 0x45000 (OP_MODE=0x80000000 SPLIT_LEFT_RIGHT)
//       VIG0.OUT_XY = 0x0, VIG1.OUT_XY = 0x320 (800) -> pair-global source-split X in [0, 1600)
//       INTF_1 underrun = MDP_SSPP_TOP0_INTR BIT(26), INTF_2 underrun = BIT(28)
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_ctl.c & dpu_plane.c & dpu_crtc.c:
//       CTL_0 = 0x15000, CTL_FLUSH = 0x018 (W1S), CTL_FETCH_PIPE_ACTIVE = 0x0fc
//       CTL_LAYER_EXT2(LM_0) = 0x070, CTL_LAYER_EXT2(LM_1) = 0x074:
//         ctl_blend_config[SSPP_DMA3][0] = { idx=2, shift=4 } (bits [7:4]) mirrored
//         symmetrically onto BOTH LM_0 and LM_1 under SPLIT_LEFT_RIGHT (dpu_crtc.c:575-577).
//       fetch_tbl[SSPP_DMA3] = BIT(3) (0x8); flush SSPP_DMA3=BIT(25), LM_0=BIT(6),
//       LM_1=BIT(7), CTL=BIT(17) -> stage flush 0x020200c0.
//       DPU 8.0 (< 12) does NOT have CTL_PIPE_ACTIVE (0x12c) or CTL_LAYER_ACTIVE (0x130).
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_lm.c & dpu_hw_catalog.c:
//       Desktop VIG0/1 live at DPU_STAGE_3 (CTL=5, BLEND3 @ +0x68).
//       Cursor stages directly above at DPU_STAGE_4 (enum 5 -> CTL=6, BLEND4 @ +0x80):
//         LM_BLEND4_OP (+0x80) = 0x00000602 (straight-alpha DRM_MODE_BLEND_COVERAGE),
//         LM_BLEND4_CONST_ALPHA (+0x84) = 0x00ff0000 (DPU 4..11 8-bit combined alpha).
//       LM_OP_MODE is never mutated (UEFI leaves COLOR3_OUT=0, SPLIT_LEFT_RIGHT preserved).
//
// Portrait scanout geometry on HUAWEI MateBook E Go (gaokun3):
//   Landscape UI (lx, ly) in [0, 2560) x [0, 1600) maps to Portrait DPU panel
//   (px, py) = (1599 - ly, lx) in [0, 1600) x [0, 2560) (matches GaokunLandscape.h).
//   Under hardware source-split (SPLIT_LEFT_RIGHT), a single SSPP_DMA3 pipe takes
//   pair-global OUT_XY = (py << 16) | px with px in [0, 1600); LM_0 renders [0, 800)
//   and LM_1 internally subtracts 800 to render [800, 1600).
//
// Zero XNU headers, zero heap allocations, pure integer (-mgeneral-regs-only).
#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif

namespace gaokun::dpu_cursor {

// Hardware bases & MMIO span (covers MDP_TOP, VIG0/1, CTL_0, SSPP_DMA2/3, LM_0/1).
constexpr uint32_t kMdss0Base          = 0x0ae00000U;
constexpr uint32_t kMdss0Len           = 0x00001000U;
constexpr uint32_t kMdssHwVerOff       = 0x0000U;
constexpr uint32_t kExpectedMdssVer    = 0x80000000U; // SC8280XP DPU 8.0

constexpr uint32_t kDpu0Base           = 0x0ae01000U;
constexpr uint32_t kDpu0CursorLen      = 0x00046000U; // covers LM_1 [0x45000, 0x45400)

// VBIF_RT real-time AXI interface (sc8280xp.dtsi: reg <0 0x0aeb0000 0 0x3000>, read-only probe only).
constexpr uint32_t kVbifRtBase         = 0x0aeb0000U;
constexpr uint32_t kVbifRtLen          = 0x00001000U; // covers VBIF_VERSION..QOS_LVL_REMAP (<=0x5cc)

// Display Reserved carveout & Stage-2 CB126 proven-mapped cursor slots:
//   - Boot GOP / RGB565 planes occupy [0xc6200000, 0xc71a0000).
//   - UBWC4 Slot 0 occupies [0xc6200000, 0xc71b4000) (GPU maps exact 0xfb4000 B).
//   - UBWC4 Slot 1 occupies [0xc7200000, 0xc81b4000) (GPU maps exact 0xfb4000 B).
//   - Live VIG0/1 UBWC4 Slot 1 fetches prove Stage-2 CB126 maps the 2 MiB L2 block
//     [0xc8000000, 0xc8200000). Placing the 2 x 128 KiB double-buffered WC cursor slots
//     at [0xc81c0000, 0xc8200000) stays strictly disjoint from GOP/RGB565/UBWC4 (48 KiB
//     guard above 0xc81b4000) AND strictly below the 32 MiB boundary (0xc8200000).
constexpr uint32_t kCarveoutSpanPa     = 0xc81c0000U;
constexpr uint32_t kSlotBytes          = 0x00020000U; // 128 KiB per slot (fits 160x160x4 = 100 KiB)
constexpr uint32_t kSlotPa[2]          = {kCarveoutSpanPa, kCarveoutSpanPa + kSlotBytes};
constexpr uint32_t kCarveoutSpanBytes  = 2U * kSlotBytes; // 256 KiB total: [0xc81c0000, 0xc8200000)
constexpr uint32_t kStage2ProvenEnd    = 0xc8200000U;

constexpr uint32_t kUiWidth            = 2560U;
constexpr uint32_t kUiHeight           = 1600U;
constexpr uint32_t kPanelWidth         = 1600U;
constexpr uint32_t kPanelHeight        = 2560U;
constexpr uint32_t kPanelHalfW         = 800U;
constexpr uint32_t kMaxDim             = 160U; // macOS Retina cursors are 128x128; <=160x160 fits 128 KiB
constexpr uint32_t kSmallLayer0Guard   = 512U; // guard Layer 0 against small cursor-sized swaps
constexpr uint32_t kStrideAlign        = 64U;

constexpr uint32_t alignStride(uint32_t widthPixels) {
    const uint32_t raw = widthPixels * 4U;
    return (raw + (kStrideAlign - 1U)) & ~(kStrideAlign - 1U);
}
constexpr uint32_t kMaxStride = alignStride(kMaxDim);

static_assert((kSlotPa[0] & 0x3fffU) == 0U && (kSlotPa[1] & 0x3fffU) == 0U,
              "cursor carveout slots must be 16 KiB aligned");
static_assert(uint64_t(kMaxStride) * kMaxDim <= kSlotBytes,
              "max 160x160 cursor must fit inside one 128 KiB slot");
static_assert(kSlotPa[0] >= 0xc81b4000U,
              "cursor carveout must stay strictly above UBWC4 Slot 1 end (0xc81b4000)");
static_assert(kSlotPa[1] + kSlotBytes == kStage2ProvenEnd && kStage2ProvenEnd < 0xc8600000U,
              "cursor carveout must stay inside VIG0/1-proven Stage-2 CB126 32 MiB span");

// SC8280XP DPU 8.0 sub-block bases (relative to kDpu0Base = 0x0ae01000).
constexpr uint32_t kVig0Base           = 0x04000U; // read-only for diag
constexpr uint32_t kVig1Base           = 0x06000U; // read-only for OUT_XY source-split check & diag
constexpr uint32_t kCtl0Base           = 0x15000U;
constexpr uint32_t kDma2Base           = 0x28000U; // read-only for diag (0x2bc nibble 0x0)
constexpr uint32_t kDma3Base           = 0x2a000U; // active single-pipe source-split cursor SSPP
constexpr uint32_t kCursorPipeBase     = kDma3Base;
constexpr uint32_t kLmBase[2]          = {0x44000U, 0x45000U}; // LM_0, LM_1
constexpr uint32_t kDiagPipeBases[4]   = {kVig0Base, kVig1Base, kDma2Base, kDma3Base};

// MDP_TOP & INTF_1/2 read-only diagnostic & underrun-guard offsets (dpu_8_0_sc8280xp.h).
constexpr uint32_t kMdpIntr2StatusOff  = 0x000cU; // INTR2_STATUS
constexpr uint32_t kMdpIntrStatusOff   = 0x0014U; // INTR_STATUS (INTF_1 underrun=BIT(26), INTF_2=BIT(28))
constexpr uint32_t kMdpIntfUnderrunMask = (1U << 26) | (1U << 28); // 0x14000000
constexpr uint32_t kMdpClkCtrlOffs[4]  = {0x02acU, 0x02b4U, 0x02bcU, 0x02c4U}; // VIG0/DMA0..VIG3/DMA3
constexpr uint32_t kMdpSplitDispEnOff  = 0x02f4U; // SPLIT_DISPLAY_EN
constexpr uint32_t kMdpDangerStatusOff = 0x0360U; // DANGER_STATUS
constexpr uint32_t kMdpSafeStatusOff   = 0x0364U; // SAFE_STATUS
constexpr uint32_t kIntfIntrStatusOff[2] = {0x351c4U, 0x361c4U}; // MDP_INTF_REV_7xxx_INTR_STATUS(1/2)

// CTL_0 register offsets (DPU 8.0).
constexpr uint32_t kCtlLayer0Off       = 0x000U;
constexpr uint32_t kCtlLayer1Off       = 0x004U;
constexpr uint32_t kCtlTopOff          = 0x014U;
constexpr uint32_t kCtlFlushOff        = 0x018U;
constexpr uint32_t kCtlLayerExtOff[2]  = {0x040U, 0x044U}; // LM_0, LM_1
constexpr uint32_t kCtlLayerExt2Off[2] = {0x070U, 0x074U}; // LM_0, LM_1
constexpr uint32_t kCtlDscActiveOff    = 0x0e8U;
constexpr uint32_t kCtlIntfActiveOff   = 0x0f4U;
constexpr uint32_t kCtlFetchPipeOff    = 0x0fcU;

// CTL_0 expected desktop state & SSPP_DMA3 cursor masks.
constexpr uint32_t kExpectedIntfActive = 0x00000006U; // INTF_1 | INTF_2
constexpr uint32_t kExpectedDscActive  = 0x00000003U; // DSC_0 | DSC_1
constexpr uint32_t kExpectedVigFetch   = 0x00030000U; // VIG0 (16) | VIG1 (17)
constexpr uint32_t kExpectedVig1OutXy  = kPanelHalfW; // 0x00000320 (pair-global x=800, y=0)
constexpr uint32_t kCursorFetchBit     = 1U << 3;     // fetch_tbl[SSPP_DMA3] = BIT(3)
constexpr uint32_t kCursorFetchMask    = kCursorFetchBit; // 0x8

// CTL_0 W1S flush bits (strictly orthogonal to VIG0/1=0x3, DMA2=BIT(24), DSPP=BIT(29), INTF=BIT(31)).
constexpr uint32_t kPipeFlushBit       = 1U << 25;    // SSPP_DMA3
constexpr uint32_t kLmFlushMask        = (1U << 6) | (1U << 7); // LM_0 | LM_1
constexpr uint32_t kCtlFlushBit        = 1U << 17;    // CTL_FLUSH_MASK_CTL
constexpr uint32_t kStageFlush         = kPipeFlushBit | kLmFlushMask | kCtlFlushBit; // 0x020200c0
constexpr uint32_t kAllowedFlushMask   = kStageFlush;

static_assert(kAllowedFlushMask == 0x020200c0U,
              "SSPP_DMA3 stage flush mask must equal 0x020200c0");
static_assert((kAllowedFlushMask & (0x3U | (1U << 24) | (1U << 29) | (1U << 31))) == 0U,
              "cursor flush mask must stay orthogonal to VIG0/1, DMA2, DSPP PCC, and INTF");

// Blend stage DPU_STAGE_4 (enum 5 -> sdm845_lm_sblk.blendstage_base[4] = 0x80),
// immediately above UEFI desktop VIG0/1 at DPU_STAGE_3 (CTL=5, BLEND3 @ +0x68).
constexpr uint32_t kStage              = 5U;          // DPU_STAGE_4
constexpr uint32_t kCtlExt2Val         = (kStage + 1U) & 0xfU; // 6 (dpu_hw_ctl.c mix_ext = i + 1)
constexpr uint32_t kCtlExt2Shift       = 4U;          // ctl_blend_config[SSPP_DMA3][0] = {2, 4}
constexpr uint32_t kCtlExt2Mask        = 0xfU << kCtlExt2Shift; // bits [7:4] in BOTH LM_0 & LM_1 EXT2

// LM_0 / LM_1 register offsets & DPU 8.0 straight-alpha coverage blend values.
constexpr uint32_t kLmOpModeOff        = 0x000U;      // read-only (never written by v5!)
constexpr uint32_t kLmOutSizeOff       = 0x004U;
constexpr uint32_t kLmBorder0Off       = 0x008U;
constexpr uint32_t kLmBorder1Off       = 0x010U;
constexpr uint32_t kLmSplitRightBit    = 1U << 31;    // SPLIT_LEFT_RIGHT (0 on LM_0, 1 on LM_1)
constexpr uint32_t kLmDiagBlendOffs[4] = {0x068U, 0x080U, 0x098U, 0x0b0U}; // BLEND3..BLEND6
constexpr uint32_t kLmBlendStageOff    = 0x080U;      // BLEND4 (DPU_STAGE_4)
constexpr uint32_t kLmBlendOpOff       = kLmBlendStageOff + 0x00U;
constexpr uint32_t kLmBlendConstOff    = kLmBlendStageOff + 0x04U; // DPU 4..11 8-bit combined alpha
// DRM_MODE_BLEND_COVERAGE (macOS 27.3 Layer 1 cursor IOSurface stores unpremultiplied BGRA,
// verified in DRAM 0x06555555 / 0x2ac8c8c8): FG_ALPHA=FG_PIXEL(2<<0), BG_ALPHA=FG_PIXEL(2<<8)|BG_INV_ALPHA(1<<10).
constexpr uint32_t kBlendOpCoverage    = 0x00000602U;
constexpr uint32_t kBlendOpOpaqueBoot  = 0x00000400U; // UEFI boot BLEND4_OP (restored on detach)
constexpr uint32_t kConstAlphaOpaque   = 0x00ff0000U; // (bg>>8) | ((fg>>8)<<16), fg=0xff, bg=0
constexpr uint32_t kExpectedLmOutSize  = (kPanelHeight << 16) | kPanelHalfW;

// SSPP register offsets (dpu_hw_sspp.c).
constexpr uint32_t kSsppSrcSizeOff     = 0x000U;
constexpr uint32_t kSsppSrcXyOff       = 0x008U;
constexpr uint32_t kSsppOutSizeOff     = 0x00cU;
constexpr uint32_t kSsppOutXyOff       = 0x010U;
constexpr uint32_t kSsppSrc0AddrOff    = 0x014U;
constexpr uint32_t kSsppSrc1AddrOff    = 0x018U;
constexpr uint32_t kSsppSrc2AddrOff    = 0x01cU;
constexpr uint32_t kSsppSrc3AddrOff    = 0x020U;
constexpr uint32_t kSsppYStride0Off    = 0x024U;
constexpr uint32_t kSsppYStride1Off    = 0x028U;
constexpr uint32_t kSsppSrcFmtOff      = 0x030U;
constexpr uint32_t kSsppUnpackOff      = 0x034U;
constexpr uint32_t kSsppOpModeOff      = 0x038U;
constexpr uint32_t kSsppConstColorOff  = 0x03cU;
constexpr uint32_t kSsppExclRecCtlOff  = 0x040U;
constexpr uint32_t kSsppUbwcStaticOff  = 0x044U;
constexpr uint32_t kSsppFetchCfgOff    = 0x048U;
constexpr uint32_t kSsppDangerLutOff   = 0x060U;
constexpr uint32_t kSsppSafeLutOff     = 0x064U;
constexpr uint32_t kSsppQosCtrlOff     = 0x06cU;
constexpr uint32_t kSsppCreqLut0Off    = 0x074U;
constexpr uint32_t kSsppCreqLut1Off    = 0x078U;
constexpr uint32_t kSsppDecimCfgOff    = 0x0b4U;
constexpr uint32_t kSsppPixExtBases[3] = {0x100U, 0x110U, 0x120U}; // C0, C1/C2, C3
constexpr uint32_t kSsppCdpCntlOff     = 0x134U;
constexpr uint32_t kSsppUbwcErrOff     = 0x138U;
constexpr uint32_t kSsppMultirectOff   = 0x170U;

// VBIF_RT read-only diagnostic offsets (dpu_hw_vbif.c, sdm845_vbif in dpu_hw_catalog.c).
constexpr uint32_t kVbifVerOff         = 0x000U;
constexpr uint32_t kVbifInRdLim0Off    = 0x0b0U; // CONF0..3 at +0x0b0..+0x0bc
constexpr uint32_t kVbifAmemtypeOff[2] = {0x160U, 0x164U}; // xin 0..7, xin 8..15
constexpr uint32_t kVbifXinPndErrOff   = 0x190U;
constexpr uint32_t kVbifXinSrcErrOff   = 0x194U;
constexpr uint32_t kVbifXinHaltOff[2]  = {0x200U, 0x204U};
constexpr uint32_t kVbifQosRpBaseOff   = 0x550U; // VBIF_XINL_QOS_RP_REMAP_000
constexpr uint32_t kVbifQosLvlBaseOff  = 0x590U; // + qos_rp_remap_size (0x40)
constexpr uint32_t kVbifQosLevels      = 8U;     // ARRAY_SIZE(sdm845_rt_pri_lvl)
constexpr uint32_t kDiagXins[4]        = {0U, 4U, 9U, 13U}; // VIG0, VIG1, DMA2, DMA3

static_assert(kVbifQosLvlBaseOff + 4U + (kVbifQosLevels - 1U) * 8U + 4U <= kVbifRtLen,
              "VBIF QoS remap registers must fit within kVbifRtLen");
static_assert(kLmBase[1] + kLmDiagBlendOffs[3] + 8U <= kDpu0CursorLen,
              "LM_1 blend stage registers must fit within kDpu0CursorLen");
static_assert(kIntfIntrStatusOff[1] + 4U <= kDpu0CursorLen,
              "INTF_2 interrupt status register must fit within kDpu0CursorLen");

// SSPP linear BGRA8888 constants.
constexpr uint32_t kFormatBgra         = 0x000237ffU; // linear BGRA8888 with SRCC3_EN (alpha)
constexpr uint32_t kUnpackBgra         = 0x03020001U; // B, G, R, A byte order
constexpr uint32_t kOpModePeOverride   = 0x80000000U; // MDSS_MDP_OP_PE_OVERRIDE (linear, no UBWC)
constexpr uint32_t kUbwcErrClear       = 1U << 31;
constexpr uint32_t kFourccBgra         = 0x42475241U; // 'BGRA'

// UEFI boot SSPP_DMA3 RT QoS defaults (observed live on Batch 84 silicon) + saved LM BLEND4/underrun baseline.
struct PipeDefaults {
    uint32_t fetchConfig = 0x00000087U; // DPU_FETCH_CONFIG_RESET_VALUE (linear)
    uint32_t qosCtrl     = 0x00000001U; // SSPP_QOS_CTRL_DANGER_SAFE_EN
    uint32_t dangerLut   = 0x0055aaffU; // UEFI live DMA3 DANGER_LUT
    uint32_t safeLut     = 0x0000f000U; // UEFI live DMA3 SAFE_LUT
    uint32_t creqLut0    = 0x44556677U; // UEFI live DMA3 CREQ_LUT_0
    uint32_t creqLut1    = 0x00112233U; // UEFI live DMA3 CREQ_LUT_1
    uint32_t cdpCntl     = 0x00000000U; // UEFI live DMA3 CDP_CNTL
    uint32_t savedBlendOp[2]    = {kBlendOpOpaqueBoot, kBlendOpOpaqueBoot};
    uint32_t savedBlendAlpha[2] = {kConstAlphaOpaque, kConstAlphaOpaque};
    uint32_t bootUnderrunBits   = 0U;   // MDP_INTR_STATUS & kMdpIntfUnderrunMask at boot
};

// Strict MMIO write allowlist enforced on every DPU0 register write.
// Rejects any access to VIG0/1, DMA2, LM_OP_MODE, DSPP, INTF, DSC, DPU >= 12 registers
// (0x12c/0x130), out-of-range DMA addresses, or non-cursor CTL_FLUSH / CTL_FETCH_PIPE_ACTIVE bits.
constexpr bool cursorWriteAllowed(uint32_t off, uint32_t val) {
    if ((off & 3U) != 0U || off >= kDpu0CursorLen) return false;

    // CTL_0 cursor-owned registers.
    if (off == kCtl0Base + kCtlFlushOff) {
        return val != 0U && (val & ~kAllowedFlushMask) == 0U;
    }
    if (off == kCtl0Base + kCtlFetchPipeOff) {
        return (val & ~kCursorFetchMask) == kExpectedVigFetch;
    }
    if (off == kCtl0Base + kCtlLayerExt2Off[0] || off == kCtl0Base + kCtlLayerExt2Off[1]) {
        const uint32_t nib = (val >> kCtlExt2Shift) & 0xfU;
        return nib == 0U || nib == kCtlExt2Val;
    }

    // LM_0 / LM_1 BLEND4 (+0x80/+0x84) ONLY — LM_OP_MODE is strictly read-only.
    for (unsigned s = 0U; s < 2U; ++s) {
        if (off >= kLmBase[s] && off < kLmBase[s] + 0x400U) {
            const uint32_t r = off - kLmBase[s];
            if (r == kLmBlendOpOff) {
                return val == 0U || val == kBlendOpOpaqueBoot || val == kBlendOpCoverage;
            }
            if (r == kLmBlendConstOff) return val == 0U || val == kConstAlphaOpaque;
            return false;
        }
    }

    // SSPP_DMA3 registers ONLY (SSPP_DMA2 is never written).
    if (off >= kCursorPipeBase && off < kCursorPipeBase + 0x200U) {
        const uint32_t r = off - kCursorPipeBase;
        if (r == kSsppSrc0AddrOff) return val == kSlotPa[0] || val == kSlotPa[1];
        if (r == kSsppSrc1AddrOff || r == kSsppSrc2AddrOff || r == kSsppSrc3AddrOff ||
            r == kSsppYStride1Off || r == kSsppConstColorOff || r == kSsppExclRecCtlOff ||
            r == kSsppUbwcStaticOff || r == kSsppDecimCfgOff || r == kSsppMultirectOff) {
            return val == 0U;
        }
        if (r == kSsppYStride0Off) return val >= 4U && val <= kMaxStride && (val & 3U) == 0U;
        if (r == kSsppSrcSizeOff || r == kSsppOutSizeOff) {
            const uint32_t w = val & 0xffffU;
            const uint32_t h = val >> 16;
            return w >= 1U && w <= kMaxDim && w <= kPanelWidth &&
                   h >= 1U && h <= kMaxDim && h <= kPanelHeight;
        }
        if (r == kSsppSrcXyOff) {
            const uint32_t x = val & 0xffffU;
            const uint32_t y = val >> 16;
            return x < kMaxDim && y < kMaxDim;
        }
        if (r == kSsppOutXyOff) {
            // Pair-global source-split coordinates: x in [0, 1600), y in [0, 2560).
            const uint32_t x = val & 0xffffU;
            const uint32_t y = val >> 16;
            return x < kPanelWidth && y < kPanelHeight;
        }
        if (r == kSsppSrcFmtOff) return val == kFormatBgra;
        if (r == kSsppUnpackOff) return val == kUnpackBgra;
        if (r == kSsppOpModeOff) return val == kOpModePeOverride;
        if (r == kSsppUbwcErrOff) return val == kUbwcErrClear;
        if (r == kSsppFetchCfgOff || r == kSsppDangerLutOff || r == kSsppSafeLutOff ||
            r == kSsppQosCtrlOff || r == kSsppCreqLut0Off || r == kSsppCreqLut1Off ||
            r == kSsppCdpCntlOff) {
            return true;
        }
        for (uint32_t ext : kSsppPixExtBases) {
            if (r == ext || r == ext + 4U) return val == 0U;
            if (r == ext + 8U) {
                const uint32_t w = val & 0xffffU;
                const uint32_t h = val >> 16;
                return w >= 1U && w <= kMaxDim && h >= 1U && h <= kMaxDim;
            }
        }
        return false;
    }
    return false;
}

// -----------------------------------------------------------------------------
// macOS 27.3 2-layer IOMFBSwapIORequest classification & Layer 1 contract
// -----------------------------------------------------------------------------
enum class SwapKind : uint8_t {
    Reject = 0,
    Layer0Only,         // Layer 0 updated, Layer 1 untouched
    Layer0AndCursorShow,// Layer 0 updated + Layer 1 cursor shown/moved
    Layer0AndCursorHide,// Layer 0 updated + Layer 1 cursor hidden
    CursorOnlyShow,     // Layer 0 untouched, Layer 1 cursor shown/moved (0 GPU wake!)
    CursorOnlyHide,     // Layer 0 untouched, Layer 1 cursor hidden (DO NOT blank L0!)
    Blank,              // Layer 0 disabled over black (hide cursor too)
    BlankAndCursorShow, // Layer 0 disabled over black, Layer 1 cursor shown
};

inline bool validBackgroundState(uint32_t updated, uint32_t disabled, uint32_t background) {
    if (updated & 0x80000000U) {
        return ((disabled & 0x80000000U) != 0U) && (background == 0xff000000U);
    }
    return background == 0U;
}

constexpr uint8_t kMaxPostFaultL0L1Rejects = 2U;

// Deferred work-loop hotplug bounce (0 -> 100 ms -> 1) state machine for runtime
// HW -> SW cursor fallback on macOS 27.3 WindowServer / QuartzCore.
//   QuartzCore IOMFBDisplay::update_cursor_capabilities() reads IORegistry
//   "IOMFBSupportsHeadOfLineSwaps" (false -> disable HW cursor, cursor_state 3/5 -> 4 -> 0)
//   only inside IOMFBDisplay::update_framebuffer_locked(), which SkyLight triggers on a
//   hotplug disconnect(0) -> reconnect(1) cycle (IOMFBHotplugKeysChangedKey=true).
//   State is stored as raw uint8_t on NativeLegacyDisplay (zero-initialized by IOKit
//   operator new; no member initializer so _native_legacy_display_allocate keeps its C2
//   branch inside check-legacy27-binds.py's 0x60-byte window).
enum class FaultBounceState : uint8_t {
    Idle          = 0U,
    ArmDisconnect = 1U,
    ArmReconnect  = 2U,
    Done          = 3U,
};

constexpr uint32_t kFaultBounceDelayMs     = 10U;
constexpr uint32_t kFaultBounceReconnectMs = 100U;

struct FaultBounceAction {
    bool notifyDisconnect  = false;
    bool notifyReconnect   = false;
    bool armReconnectTimer = false;
    bool completed         = false;
};

// Transition Idle -> ArmDisconnect when the deferred work-loop timer is available.
// If timerAvailable is false, state stays Idle so a later timer attach can still arm.
inline bool faultBounceBegin(uint8_t &state, bool timerAvailable) {
    if (state != uint8_t(FaultBounceState::Idle) || !timerAvailable) return false;
    state = uint8_t(FaultBounceState::ArmDisconnect);
    return true;
}

// Advance one deferred bounce step strictly on NativeLegacyDisplay's IOWorkLoop.
inline FaultBounceAction faultBounceTick(uint8_t &state, bool displayActive) {
    FaultBounceAction act{};
    if (!displayActive) {
        state = uint8_t(FaultBounceState::Done);
        return act;
    }
    if (state == uint8_t(FaultBounceState::ArmDisconnect)) {
        state = uint8_t(FaultBounceState::ArmReconnect);
        act.notifyDisconnect = true;
        act.armReconnectTimer = true;
    } else if (state == uint8_t(FaultBounceState::ArmReconnect)) {
        state = uint8_t(FaultBounceState::Done);
        act.notifyReconnect = true;
        act.completed = true;
    }
    return act;
}

// Fail-safe when re-arming the 100 ms reconnect timer fails right after hotplug(0):
// transitions ArmReconnect -> Done and returns true so the caller immediately restores
// hotplug(1) and never leaves the display stranded unplugged.
inline bool faultBounceRecoverRearmFailure(uint8_t &state) {
    if (state != uint8_t(FaultBounceState::ArmReconnect)) return false;
    state = uint8_t(FaultBounceState::Done);
    return true;
}

inline void faultBounceCancel(uint8_t &state) {
    state = uint8_t(FaultBounceState::Done);
}

inline SwapKind classifySwap(uint32_t updated, uint32_t disabled, uint32_t background,
                             bool hasSurf0, bool hasSurf1, bool hasSurf2, bool hasSurf3,
                             bool hwCursorEnabled, bool cursorPublished = false,
                             bool allowPostFaultL0Downgrade = false) {
    constexpr uint32_t kKnown = 0x8000000fU;
    if (((updated | disabled) & ~kKnown) != 0U) return SwapKind::Reject;
    if ((disabled & ~updated) != 0U) return SwapKind::Reject;
    if (!validBackgroundState(updated, disabled, background)) return SwapKind::Reject;
    if (hasSurf2 || hasSurf3) return SwapKind::Reject;

    const uint32_t active = (updated & ~disabled) & 0xfU;
    if ((active & ~0x3U) != 0U) return SwapKind::Reject;

    const bool l0Upd  = (updated & 1U) != 0U;
    const bool l0Dis  = (disabled & 1U) != 0U;
    const bool l0Show = l0Upd && !l0Dis;
    const bool l1Upd  = (updated & 2U) != 0U;
    const bool l1Dis  = (disabled & 2U) != 0U;
    const bool l1Show = l1Upd && !l1Dis;

    // Legacy single-layer mode when HW cursor was never published at boot (100% identical
    // to original contract, except Layer-1-only disable is NEVER misclassified as Blank).
    if (!hwCursorEnabled && !cursorPublished) {
        if (hasSurf1 || l1Show) return SwapKind::Reject;
        if (hasSurf0 && active == 1U) return SwapKind::Layer0Only;
        if (!hasSurf0 && updated != 0U && updated == disabled &&
            (l0Dis || (((updated & 0xfU) == 0U) && ((updated & 0x80000000U) != 0U)))) {
            return SwapKind::Blank;
        }
        return SwapKind::Reject;
    }

    // Surface pointer consistency checks (shared by active 2-layer mode and post-fault
    // teardown/recovery when 2-layer cursor contract was published at boot).
    // Note: AppleParavirtDisplay / WindowServer may hide Layer 1 either via
    // disabled bit 1 OR via updated bit 1 with a null Layer-1 surface pointer;
    // treat both cleanly as Layer-1 hide so set_cursor_surface never fails.
    if (l0Show && !hasSurf0) return SwapKind::Reject;
    if (l0Dis && hasSurf0) return SwapKind::Reject;
    if (!l0Upd && hasSurf0) return SwapKind::Reject;
    if (l1Dis && hasSurf1) return SwapKind::Reject;
    if (!l1Upd && hasSurf1) return SwapKind::Reject;
    const bool l1EffHide = l1Dis || (l1Upd && !hasSurf1);
    const bool l1EffShow = l1Upd && !l1EffHide;

    // Runtime fault latched after boot published CursorPlane=1 / MaxNumLayers=2:
    //   - Always accept Layer0Only, Layer0AndCursorHide, CursorOnlyHide, and Blank so
    //     in-flight teardown and WindowServer's SW-composited desktop frames never stall.
    //   - Always reject CursorOnlyShow and BlankAndCursorShow to drive WindowServer back
    //     to software cursor compositing (CGCursorIsDrawnInFramebuffer=True).
    //   - Reject the first kMaxPostFaultL0L1Rejects Layer0AndCursorShow swaps to force
    //     immediate SW-cursor takeover even during continuous L0+L1 animation/video; if
    //     the compositor still submits L0+L1 beyond that bound, downgrade to
    //     Layer0AndCursorHide so Layer-0 desktop frames can never freeze.
    if (!hwCursorEnabled && cursorPublished) {
        if (l0Show) {
            if (l1EffShow) {
                return allowPostFaultL0Downgrade ? SwapKind::Layer0AndCursorHide : SwapKind::Reject;
            }
            if (l1EffHide) return SwapKind::Layer0AndCursorHide;
            return SwapKind::Layer0Only;
        }
        if (l0Dis) {
            return l1EffShow ? SwapKind::Reject : SwapKind::Blank;
        }
        if (l1EffShow) return SwapKind::Reject;
        if (l1EffHide) return SwapKind::CursorOnlyHide;
        if (((updated & 0xfU) == 0U) && ((updated & 0x80000000U) != 0U) && updated == disabled) {
            return SwapKind::Blank;
        }
        return SwapKind::Reject;
    }

    if (l0Show) {
        if (l1EffShow) return SwapKind::Layer0AndCursorShow;
        if (l1EffHide) return SwapKind::Layer0AndCursorHide;
        return SwapKind::Layer0Only;
    }
    if (l0Dis) {
        return l1EffShow ? SwapKind::BlankAndCursorShow : SwapKind::Blank;
    }
    // Layer 0 was not updated.
    if (l1EffShow) return SwapKind::CursorOnlyShow;
    if (l1EffHide) return SwapKind::CursorOnlyHide;
    // Background-only blank (e.g. updated==disabled==0x80000000).
    if (((updated & 0xfU) == 0U) && ((updated & 0x80000000U) != 0U) && updated == disabled) {
        return SwapKind::Blank;
    }
    return SwapKind::Reject;
}

inline bool isPostFaultL0L1ProbeReject(uint32_t updated, uint32_t disabled, uint32_t background,
                                       bool hasSurf0, bool hasSurf1, bool hasSurf2, bool hasSurf3,
                                       bool hwCursorEnabled, bool cursorPublished) {
    return !hwCursorEnabled && cursorPublished &&
           classifySwap(updated, disabled, background, hasSurf0, hasSurf1, hasSurf2, hasSurf3,
                        true, true, false) == SwapKind::Layer0AndCursorShow;
}

inline bool swapTouchesLayer0(SwapKind k) {
    return k == SwapKind::Layer0Only || k == SwapKind::Layer0AndCursorShow ||
           k == SwapKind::Layer0AndCursorHide;
}

inline bool swapTouchesCursor(SwapKind k) {
    return k == SwapKind::Layer0AndCursorShow || k == SwapKind::Layer0AndCursorHide ||
           k == SwapKind::CursorOnlyShow || k == SwapKind::CursorOnlyHide ||
           k == SwapKind::BlankAndCursorShow;
}

inline bool swapShowsCursor(SwapKind k) {
    return k == SwapKind::Layer0AndCursorShow || k == SwapKind::CursorOnlyShow ||
           k == SwapKind::BlankAndCursorShow;
}

inline bool swapIsCursorOnly(SwapKind k) {
    return k == SwapKind::CursorOnlyShow || k == SwapKind::CursorOnlyHide;
}

inline bool swapIsBlank(SwapKind k) {
    return k == SwapKind::Blank || k == SwapKind::BlankAndCursorShow;
}

// Validate Layer 1 surface properties and 1:1 unscaled source/dest rectangles.
// Accepts:
//   - Completely off-screen clipped cursor (kern_SwapSetLayer zeroes both r1s and r1d),
//   - Full or edge-clipped / sub-rect 1:1 unscaled BGRA cursor (srcW==dstW && srcH==dstH)
//     strictly inside [0, surfW] x [0, surfH] with surfW,surfH <= kMaxDim (160).
// Rejects non-BGRA, planar, >kMaxDim, excessive stride, out-of-bounds crop, negative
// extents, or scaled cursors (SSPP_DMA3 has no scaler) so WindowServer composites in SW.
inline bool validateLayer1Geometry(uint64_t surfW, uint64_t surfH, uint64_t stride,
                                   uint64_t allocBytes, uint64_t descBytes,
                                   uint32_t format, uint32_t planes,
                                   uint32_t srcX, uint32_t srcY,
                                   uint32_t srcW, uint32_t srcH,
                                   int32_t dstX, int32_t dstY,
                                   int32_t dstW, int32_t dstH) {
    if (format != kFourccBgra || planes != 0U) return false;
    if (surfW == 0U || surfH == 0U || surfW > kMaxDim || surfH > kMaxDim) return false;
    constexpr uint64_t kMaxSrcStride = uint64_t(kMaxDim) * 4ULL * 16ULL; // 10 KiB max row pitch
    if ((stride & 3U) != 0U || stride < surfW * 4ULL || stride > kMaxSrcStride) return false;
    const uint64_t need = stride * surfH;
    if (allocBytes < need || descBytes < allocBytes) return false;
    if (dstX < -16384 || dstX > 16384 || dstY < -16384 || dstY > 16384) return false;
    if (dstW < 0 || dstH < 0) return false;
    // Completely clipped off-screen by IOMobileFramebuffer kern_SwapSetLayer (zeroed rects):
    // accepted so applyCursorLayer() cleanly hides SSPP_DMA3 instead of rejecting the swap.
    if (srcW == 0U && srcH == 0U && dstW == 0 && dstH == 0) {
        return srcX == 0U && srcY == 0U;
    }
    if (srcW == 0U || srcH == 0U || dstW <= 0 || dstH <= 0) return false;
    // Require strict 1:1 unscaled mapping (SSPP_DMA3 has no QSEED scaler).
    if (uint64_t(srcW) != uint64_t(dstW) || uint64_t(srcH) != uint64_t(dstH)) return false;
    if (uint64_t(srcX) + uint64_t(srcW) > surfW || uint64_t(srcY) + uint64_t(srcH) > surfH) {
        return false;
    }
    return true;
}

// Hard safety invariant for Layer 0 when 2-layer HW cursor mode is active:
// never let a small cursor-sized (<=512x512) or tiny sub-rect non-full-screen
// surface on Layer 0 fall through into gaokunLandscapeScaled() and blank the desktop.
constexpr bool layer0RectSafeForCursorMode(uint32_t srW, uint32_t srH,
                                           uint32_t drW, uint32_t drH,
                                           uint32_t dispW, uint32_t dispH,
                                           unsigned ratio) {
    if (ratio != 0U) return true; // exact 1x or 2x full-screen desktop swap
    if (dispW == 0U || dispH == 0U) return false;
    if (srW <= kSmallLayer0Guard && srH <= kSmallLayer0Guard) return false;
    if (drW < dispW / 2U && drH < dispH / 2U) return false;
    return true;
}

// -----------------------------------------------------------------------------
// Glyph tight-bounds scan, FNV-1a fingerprint, and pure-integer 90 deg CW rotator
// -----------------------------------------------------------------------------
struct GlyphBounds {
    uint16_t x = 0U;
    uint16_t y = 0U;
    uint16_t w = 0U;
    uint16_t h = 0U;
    uint64_t hash = 0ULL;
    bool empty() const { return w == 0U || h == 0U; }
};

// Scan an unpremultiplied BGRA8888 cursor surface for its 64-bit content hash
// and tight non-zero-alpha bounding box. Pure integer (-mgeneral-regs-only).
inline bool scanGlyphAndHash(const void *src, uint64_t srcBytes, uint64_t srcStride,
                             uint32_t srcW, uint32_t srcH, GlyphBounds &out) {
    out = GlyphBounds{};
    if (!src || srcW == 0U || srcH == 0U || srcW > kMaxDim || srcH > kMaxDim) return false;
    if ((srcStride & 3U) != 0U || srcStride < uint64_t(srcW) * 4ULL) return false;
    if (srcStride > UINT64_MAX / srcH || srcStride * srcH > srcBytes) return false;

    const auto *base = static_cast<const uint8_t *>(src);
    uint64_t h = 0xcbf29ce484222325ULL;
    h = (h ^ ((uint64_t(srcW) << 16) | uint64_t(srcH))) * 0x100000001b3ULL;

    uint32_t minX = srcW, minY = srcH, maxX = 0U, maxY = 0U;
    bool anyOpaque = false;

    for (uint32_t y = 0U; y < srcH; ++y) {
        const uint8_t *row = base + uint64_t(y) * srcStride;
        for (uint32_t x = 0U; x < srcW; ++x) {
            uint32_t px = 0U;
            __builtin_memcpy(&px, row + uint64_t(x) * 4ULL, 4U);
            h = (h ^ px) * 0x100000001b3ULL;
            if ((px >> 24) != 0U) {
                anyOpaque = true;
                if (x < minX) minX = x;
                if (x > maxX) maxX = x;
                if (y < minY) minY = y;
                if (y > maxY) maxY = y;
            }
        }
    }

    out.hash = h;
    if (anyOpaque) {
        out.x = uint16_t(minX);
        out.y = uint16_t(minY);
        out.w = uint16_t(maxX - minX + 1U);
        out.h = uint16_t(maxY - minY + 1U);
    }
    return true;
}

// Pure-integer 90 deg CW rotation matching GaokunLandscape.h: (lx, ly) -> (H - 1 - ly, lx).
// Rotates landscape glyph sub-rect [gx, gx+gw) x [gy, gy+gh) into a portrait buffer
// of dimensions rotW = gh, rotH = gw, stride = alignStride(gh) using sequential 32-bit
// stores into Write-Combined carveout memory.
inline bool rotate90CwBgra(volatile void *dst, uint64_t dstBytes, uint32_t &outRotStride,
                           const void *src, uint64_t srcBytes, uint64_t srcStride,
                           uint32_t srcW, uint32_t srcH,
                           uint32_t gx, uint32_t gy, uint32_t gw, uint32_t gh) {
    outRotStride = 0U;
    if (!dst || !src || srcW == 0U || srcH == 0U || srcW > kMaxDim || srcH > kMaxDim) return false;
    if (gw == 0U || gh == 0U || gx + gw > srcW || gy + gh > srcH) return false;
    if ((reinterpret_cast<uintptr_t>(dst) & 3U) != 0U) return false;
    if ((srcStride & 3U) != 0U || srcStride < uint64_t(srcW) * 4ULL) return false;
    if (srcStride > UINT64_MAX / srcH || srcStride * srcH > srcBytes) return false;

    const uint32_t rotW = gh;
    const uint32_t rotH = gw;
    const uint32_t rotStride = alignStride(rotW);
    if (uint64_t(rotStride) * rotH > dstBytes) return false;

    const auto *srcBase = static_cast<const uint8_t *>(src);
    auto *dstBase = static_cast<volatile uint8_t *>(dst);

    for (uint32_t ry = 0U; ry < rotH; ++ry) {
        auto *dstRow = reinterpret_cast<volatile uint32_t *>(dstBase + uint64_t(ry) * rotStride);
        const uint32_t sx = gx + ry;
        const uint64_t sxByte = uint64_t(sx) * 4ULL;
        for (uint32_t rx = 0U; rx < rotW; ++rx) {
            const uint32_t sy = gy + (gh - 1U - rx);
            uint32_t px = 0U;
            __builtin_memcpy(&px, srcBase + uint64_t(sy) * srcStride + sxByte, 4U);
            dstRow[rx] = px;
        }
    }

    outRotStride = rotStride;
    return true;
}

// -----------------------------------------------------------------------------
// Single-pipe source-split DPU 8.0 target planner & hardware state machine
// -----------------------------------------------------------------------------
struct Target {
    bool active = false;
    uint32_t addr = 0U;
    uint32_t stride = 0U;
    uint16_t srcX = 0U, srcY = 0U;
    uint16_t outX = 0U, outY = 0U; // pair-global portrait coords: outX in [0, 1600), outY in [0, 2560)
    uint16_t w = 0U, h = 0U;
    bool dirtyPixels = false;

    bool visible() const { return active; }
    bool crossesSeam() const {
        return active && outX < kPanelHalfW && (uint32_t(outX) + uint32_t(w)) > kPanelHalfW;
    }
    bool sameGeometry(const Target &o) const {
        if (!active && !o.active) return true;
        return active == o.active && addr == o.addr && stride == o.stride &&
               srcX == o.srcX && srcY == o.srcY &&
               outX == o.outX && outY == o.outY &&
               w == o.w && h == o.h;
    }
    uint32_t srcSize() const { return (uint32_t(h) << 16) | w; }
    uint32_t srcXy()   const { return (uint32_t(srcY) << 16) | srcX; }
    uint32_t outSize() const { return (uint32_t(h) << 16) | w; }
    uint32_t outXy()   const { return (uint32_t(outY) << 16) | outX; }
};

// Clip landscape glyph [panelX+gx, panelX+gx+gw) x [panelY+gy, panelY+gy+gh),
// intersected with IOMFB source crop [cropX, cropX+cropW) x [cropY, cropY+cropH),
// to [0, 2560) x [0, 1600), and transform via (px, py) = (1599 - ly, lx) to pair-global
// portrait [0, 1600) x [0, 2560) for single-pipe source-split SSPP_DMA3 across LM_0/LM_1.
// The rotated slot buffer always holds the full unclipped glyph (rotW = gh, rotH = gw).
inline Target planLandscapeCropped(uint32_t slotPa, uint32_t rotStride,
                                   int32_t panelX, int32_t panelY,
                                   uint32_t gx, uint32_t gy, uint32_t gw, uint32_t gh,
                                   uint32_t cropX, uint32_t cropY,
                                   uint32_t cropW, uint32_t cropH,
                                   bool dirtyPixels = false) {
    Target out{};
    if ((slotPa != kSlotPa[0] && slotPa != kSlotPa[1]) ||
        rotStride == 0U || rotStride > kMaxStride || (rotStride & 3U) != 0U ||
        gw == 0U || gh == 0U || gw > kMaxDim || gh > kMaxDim ||
        cropW == 0U || cropH == 0U) {
        return out;
    }

    // Intersect tight glyph rect with IOMFB source crop rect in surface coordinates.
    const uint64_t visX0 = gx > cropX ? uint64_t(gx) : uint64_t(cropX);
    const uint64_t visY0 = gy > cropY ? uint64_t(gy) : uint64_t(cropY);
    const uint64_t gX1   = uint64_t(gx) + uint64_t(gw);
    const uint64_t gY1   = uint64_t(gy) + uint64_t(gh);
    const uint64_t cX1   = uint64_t(cropX) + uint64_t(cropW);
    const uint64_t cY1   = uint64_t(cropY) + uint64_t(cropH);
    const uint64_t visX1 = gX1 < cX1 ? gX1 : cX1;
    const uint64_t visY1 = gY1 < cY1 ? gY1 : cY1;
    if (visX0 >= visX1 || visY0 >= visY1) return out;

    const int64_t rawGlyphLx0 = int64_t(panelX) + int64_t(gx);
    const int64_t rawGlyphLy1 = int64_t(panelY) + int64_t(gY1);

    const int64_t rawLx0 = int64_t(panelX) + int64_t(visX0);
    const int64_t rawLy0 = int64_t(panelY) + int64_t(visY0);
    const int64_t rawLx1 = int64_t(panelX) + int64_t(visX1);
    const int64_t rawLy1 = int64_t(panelY) + int64_t(visY1);

    const int64_t lx0 = rawLx0 < 0 ? 0 : rawLx0;
    const int64_t ly0 = rawLy0 < 0 ? 0 : rawLy0;
    const int64_t lx1 = rawLx1 > int64_t(kUiWidth)  ? int64_t(kUiWidth)  : rawLx1;
    const int64_t ly1 = rawLy1 > int64_t(kUiHeight) ? int64_t(kUiHeight) : rawLy1;
    if (lx0 >= lx1 || ly0 >= ly1) return out;

    // Portrait unclipped origin of rotated glyph pixel (rx=0, ry=0):
    //   rx=0 corresponds to dy = gh - 1 -> ly = rawGlyphLy1 - 1 -> px = 1600 - rawGlyphLy1.
    //   ry=0 corresponds to dx = 0      -> lx = rawGlyphLx0     -> py = rawGlyphLx0.
    const int64_t rawPx0 = int64_t(kPanelWidth) - rawGlyphLy1;
    const int64_t rawPy0 = rawGlyphLx0;

    // Pair-global portrait clipped bounding box [px0, px1) x [py0, py1) in [0, 1600) x [0, 2560).
    const int64_t px0 = int64_t(kPanelWidth) - ly1;
    const int64_t px1 = int64_t(kPanelWidth) - ly0;
    const int64_t py0 = lx0;
    const int64_t py1 = lx1;
    if (px0 >= px1 || py0 >= py1) return out;

    out.active      = true;
    out.addr        = slotPa;
    out.stride      = rotStride;
    out.srcX        = uint16_t(px0 - rawPx0);
    out.srcY        = uint16_t(py0 - rawPy0);
    out.outX        = uint16_t(px0); // Pair-global X in [0, 1600): LM_1 internally subtracts 800
    out.outY        = uint16_t(py0);
    out.w           = uint16_t(px1 - px0);
    out.h           = uint16_t(py1 - py0);
    out.dirtyPixels = dirtyPixels;
    return out;
}

inline Target planLandscape(uint32_t slotPa, uint32_t rotStride,
                            int32_t panelX, int32_t panelY,
                            uint32_t gx, uint32_t gy, uint32_t gw, uint32_t gh,
                            bool dirtyPixels = false) {
    return planLandscapeCropped(slotPa, rotStride, panelX, panelY,
                                gx, gy, gw, gh, gx, gy, gw, gh, dirtyPixels);
}

inline uint32_t flushMask(const Target &prev, bool prevValid, const Target &next) {
    if (!prevValid) {
        return next.active ? kStageFlush : 0U;
    }
    if (prev.active != next.active) {
        return kStageFlush;
    }
    if (next.active && (!prev.sameGeometry(next) || next.dirtyPixels)) {
        return kPipeFlushBit;
    }
    return 0U;
}

struct ProbeSnapshot {
    bool valid = false;
    bool capable = false;
    uint32_t mdssHwVer = 0U;
    uint32_t ctlIntfActive = 0U;
    uint32_t ctlDscActive = 0U;
    uint32_t ctlFetchPipe = 0U;
    uint32_t ctlLayer[2]{};
    uint32_t ctlLayerExt2[2]{};
    uint32_t lmOpMode[2]{};
    uint32_t lmOutSize[2]{};
    uint32_t vig1OutXy = 0U;
    PipeDefaults defaults{};
};

// Verify SC8280XP DPU 8.0 source-split dual-LM desktop topology with idle SSPP_DMA3
// and snapshot UEFI boot DMA3 RT QoS, LM BLEND4 values, and MDP underrun baseline.
template <typename MdssBus, typename DpuBus>
inline bool probeHardware(const MdssBus &mdss, const DpuBus &dpu, ProbeSnapshot &out) {
    out = ProbeSnapshot{};
    const uint32_t hwVer = mdss.read(kMdssHwVerOff);
    out.mdssHwVer = hwVer;
    if (hwVer != kExpectedMdssVer) return false;

    out.ctlIntfActive   = dpu.read(kCtl0Base + kCtlIntfActiveOff);
    out.ctlDscActive    = dpu.read(kCtl0Base + kCtlDscActiveOff);
    out.ctlFetchPipe    = dpu.read(kCtl0Base + kCtlFetchPipeOff);
    out.ctlLayer[0]     = dpu.read(kCtl0Base + kCtlLayer0Off);
    out.ctlLayer[1]     = dpu.read(kCtl0Base + kCtlLayer1Off);
    out.ctlLayerExt2[0] = dpu.read(kCtl0Base + kCtlLayerExt2Off[0]);
    out.ctlLayerExt2[1] = dpu.read(kCtl0Base + kCtlLayerExt2Off[1]);
    out.lmOpMode[0]     = dpu.read(kLmBase[0] + kLmOpModeOff);
    out.lmOpMode[1]     = dpu.read(kLmBase[1] + kLmOpModeOff);
    out.lmOutSize[0]    = dpu.read(kLmBase[0] + kLmOutSizeOff);
    out.lmOutSize[1]    = dpu.read(kLmBase[1] + kLmOutSizeOff);
    out.vig1OutXy       = dpu.read(kVig1Base + kSsppOutXyOff);
    out.valid = true;

    const bool ctlOk = out.ctlIntfActive == kExpectedIntfActive &&
                       out.ctlDscActive == kExpectedDscActive &&
                       out.ctlFetchPipe == kExpectedVigFetch;
    const bool ext2Free = ((out.ctlLayerExt2[0] & kCtlExt2Mask) == 0U) &&
                          ((out.ctlLayerExt2[1] & kCtlExt2Mask) == 0U);
    const bool lmOk = out.lmOutSize[0] == kExpectedLmOutSize &&
                      out.lmOutSize[1] == kExpectedLmOutSize &&
                      out.lmOpMode[0] != UINT32_MAX && out.lmOpMode[1] != UINT32_MAX &&
                      ((out.lmOpMode[0] & kLmSplitRightBit) == 0U) &&
                      ((out.lmOpMode[1] & kLmSplitRightBit) != 0U) &&
                      out.vig1OutXy == kExpectedVig1OutXy;

    // Preserve UEFI live SSPP_DMA3 RT QoS/CDP and LM BLEND4 values (never downgrade!).
    out.defaults = PipeDefaults{};
    const uint32_t d3Fetch = dpu.read(kCursorPipeBase + kSsppFetchCfgOff);
    const uint32_t d3Dng   = dpu.read(kCursorPipeBase + kSsppDangerLutOff);
    const uint32_t d3Safe  = dpu.read(kCursorPipeBase + kSsppSafeLutOff);
    const uint32_t d3Qos   = dpu.read(kCursorPipeBase + kSsppQosCtrlOff);
    const uint32_t d3Creq0 = dpu.read(kCursorPipeBase + kSsppCreqLut0Off);
    const uint32_t d3Creq1 = dpu.read(kCursorPipeBase + kSsppCreqLut1Off);
    const uint32_t d3Cdp   = dpu.read(kCursorPipeBase + kSsppCdpCntlOff);
    if (d3Fetch != 0U && d3Fetch != UINT32_MAX) out.defaults.fetchConfig = d3Fetch;
    if (d3Dng != 0U && d3Dng != UINT32_MAX)     out.defaults.dangerLut   = d3Dng;
    if (d3Safe != 0U && d3Safe != UINT32_MAX)   out.defaults.safeLut     = d3Safe;
    if (d3Qos != 0U && d3Qos != UINT32_MAX)     out.defaults.qosCtrl     = d3Qos;
    if (d3Creq0 != 0U && d3Creq0 != UINT32_MAX) out.defaults.creqLut0    = d3Creq0;
    if (d3Creq1 != UINT32_MAX)                  out.defaults.creqLut1    = d3Creq1;
    if (d3Cdp != UINT32_MAX)                    out.defaults.cdpCntl     = d3Cdp;

    for (unsigned s = 0U; s < 2U; ++s) {
        const uint32_t bop = dpu.read(kLmBase[s] + kLmBlendOpOff);
        const uint32_t bal = dpu.read(kLmBase[s] + kLmBlendConstOff);
        if (bop == 0U || bop == kBlendOpOpaqueBoot || bop == kBlendOpCoverage) {
            out.defaults.savedBlendOp[s] = bop;
        }
        if (bal == 0U || bal == kConstAlphaOpaque) {
            out.defaults.savedBlendAlpha[s] = bal;
        }
    }
    const uint32_t bootIntr = dpu.read(kMdpIntrStatusOff);
    if (bootIntr != UINT32_MAX) {
        out.defaults.bootUnderrunBits = bootIntr & kMdpIntfUnderrunMask;
    }

    out.capable = ctlOk && ext2Free && lmOk;
    return out.capable;
}

// -----------------------------------------------------------------------------
// Strictly read-only hardware diagnostic probe (`gk-hw-cursor=2`)
// Zero MMIO writes (enforced by const bus references); zero raw TTBR/PA fields.
// -----------------------------------------------------------------------------
struct PipeDiag {
    uint32_t outXy = 0U;
    uint32_t fmt = 0U;
    uint32_t opMode = 0U;
    uint32_t exclRec = 0U;
    uint32_t ubwcStatic = 0U;
    uint32_t ubwcErr = 0U;
    uint32_t fetchCfg = 0U;
    uint32_t dangerLut = 0U;
    uint32_t safeLut = 0U;
    uint32_t qosCtrl = 0U;
    uint32_t creqLut0 = 0U;
    uint32_t creqLut1 = 0U;
    uint32_t decim = 0U;
    uint32_t cdpCntl = 0U;
    uint32_t multirect = 0U;
};

struct LmDiag {
    uint32_t opMode = 0U;
    uint32_t outSize = 0U;
    uint32_t border0 = 0U;
    uint32_t border1 = 0U;
    uint32_t blendOp[4]{};    // BLEND3..6 OP (+0x68, +0x80, +0x98, +0xb0)
    uint32_t blendAlpha[4]{}; // BLEND3..6 CONST_ALPHA (+0x6c, +0x84, +0x9c, +0xb4)
};

struct VbifDiag {
    bool valid = false;
    uint32_t version = 0U;
    uint32_t amemtype[2]{}; // 0x160, 0x164
    uint32_t inRdLim[4]{};  // 0x0b0..0x0bc
    uint32_t halt[2]{};     // 0x200, 0x204
    uint32_t pndErr = 0U;   // 0x190
    uint32_t srcErr = 0U;   // 0x194
    uint32_t qosRp[4]{};    // packed 8-level RP remap for xin 0, 4, 9, 13
    uint32_t qosLvl[4]{};   // packed 8-level LVL remap for xin 0, 4, 9, 13
};

struct DiagSnapshot {
    bool valid = false;
    bool capable = false;
    uint32_t mdssHwVer = 0U;
    // CTL_0
    uint32_t ctlTop = 0U;
    uint32_t ctlLayer[2]{};
    uint32_t ctlLayerExt[2]{};
    uint32_t ctlLayerExt2[2]{};
    uint32_t ctlFlush = 0U;
    uint32_t ctlIntfActive = 0U;
    uint32_t ctlDscActive = 0U;
    uint32_t ctlFetchPipe = 0U;
    // MDP_TOP + INTF_1/2
    uint32_t splitDispEn = 0U;
    uint32_t clkCtrl[4]{};
    uint32_t dangerStatus = 0U;
    uint32_t safeStatus = 0U;
    uint32_t intrStatus = 0U;
    uint32_t intr2Status = 0U;
    uint32_t intfIntr[2]{};
    // SSPP: [0]=VIG0, [1]=VIG1, [2]=DMA2, [3]=DMA3
    PipeDiag pipe[4]{};
    // LM_0, LM_1
    LmDiag lm[2]{};
    // VBIF_RT
    VbifDiag vbif{};
};

template <typename VbifRo>
inline uint32_t readVbifQosPacked(const VbifRo &vbif, uint32_t baseOff, uint32_t xinId) {
    uint32_t packed = 0U;
    const uint32_t regWordOff = ((xinId & 8U) >> 3) * 4U;
    const uint32_t shift = (xinId & 7U) * 4U;
    for (uint32_t lvl = 0U; lvl < kVbifQosLevels; ++lvl) {
        const uint32_t v = vbif.read(baseOff + regWordOff + lvl * 8U);
        const uint32_t nib = (v >> shift) & 0xfU;
        packed |= nib << (lvl * 4U);
    }
    return packed;
}

template <typename MdssRo, typename DpuRo, typename VbifRo>
inline bool probeDiag(const MdssRo &mdss, const DpuRo &dpu, const VbifRo *vbif,
                      DiagSnapshot &out) {
    out = DiagSnapshot{};
    out.mdssHwVer = mdss.read(kMdssHwVerOff);
    if (out.mdssHwVer != kExpectedMdssVer) return false;

    // CTL_0
    out.ctlTop          = dpu.read(kCtl0Base + kCtlTopOff);
    out.ctlLayer[0]     = dpu.read(kCtl0Base + kCtlLayer0Off);
    out.ctlLayer[1]     = dpu.read(kCtl0Base + kCtlLayer1Off);
    out.ctlLayerExt[0]  = dpu.read(kCtl0Base + kCtlLayerExtOff[0]);
    out.ctlLayerExt[1]  = dpu.read(kCtl0Base + kCtlLayerExtOff[1]);
    out.ctlLayerExt2[0] = dpu.read(kCtl0Base + kCtlLayerExt2Off[0]);
    out.ctlLayerExt2[1] = dpu.read(kCtl0Base + kCtlLayerExt2Off[1]);
    out.ctlFlush        = dpu.read(kCtl0Base + kCtlFlushOff);
    out.ctlIntfActive   = dpu.read(kCtl0Base + kCtlIntfActiveOff);
    out.ctlDscActive    = dpu.read(kCtl0Base + kCtlDscActiveOff);
    out.ctlFetchPipe    = dpu.read(kCtl0Base + kCtlFetchPipeOff);

    // MDP_TOP + INTF_1/2
    out.splitDispEn  = dpu.read(kMdpSplitDispEnOff);
    for (unsigned i = 0U; i < 4U; ++i) out.clkCtrl[i] = dpu.read(kMdpClkCtrlOffs[i]);
    out.dangerStatus = dpu.read(kMdpDangerStatusOff);
    out.safeStatus   = dpu.read(kMdpSafeStatusOff);
    out.intrStatus   = dpu.read(kMdpIntrStatusOff);
    out.intr2Status  = dpu.read(kMdpIntr2StatusOff);
    out.intfIntr[0]  = dpu.read(kIntfIntrStatusOff[0]);
    out.intfIntr[1]  = dpu.read(kIntfIntrStatusOff[1]);

    // VIG0, VIG1, DMA2, DMA3
    for (unsigned i = 0U; i < 4U; ++i) {
        const uint32_t b = kDiagPipeBases[i];
        PipeDiag &p = out.pipe[i];
        p.outXy      = dpu.read(b + kSsppOutXyOff);
        p.fmt        = dpu.read(b + kSsppSrcFmtOff);
        p.opMode     = dpu.read(b + kSsppOpModeOff);
        p.exclRec    = dpu.read(b + kSsppExclRecCtlOff);
        p.ubwcStatic = dpu.read(b + kSsppUbwcStaticOff);
        p.ubwcErr    = dpu.read(b + kSsppUbwcErrOff);
        p.fetchCfg   = dpu.read(b + kSsppFetchCfgOff);
        p.dangerLut  = dpu.read(b + kSsppDangerLutOff);
        p.safeLut    = dpu.read(b + kSsppSafeLutOff);
        p.qosCtrl    = dpu.read(b + kSsppQosCtrlOff);
        p.creqLut0   = dpu.read(b + kSsppCreqLut0Off);
        p.creqLut1   = dpu.read(b + kSsppCreqLut1Off);
        p.decim      = dpu.read(b + kSsppDecimCfgOff);
        p.cdpCntl    = dpu.read(b + kSsppCdpCntlOff);
        p.multirect  = dpu.read(b + kSsppMultirectOff);
    }

    // LM_0, LM_1
    for (unsigned s = 0U; s < 2U; ++s) {
        const uint32_t b = kLmBase[s];
        LmDiag &l = out.lm[s];
        l.opMode  = dpu.read(b + kLmOpModeOff);
        l.outSize = dpu.read(b + kLmOutSizeOff);
        l.border0 = dpu.read(b + kLmBorder0Off);
        l.border1 = dpu.read(b + kLmBorder1Off);
        for (unsigned j = 0U; j < 4U; ++j) {
            l.blendOp[j]    = dpu.read(b + kLmDiagBlendOffs[j]);
            l.blendAlpha[j] = dpu.read(b + kLmDiagBlendOffs[j] + 4U);
        }
    }

    // VBIF_RT (optional if caller could not map)
    if (vbif) {
        out.vbif.version     = vbif->read(kVbifVerOff);
        out.vbif.amemtype[0] = vbif->read(kVbifAmemtypeOff[0]);
        out.vbif.amemtype[1] = vbif->read(kVbifAmemtypeOff[1]);
        for (unsigned i = 0U; i < 4U; ++i) {
            out.vbif.inRdLim[i] = vbif->read(kVbifInRdLim0Off + i * 4U);
        }
        out.vbif.halt[0] = vbif->read(kVbifXinHaltOff[0]);
        out.vbif.halt[1] = vbif->read(kVbifXinHaltOff[1]);
        out.vbif.pndErr  = vbif->read(kVbifXinPndErrOff);
        out.vbif.srcErr  = vbif->read(kVbifXinSrcErrOff);
        for (unsigned i = 0U; i < 4U; ++i) {
            out.vbif.qosRp[i]  = readVbifQosPacked(*vbif, kVbifQosRpBaseOff, kDiagXins[i]);
            out.vbif.qosLvl[i] = readVbifQosPacked(*vbif, kVbifQosLvlBaseOff, kDiagXins[i]);
        }
        out.vbif.valid = (out.vbif.version != UINT32_MAX);
    }

    const bool ctlOk = out.ctlIntfActive == kExpectedIntfActive &&
                       out.ctlDscActive == kExpectedDscActive &&
                       out.ctlFetchPipe == kExpectedVigFetch;
    const bool ext2Free = ((out.ctlLayerExt2[0] & kCtlExt2Mask) == 0U) &&
                          ((out.ctlLayerExt2[1] & kCtlExt2Mask) == 0U);
    const bool lmOk = out.lm[0].outSize == kExpectedLmOutSize &&
                      out.lm[1].outSize == kExpectedLmOutSize &&
                      out.lm[0].opMode != UINT32_MAX && out.lm[1].opMode != UINT32_MAX &&
                      ((out.lm[0].opMode & kLmSplitRightBit) == 0U) &&
                      ((out.lm[1].opMode & kLmSplitRightBit) != 0U) &&
                      out.pipe[1].outXy == kExpectedVig1OutXy;
    out.capable = ctlOk && ext2Free && lmOk;
    out.valid = true;
    return true;
}

inline size_t formatDiagSummary(const DiagSnapshot &d, const char *smmuLine, const char *bankLine,
                                char *buf, size_t cap) {
    if (!buf || cap == 0U) return 0U;
    buf[0] = '\0';
    size_t pos = 0U;
    auto append = [&](int n) {
        if (n <= 0) return;
        if (size_t(n) >= cap - pos) pos = cap - 1U;
        else pos += size_t(n);
    };
    append(snprintf(buf + pos, cap - pos,
                    "en=0 ok=0 rc=6 mode=diag hw=%x cap=%u valid=%u",
                    d.mdssHwVer, d.capable ? 1U : 0U, d.valid ? 1U : 0U));
    if (!d.valid) return pos;

    append(snprintf(buf + pos, cap - pos,
                    "\nCTL top=%x l=%x/%x ext=%x/%x ext2=%x/%x fl=%x intf=%x dsc=%x fp=%x",
                    d.ctlTop, d.ctlLayer[0], d.ctlLayer[1],
                    d.ctlLayerExt[0], d.ctlLayerExt[1],
                    d.ctlLayerExt2[0], d.ctlLayerExt2[1],
                    d.ctlFlush, d.ctlIntfActive, d.ctlDscActive, d.ctlFetchPipe));
    append(snprintf(buf + pos, cap - pos,
                    "\nTOP split=%x clk=%x/%x/%x/%x dng=%x safe=%x intr=%x/%x intf=%x/%x",
                    d.splitDispEn,
                    d.clkCtrl[0], d.clkCtrl[1], d.clkCtrl[2], d.clkCtrl[3],
                    d.dangerStatus, d.safeStatus, d.intrStatus, d.intr2Status,
                    d.intfIntr[0], d.intfIntr[1]));

    static constexpr const char *kPipeNames[4] = {"VIG0", "VIG1", "DMA2", "DMA3"};
    for (unsigned i = 0U; i < 4U; ++i) {
        const PipeDiag &p = d.pipe[i];
        append(snprintf(buf + pos, cap - pos,
                        "\n%s xy=%x fmt=%x op=%x ex=%x ub=%x ube=%x fc=%x dl=%x sl=%x qos=%x cq=%x/%x dec=%x cdp=%x mr=%x",
                        kPipeNames[i], p.outXy, p.fmt, p.opMode, p.exclRec,
                        p.ubwcStatic, p.ubwcErr, p.fetchCfg, p.dangerLut, p.safeLut,
                        p.qosCtrl, p.creqLut0, p.creqLut1, p.decim, p.cdpCntl, p.multirect));
    }
    for (unsigned s = 0U; s < 2U; ++s) {
        const LmDiag &l = d.lm[s];
        append(snprintf(buf + pos, cap - pos,
                        "\nLM%u op=%x out=%x b=%x/%x s3=%x/%x s4=%x/%x s5=%x/%x s6=%x/%x",
                        s, l.opMode, l.outSize, l.border0, l.border1,
                        l.blendOp[0], l.blendAlpha[0], l.blendOp[1], l.blendAlpha[1],
                        l.blendOp[2], l.blendAlpha[2], l.blendOp[3], l.blendAlpha[3]));
    }
    append(snprintf(buf + pos, cap - pos,
                    "\nVBIF ok=%u ver=%x am=%x/%x rd=%x/%x/%x/%x h=%x/%x err=%x/%x rp=%x/%x/%x/%x lv=%x/%x/%x/%x",
                    d.vbif.valid ? 1U : 0U, d.vbif.version,
                    d.vbif.amemtype[0], d.vbif.amemtype[1],
                    d.vbif.inRdLim[0], d.vbif.inRdLim[1], d.vbif.inRdLim[2], d.vbif.inRdLim[3],
                    d.vbif.halt[0], d.vbif.halt[1],
                    d.vbif.pndErr, d.vbif.srcErr,
                    d.vbif.qosRp[0], d.vbif.qosRp[1], d.vbif.qosRp[2], d.vbif.qosRp[3],
                    d.vbif.qosLvl[0], d.vbif.qosLvl[1], d.vbif.qosLvl[2], d.vbif.qosLvl[3]));
    if (smmuLine && smmuLine[0]) {
        append(snprintf(buf + pos, cap - pos, "\nSMMU %s", smmuLine));
        if (bankLine && bankLine[0]) {
            append(snprintf(buf + pos, cap - pos, " | %s", bankLine));
        }
    }
    return pos;
}

// Program single-pipe source-split SSPP_DMA3, symmetric LM_0/LM_1 BLEND4 (+0x80),
// and symmetric CTL_LAYER_EXT2(LM_0/LM_1) + CTL_FETCH_PIPE_ACTIVE.
// Never mutates LM_OP_MODE. Caller must invoke barrier() and write CTL_FLUSH.
template <typename DpuBus>
inline void program(DpuBus &dpu, const Target &prev, bool prevValid,
                    const Target &next, const PipeDefaults &defs) {
    const bool wasActive = prevValid && prev.active;
    const uint32_t pipe  = kCursorPipeBase;

    if (next.active) {
        const bool start = !wasActive;
        if (start) {
            dpu.write(pipe + kSsppSrc1AddrOff, 0U);
            dpu.write(pipe + kSsppSrc2AddrOff, 0U);
            dpu.write(pipe + kSsppSrc3AddrOff, 0U);
            dpu.write(pipe + kSsppYStride1Off, 0U);
            dpu.write(pipe + kSsppMultirectOff, 0U);
            dpu.write(pipe + kSsppConstColorOff, 0U);
            dpu.write(pipe + kSsppExclRecCtlOff, 0U);
            dpu.write(pipe + kSsppUbwcStaticOff, 0U);
            dpu.write(pipe + kSsppDecimCfgOff, 0U);
            dpu.write(pipe + kSsppFetchCfgOff, defs.fetchConfig);
            dpu.write(pipe + kSsppDangerLutOff, defs.dangerLut);
            dpu.write(pipe + kSsppSafeLutOff, defs.safeLut);
            dpu.write(pipe + kSsppCreqLut0Off, defs.creqLut0);
            dpu.write(pipe + kSsppCreqLut1Off, defs.creqLut1);
            dpu.write(pipe + kSsppCdpCntlOff, defs.cdpCntl);
            dpu.write(pipe + kSsppQosCtrlOff, defs.qosCtrl);
            dpu.write(pipe + kSsppSrcFmtOff, kFormatBgra);
            dpu.write(pipe + kSsppUnpackOff, kUnpackBgra);
            dpu.write(pipe + kSsppOpModeOff, kOpModePeOverride);
            dpu.write(pipe + kSsppUbwcErrOff, kUbwcErrClear);
            for (uint32_t ext : kSsppPixExtBases) {
                dpu.write(pipe + ext, 0U);
                dpu.write(pipe + ext + 4U, 0U);
            }
        }
        if (start || prev.addr != next.addr) dpu.write(pipe + kSsppSrc0AddrOff, next.addr);
        if (start || prev.stride != next.stride) dpu.write(pipe + kSsppYStride0Off, next.stride);
        if (start || prev.srcSize() != next.srcSize()) {
            dpu.write(pipe + kSsppSrcSizeOff, next.srcSize());
            for (uint32_t ext : kSsppPixExtBases) {
                dpu.write(pipe + ext + 8U, next.srcSize());
            }
        }
        if (start || prev.srcXy() != next.srcXy()) dpu.write(pipe + kSsppSrcXyOff, next.srcXy());
        if (start || prev.outSize() != next.outSize()) dpu.write(pipe + kSsppOutSizeOff, next.outSize());
        if (start || prev.outXy() != next.outXy()) dpu.write(pipe + kSsppOutXyOff, next.outXy());

        if (start) {
            for (unsigned s = 0U; s < 2U; ++s) {
                dpu.write(kLmBase[s] + kLmBlendConstOff, kConstAlphaOpaque);
                dpu.write(kLmBase[s] + kLmBlendOpOff, kBlendOpCoverage);

                const uint32_t ext2 = dpu.read(kCtl0Base + kCtlLayerExt2Off[s]);
                dpu.write(kCtl0Base + kCtlLayerExt2Off[s],
                          (ext2 & ~kCtlExt2Mask) | (kCtlExt2Val << kCtlExt2Shift));
            }
            const uint32_t fetch = dpu.read(kCtl0Base + kCtlFetchPipeOff);
            dpu.write(kCtl0Base + kCtlFetchPipeOff, fetch | kCursorFetchBit);
        }
    } else if (wasActive) {
        for (unsigned s = 0U; s < 2U; ++s) {
            const uint32_t ext2 = dpu.read(kCtl0Base + kCtlLayerExt2Off[s]);
            dpu.write(kCtl0Base + kCtlLayerExt2Off[s], ext2 & ~kCtlExt2Mask);

            dpu.write(kLmBase[s] + kLmBlendOpOff, defs.savedBlendOp[s]);
            dpu.write(kLmBase[s] + kLmBlendConstOff, defs.savedBlendAlpha[s]);
        }
        const uint32_t fetch = dpu.read(kCtl0Base + kCtlFetchPipeOff);
        dpu.write(kCtl0Base + kCtlFetchPipeOff, fetch & ~kCursorFetchBit);
    }
}

// Result of a cursor update/stage attempt. DeferredBusy preserves both WC slots
// and cursor visibility when scannedSlot is actively scanning out AND queuedSlot
// (!= scannedSlot) still has an unlatched SSPP_DMA3 flush in flight.
enum class UpdateStatus : uint8_t {
    Ok = 0,
    DeferredBusy = 1,
    Failed = 2,
};

// Stateful single-lock cursor controller managing glyph cache, double-buffer slot
// selection, live topology & INTF underrun validation, and telemetry counters.
struct Controller {
    PipeDefaults defaults{};
    Target current{};
    bool currentValid = false;
    bool faultLatched = false;

    // Double-buffer slot tracking:
    //   - scannedSlot: slot currently scanned by hardware SSPP_DMA3.
    //   - queuedSlot:  slot programmed into SSPP_DMA3 SRC0_ADDR (latched or armed).
    //   - slotInFlight: true while an SSPP_DMA3 flush (CTL_FLUSH or pendingFlush)
    //                   has been armed since the last observed flush-bit clear.
    // syncSlotState(dpu) runs before every flush write / pendingFlush arm so
    // scannedSlot never goes stale across move-only (sameGlyph) or hide calls,
    // and two-slots-busy (slotValid && slotInFlight && queuedSlot != scannedSlot)
    // returns UpdateStatus::DeferredBusy instead of overwriting either slot.
    uint8_t scannedSlot = 0U;
    uint8_t queuedSlot = 0U;
    bool slotValid = false;
    bool slotInFlight = false;

    // Cached rotated glyph identity (enables zero-copy move-only fast path).
    const void *cachedSurface = nullptr;
    uint32_t cachedSrcW = 0U;
    uint32_t cachedSrcH = 0U;
    uint64_t cachedStride = 0ULL;
    GlyphBounds cachedGlyph{};
    uint32_t cachedRotStride = 0U;

    // Staged cursor CTL_FLUSH bits waiting to coalesce into a same-VBlank
    // Layer-0 VIG0/VIG1 CTL_FLUSH (or flushed explicitly on CPU fallback).
    uint32_t pendingFlush = 0U;

    // Telemetry counters.
    uint32_t shows = 0U;
    uint32_t hides = 0U;
    uint32_t moves = 0U;
    uint32_t rots = 0U;
    uint32_t splitHits = 0U; // cursor straddling px=800 source-split seam
    uint32_t noOps = 0U;
    uint32_t coalesced = 0U;
    uint32_t busyDefers = 0U; // two-slots-busy deferrals preventing mid-scanout overwrite
    uint32_t fallbacks = 0U;
    uint32_t errs = 0U;
    uint32_t underrunFaults = 0U;
    uint32_t lastUnderrunIntr = 0U;
    uint32_t mapFails = 0U;
    uint32_t emptyGlyphs = 0U;
    uint32_t cropZeros = 0U;
    int32_t  lastPanelX = 0;
    int32_t  lastPanelY = 0;
    uint32_t lastRotUs = 0U;
    uint32_t maxRotUs = 0U;

    template <typename DpuBus>
    static bool runtimeTopologyOk(const DpuBus &dpu) {
        const uint32_t intf  = dpu.read(kCtl0Base + kCtlIntfActiveOff);
        const uint32_t dsc   = dpu.read(kCtl0Base + kCtlDscActiveOff);
        const uint32_t fetch = dpu.read(kCtl0Base + kCtlFetchPipeOff);
        const uint32_t ext0  = dpu.read(kCtl0Base + kCtlLayerExt2Off[0]);
        const uint32_t ext1  = dpu.read(kCtl0Base + kCtlLayerExt2Off[1]);
        const uint32_t lm0   = dpu.read(kLmBase[0] + kLmOpModeOff);
        const uint32_t lm1   = dpu.read(kLmBase[1] + kLmOpModeOff);
        const uint32_t vig1  = dpu.read(kVig1Base + kSsppOutXyOff);
        return intf == kExpectedIntfActive &&
               dsc == kExpectedDscActive &&
               fetch != UINT32_MAX &&
               (fetch & ~kCursorFetchMask) == kExpectedVigFetch &&
               ext0 != UINT32_MAX && ext1 != UINT32_MAX &&
               lm0 != UINT32_MAX && lm1 != UINT32_MAX &&
               (lm0 & kLmSplitRightBit) == 0U &&
               (lm1 & kLmSplitRightBit) != 0U &&
               vig1 == kExpectedVig1OutXy;
    }

    // Fail-safe runtime INTF_1/INTF_2 underrun guard (MDP_INTR_STATUS BIT(26)|BIT(28)).
    // If a new underrun appears while SSPP_DMA3 is active, immediately detach DMA3 back
    // to exact UEFI boot state, flush, and latch faultLatched to prevent any screen flashing.
    template <typename DpuBus>
    bool checkUnderrunAndDetach(DpuBus &dpu) {
        if (!currentValid || !current.visible()) return true;
        const uint32_t intr = dpu.read(kMdpIntrStatusOff);
        if (intr == UINT32_MAX ||
            ((intr & kMdpIntfUnderrunMask & ~defaults.bootUnderrunBits) != 0U)) {
            lastUnderrunIntr = intr;
            ++underrunFaults;
            ++errs;
            ++fallbacks;
            faultLatched = true;
            pendingFlush = 0U;
            slotInFlight = false;
            if (intr != UINT32_MAX) {
                program(dpu, current, true, Target{}, defaults);
                dpu.barrier();
                dpu.write(kCtl0Base + kCtlFlushOff, kStageFlush);
                dpu.barrier();
                current = Target{};
            }
            return false;
        }
        return true;
    }

    // Synchronize scannedSlot / slotInFlight against live CTL_FLUSH and pendingFlush.
    // Must be called BEFORE arming any new CTL_FLUSH write or pendingFlush bit so
    // a VSync latch that occurred prior to a move-only or hide update is never lost.
    template <typename DpuBus>
    bool syncSlotState(DpuBus &dpu) {
        const uint32_t fl = dpu.read(kCtl0Base + kCtlFlushOff);
        if (fl == UINT32_MAX) {
            ++errs;
            ++fallbacks;
            faultLatched = true;
            pendingFlush = 0U;
            slotInFlight = false;
            current = Target{};
            currentValid = true;
            return false;
        }
        if (((fl | pendingFlush) & kPipeFlushBit) == 0U) {
            if (slotValid) scannedSlot = queuedSlot;
            slotInFlight = false;
        }
        return true;
    }

    template <typename DpuBus>
    bool commitTarget(DpuBus &dpu, const Target &next, bool deferFlush = false,
                      bool alreadySynced = false) {
        if (faultLatched) {
            ++fallbacks;
            return false;
        }
        if (!runtimeTopologyOk(dpu)) {
            ++errs;
            ++fallbacks;
            faultLatched = true;
            pendingFlush = 0U;
            slotInFlight = false;
            current = Target{};
            currentValid = true;
            return false;
        }
        if (!checkUnderrunAndDetach(dpu)) {
            return false;
        }
        if (!alreadySynced && !syncSlotState(dpu)) {
            return false;
        }
        const uint32_t stepMask = flushMask(current, currentValid, next) & kAllowedFlushMask;
        if (stepMask == 0U && currentValid && current.sameGeometry(next)) {
            if (!deferFlush && pendingFlush != 0U) {
                const uint32_t fl = pendingFlush & kAllowedFlushMask;
                pendingFlush = 0U;
                if ((fl & kPipeFlushBit) != 0U) slotInFlight = true;
                dpu.barrier();
                dpu.write(kCtl0Base + kCtlFlushOff, fl);
                dpu.barrier();
            } else {
                ++noOps;
            }
            return true;
        }
        program(dpu, current, currentValid, next, defaults);
        dpu.barrier();
        const uint32_t combined = (pendingFlush | stepMask) & kAllowedFlushMask;
        if ((combined & kPipeFlushBit) != 0U) slotInFlight = true;
        if (deferFlush) {
            pendingFlush = combined;
        } else {
            pendingFlush = 0U;
            if (combined != 0U) {
                dpu.write(kCtl0Base + kCtlFlushOff, combined);
                dpu.barrier();
            }
        }
        current = next;
        currentValid = true;
        return true;
    }

    // Consume staged cursor CTL_FLUSH bits to OR atomically into a Layer-0 VIG0/1
    // CTL_FLUSH write (single VBlank latch for desktop + cursor). Leaves slotInFlight
    // armed until the hardware CTL_FLUSH pipe bit actually clears at VSync.
    uint32_t takePendingFlush() {
        const uint32_t mask = pendingFlush & kAllowedFlushMask;
        pendingFlush = 0U;
        if ((mask & kPipeFlushBit) != 0U) slotInFlight = true;
        if (mask != 0U) ++coalesced;
        return mask;
    }

    // Flush any remaining staged cursor bits if Layer-0 took a CPU fallback or dropped.
    template <typename DpuBus>
    bool flushPending(DpuBus &dpu) {
        const uint32_t mask = pendingFlush & kAllowedFlushMask;
        if (mask == 0U) return true;
        if (faultLatched) {
            pendingFlush = 0U;
            slotInFlight = false;
            return false;
        }
        if (!runtimeTopologyOk(dpu)) {
            ++errs;
            ++fallbacks;
            faultLatched = true;
            pendingFlush = 0U;
            slotInFlight = false;
            current = Target{};
            currentValid = true;
            return false;
        }
        if (!checkUnderrunAndDetach(dpu)) {
            return false;
        }
        // Keep pendingFlush set during syncSlotState so an un-written staged flush
        // never prematurely advances scannedSlot before CTL_FLUSH receives it.
        if (!syncSlotState(dpu)) {
            return false;
        }
        pendingFlush = 0U;
        if ((mask & kPipeFlushBit) != 0U) slotInFlight = true;
        dpu.barrier();
        dpu.write(kCtl0Base + kCtlFlushOff, mask);
        dpu.barrier();
        return true;
    }

    template <typename DpuBus>
    bool hide(DpuBus &dpu, bool deferFlush = false, bool alreadySynced = false) {
        if (faultLatched) {
            // Post-fault hide/teardown is an idempotent no-op without touching faulted MMIO.
            pendingFlush = 0U;
            slotInFlight = false;
            current = Target{};
            currentValid = true;
            return true;
        }
        if (!currentValid || !current.visible()) {
            current = Target{};
            currentValid = true;
            if (!deferFlush) (void)flushPending(dpu);
            else if (!alreadySynced) (void)syncSlotState(dpu);
            return true;
        }
        const bool ok = commitTarget(dpu, Target{}, deferFlush, alreadySynced);
        if (ok) ++hides;
        return ok;
    }

    // Update cursor from a mapped BGRA8888 surface with optional IOMFB source crop
    // [cropX, cropX+cropW) x [cropY, cropY+cropH). Caller provides the two WC slot
    // virtual pointers slotVa[0..1] (each kSlotBytes bytes).
    // panelX/panelY is the landscape coordinate where surface pixel (0, 0) lands
    // (i.e. dstX - srcX, dstY - srcY for edge-clipped swaps).
    template <typename DpuBus>
    UpdateStatus updateCropped(DpuBus &dpu, volatile void *slotVa[2],
                               const void *surfaceId, const void *srcPixels,
                               uint64_t srcBytes, uint64_t srcStride,
                               uint32_t srcW, uint32_t srcH,
                               uint32_t cropX, uint32_t cropY,
                               uint32_t cropW, uint32_t cropH,
                               int32_t panelX, int32_t panelY,
                               bool deferFlush = false) {
        if (faultLatched || !slotVa || !slotVa[0] || !slotVa[1]) {
            ++fallbacks;
            return UpdateStatus::Failed;
        }

        if (cropW == 0U || cropH == 0U) {
            ++cropZeros;
            lastPanelX = panelX;
            lastPanelY = panelY;
            return hide(dpu, deferFlush) ? UpdateStatus::Ok : UpdateStatus::Failed;
        }

        GlyphBounds gb{};
        if (!scanGlyphAndHash(srcPixels, srcBytes, srcStride, srcW, srcH, gb)) {
            ++fallbacks;
            return UpdateStatus::Failed;
        }

        // Completely transparent cursor surface -> cleanly detach SSPP_DMA3.
        if (gb.empty()) {
            ++emptyGlyphs;
            return hide(dpu, deferFlush) ? UpdateStatus::Ok : UpdateStatus::Failed;
        }

        if (!runtimeTopologyOk(dpu)) {
            ++errs;
            ++fallbacks;
            faultLatched = true;
            pendingFlush = 0U;
            slotInFlight = false;
            current = Target{};
            currentValid = true;
            return UpdateStatus::Failed;
        }
        if (!checkUnderrunAndDetach(dpu)) {
            return UpdateStatus::Failed;
        }
        // Always sync scannedSlot / slotInFlight BEFORE sameGlyph moves or glyph
        // uploads so a VSync clear before a move-only call is never lost.
        if (!syncSlotState(dpu)) {
            return UpdateStatus::Failed;
        }

        const bool sameGlyph = slotValid &&
                               cachedSurface == surfaceId &&
                               cachedSrcW == srcW &&
                               cachedSrcH == srcH &&
                               cachedStride == srcStride &&
                               cachedGlyph.hash == gb.hash &&
                               cachedGlyph.x == gb.x && cachedGlyph.y == gb.y &&
                               cachedGlyph.w == gb.w && cachedGlyph.h == gb.h &&
                               cachedRotStride != 0U;

        const bool wasVisible = currentValid && current.visible();
        uint8_t useSlot = queuedSlot;
        uint32_t rotStride = cachedRotStride;
        bool dirtyPixels = false;

        if (!sameGlyph) {
            useSlot = slotValid ? uint8_t(scannedSlot ^ 1U) : 0U;
            rotStride = alignStride(gb.h);
            dirtyPixels = true;
        }

        const Target next = planLandscapeCropped(kSlotPa[useSlot], rotStride,
                                                 panelX, panelY,
                                                 gb.x, gb.y, gb.w, gb.h,
                                                 cropX, cropY, cropW, cropH,
                                                 dirtyPixels);
        if (!next.visible()) {
            // Completely clipped outside [0, 2560) x [0, 1600) or crop rect: detach SSPP_DMA3
            // without touching either WC slot or cachedGlyph.
            ++cropZeros;
            lastPanelX = panelX;
            lastPanelY = panelY;
            return hide(dpu, deferFlush, /*alreadySynced=*/true)
                ? UpdateStatus::Ok
                : UpdateStatus::Failed;
        }

        if (!sameGlyph) {
            // Both WC slots are occupied when scannedSlot is actively scanning out AND
            // queuedSlot (!= scannedSlot) still has an unlatched pipe flush in flight.
            // Defer cleanly instead of overwriting either slot or hiding the cursor.
            if (slotValid && slotInFlight && queuedSlot != scannedSlot) {
                ++busyDefers;
                return UpdateStatus::DeferredBusy;
            }
            uint32_t actualRotStride = 0U;
            if (!rotate90CwBgra(slotVa[useSlot], kSlotBytes, actualRotStride,
                                srcPixels, srcBytes, srcStride, srcW, srcH,
                                gb.x, gb.y, gb.w, gb.h) ||
                actualRotStride != rotStride) {
                ++fallbacks;
                return UpdateStatus::Failed;
            }
            dpu.barrier();
        }

        const bool ok = commitTarget(dpu, next, deferFlush, /*alreadySynced=*/true);
        if (!ok) {
            return UpdateStatus::Failed;
        }

        if (!sameGlyph) {
            cachedSurface = surfaceId;
            cachedSrcW = srcW;
            cachedSrcH = srcH;
            cachedStride = srcStride;
            cachedGlyph = gb;
            cachedRotStride = rotStride;
            if (!slotValid) scannedSlot = useSlot;
            queuedSlot = useSlot;
            slotValid = true;
            ++rots;
        }
        lastPanelX = panelX;
        lastPanelY = panelY;
        if (!wasVisible) ++shows;
        else ++moves;
        if (next.crossesSeam()) ++splitHits;
        return UpdateStatus::Ok;
    }

    template <typename DpuBus>
    UpdateStatus update(DpuBus &dpu, volatile void *slotVa[2],
                        const void *surfaceId, const void *srcPixels,
                        uint64_t srcBytes, uint64_t srcStride,
                        uint32_t srcW, uint32_t srcH,
                        int32_t panelX, int32_t panelY,
                        bool deferFlush = false) {
        return updateCropped(dpu, slotVa, surfaceId, srcPixels, srcBytes, srcStride,
                             srcW, srcH, 0U, 0U, srcW, srcH, panelX, panelY, deferFlush);
    }
};

} // namespace gaokun::dpu_cursor
