#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

#ifdef _WIN32
#define GNM_SYSV_ABI __attribute__((sysv_abi))
#else
#define GNM_SYSV_ABI
#endif

namespace Kernel {

// =========================================================================
// Opcodes PM4 Type-3 (AMD GCN Sea Islands / PS4 Liverpool)
// =========================================================================
enum Pm4Opcode : uint8_t {
    IT_NOP                      = 0x10,
    IT_SET_BASE                 = 0x11,
    IT_CLEAR_STATE              = 0x12,
    IT_INDEX_BUFFER_SIZE        = 0x13,
    IT_DISPATCH_DIRECT          = 0x15,
    IT_DISPATCH_INDIRECT        = 0x16,
    IT_SET_PREDICATION          = 0x20,
    IT_DRAW_INDEX_OFFSET_2      = 0x24,
    IT_INDEX_BASE               = 0x26,
    IT_DRAW_INDEX_2             = 0x27,
    IT_DRAW_INDEX_INDIRECT      = 0x28,
    IT_DRAW_INDEX_MULTI_INST    = 0x29,
    IT_INDEX_TYPE               = 0x2A,
    IT_DRAW_INDEX_AUTO          = 0x2D,
    IT_DRAW_OPAQUE_AUTO         = 0x2E,
    IT_NUM_INSTANCES            = 0x2F,
    IT_WRITE_DATA               = 0x37,
    IT_MEM_SEMAPHORE            = 0x39,
    IT_WAIT_REG_MEM             = 0x3C,
    IT_INDIRECT_BUFFER          = 0x3F,
    IT_EVENT_WRITE              = 0x46,
    IT_EVENT_WRITE_EOP          = 0x47,
    IT_DMA_DATA                 = 0x50,
    IT_SET_CONFIG_REG           = 0x68,
    IT_SET_CONTEXT_REG          = 0x69,
    IT_SET_SH_REG               = 0x76,
    IT_SET_UCONFIG_REG          = 0x79,
};

// Offsets relatifs dans SET_CONTEXT_REG (base hardware = 0x28000, index = (addr - 0x28000)/4)
enum GnmContextReg : uint16_t {
    CTX_PA_SC_SCREEN_SCISSOR_TL = 0x00C,
    CTX_PA_SC_SCREEN_SCISSOR_BR = 0x00D,
    CTX_DB_Z_INFO               = 0x010,
    CTX_DB_STENCIL_INFO         = 0x011,
    CTX_DB_Z_READ_BASE          = 0x012,
    CTX_DB_Z_WRITE_BASE         = 0x014,
    CTX_PA_SC_WINDOW_SCISSOR_TL = 0x081,
    CTX_PA_SC_WINDOW_SCISSOR_BR = 0x082,
    CTX_CB_TARGET_MASK          = 0x08E,
    CTX_CB_SHADER_MASK          = 0x08F,
    CTX_VGT_INDX_OFFSET         = 0x102,
    CTX_CB_BLEND_RED            = 0x105, // 0x28414
    CTX_CB_BLEND_GREEN          = 0x106,
    CTX_CB_BLEND_BLUE           = 0x107,
    CTX_CB_BLEND_ALPHA          = 0x108,
    CTX_DB_STENCIL_CONTROL      = 0x10B,
    CTX_DB_STENCILREFMASK       = 0x10C,
    CTX_DB_STENCILREFMASK_BF    = 0x10D,
    CTX_PA_SC_VPORT_ZMIN_0      = 0x0B4, // 0x282D0
    CTX_PA_SC_VPORT_ZMAX_0      = 0x0B5, // 0x282D4
    CTX_PA_SC_VPORT_XSCALE_0    = 0x10F,
    CTX_PA_SC_VPORT_XOFFSET_0   = 0x110,
    CTX_PA_SC_VPORT_YSCALE_0    = 0x111,
    CTX_PA_SC_VPORT_YOFFSET_0   = 0x112,
    CTX_PA_SC_VPORT_ZSCALE_0    = 0x113,
    CTX_PA_SC_VPORT_ZOFFSET_0   = 0x114,
    CTX_SPI_PS_INPUT_ENA        = 0x1B3,
    CTX_SPI_PS_INPUT_ADDR       = 0x1B4,
    CTX_SPI_SHADER_COL_FORMAT   = 0x1C5,
    CTX_CB_BLEND0_CONTROL       = 0x1E0,
    CTX_DB_DEPTH_CONTROL        = 0x200,
    CTX_CB_COLOR_CONTROL        = 0x202,
    CTX_PA_CL_CLIP_CNTL         = 0x204, // 0x28810
    CTX_PA_SU_SC_MODE_CNTL      = 0x205, // 0x28814
    CTX_PA_CL_VTE_CNTL          = 0x206, // 0x28818
    CTX_VGT_PRIMITIVE_TYPE      = 0x242, // UConfig 0x30908 sur Sea Islands
    CTX_PA_SU_POLY_OFFSET_DB_FMT_CNTL = 0x2DE, // 0x28B78
    CTX_PA_SU_POLY_OFFSET_CLAMP       = 0x2DF,
    CTX_PA_SU_POLY_OFFSET_FRONT_SCALE = 0x2E0,
    CTX_PA_SU_POLY_OFFSET_FRONT_OFFSET = 0x2E1,
    CTX_PA_SU_POLY_OFFSET_BACK_SCALE  = 0x2E2,
    CTX_PA_SU_POLY_OFFSET_BACK_OFFSET = 0x2E3,
    CTX_CB_COLOR0_BASE          = 0x318,
    CTX_CB_COLOR0_PITCH         = 0x319,
    CTX_CB_COLOR0_SLICE         = 0x31A,
    CTX_CB_COLOR0_VIEW          = 0x31B,
    CTX_CB_COLOR0_INFO          = 0x31C,
    CTX_CB_COLOR0_ATTRIB        = 0x31D,
    CTX_CB_COLOR0_DCC_CONTROL   = 0x31E,
    CTX_CB_COLOR0_CMASK         = 0x31F,
    CTX_CB_COLOR0_FMASK         = 0x321,
    CTX_CB_COLOR0_CLEAR_WORD0   = 0x323,
    CTX_CB_COLOR0_CLEAR_WORD1   = 0x324,
};

// Offsets relatifs dans SET_SH_REG (base hardware = 0xB000, index = (addr - 0xB000)/4)
enum GnmShReg : uint16_t {
    SH_SPI_SHADER_PGM_LO_PS     = 0x008,
    SH_SPI_SHADER_PGM_HI_PS     = 0x009,
    SH_SPI_SHADER_PGM_RSRC1_PS  = 0x00A,
    SH_SPI_SHADER_PGM_RSRC2_PS  = 0x00B,
    SH_SPI_SHADER_USER_DATA_PS0 = 0x00C, // .. 0x01B (16 regs)

