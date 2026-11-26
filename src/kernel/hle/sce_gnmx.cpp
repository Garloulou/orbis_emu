// =========================================================================
// libSceGnmx : couche haut niveau GNMX (GfxContext, CUE, shaders, draws)
// Inspiré du modèle PM4 / ConstantUpdateEngine de shadPS4
// =========================================================================

#include "kernel/hle/hle_internal.h"
#include "kernel/gnm.h"
#include <cstring>

namespace Kernel {

namespace {

// Disposition simplifiée d'un Gnmx::CommandBuffer (m_beginptr, m_endptr, m_cmdptr)
struct GnmxCmdBuf {
    uint32_t* m_cmdptr;
    uint32_t* m_beginptr;
    uint32_t* m_endptr;
};

struct GnmxGfxContext {
    GnmxCmdBuf dcb;
    GnmxCmdBuf ccb;
    void*      cue;
};

inline uint32_t pm4_hdr(uint8_t op, uint32_t total_dwords) {
    return (3U << 30) | (((total_dwords - 2U) & 0x3FFFU) << 16) | (static_cast<uint32_t>(op) << 8);
}

inline void dcb_emit(GnmxCmdBuf& cb, const uint32_t* words, uint32_t count) {
    if (!cb.m_cmdptr || !words || count == 0) return;
    if (cb.m_endptr && (cb.m_cmdptr + count > cb.m_endptr)) return;
    std::memcpy(cb.m_cmdptr, words, count * sizeof(uint32_t));
    cb.m_cmdptr += count;
}

inline void dcb_set_context_reg(GnmxCmdBuf& cb, uint16_t offset, uint32_t value) {
    uint32_t pkt[3] = { pm4_hdr(IT_SET_CONTEXT_REG, 3), offset, value };
    dcb_emit(cb, pkt, 3);
}

inline void dcb_set_sh_reg(GnmxCmdBuf& cb, uint16_t offset, const uint32_t* values, uint32_t n) {
    if (n == 0 || n > 16) return;
    uint32_t pkt[18];
    pkt[0] = pm4_hdr(IT_SET_SH_REG, 2 + n);
    pkt[1] = offset;
    for (uint32_t i = 0; i < n; ++i) pkt[2 + i] = values[i];
    dcb_emit(cb, pkt, 2 + n);
}

} // namespace

static int32_t SYSV_ABI hle_sceGnmxInitializeGfxContext(GnmxGfxContext* ctx,
                                                        void* cueHeap, uint32_t cueSize,
                                                        void* dcbBuffer, uint32_t dcbSizeInBytes,
                                                        void* ccbBuffer, uint32_t ccbSizeInBytes) {
    (void)cueSize;
    if (!ctx) return -0x7FFDFFEA;
    ctx->cue = cueHeap;
    ctx->dcb.m_beginptr = static_cast<uint32_t*>(dcbBuffer);
    ctx->dcb.m_cmdptr   = static_cast<uint32_t*>(dcbBuffer);
    ctx->dcb.m_endptr   = dcbBuffer ? (static_cast<uint32_t*>(dcbBuffer) + (dcbSizeInBytes / 4U)) : nullptr;
    ctx->ccb.m_beginptr = static_cast<uint32_t*>(ccbBuffer);
    ctx->ccb.m_cmdptr   = static_cast<uint32_t*>(ccbBuffer);
    ctx->ccb.m_endptr   = ccbBuffer ? (static_cast<uint32_t*>(ccbBuffer) + (ccbSizeInBytes / 4U)) : nullptr;
    return 0;
}

static void SYSV_ABI hle_sceGnmxResetGfxContext(GnmxGfxContext* ctx) {
    if (!ctx) return;
    ctx->dcb.m_cmdptr = ctx->dcb.m_beginptr;
    ctx->ccb.m_cmdptr = ctx->ccb.m_beginptr;
}

static int32_t SYSV_ABI hle_sceGnmxSubmitGfxContext(GnmxGfxContext* ctx) {
    if (!ctx || !ctx->dcb.m_beginptr || !ctx->dcb.m_cmdptr) return 0;
    if (ctx->dcb.m_cmdptr > ctx->dcb.m_beginptr) {
        void* dcb_addr = ctx->dcb.m_beginptr;
        uint32_t dcb_sz = static_cast<uint32_t>((ctx->dcb.m_cmdptr - ctx->dcb.m_beginptr) * 4U);
        void* ccb_addr = ctx->ccb.m_beginptr;
        uint32_t ccb_sz = (ctx->ccb.m_cmdptr > ctx->ccb.m_beginptr)
            ? static_cast<uint32_t>((ctx->ccb.m_cmdptr - ctx->ccb.m_beginptr) * 4U) : 0U;
        GnmProcessor::instance().submit_command_buffers(1, &dcb_addr, &dcb_sz, &ccb_addr, &ccb_sz);
    }
    return 0;
}

static int32_t SYSV_ABI hle_sceGnmxSubmitAndFlipGfxContext(GnmxGfxContext* ctx, int32_t videoOutHandle,
                                                            uint32_t displayBufferIndex, uint32_t flipMode, int64_t flipArg) {
    (void)videoOutHandle; (void)flipMode;
    hle_sceGnmxSubmitGfxContext(ctx);
    g_last_flip_arg = static_cast<uint64_t>(flipArg);
    DisplayManager::instance().submit_flip(static_cast<int>(displayBufferIndex));
    notify_flip_events(flipArg);
    restore_current_tcb_fs();
    return 0;
}

static void SYSV_ABI hle_sceGnmxDrawInitDefaultHardwareState(GnmxGfxContext* ctx) {
    if (!ctx) return;
    dcb_set_context_reg(ctx->dcb, CTX_CB_TARGET_MASK, 0xFU);
    dcb_set_context_reg(ctx->dcb, CTX_DB_DEPTH_CONTROL, 0U);
    dcb_set_context_reg(ctx->dcb, CTX_CB_BLEND0_CONTROL, 0U);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SU_SC_MODE_CNTL, 0U);
    dcb_set_context_reg(ctx->dcb, CTX_VGT_INDX_OFFSET, 0U);
}