    SH_SPI_SHADER_PGM_LO_VS     = 0x048,
    SH_SPI_SHADER_PGM_HI_VS     = 0x049,
    SH_SPI_SHADER_PGM_RSRC1_VS  = 0x04A,
    SH_SPI_SHADER_PGM_RSRC2_VS  = 0x04B,
    SH_SPI_SHADER_USER_DATA_VS0 = 0x04C, // .. 0x05B (16 regs)

    SH_SPI_SHADER_PGM_LO_CS     = 0x20C,
    SH_SPI_SHADER_PGM_HI_CS     = 0x20D,
    SH_SPI_SHADER_USER_DATA_CS0 = 0x240, // 0xB900 .. 0xB93C (16 regs)
};

// =========================================================================
// Structures de registres shaders PS4 (libSceGnmDriver)
// =========================================================================
struct VsStageRegisters {
    uint32_t spiShaderPgmLoVs;
    uint32_t spiShaderPgmHiVs;
    uint32_t spiShaderPgmRsrc1Vs;
    uint32_t spiShaderPgmRsrc2Vs;
    uint32_t spiVsOutConfig;
    uint32_t spiShaderPosFormat;
    uint32_t paClVsOutCntl;
};

struct PsStageRegisters {
    uint32_t spiShaderPgmLoPs;
    uint32_t spiShaderPgmHiPs;
    uint32_t spiShaderPgmRsrc1Ps;
    uint32_t spiShaderPgmRsrc2Ps;
    uint32_t spiShaderZFormat;
    uint32_t spiShaderColFormat;
    uint32_t spiPsInputEna;
    uint32_t spiPsInputAddr;
    uint32_t spiPsInControl;
    uint32_t spiBarycCntl;
    uint32_t dbShaderControl;
    uint32_t cbShaderMask;
};

struct CsStageRegisters {
    uint32_t computePgmLo;
    uint32_t computePgmHi;
    uint32_t computePgmRsrc1;
    uint32_t computePgmRsrc2;
    uint32_t computeNumThreadX;
    uint32_t computeNumThreadY;
    uint32_t computeNumThreadZ;
};

// =========================================================================
// État GPU & Processeur de commandes PM4
// =========================================================================
struct GpuState {
    uint32_t context_regs[1024]{};
    uint32_t sh_regs[1024]{};
    uint32_t uconfig_regs[1024]{};

    GpuState() {
        context_regs[CTX_CB_TARGET_MASK] = 0xFU;
    }

    uint64_t index_base = 0;
    uint32_t num_instances = 1;
    uint32_t index_type = 0;     // 0 = 16-bit, 1 = 32-bit
    uint32_t primitive_type = 4; // 4 = DI_PT_TRILIST

    uint64_t total_draws = 0;
    uint64_t total_dispatches = 0;
    uint64_t total_dma = 0;
};

class GnmProcessor {
public:
    static GnmProcessor& instance();

    // Décode et exécute les command buffers soumis par sceGnmSubmit*
    void submit_command_buffers(uint32_t count,
                                void* const* dcb_addrs,
                                const uint32_t* dcb_sizes,
                                void* const* ccb_addrs,
                                const uint32_t* ccb_sizes);

    // Enregistre les adresses des display buffers pour aider au mapping CB_COLOR0 -> écran
    void set_display_buffers(void* const* addrs, int count);

    const GpuState& state() const { return m_state; }

private:
    GnmProcessor() = default;

    void process_dcb(const uint32_t* dwords, uint32_t num_dwords, int depth = 0);
    void handle_type3(uint8_t opcode, uint32_t header, const uint32_t* payload, uint32_t count);

    // Constant Engine (CCB) : execute en parallele du DE, synchronise par compteurs CE/DE.
    // run_ce(true) avance le CE jusqu'a ce qu'il soit en avance sur le DE ; run_ce(false) le vide.
    void run_ce(bool until_ahead);

    void exec_dma_data(const uint32_t* payload, uint32_t count);
    void exec_event_write_eop(const uint32_t* payload, uint32_t count);
    void exec_draw_index(uint32_t index_count, uint64_t index_addr, bool auto_index);

    std::mutex m_mtx;
    GpuState m_state;
    void* m_display_buffers[4] = {nullptr, nullptr, nullptr, nullptr};
    int m_display_buffer_count = 0;
    std::vector<uint64_t> m_cleared_rts_this_submit;
    std::vector<uint64_t> m_drawn_rts_this_submit; // RT ayant deja recu un draw reel dans ce submit
    bool  m_has_const_ps_color = false;            // draw courant : couleur constante calculee par le PS
    float m_const_ps_color[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    std::vector<uint64_t> m_zbuf_needs_init_rts;

    struct CeFrame { const uint32_t* dw; uint32_t n; uint32_t i; };
    std::vector<CeFrame> m_ce_stack;
    std::vector<uint32_t> m_ce_ram = std::vector<uint32_t>(0x10000 / 4, 0u); // 64 Ko (offsets 16 bits)
    uint64_t m_ce_count = 0;
    uint64_t m_de_count = 0;
};

// =========================================================================
// Encodeurs PM4 HLE (libSceGnmDriver) — signatures exactes PS4
// =========================================================================
int32_t GNM_SYSV_ABI hle_sceGnmDrawInitDefaultHardwareState(uint32_t* cmdBuffer, uint32_t numDwords);
int32_t GNM_SYSV_ABI hle_sceGnmDispatchInitDefaultHardwareState(uint32_t* cmdBuffer, uint32_t numDwords);

int32_t GNM_SYSV_ABI hle_sceGnmSetVsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                           const VsStageRegisters* vsRegs, uint32_t shaderModifier);
int32_t GNM_SYSV_ABI hle_sceGnmUpdateVsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                              const VsStageRegisters* vsRegs, uint32_t shaderModifier);
int32_t GNM_SYSV_ABI hle_sceGnmSetPsShader350(uint32_t* cmdBuffer, uint32_t numDwords,
                                              const PsStageRegisters* psRegs);