static void SYSV_ABI hle_sceGnmxSetVsShader(GnmxGfxContext* ctx, const uint32_t* vsRegs, uint32_t shaderModifier) {
    (void)shaderModifier;
    if (!ctx || !vsRegs) return;
    dcb_set_sh_reg(ctx->dcb, SH_SPI_SHADER_PGM_LO_VS, vsRegs, 4);
}

static void SYSV_ABI hle_sceGnmxSetPsShader(GnmxGfxContext* ctx, const uint32_t* psRegs) {
    if (!ctx || !psRegs) return;
    dcb_set_sh_reg(ctx->dcb, SH_SPI_SHADER_PGM_LO_PS, psRegs, 4);
}

static void SYSV_ABI hle_sceGnmxSetCsShader(GnmxGfxContext* ctx, const uint32_t* csRegs, uint32_t shaderModifier) {
    (void)ctx; (void)csRegs; (void)shaderModifier;
}

static void SYSV_ABI hle_sceGnmxSetVsharp(GnmxGfxContext* ctx, uint32_t stage, uint32_t startSlot, const uint32_t* vsharp) {
    if (!ctx || !vsharp) return;
    uint16_t base = (stage == 0) ? SH_SPI_SHADER_USER_DATA_PS0 : SH_SPI_SHADER_USER_DATA_VS0;
    if (startSlot <= 12) dcb_set_sh_reg(ctx->dcb, static_cast<uint16_t>(base + startSlot), vsharp, 4);
}

static void SYSV_ABI hle_sceGnmxSetTsharp(GnmxGfxContext* ctx, uint32_t stage, uint32_t startSlot, const uint32_t* tsharp) {
    if (!ctx || !tsharp) return;
    uint16_t base = (stage == 0) ? SH_SPI_SHADER_USER_DATA_PS0 : SH_SPI_SHADER_USER_DATA_VS0;
    if (startSlot <= 8) dcb_set_sh_reg(ctx->dcb, static_cast<uint16_t>(base + startSlot), tsharp, 8);
}

static void SYSV_ABI hle_sceGnmxSetSsharp(GnmxGfxContext* ctx, uint32_t stage, uint32_t startSlot, const uint32_t* ssharp) {
    if (!ctx || !ssharp) return;
    uint16_t base = (stage == 0) ? SH_SPI_SHADER_USER_DATA_PS0 : SH_SPI_SHADER_USER_DATA_VS0;
    if (startSlot <= 12) dcb_set_sh_reg(ctx->dcb, static_cast<uint16_t>(base + startSlot), ssharp, 4);
}

static void SYSV_ABI hle_sceGnmxSetRenderTarget(GnmxGfxContext* ctx, uint32_t rtIndex, const uint32_t* rt) {
    if (!ctx || !rt || rtIndex != 0) return;
    // RenderTarget::m_regs[0..7] -> CB_COLOR0_BASE..ATTRIB
    for (uint16_t i = 0; i < 6; ++i) {
        dcb_set_context_reg(ctx->dcb, static_cast<uint16_t>(CTX_CB_COLOR0_BASE + i), rt[i]);
    }
}

static void SYSV_ABI hle_sceGnmxSetDepthRenderTarget(GnmxGfxContext* ctx, const uint32_t* depthRt) {
    if (!ctx || !depthRt) return;
    dcb_set_context_reg(ctx->dcb, CTX_DB_Z_INFO, depthRt[0]);
    dcb_set_context_reg(ctx->dcb, CTX_DB_Z_READ_BASE, depthRt[2]);
    dcb_set_context_reg(ctx->dcb, CTX_DB_Z_WRITE_BASE, depthRt[3]);
}

static void SYSV_ABI hle_sceGnmxSetViewport(GnmxGfxContext* ctx, uint32_t vpId, float dmin, float dmax,
                                            const float* scale, const float* offset) {
    (void)vpId; (void)dmin; (void)dmax;
    if (!ctx || !scale || !offset) return;
    uint32_t xs = 0, xo = 0, ys = 0, yo = 0, zs = 0, zo = 0;
    std::memcpy(&xs, &scale[0], 4);  std::memcpy(&xo, &offset[0], 4);
    std::memcpy(&ys, &scale[1], 4);  std::memcpy(&yo, &offset[1], 4);
    std::memcpy(&zs, &scale[2], 4);  std::memcpy(&zo, &offset[2], 4);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SC_VPORT_XSCALE_0, xs);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SC_VPORT_XOFFSET_0, xo);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SC_VPORT_YSCALE_0, ys);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SC_VPORT_YOFFSET_0, yo);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SC_VPORT_ZSCALE_0, zs);
    dcb_set_context_reg(ctx->dcb, CTX_PA_SC_VPORT_ZOFFSET_0, zo);
}

static void SYSV_ABI hle_sceGnmxSetDepthStencilControl(GnmxGfxContext* ctx, uint32_t reg) {
    if (ctx) dcb_set_context_reg(ctx->dcb, CTX_DB_DEPTH_CONTROL, reg);
}

static void SYSV_ABI hle_sceGnmxSetBlendControl(GnmxGfxContext* ctx, uint32_t rtIndex, uint32_t reg) {
    if (ctx && rtIndex == 0) dcb_set_context_reg(ctx->dcb, CTX_CB_BLEND0_CONTROL, reg);
}

static void SYSV_ABI hle_sceGnmxSetPrimitiveSetup(GnmxGfxContext* ctx, uint32_t reg) {
    if (ctx) dcb_set_context_reg(ctx->dcb, CTX_PA_SU_SC_MODE_CNTL, reg);
}

static void SYSV_ABI hle_sceGnmxSetPrimitiveType(GnmxGfxContext* ctx, uint32_t primType) {
    if (!ctx) return;
    uint32_t pkt[3] = { pm4_hdr(IT_SET_UCONFIG_REG, 3), 0x242U, primType };
    dcb_emit(ctx->dcb, pkt, 3);
}

static void SYSV_ABI hle_sceGnmxSetIndexType(GnmxGfxContext* ctx, uint32_t indexType) {
    if (!ctx) return;
    uint32_t pkt[2] = { pm4_hdr(IT_INDEX_TYPE, 2), indexType };
    dcb_emit(ctx->dcb, pkt, 2);
}

static void SYSV_ABI hle_sceGnmxDrawIndex(GnmxGfxContext* ctx, uint32_t indexCount, const void* indexAddr) {
    if (!ctx) return;
    uint64_t addr = reinterpret_cast<uint64_t>(indexAddr);
    uint32_t pkt[6] = {
        pm4_hdr(IT_DRAW_INDEX_2, 6),
        indexCount,
        static_cast<uint32_t>(addr & 0xFFFFFFFFULL),
        static_cast<uint32_t>((addr >> 32) & 0xFFFFFFFFULL),
        indexCount,
        0U
    };
    dcb_emit(ctx->dcb, pkt, 6);
}