int32_t GNM_SYSV_ABI hle_sceGnmUpdatePsShader350(uint32_t* cmdBuffer, uint32_t numDwords,
                                                 const PsStageRegisters* psRegs);
int32_t GNM_SYSV_ABI hle_sceGnmSetCsShaderWithModifier(uint32_t* cmdBuffer, uint32_t numDwords,
                                                       const CsStageRegisters* csRegs, uint32_t shaderModifier);
int32_t GNM_SYSV_ABI hle_sceGnmSetEmbeddedVsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                                   uint32_t shaderId, uint32_t shaderModifier);
int32_t GNM_SYSV_ABI hle_sceGnmSetEmbeddedPsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                                   uint32_t shaderId, uint32_t shaderModifier);

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndex(uint32_t* cmdBuffer, uint32_t numDwords,
                                         uint32_t indexCount, const void* indexAddr,
                                         uint32_t predAndMod, uint32_t inlineMode);
int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexAuto(uint32_t* cmdBuffer, uint32_t numDwords,
                                             uint32_t indexCount, uint32_t predAndMod);
int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexOffset(uint32_t* cmdBuffer, uint32_t numDwords,
                                               uint32_t indexOffset, uint32_t indexCount, uint32_t predAndMod);
int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexIndirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                                 uint32_t dataOffsetInBytes, uint32_t predAndMod);
int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexMultiInstanced(uint32_t* cmdBuffer, uint32_t numDwords,
                                                       uint32_t indexCount, const void* indexAddr,
                                                       uint32_t predAndMod, uint32_t inlineMode);
int32_t GNM_SYSV_ABI hle_sceGnmDrawIndirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                            uint32_t dataOffsetInBytes, uint32_t predAndMod);
int32_t GNM_SYSV_ABI hle_sceGnmDrawOpaqueAuto(uint32_t* cmdBuffer, uint32_t numDwords,
                                              uint32_t predAndMod);
int32_t GNM_SYSV_ABI hle_sceGnmDispatchDirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                              uint32_t threadGroupX, uint32_t threadGroupY, uint32_t threadGroupZ,
                                              uint32_t pred);
int32_t GNM_SYSV_ABI hle_sceGnmDispatchIndirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                                uint32_t dataOffsetInBytes, uint32_t pred);

int32_t GNM_SYSV_ABI hle_sceGnmSetVgtControl(uint32_t* cmdBuffer, uint32_t numDwords,
                                            uint32_t primGroupSizeMinusOne, uint32_t partialVsWaveMode,
                                            uint32_t wdSwitchOnlyOnEopMode);
int32_t GNM_SYSV_ABI hle_sceGnmResetVgtControl(uint32_t* cmdBuffer, uint32_t numDwords);

int32_t GNM_SYSV_ABI hle_sceGnmInsertMarkerNop(uint32_t* cmdBuffer, uint32_t numDwords);
int32_t GNM_SYSV_ABI hle_sceGnmInsertWaitFlipDone(uint32_t* cmdBuffer, uint32_t numDwords,
                                                  int32_t videoOutHandle, uint32_t displayBufferIndex);
int32_t GNM_SYSV_ABI hle_sceGnmRequestFlipAndSubmitDone(uint32_t* cmdBuffer, uint32_t numDwords,
                                                        int32_t videoOutHandle, uint32_t displayBufferIndex,
                                                        uint32_t flipMode, int64_t flipArg);

} // namespace Kernel   