static void SYSV_ABI hle_sceGnmxDrawIndexAuto(GnmxGfxContext* ctx, uint32_t indexCount) {
    if (!ctx) return;
    uint32_t pkt[3] = { pm4_hdr(IT_DRAW_INDEX_AUTO, 3), indexCount, 0U };
    dcb_emit(ctx->dcb, pkt, 3);
}

static void SYSV_ABI hle_sceGnmxDrawIndexOffset(GnmxGfxContext* ctx, uint32_t indexOffset, uint32_t indexCount) {
    if (!ctx) return;
    uint32_t pkt[4] = { pm4_hdr(IT_DRAW_INDEX_OFFSET_2, 4), indexCount, indexOffset, indexCount };
    dcb_emit(ctx->dcb, pkt, 4);
}

static void SYSV_ABI hle_sceGnmxDispatch(GnmxGfxContext* ctx, uint32_t tx, uint32_t ty, uint32_t tz) {
    if (!ctx) return;
    uint32_t pkt[5] = { pm4_hdr(IT_DISPATCH_DIRECT, 5), tx, ty, tz, 1U };
    dcb_emit(ctx->dcb, pkt, 5);
}

static void SYSV_ABI hle_sceGnmxNop() {}

void register_sce_gnmx(SyscallManager& mgr) {
    REG_HLE("sceGnmxInitializeGfxContext", hle_sceGnmxInitializeGfxContext);
    REG_HLE("sceGnmxResetGfxContext", hle_sceGnmxResetGfxContext);
    REG_HLE("sceGnmxSubmitGfxContext", hle_sceGnmxSubmitGfxContext);
    REG_HLE("sceGnmxSubmitAndFlipGfxContext", hle_sceGnmxSubmitAndFlipGfxContext);
    REG_HLE("sceGnmxDrawInitDefaultHardwareState", hle_sceGnmxDrawInitDefaultHardwareState);
    REG_HLE("sceGnmxSetVsShader", hle_sceGnmxSetVsShader);
    REG_HLE("sceGnmxSetPsShader", hle_sceGnmxSetPsShader);
    REG_HLE("sceGnmxSetCsShader", hle_sceGnmxSetCsShader);
    REG_HLE("sceGnmxSetVsharp", hle_sceGnmxSetVsharp);
    REG_HLE("sceGnmxSetTsharp", hle_sceGnmxSetTsharp);
    REG_HLE("sceGnmxSetSsharp", hle_sceGnmxSetSsharp);
    REG_HLE("sceGnmxSetRenderTarget", hle_sceGnmxSetRenderTarget);
    REG_HLE("sceGnmxSetDepthRenderTarget", hle_sceGnmxSetDepthRenderTarget);
    REG_HLE("sceGnmxSetViewport", hle_sceGnmxSetViewport);
    REG_HLE("sceGnmxSetDepthStencilControl", hle_sceGnmxSetDepthStencilControl);
    REG_HLE("sceGnmxSetBlendControl", hle_sceGnmxSetBlendControl);
    REG_HLE("sceGnmxSetPrimitiveSetup", hle_sceGnmxSetPrimitiveSetup);
    REG_HLE("sceGnmxSetPrimitiveType", hle_sceGnmxSetPrimitiveType);
    REG_HLE("sceGnmxSetIndexType", hle_sceGnmxSetIndexType);
    REG_HLE("sceGnmxDrawIndex", hle_sceGnmxDrawIndex);
    REG_HLE("sceGnmxDrawIndexAuto", hle_sceGnmxDrawIndexAuto);
    REG_HLE("sceGnmxDrawIndexOffset", hle_sceGnmxDrawIndexOffset);
    REG_HLE("sceGnmxDispatch", hle_sceGnmxDispatch);
    REG_HLE("sceGnmxPushMarker", hle_sceGnmxNop);
    REG_HLE("sceGnmxPopMarker", hle_sceGnmxNop);
    REG_HLE("sceGnmxSetMarker", hle_sceGnmxNop);
}

} // namespace Kernel
