#include "gpu/gnm.h"
#include "gpu/gcn/gcn_vm.h"
#include "gpu/gcn/gcn_ps_translator.h"
#include "gpu/gcn/gcn_vs_translator.h"
#include "gpu/gcn/gcn_cs_translator.h"
#include "gpu/gcn/gcn_shader_compiler.h"
#include "gpu/render_backend.h"
#include "video/videodec.h"
#include "common/log.h"
#include "common/names.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <functional>
#include <iostream>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace Kernel {

// =========================================================================
// Helpers de sécurité mémoire & encodage PM4
// =========================================================================

static constexpr uint64_t kMinGpuAddr = 0x400000ULL;
static constexpr uint64_t kMaxGpuAddr = 0x7FFFFFFFFFFFULL;

static bool is_valid_gpu_ptr(uint64_t addr, size_t size = 4) {
    if (size == 0 || addr < kMinGpuAddr || addr > kMaxGpuAddr) return false;
    if (size > (kMaxGpuAddr - addr + 1ULL)) return false;
#ifdef _WIN32
    // Fast-path: cache multi-entrées des régions mémoire valides (évite VirtualQuery répété)
    struct RegionCache { uintptr_t b, e; };
    static thread_local RegionCache s_cache[16]{};
    static thread_local int s_next = 0;

    const uintptr_t end_addr = static_cast<uintptr_t>(addr) + size;
    for (int i = 0; i < 16; ++i) {
        if (addr >= s_cache[i].b && end_addr <= s_cache[i].e) {
            return true;
        }
    }

    uintptr_t cur = static_cast<uintptr_t>(addr);
    while (cur < end_addr) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) return false;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        const DWORD p = mbi.Protect & 0xFFU;
        const bool readable = (p == PAGE_READWRITE || p == PAGE_READONLY ||
                               p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE ||
                               p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY);
        if (!readable) return false;

        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = base + mbi.RegionSize;
        if (region_end <= cur) return false;

        s_cache[s_next] = {base, region_end};
        s_next = (s_next + 1) & 15;
        cur = region_end;
    }
#endif
    return true;
}

static bool is_writable_gpu_ptr(uint64_t addr, size_t size = 4) {
    if (size == 0 || addr < kMinGpuAddr || addr > kMaxGpuAddr) return false;
    if (size > (kMaxGpuAddr - addr + 1ULL)) return false;
#ifdef _WIN32
    static thread_local uintptr_t s_last_wbase = 0;
    static thread_local uintptr_t s_last_wend  = 0;

    const uintptr_t end_addr = static_cast<uintptr_t>(addr) + size;
    if (addr >= s_last_wbase && end_addr <= s_last_wend) {
        return true;
    }

    uintptr_t cur = static_cast<uintptr_t>(addr);
    while (cur < end_addr) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi)) == 0) {
            return false;
        }
        if (mbi.State != MEM_COMMIT) return false;
        if ((mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
        const DWORD p = mbi.Protect & 0xFFU;
        const bool writable = (p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE ||
                               p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY);
        if (!writable) return false;

        const uintptr_t base = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        const uintptr_t region_end = base + mbi.RegionSize;
        if (region_end <= cur) return false;

        s_last_wbase = base;
        s_last_wend  = region_end;
        cur = region_end;
    }
#endif
    return true;
}

static inline uint32_t pm4_type3_header(uint8_t opcode, uint32_t payload_dwords) {
    // Bit 31:30 = 3 (Type 3), Bit 29:16 = count - 1 (max 0x3FFF), Bit 15:8 = opcode
    uint32_t cnt = (payload_dwords > 0) ? (payload_dwords - 1) : 0;
    return (3U << 30) | ((cnt & 0x3FFFU) << 16) | (static_cast<uint32_t>(opcode) << 8);
}

static inline uint32_t pm4_type2_nop() {
    return 0x80000000U;
}

static void fill_pm4_nops(uint32_t* cmdBuffer, uint32_t numDwords) {
    if (!cmdBuffer || numDwords == 0) return;
    // Un paquet Type-3 IT_NOP encode au maximum 16384 dwords de payload (16385 dwords au total)
    constexpr uint32_t kMaxNopPacketDwords = 16385U;
    uint32_t offset = 0;
    while (offset < numDwords) {
        uint32_t rem = numDwords - offset;
        if (rem == 1) {
            cmdBuffer[offset] = pm4_type2_nop();
            break;
        }
        uint32_t chunk = std::min(rem, kMaxNopPacketDwords);
        cmdBuffer[offset] = pm4_type3_header(IT_NOP, chunk - 1U);
        std::memset(cmdBuffer + offset + 1, 0, static_cast<size_t>(chunk - 1U) * sizeof(uint32_t));
        offset += chunk;
    }
}

static void pad_remaining_nops(uint32_t* cmdBuffer, uint32_t usedDwords, uint32_t totalDwords) {
    if (usedDwords >= totalDwords) return;
    fill_pm4_nops(cmdBuffer + usedDwords, totalDwords - usedDwords);
}

// =========================================================================
// Encodeurs PM4 HLE (libSceGnmDriver)
// =========================================================================

int32_t GNM_SYSV_ABI hle_sceGnmDrawInitDefaultHardwareState(uint32_t* cmdBuffer, uint32_t numDwords) {
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDispatchInitDefaultHardwareState(uint32_t* cmdBuffer, uint32_t numDwords) {
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmSetVsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                           const VsStageRegisters* vsRegs, uint32_t shaderModifier) {
    (void)shaderModifier;
    if (!cmdBuffer || numDwords == 0) return -1;
    if (!vsRegs || numDwords < 6) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    // Encode SET_SH_REG pour SPI_SHADER_PGM_LO_VS (0x048, 4 dwords: LO, HI, RSRC1, RSRC2)
    cmdBuffer[0] = pm4_type3_header(IT_SET_SH_REG, 5);
    cmdBuffer[1] = SH_SPI_SHADER_PGM_LO_VS;
    cmdBuffer[2] = vsRegs->spiShaderPgmLoVs;
    cmdBuffer[3] = vsRegs->spiShaderPgmHiVs;
    cmdBuffer[4] = vsRegs->spiShaderPgmRsrc1Vs;
    cmdBuffer[5] = vsRegs->spiShaderPgmRsrc2Vs;
    pad_remaining_nops(cmdBuffer, 6, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmUpdateVsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                              const VsStageRegisters* vsRegs, uint32_t shaderModifier) {
    return hle_sceGnmSetVsShader(cmdBuffer, numDwords, vsRegs, shaderModifier);
}

int32_t GNM_SYSV_ABI hle_sceGnmSetPsShader350(uint32_t* cmdBuffer, uint32_t numDwords,
                                              const PsStageRegisters* psRegs) {
    if (!cmdBuffer || numDwords == 0) return -1;
    if (!psRegs || numDwords < 6) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    // Encode SET_SH_REG pour SPI_SHADER_PGM_LO_PS (0x008, 4 dwords)
    uint32_t pos = 0;
    cmdBuffer[pos++] = pm4_type3_header(IT_SET_SH_REG, 5);
    cmdBuffer[pos++] = SH_SPI_SHADER_PGM_LO_PS;
    cmdBuffer[pos++] = psRegs->spiShaderPgmLoPs;
    cmdBuffer[pos++] = psRegs->spiShaderPgmHiPs;
    cmdBuffer[pos++] = psRegs->spiShaderPgmRsrc1Ps;
    cmdBuffer[pos++] = psRegs->spiShaderPgmRsrc2Ps;

    if (pos + 4 <= numDwords) {
        cmdBuffer[pos++] = pm4_type3_header(IT_SET_CONTEXT_REG, 3);
        cmdBuffer[pos++] = CTX_SPI_PS_INPUT_ENA;
        cmdBuffer[pos++] = psRegs->spiPsInputEna;
        cmdBuffer[pos++] = psRegs->spiPsInputAddr;
    }
    if (pos + 3 <= numDwords) {
        cmdBuffer[pos++] = pm4_type3_header(IT_SET_CONTEXT_REG, 2);
        cmdBuffer[pos++] = CTX_SPI_SHADER_COL_FORMAT;
        cmdBuffer[pos++] = psRegs->spiShaderColFormat;
    }
    pad_remaining_nops(cmdBuffer, pos, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmUpdatePsShader350(uint32_t* cmdBuffer, uint32_t numDwords,
                                                 const PsStageRegisters* psRegs) {
    return hle_sceGnmSetPsShader350(cmdBuffer, numDwords, psRegs);
}

int32_t GNM_SYSV_ABI hle_sceGnmSetCsShaderWithModifier(uint32_t* cmdBuffer, uint32_t numDwords,
                                                       const CsStageRegisters* csRegs, uint32_t shaderModifier) {
    (void)shaderModifier;
    if (!cmdBuffer || numDwords == 0) return -1;
    if (!csRegs || numDwords < 4) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    cmdBuffer[0] = pm4_type3_header(IT_SET_SH_REG, 3);
    cmdBuffer[1] = SH_SPI_SHADER_PGM_LO_CS;
    cmdBuffer[2] = csRegs->computePgmLo;
    cmdBuffer[3] = csRegs->computePgmHi;
    pad_remaining_nops(cmdBuffer, 4, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmSetEmbeddedVsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                                   uint32_t shaderId, uint32_t shaderModifier) {
    (void)shaderId; (void)shaderModifier;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmSetEmbeddedPsShader(uint32_t* cmdBuffer, uint32_t numDwords,
                                                   uint32_t shaderId, uint32_t shaderModifier) {
    (void)shaderId; (void)shaderModifier;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndex(uint32_t* cmdBuffer, uint32_t numDwords,
                                         uint32_t indexCount, const void* indexAddr,
                                         uint32_t predAndMod, uint32_t inlineMode) {
    (void)predAndMod; (void)inlineMode;
    if (!cmdBuffer || numDwords == 0) return -1;
    if (numDwords < 6) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    uint64_t addr = reinterpret_cast<uint64_t>(indexAddr);
    // Format standard IT_DRAW_INDEX_2 (0x27) : 5 dwords payload
    // [0] maxSize (indexCount), [1] indexBaseLo, [2] indexBaseHi, [3] indexCount, [4] drawInitiator
    cmdBuffer[0] = pm4_type3_header(IT_DRAW_INDEX_2, 5);
    cmdBuffer[1] = indexCount;
    cmdBuffer[2] = static_cast<uint32_t>(addr & 0xFFFFFFFFULL);
    cmdBuffer[3] = static_cast<uint32_t>((addr >> 32) & 0xFFFFULL);
    cmdBuffer[4] = indexCount;
    cmdBuffer[5] = 0; // DI_SRC_SEL_DMA
    pad_remaining_nops(cmdBuffer, 6, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexAuto(uint32_t* cmdBuffer, uint32_t numDwords,
                                             uint32_t indexCount, uint32_t predAndMod) {
    (void)predAndMod;
    if (!cmdBuffer || numDwords == 0) return -1;
    if (numDwords < 3) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    // IT_DRAW_INDEX_AUTO (0x2D) : 2 dwords payload [0] indexCount, [1] drawInitiator
    cmdBuffer[0] = pm4_type3_header(IT_DRAW_INDEX_AUTO, 2);
    cmdBuffer[1] = indexCount;
    cmdBuffer[2] = 2; // DI_SRC_SEL_AUTO_INDEX
    pad_remaining_nops(cmdBuffer, 3, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexOffset(uint32_t* cmdBuffer, uint32_t numDwords,
                                               uint32_t indexOffset, uint32_t indexCount, uint32_t predAndMod) {
    (void)predAndMod;
    if (!cmdBuffer || numDwords == 0) return -1;
    if (numDwords < 5) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    // IT_DRAW_INDEX_OFFSET_2 (0x24) : 1 header + 4 dwords payload = 5 dwords
    cmdBuffer[0] = pm4_type3_header(IT_DRAW_INDEX_OFFSET_2, 4);
    cmdBuffer[1] = indexCount;
    cmdBuffer[2] = indexOffset;
    cmdBuffer[3] = indexCount;
    cmdBuffer[4] = 0; // DI_SRC_SEL_DMA
    pad_remaining_nops(cmdBuffer, 5, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexIndirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                                 uint32_t dataOffsetInBytes, uint32_t predAndMod) {
    (void)dataOffsetInBytes; (void)predAndMod;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndexMultiInstanced(uint32_t* cmdBuffer, uint32_t numDwords,
                                                       uint32_t indexCount, const void* indexAddr,
                                                       uint32_t predAndMod, uint32_t inlineMode) {
    return hle_sceGnmDrawIndex(cmdBuffer, numDwords, indexCount, indexAddr, predAndMod, inlineMode);
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawIndirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                            uint32_t dataOffsetInBytes, uint32_t predAndMod) {
    (void)dataOffsetInBytes; (void)predAndMod;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDrawOpaqueAuto(uint32_t* cmdBuffer, uint32_t numDwords,
                                              uint32_t predAndMod) {
    (void)predAndMod;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDispatchDirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                              uint32_t threadGroupX, uint32_t threadGroupY, uint32_t threadGroupZ,
                                              uint32_t pred) {
    (void)pred;
    if (!cmdBuffer || numDwords == 0) return -1;
    if (numDwords < 5) {
        fill_pm4_nops(cmdBuffer, numDwords);
        return 0;
    }
    cmdBuffer[0] = pm4_type3_header(IT_DISPATCH_DIRECT, 4);
    cmdBuffer[1] = threadGroupX;
    cmdBuffer[2] = threadGroupY;
    cmdBuffer[3] = threadGroupZ;
    cmdBuffer[4] = 1; // dispatchInitiator
    pad_remaining_nops(cmdBuffer, 5, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmDispatchIndirect(uint32_t* cmdBuffer, uint32_t numDwords,
                                                uint32_t dataOffsetInBytes, uint32_t pred) {
    (void)dataOffsetInBytes; (void)pred;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmSetVgtControl(uint32_t* cmdBuffer, uint32_t numDwords,
                                            uint32_t primGroupSizeMinusOne, uint32_t partialVsWaveMode,
                                            uint32_t wdSwitchOnlyOnEopMode) {
    (void)primGroupSizeMinusOne; (void)partialVsWaveMode; (void)wdSwitchOnlyOnEopMode;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmResetVgtControl(uint32_t* cmdBuffer, uint32_t numDwords) {
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmInsertMarkerNop(uint32_t* cmdBuffer, uint32_t numDwords) {
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmInsertWaitFlipDone(uint32_t* cmdBuffer, uint32_t numDwords,
                                                  int32_t videoOutHandle, uint32_t displayBufferIndex) {
    (void)videoOutHandle; (void)displayBufferIndex;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

int32_t GNM_SYSV_ABI hle_sceGnmRequestFlipAndSubmitDone(uint32_t* cmdBuffer, uint32_t numDwords,
                                                        int32_t videoOutHandle, uint32_t displayBufferIndex,
                                                        uint32_t flipMode, int64_t flipArg) {
    (void)videoOutHandle; (void)displayBufferIndex; (void)flipMode; (void)flipArg;
    if (!cmdBuffer || numDwords == 0) return -1;
    fill_pm4_nops(cmdBuffer, numDwords);
    return 0;
}

// =========================================================================
// Décodeur & Processeur de commandes PM4 (GnmProcessor)
// =========================================================================

GnmProcessor& GnmProcessor::instance() {
    static GnmProcessor s_instance;
    return s_instance;
}

void GnmProcessor::set_display_buffers(void* const* addrs, int count) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!addrs || count <= 0) {
        m_display_buffer_count = 0;
        return;
    }
    m_display_buffer_count = std::min(count, 4);
    for (int i = 0; i < m_display_buffer_count; ++i) {
        m_display_buffers[i] = addrs[i];
    }
}

static struct GnmProf {
    uint64_t cs_us = 0, cs_cnt = 0;
    uint64_t ps_us = 0, ps_ok = 0, ps_fail = 0;
    uint64_t d3d_us = 0;
} g_gnm_prof;

void GnmProcessor::submit_command_buffers(uint32_t count,
                                          void* const* dcb_addrs,
                                          const uint32_t* dcb_sizes,
                                          void* const* ccb_addrs,
                                          const uint32_t* ccb_sizes) {
    if (!dcb_addrs || !dcb_sizes || count == 0) return;

    std::lock_guard<std::mutex> lock(m_mtx);

    static std::atomic<uint64_t> s_submit_count{0};
    uint64_t sub_idx = ++s_submit_count;

    LOG_DEBUG(GPU, "submit_command_buffers #%llu count=%u dcb0=0x%llX size0=%u",
              static_cast<unsigned long long>(sub_idx), count,
              dcb_addrs[0] ? reinterpret_cast<unsigned long long>(dcb_addrs[0]) : 0ULL,
              dcb_sizes[0]);

    uint64_t draws_before = m_state.total_draws;
    uint64_t dma_before   = m_state.total_dma;
    m_cleared_rts_this_submit.clear();
    m_drawn_rts_this_submit.clear();
    auto t0 = std::chrono::steady_clock::now();

    // Chaque DCB s'execute avec son CCB (Constant Engine) : le CE avance a la demande
    // (WAIT_ON_CE_COUNTER du DE), puis ce qui reste du CCB est vide en fin de DCB.
    m_ce_count = 0;
    m_de_count = 0;
    for (uint32_t i = 0; i < count; ++i) {
        m_ce_stack.clear();
        if (ccb_addrs && ccb_sizes && ccb_addrs[i] && ccb_sizes[i] >= 4 &&
            is_valid_gpu_ptr(reinterpret_cast<uint64_t>(ccb_addrs[i]), ccb_sizes[i])) {
            m_ce_stack.push_back({static_cast<const uint32_t*>(ccb_addrs[i]), ccb_sizes[i] / 4U, 0U});
        }
        if (dcb_addrs[i] && dcb_sizes[i] >= 4 && is_valid_gpu_ptr(reinterpret_cast<uint64_t>(dcb_addrs[i]), dcb_sizes[i])) {
            process_dcb(static_cast<const uint32_t*>(dcb_addrs[i]), dcb_sizes[i] / 4U, 0);
        }
        run_ce(false);
    }

    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
    uint64_t cb0_base = static_cast<uint64_t>(m_state.context_regs[CTX_CB_COLOR0_BASE]) << 8;
    uint64_t vs_addr  = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_VS] & 0xFFU) << 40) |
                        (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_VS]) << 8);
    uint64_t ps_addr  = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_PS] & 0xFFU) << 40) |
                        (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_PS]) << 8);
    if (sub_idx == 2 || sub_idx == 60) {
        LOG_INFO(GPU, "Submit #%llu (%lld ms) | draws=%llu dma=%llu | CB_COLOR0_BASE=0x%llX VS=0x%llX PS=0x%llX",
                 static_cast<unsigned long long>(sub_idx), static_cast<long long>(ms),
                 static_cast<unsigned long long>(m_state.total_draws - draws_before),
                 static_cast<unsigned long long>(m_state.total_dma - dma_before),
                 static_cast<unsigned long long>(cb0_base),
                 static_cast<unsigned long long>(vs_addr),
                 static_cast<unsigned long long>(ps_addr));
    } else {
        LOG_TRACE(GPU, "Submit #%llu (%lld ms) | draws=%llu dma=%llu | CB0=0x%llX VS=0x%llX PS=0x%llX",
                  static_cast<unsigned long long>(sub_idx), static_cast<long long>(ms),
                  static_cast<unsigned long long>(m_state.total_draws - draws_before),
                  static_cast<unsigned long long>(m_state.total_dma - dma_before),
                  static_cast<unsigned long long>(cb0_base),
                  static_cast<unsigned long long>(vs_addr),
                  static_cast<unsigned long long>(ps_addr));
    }
}

void GnmProcessor::run_ce(bool until_ahead) {
    while (!m_ce_stack.empty()) {
        if (until_ahead && m_ce_count > m_de_count) return;
        CeFrame& f = m_ce_stack.back();
        if (f.i >= f.n) { m_ce_stack.pop_back(); continue; }
        const uint32_t hdr = f.dw[f.i];
        const uint32_t ptype = (hdr >> 30) & 0x3U;
        if (hdr == 0 || ptype == 1 || ptype == 2) { ++f.i; continue; }
        const uint32_t cnt = ((hdr >> 16) & 0x3FFFU) + 1U;
        if (1ULL + cnt > static_cast<uint64_t>(f.n - f.i)) { f.i = f.n; continue; }
        const uint32_t* p = f.dw + f.i + 1;
        f.i += 1U + cnt;
        if (ptype == 0) continue;
        const uint8_t op = static_cast<uint8_t>((hdr >> 8) & 0xFFU);
        uint32_t* ram = m_ce_ram.data();
        const uint32_t ram_dw = static_cast<uint32_t>(m_ce_ram.size());
        switch (op) {
            case 0x33:   // INDIRECT_BUFFER_CONST
            case IT_INDIRECT_BUFFER: {
                if (cnt < 3 || m_ce_stack.size() > 4) break;
                const uint64_t ib = static_cast<uint64_t>(p[0] & ~3U) | (static_cast<uint64_t>(p[1] & 0xFFFFU) << 32);
                const uint32_t nd = p[2] & 0xFFFFFU;
                if (nd > 0 && is_valid_gpu_ptr(ib, static_cast<size_t>(nd) * 4U))
                    m_ce_stack.push_back({reinterpret_cast<const uint32_t*>(ib), nd, 0U}); // f invalide apres push
                break;
            }
            case 0x80: { // LOAD_CONST_RAM : memoire -> CE RAM
                if (cnt < 4) break;
                const uint64_t src = static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1] & 0xFFFFU) << 32);
                const uint32_t nd = p[2] & 0x7FFFU, off = (p[3] & 0xFFFFU) >> 2;
                if (nd == 0 || off + nd > ram_dw || !is_valid_gpu_ptr(src, static_cast<size_t>(nd) * 4U)) break;
                std::memcpy(ram + off, reinterpret_cast<const void*>(src), static_cast<size_t>(nd) * 4U);
                break;
            }
            case 0x81: { // WRITE_CONST_RAM : donnees immediates -> CE RAM
                if (cnt < 2) break;
                const uint32_t off = (p[0] & 0xFFFFU) >> 2, nd = cnt - 1U;
                if (off + nd > ram_dw) break;
                std::memcpy(ram + off, p + 1, static_cast<size_t>(nd) * 4U);
                break;
            }
            case 0x83: { // DUMP_CONST_RAM : CE RAM -> memoire
                if (cnt < 4) break;
                const uint32_t off = (p[0] & 0xFFFFU) >> 2, nd = p[1] & 0x7FFFU;
                const uint64_t dst = static_cast<uint64_t>(p[2]) | (static_cast<uint64_t>(p[3] & 0xFFFFU) << 32);
                if (nd == 0 || off + nd > ram_dw || !is_writable_gpu_ptr(dst, static_cast<size_t>(nd) * 4U)) break;
                std::memcpy(reinterpret_cast<void*>(dst), ram + off, static_cast<size_t>(nd) * 4U);
                break;
            }
            case 0x84: ++m_ce_count; break; // INCREMENT_CE_COUNTER
            case IT_NOP: handle_type3(op, hdr, p, cnt); break;
            default: break; // WAIT_ON_DE_COUNTER_DIFF (0x88), SWITCH_BUFFER... : rien a faire en sequentiel
        }
    }
}

void GnmProcessor::process_dcb(const uint32_t* dwords, uint32_t num_dwords, int depth) {
    if (!dwords || num_dwords == 0 || depth > 4) return;

    uint32_t i = 0;
    while (i < num_dwords) {
        uint32_t hdr = dwords[i];
        if (hdr == 0) {
            ++i;
            continue;
        }
        uint32_t ptype = (hdr >> 30) & 0x3U;
        if (ptype == 3) {
            uint32_t cnt = ((hdr >> 16) & 0x3FFFU) + 1U;
            uint8_t op   = static_cast<uint8_t>((hdr >> 8) & 0xFFU);
            if (1ULL + cnt > static_cast<uint64_t>(num_dwords - i)) {
                break;
            }
            if (op == IT_INDIRECT_BUFFER && cnt >= 3) {
                uint64_t ib_addr = static_cast<uint64_t>(dwords[i + 1] & ~3U) |
                                   (static_cast<uint64_t>(dwords[i + 2] & 0xFFFFU) << 32);
                uint32_t ib_dwords = dwords[i + 3] & 0xFFFFFU;
                if (ib_dwords > 0 && is_valid_gpu_ptr(ib_addr, static_cast<size_t>(ib_dwords) * 4U)) {
                    process_dcb(reinterpret_cast<const uint32_t*>(ib_addr), ib_dwords, depth + 1);
                }
            } else {
                handle_type3(op, hdr, dwords + i + 1, cnt);
            }
            i += 1U + cnt;
        } else if (ptype == 2) {
            ++i;
        } else if (ptype == 0) {
            uint32_t cnt = ((hdr >> 16) & 0x3FFFU) + 1U;
            if (1ULL + cnt > static_cast<uint64_t>(num_dwords - i)) break;
            i += 1U + cnt;
        } else {
            // Type 1 invalide dans flux linéaire — avancer d'un dword
            ++i;
        }
    }
}

static void dispatch_compute_common(GpuState& state, uint64_t cs_pc, uint32_t gx, uint32_t gy, uint32_t gz) {
    if (cs_pc == 0 || gx == 0 || gy == 0 || gz == 0) return;
    auto ct0 = std::chrono::steady_clock::now();
    bool gpu_ok = false;
    static const bool s_gcn_cs = []() { const char* e = std::getenv("ORBIS_GCN_CS"); return !(e && *e == '0'); }();
    if (s_gcn_cs && active_render_backend().is_initialized()) {
        GcnCsConfig ccfg;
        ccfg.ntx = state.sh_regs[0x207] & 0xFFFFU;
        ccfg.nty = state.sh_regs[0x208] & 0xFFFFU;
        ccfg.ntz = state.sh_regs[0x209] & 0xFFFFU;
        if (ccfg.ntx == 0 || ccfg.ntx > 1024) ccfg.ntx = 64;
        if (ccfg.nty == 0 || ccfg.nty > 1024) ccfg.nty = 1;
        if (ccfg.ntz == 0 || ccfg.ntz > 1024) ccfg.ntz = 1;
        ccfg.rsrc2 = state.sh_regs[0x213];
        ccfg.user_sgpr = (ccfg.rsrc2 >> 1) & 0x1FU;
        if (ccfg.user_sgpr == 0 || ccfg.user_sgpr > 16) ccfg.user_sgpr = 16;
        uint32_t cs_ud[16];
        for (int k = 0; k < 16; ++k) cs_ud[k] = state.sh_regs[SH_SPI_SHADER_USER_DATA_CS0 + k];
        const GcnCsProgram* cprog = gcn_get_cs_program(cs_pc, ccfg, cs_ud);
        static thread_local std::vector<uint32_t> s_cs_slots;
        if (cprog && cprog->ok && gcn_cs_eval_scalars(*cprog, cs_pc, ccfg, cs_ud, s_cs_slots)) {
            uint32_t cs_bufs[GCN_CS_MAX_BUFS][4]{};
            const uint32_t nbuf = static_cast<uint32_t>(std::min<size_t>(cprog->bufs.size(), GCN_CS_MAX_BUFS));
            for (uint32_t b = 0; b < nbuf; ++b) {
                for (int k = 0; k < 4; ++k) {
                    const int sl = cprog->bufs[b].cs_slot[k];
                    cs_bufs[b][k] = (sl >= 0 && static_cast<size_t>(sl) < s_cs_slots.size()) ? s_cs_slots[sl] : 0u;
                }
            }
            gpu_ok = active_render_backend().dispatch_compute(
                gx, gy, gz, cprog, s_cs_slots.data(),
                static_cast<uint32_t>(s_cs_slots.size()), cs_bufs, nbuf);
        }
    }
    if (!gpu_ok) {
        uint64_t wr_lo = 0, wr_hi = 0;
        GcnVm::take_cs_write_range(wr_lo, wr_hi); // remise a zero
        GcnVm::run_compute_shader(state, cs_pc, gx, gy, gz);
        if (GcnVm::take_cs_write_range(wr_lo, wr_hi)) { // buffers/textures ecrits par le CPU : caches GPU perimes
            active_render_backend().invalidate_texture_range(wr_lo, static_cast<size_t>(wr_hi - wr_lo));
        }
    }
    g_gnm_prof.cs_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - ct0).count());
    ++g_gnm_prof.cs_cnt;
}

void GnmProcessor::handle_type3(uint8_t opcode, uint32_t header, const uint32_t* payload, uint32_t count) {
    (void)header;
    switch (opcode) {
        case IT_NOP: {
            if (count >= 1) {
                LOG_TRACE(PM4, "IT_NOP count=%u marker=0x%08X", count, payload[0]);
            }
            if (count >= 4 && (payload[0] == 0x68750778U || payload[0] == 0x68750781U)) {
                uint64_t addr = static_cast<uint64_t>(payload[1] & ~3U) |
                                (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
                LOG_TRACE(PM4, "IT_NOP label write (0x%08X) addr=0x%llX val=0x%08X",
                          payload[0], static_cast<unsigned long long>(addr), payload[3]);
                if (addr != 0 && is_writable_gpu_ptr(addr, 4)) {
                    std::memcpy(reinterpret_cast<void*>(addr), &payload[3], 4);
                }
            }
            break;
        }

        case IT_SET_CONFIG_REG: {
            if (count >= 2) {
                uint32_t reg_offset = payload[0] & 0xFFFFU;
                for (uint32_t k = 1; k < count; ++k) {
                    LOG_TRACE(PM4, "SET_CONFIG_REG (0x%04X)=0x%08X", reg_offset + (k - 1), payload[k]);
                }
            }
            break;
        }

        case IT_SET_CONTEXT_REG: {
            if (count >= 2) {
                uint32_t reg_offset = payload[0] & 0xFFFFU;
                for (uint32_t k = 1; k < count; ++k) {
                    uint32_t reg = reg_offset + (k - 1);
                    if (reg < 1024) {
                        m_state.context_regs[reg] = payload[k];
                    }
                    const char* rname = OrbisNames::gcn_reg_name(0x28000U + reg * 4U);
                    LOG_TRACE(PM4, "SET_CONTEXT %s (0x%04X)=0x%08X",
                              rname ? rname : "CTX_REG", reg, payload[k]);
                }
            }
            break;
        }

        case IT_SET_SH_REG: {
            if (count >= 2) {
                uint32_t reg_offset = payload[0] & 0xFFFFU;
                for (uint32_t k = 1; k < count; ++k) {
                    uint32_t reg = reg_offset + (k - 1);
                    if (reg < 1024) {
                        m_state.sh_regs[reg] = payload[k];
                    }
                    const char* rname = OrbisNames::gcn_reg_name(0x2C000U + reg * 4U);
                    LOG_TRACE(PM4, "SET_SH %s (0x%04X)=0x%08X",
                              rname ? rname : "SH_REG", reg, payload[k]);
                }
            }
            break;
        }

        case IT_SET_UCONFIG_REG: {
            if (count >= 2) {
                uint32_t reg_offset = payload[0] & 0xFFFFU;
                for (uint32_t k = 1; k < count; ++k) {
                    uint32_t reg = reg_offset + (k - 1);
                    if (reg < 1024) {
                        m_state.uconfig_regs[reg] = payload[k];
                    }
                    if (reg == CTX_VGT_PRIMITIVE_TYPE) {
                        m_state.primitive_type = payload[k] & 0x3FU;
                    }
                    const char* rname = OrbisNames::gcn_reg_name(0x30000U + reg * 4U);
                    LOG_TRACE(PM4, "SET_UCONFIG %s (0x%04X)=0x%08X",
                              rname ? rname : "UCONFIG_REG", reg, payload[k]);
                }
            }
            break;
        }

        case IT_NUM_INSTANCES: {
            if (count >= 1) {
                m_state.num_instances = payload[0] ? payload[0] : 1;
                LOG_DEBUG(PM4, "NUM_INSTANCES %u", m_state.num_instances);
            }
            break;
        }

        case IT_INDEX_BUFFER_SIZE: {
            if (count >= 1) {
                LOG_TRACE(PM4, "INDEX_BUFFER_SIZE %u", payload[0]);
            }
            break;
        }

        case IT_INDEX_TYPE: {
            if (count >= 1) {
                m_state.index_type = payload[0] & 0x3U;
                LOG_TRACE(PM4, "INDEX_TYPE %u (%s)", m_state.index_type,
                          m_state.index_type == 1 ? "UINT32" : "UINT16");
            }
            break;
        }

        case IT_INDEX_BASE: {
            if (count >= 2) {
                m_state.index_base = static_cast<uint64_t>(payload[0] & ~1U) |
                                     (static_cast<uint64_t>(payload[1] & 0xFFFFU) << 32);
                LOG_TRACE(PM4, "INDEX_BASE 0x%llX", static_cast<unsigned long long>(m_state.index_base));
            }
            break;
        }

        case IT_DMA_DATA: {
            LOG_TRACE(PM4, "DMA_DATA count=%u", count);
            exec_dma_data(payload, count);
            break;
        }

        case IT_EVENT_WRITE_EOP: {
            LOG_TRACE(PM4, "EVENT_WRITE_EOP count=%u", count);
            exec_event_write_eop(payload, count);
            break;
        }

        case 0x48: { // EVENT_WRITE_EOS : label ecrit en fin de shader (compute / Gnm writeAtEndOfShader)
            if (count >= 4) {
                const uint64_t addr = static_cast<uint64_t>(payload[1] & ~3U) |
                                      (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
                const uint32_t cmd = (payload[2] >> 29) & 0x7U; // 2 = ecrire la donnee
                LOG_TRACE(PM4, "EVENT_WRITE_EOS cmd=%u addr=0x%llX data=0x%08X",
                          cmd, static_cast<unsigned long long>(addr), payload[3]);
                if (cmd == 2 && addr && is_writable_gpu_ptr(addr, 4)) {
                    std::memcpy(reinterpret_cast<void*>(addr), &payload[3], 4);
                }
            }
            break;
        }

        case 0x49: { // RELEASE_MEM (CI+) : comme EVENT_WRITE_EOP, autre disposition
            if (count >= 6) {
                const uint32_t data_sel = (payload[1] >> 29) & 0x7U;
                const uint64_t addr = static_cast<uint64_t>(payload[2] & ~3U) |
                                      (static_cast<uint64_t>(payload[3] & 0xFFFFU) << 32);
                LOG_TRACE(PM4, "RELEASE_MEM data_sel=%u addr=0x%llX",
                          data_sel, static_cast<unsigned long long>(addr));
                if (addr && data_sel == 1 && is_writable_gpu_ptr(addr, 4)) {
                    std::memcpy(reinterpret_cast<void*>(addr), &payload[4], 4);
                } else if (addr && data_sel == 2 && is_writable_gpu_ptr(addr, 8)) {
                    const uint64_t v = static_cast<uint64_t>(payload[4]) | (static_cast<uint64_t>(payload[5]) << 32);
                    std::memcpy(reinterpret_cast<void*>(addr), &v, 8);
                } else if (addr && (data_sel == 3 || data_sel == 4) && is_writable_gpu_ptr(addr, 8)) {
                    uint64_t ts = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
                    if (ts == 0) ts = 1;
                    std::memcpy(reinterpret_cast<void*>(addr), &ts, 8);
                }
            }
            break;
        }

        case 0x46: { // EVENT_WRITE (flush de caches, statistiques, occlusion ZPASS_DONE)
            LOG_TRACE(PM4, "%s count=%u", OrbisNames::pm4_opcode_name(opcode), count);
            if (count >= 3) {
                const uint32_t event_idx = (payload[0] >> 8) & 0xFU;
                if (event_idx == 1U || event_idx == 2U) {
                    const uint64_t addr = static_cast<uint64_t>(payload[1] & ~7U) |
                                          (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
                    if (addr && is_writable_gpu_ptr(addr, 8)) {
                        const uint64_t val = 1000ULL;
                        std::memcpy(reinterpret_cast<void*>(addr), &val, 8);
                    }
                }
            }
            break;
        }
        case 0x58: { // ACQUIRE_MEM (synchronisation / invalidation de caches sur plage memoire)
            LOG_TRACE(PM4, "%s count=%u", OrbisNames::pm4_opcode_name(opcode), count);
            if (count >= 5) {
                const uint64_t size = (static_cast<uint64_t>(payload[1]) | (static_cast<uint64_t>(payload[2] & 0xFFU) << 32)) << 8;
                const uint64_t base = (static_cast<uint64_t>(payload[3]) | (static_cast<uint64_t>(payload[4] & 0xFFU) << 32)) << 8;
                if (base != 0 && size != 0 && size <= (1ULL << 32)) {
                    GcnVm::invalidate_texture_range(base, size);
                    active_render_backend().invalidate_texture_range(base, size);
                }
            }
            break;
        }
        case 0x3C: { // WAIT_REG_MEM (attente bornee si mem_space=1)
            LOG_TRACE(PM4, "%s count=%u", OrbisNames::pm4_opcode_name(opcode), count);
            if (count >= 5 && (payload[0] & 0x10U) != 0) {
                const uint32_t func = payload[0] & 0x7U;
                const uint64_t addr = static_cast<uint64_t>(payload[1] & ~3U) |
                                      (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
                const uint32_t ref  = payload[3];
                const uint32_t mask = payload[4];
                if (func != 0 && func != 7 && is_valid_gpu_ptr(addr, 4)) {
                    auto match = [&](uint32_t v) -> bool {
                        const uint32_t m = v & mask;
                        switch (func) {
                            case 1: return m <  ref;
                            case 2: return m <= ref;
                            case 3: return m == ref;
                            case 4: return m != ref;
                            case 5: return m >= ref;
                            case 6: return m >  ref;
                            default: return true;
                        }
                    };
                    const volatile uint32_t* ptr = reinterpret_cast<const volatile uint32_t*>(addr);
                    for (int it = 0; it < 20 && !match(*ptr); ++it) {
                        std::this_thread::sleep_for(std::chrono::microseconds(200));
                    }
                }
            }
            break;
        }

        case IT_DRAW_INDEX_2: {
            if (count >= 4) {
                uint64_t idx_addr = static_cast<uint64_t>(payload[1]) |
                                    (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
                uint32_t idx_cnt  = payload[3];
                LOG_DEBUG(PM4, "DRAW_INDEX_2 count=%u idx_addr=0x%llX",
                          idx_cnt, static_cast<unsigned long long>(idx_addr));
                exec_draw_index(idx_cnt, idx_addr, false);
            }
            break;
        }

        case IT_DRAW_INDEX_AUTO: {
            if (count >= 1) {
                LOG_DEBUG(PM4, "DRAW_INDEX_AUTO count=%u", payload[0]);
                exec_draw_index(payload[0], 0, true);
            }
            break;
        }

        case IT_DRAW_INDEX_OFFSET_2:
        case 0x35: { // PKT3_DRAW_INDEX_OFFSET_2 (AMD CIK / PS4 Gnmx)
            if (count >= 3) {
                uint32_t idx_off = payload[1];
                uint32_t idx_cnt = payload[2];
                uint64_t elem_sz = (m_state.index_type == 1) ? 4ULL : 2ULL;
                uint64_t idx_addr = (m_state.index_base != 0)
                                        ? (m_state.index_base + static_cast<uint64_t>(idx_off) * elem_sz)
                                        : 0ULL;
                LOG_DEBUG(PM4, "DRAW_INDEX_OFFSET_2 off=%u count=%u idx_addr=0x%llX",
                          idx_off, idx_cnt, static_cast<unsigned long long>(idx_addr));
                exec_draw_index(idx_cnt, idx_addr, false);
            }
            break;
        }

        case IT_DISPATCH_DIRECT: {
            ++m_state.total_dispatches;
            if (count >= 3) {
                uint64_t cs_pc = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_CS] & 0xFFU) << 40) |
                                 (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_CS]) << 8);
                LOG_DEBUG(PM4, "DISPATCH_DIRECT (%u, %u, %u) cs_pc=0x%llX",
                          payload[0], payload[1], payload[2], static_cast<unsigned long long>(cs_pc));
                dispatch_compute_common(m_state, cs_pc, payload[0], payload[1], payload[2]);
            }
            break;
        }

        case IT_SET_PREDICATION:
            break;

        case IT_DISPATCH_INDIRECT: {
            if (count >= 2) {
                const uint64_t addr = static_cast<uint64_t>(payload[0] & ~3U) |
                                      (static_cast<uint64_t>(payload[1] & 0xFFFFU) << 32);
                if (addr && is_valid_gpu_ptr(addr, 12)) {
                    uint32_t dims[3]{};
                    std::memcpy(dims, reinterpret_cast<const void*>(addr), 12);
                    if (dims[0] && dims[1] && dims[2]) {
                        uint64_t cs_pc = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_CS] & 0xFFU) << 40) |
                                         (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_CS]) << 8);
                        if (cs_pc) {
                            ++m_state.total_dispatches;
                            dispatch_compute_common(m_state, cs_pc, dims[0], dims[1], dims[2]);
                        }
                    }
                }
            }
            break;
        }

        case IT_WRITE_DATA: {
            if (count >= 4) {
                uint32_t dst_sel = (payload[0] >> 8) & 0xFU;
                uint64_t addr = static_cast<uint64_t>(payload[1] & ~3U) |
                                (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
                uint32_t ndw = count - 3;
                LOG_TRACE(PM4, "WRITE_DATA dst_sel=%u addr=0x%llX ndw=%u",
                          dst_sel, static_cast<unsigned long long>(addr), ndw);
                if (dst_sel == 2 || dst_sel == 5) {
                    if (addr != 0 && ndw > 0 && is_writable_gpu_ptr(addr, static_cast<size_t>(ndw) * 4U)) {
                        std::memcpy(reinterpret_cast<void*>(addr), &payload[3], static_cast<size_t>(ndw) * 4U);
                    }
                }
            }
            break;
        }

        case 0x85: ++m_de_count; break;          // INCREMENT_DE_COUNTER
        case 0x86: run_ce(true); break;          // WAIT_ON_CE_COUNTER : le CE doit etre en avance
        case 0x80: case 0x81: case 0x83: case 0x84: case 0x88: case 0x8B:
            break;                               // paquets CE hors CCB : ignores

        default: {
            const char* opname = OrbisNames::pm4_opcode_name(opcode);
            OrbisLog::log_unimplemented("PM4", opname ? opname : "UNKNOWN", "opcode PM4 inconnu");
            LOG_WARN(PM4, "PM4 opcode non gere: 0x%02X (%s) count=%u",
                     static_cast<unsigned>(opcode), opname ? opname : "?", count);
            break;
        }
    }
}

void GnmProcessor::exec_dma_data(const uint32_t* payload, uint32_t count) {
    if (count < 6) return;
    ++m_state.total_dma;

    uint32_t dma_ctrl = payload[0];
    uint32_t src_sel  = (dma_ctrl >> 29) & 0x3U; // 0=SRC_ADDR, 1=GDS, 2=DATA, 3=SRC_ADDR_USING_L2
    uint32_t dst_sel  = (dma_ctrl >> 20) & 0x3U; // 0=DST_ADDR, 1=GDS, 2=NOWHERE, 3=DST_ADDR_USING_L2

    uint64_t src_addr = static_cast<uint64_t>(payload[1]) |
                        (static_cast<uint64_t>(payload[2] & 0xFFFFU) << 32);
    uint64_t dst_addr = static_cast<uint64_t>(payload[3]) |
                        (static_cast<uint64_t>(payload[4] & 0xFFFFU) << 32);
    uint32_t byte_cnt = payload[5] & 0x1FFFFFU;

    static const uint64_t s_log_frame_dma = []() -> uint64_t {
        const char* lf = std::getenv("ORBIS_LOG_FRAME");
        return lf ? std::strtoull(lf, nullptr, 10) : 0ULL;
    }();
    if (s_log_frame_dma && active_render_backend().frame_count() + 1 == s_log_frame_dma) {
        std::cout << "[DMA_LOG] src_sel=" << src_sel << " dst_sel=" << dst_sel << std::hex
                  << " src=0x" << src_addr << " dst=0x" << dst_addr << std::dec << " bytes=" << byte_cnt << "\n";
    }
    if (byte_cnt == 0 || dst_sel == 1 /* GDS */ || dst_sel == 2 /* NOWHERE */) return;
    if (!is_writable_gpu_ptr(dst_addr, byte_cnt)) return;

    bool wrote = false;
    if (src_sel == 2 /* DATA (constant fill) */) {
        uint32_t fill_val = payload[1];
        uint8_t* dst8     = reinterpret_cast<uint8_t*>(dst_addr);
        uint32_t dwords   = byte_cnt / 4U;
        for (uint32_t i = 0; i < dwords; ++i) {
            std::memcpy(dst8 + static_cast<size_t>(i) * 4U, &fill_val, 4);
        }
        uint32_t rem = byte_cnt % 4U;
        if (rem > 0) {
            std::memcpy(dst8 + static_cast<size_t>(dwords) * 4U, &fill_val, rem);
        }
        wrote = true;
    } else if (src_sel == 0 || src_sel == 3 /* SRC_ADDR / SRC_ADDR_USING_L2 */) {
        if (is_valid_gpu_ptr(src_addr, byte_cnt)) {
            std::memmove(reinterpret_cast<void*>(dst_addr),
                         reinterpret_cast<const void*>(src_addr),
                         byte_cnt);
            wrote = true;
        }
    }

    if (wrote) {
        GcnVm::invalidate_texture_range(dst_addr, byte_cnt);
        active_render_backend().invalidate_texture_range(dst_addr, byte_cnt);
    }
}

void GnmProcessor::exec_event_write_eop(const uint32_t* payload, uint32_t count) {
    if (count < 5) return;
    uint32_t addr_lo  = payload[1] & ~3U;
    uint32_t ctl_hi   = payload[2];
    uint64_t addr     = static_cast<uint64_t>(addr_lo) |
                        (static_cast<uint64_t>(ctl_hi & 0xFFFFU) << 32);
    uint32_t data_sel = (ctl_hi >> 29) & 0x7U;

    if (data_sel == 0 || addr == 0) return;
    if (data_sel == 1 && is_writable_gpu_ptr(addr, 4)) {
        uint32_t val = payload[3];
        std::memcpy(reinterpret_cast<void*>(addr), &val, 4);
    } else if (data_sel == 2 && is_writable_gpu_ptr(addr, 8)) {
        uint64_t val = static_cast<uint64_t>(payload[3]) |
                       (static_cast<uint64_t>(payload[4]) << 32);
        std::memcpy(reinterpret_cast<void*>(addr), &val, 8);
    } else if ((data_sel == 3 || data_sel == 4) && is_writable_gpu_ptr(addr, 8)) {
        // Horloge/compteur GPU 64 bits (évite le blocage des jeux qui attendent un timestamp non nul)
        uint64_t ts = static_cast<uint64_t>(
            std::chrono::steady_clock::now().time_since_epoch().count());
        if (ts == 0) ts = 1;
        std::memcpy(reinterpret_cast<void*>(addr), &ts, 8);
    }
}

static bool eval_z_test(uint32_t z_func, float z, float zbuf_val) {
    switch (z_func & 7U) {
        case 0: return false;              // NEVER
        case 1: return z < zbuf_val;       // LESS
        case 2: return z == zbuf_val;      // EQUAL
        case 3: return z <= zbuf_val;      // LESS_EQUAL
        case 4: return z > zbuf_val;       // GREATER
        case 5: return z != zbuf_val;      // NOT_EQUAL
        case 6: return z >= zbuf_val;      // GREATER_EQUAL
        case 7: return true;               // ALWAYS
        default: return z <= zbuf_val;
    }
}

// -------------------------------------------------------------------------
// Localisation du T# reellement utilise par un pixel shader GCN.
// Parcourt le code du PS jusqu'au premier MIMG (IMAGE_SAMPLE/LOAD), recupere son registre de
// ressource (srsrc) puis remonte au S_LOAD_DWORDX8 / S_MOV qui l'a rempli depuis les user data.
// Sert de repli quand les heuristiques (table udPS[8..9], T# inline) ne trouvent rien.
// -------------------------------------------------------------------------
static bool find_ps_tsharp_from_code(uint64_t ps_pc, const uint32_t* ud_ps, uint32_t out_ts[8]) {
    if (ps_pc == 0 || !is_valid_gpu_ptr(ps_pc, 8)) return false;
    // Origine de chaque SGPR : -1 inconnu, sinon (source) encodee comme ci-dessous
    struct SgprSrc { int kind = 0; uint32_t a = 0; uint32_t b = 0; }; // kind 1 = user data idx a
                                                                    // kind 2 = charge depuis [sbase a]+b octets
    SgprSrc src[104];
    for (uint32_t i = 0; i < 16 && i < 104; ++i) { src[i].kind = 1; src[i].a = i; }

    uint64_t pc = ps_pc;
    for (int step = 0; step < 1024; ++step) {
        if (!is_valid_gpu_ptr(pc, 8)) return false;
        const uint32_t inst = *reinterpret_cast<const uint32_t*>(pc);
        const uint32_t inst1 = *reinterpret_cast<const uint32_t*>(pc + 4);
        uint32_t len = 1;
        if ((inst & 0x80000000U) == 0) {                       // VOP1 / VOPC / VOP2
            const uint32_t top7 = (inst >> 25) & 0x7FU;
            const uint32_t s0 = inst & 0x1FFU;
            if (top7 == 0x3FU || top7 == 0x3EU) len = (s0 == 255) ? 2 : 1;
            else {
                const uint32_t op = (inst >> 25) & 0x3FU;
                len = (s0 == 255 || op == 0x20 || op == 0x21) ? 2 : 1;
            }
        } else {
            const uint32_t top9 = (inst >> 23) & 0x1FFU;
            const uint32_t enc6 = (inst >> 26) & 0x3FU;
            if (top9 == 0x17FU) {                                // SOPP
                if (((inst >> 16) & 0x7FU) == 1U) return false; // S_ENDPGM sans MIMG
            } else if (top9 == 0x17DU) {                         // SOP1
                const uint32_t op = (inst >> 8) & 0xFFU, sdst = (inst >> 16) & 0x7FU, s0 = inst & 0xFFU;
                len = (s0 == 255) ? 2 : 1;
                if (op == 3 && sdst < 104 && s0 < 104) src[sdst] = src[s0];                      // S_MOV_B32
                if (op == 4 && sdst + 1 < 104 && s0 + 1 < 104) { src[sdst] = src[s0]; src[sdst + 1] = src[s0 + 1]; } // S_MOV_B64
            } else if (top9 == 0x17EU) {                         // SOPC
                len = ((inst & 0xFFU) == 255 || ((inst >> 8) & 0xFFU) == 255) ? 2 : 1;
            } else if (((inst >> 28) & 0xFU) == 0xBU) {          // SOPK
                len = 1;
            } else if (((inst >> 30) & 0x3U) == 2U) {            // SOP2
                len = ((inst & 0xFFU) == 255 || ((inst >> 8) & 0xFFU) == 255) ? 2 : 1;
                const uint32_t sdst = (inst >> 16) & 0x7FU;
                if (sdst < 104) src[sdst].kind = 0;
            } else if (((inst >> 27) & 0x1FU) == 0x18U) {        // SMRD
                const uint32_t op = (inst >> 22) & 0x1FU, sdst = (inst >> 15) & 0x7FU;
                const uint32_t sbase = ((inst >> 9) & 0x3FU) << 1;
                const bool imm = ((inst >> 8) & 1U) != 0;
                const uint32_t off = inst & 0xFFU;
                uint32_t n = 1;
                if (op == 1 || op == 9) n = 2; else if (op == 2 || op == 10) n = 4;
                else if (op == 3 || op == 11) n = 8; else if (op == 4 || op == 12) n = 16;
                for (uint32_t d = 0; d < n && sdst + d < 104; ++d) {
                    if (imm && src[sbase].kind == 1) {
                        src[sdst + d].kind = 2;
                        src[sdst + d].a = src[sbase].a;
                        src[sdst + d].b = off * 4U + d * 4U;
                    } else {
                        src[sdst + d].kind = 0;
                    }
                }
            } else if (enc6 == 0x3CU) {                          // MIMG : premier echantillonnage
                const uint32_t srsrc = ((inst1 >> 16) & 0x1FU) << 2;
                if (srsrc + 7 >= 104) return false;
                // T# entier dans des user data consecutives
                if (src[srsrc].kind == 1 && src[srsrc].a + 7 < 16) {
                    bool contiguous = true;
                    for (uint32_t d = 1; d < 8; ++d) {
                        if (src[srsrc + d].kind != 1 || src[srsrc + d].a != src[srsrc].a + d) contiguous = false;
                    }
                    if (contiguous) {
                        for (uint32_t d = 0; d < 8; ++d) out_ts[d] = ud_ps[src[srsrc].a + d];
                        return true;
                    }
                }
                // T# charge par S_LOAD_DWORDX8 depuis une table pointee par les user data
                if (src[srsrc].kind == 2) {
                    // a = index de user data du pointeur de table, b = offset en octets
                    const uint32_t ud = src[srsrc].a;
                    if (ud + 1 >= 16) return false;
                    const uint64_t base = static_cast<uint64_t>(ud_ps[ud]) |
                                          (static_cast<uint64_t>(ud_ps[ud + 1] & 0xFFFFU) << 32);
                    const uint64_t addr = base + src[srsrc].b;
                    if (!is_valid_gpu_ptr(addr, 32)) return false;
                    std::memcpy(out_ts, reinterpret_cast<const void*>(addr), 32);
                    return true;
                }
                return false;
            } else if (enc6 == 0x32U) {                          // VINTRP
                len = 1;
            } else {                                             // VOP3, MUBUF, MTBUF, DS, EXP...
                len = 2;
            }
        }
        pc += static_cast<uint64_t>(len) * 4ULL;
    }
    return false;
}

void GnmProcessor::exec_draw_index(uint32_t index_count, uint64_t index_addr, bool auto_index) {
    ++m_state.total_draws;
    m_has_const_ps_color = false;
    uint64_t cb0_base = static_cast<uint64_t>(m_state.context_regs[CTX_CB_COLOR0_BASE]) << 8;
    bool log_this_frame = false;
    // Variables d'environnement lues une seule fois (getenv a chaque draw coutait cher)
    static const uint64_t s_log_frame_target = []() -> uint64_t {
        const char* lf = std::getenv("ORBIS_LOG_FRAME");
        return lf ? std::strtoull(lf, nullptr, 10) : 0ULL;
    }();
    static const bool s_log_3d = (std::getenv("ORBIS_LOG_3D") != nullptr) || (std::getenv("ORBIS_LOG_RENDER") != nullptr);
    static struct RenderStats {
        uint64_t last_frame = 0;
        uint64_t draws_total = 0;
        uint64_t draws_3d = 0;
        uint64_t draws_submitted = 0;
        uint64_t skipped_cb0 = 0;
        uint64_t skipped_prim = 0;
        uint64_t skipped_vb = 0;
        uint64_t skipped_idx = 0;
        uint64_t vm_ok_verts = 0;
        uint64_t vm_fail_verts = 0;
        uint64_t verts_submitted = 0;
    } s_rstats;
    {
        uint64_t cur_frame = active_render_backend().frame_count();
        if (cur_frame != s_rstats.last_frame) {
            if (s_rstats.last_frame == 0 || (cur_frame % 120 == 0) || s_log_3d) {
                if (s_rstats.draws_total > 0) {
                    LOG_INFO(GPU, "RENDER_STATS frame=%llu backend=%s draws=%llu 3d=%llu sub=%llu verts=%llu vm_ok=%llu vm_fail=%llu skip(cb0=%llu,prim=%llu,vb=%llu,idx=%llu) prof(cs=%llu/%llums ps=%llu/%llu/%llums d3d=%llums)",
                             static_cast<unsigned long long>(s_rstats.last_frame),
                             active_render_backend().name(),
                             static_cast<unsigned long long>(s_rstats.draws_total),
                             static_cast<unsigned long long>(s_rstats.draws_3d),
                             static_cast<unsigned long long>(s_rstats.draws_submitted),
                             static_cast<unsigned long long>(s_rstats.verts_submitted),
                             static_cast<unsigned long long>(s_rstats.vm_ok_verts),
                             static_cast<unsigned long long>(s_rstats.vm_fail_verts),
                             static_cast<unsigned long long>(s_rstats.skipped_cb0),
                             static_cast<unsigned long long>(s_rstats.skipped_prim),
                             static_cast<unsigned long long>(s_rstats.skipped_vb),
                             static_cast<unsigned long long>(s_rstats.skipped_idx),
                             static_cast<unsigned long long>(g_gnm_prof.cs_cnt),
                             static_cast<unsigned long long>(g_gnm_prof.cs_us / 1000),
                             static_cast<unsigned long long>(g_gnm_prof.ps_ok),
                             static_cast<unsigned long long>(g_gnm_prof.ps_fail),
                             static_cast<unsigned long long>(g_gnm_prof.ps_us / 1000),
                             static_cast<unsigned long long>(g_gnm_prof.d3d_us / 1000));
                }
            }
            g_gnm_prof = {};
            s_rstats.last_frame = cur_frame;
            s_rstats.draws_total = s_rstats.draws_3d = s_rstats.draws_submitted = 0;
            s_rstats.skipped_cb0 = s_rstats.skipped_prim = s_rstats.skipped_vb = s_rstats.skipped_idx = 0;
            s_rstats.vm_ok_verts = s_rstats.vm_fail_verts = s_rstats.verts_submitted = 0;
        }
        ++s_rstats.draws_total;
        if (index_count >= 100) ++s_rstats.draws_3d;
    }
    if (s_log_frame_target > 0 && active_render_backend().frame_count() + 1 == s_log_frame_target) {
        log_this_frame = true;
    }
    static std::atomic<uint64_t> s_log_3d_frame{0};
    if (!log_this_frame && index_count >= 100 && s_log_3d) {
        uint64_t cur_f = active_render_backend().frame_count() + 1;
        uint64_t expected = 0;
        if (s_log_3d_frame.compare_exchange_strong(expected, cur_f) || expected == cur_f) {
            log_this_frame = true;
        }
    }

    LOG_DEBUG(GPU, "DRAW_INDEX idx=%u inst=%u prim=%u cb0=0x%llX cbinfo=0x%08X auto=%d",
              index_count, m_state.num_instances, m_state.primitive_type,
              static_cast<unsigned long long>(cb0_base),
              m_state.context_regs[CTX_CB_COLOR_CONTROL],
              auto_index ? 1 : 0);

    // Vérifier si le Render Target actif est l'un des Display Buffers enregistrés
    const uint32_t cb0_fmt = (m_state.context_regs[CTX_CB_COLOR0_INFO] >> 2) & 0x1FU;
    bool is_disp = false;
    if (cb0_fmt != 0) {
        for (int b = 0; b < m_display_buffer_count; ++b) {
            if (reinterpret_cast<uint64_t>(m_display_buffers[b]) == cb0_base) {
                is_disp = true;
                break;
            }
        }
    }
    const bool use_d3d = active_render_backend().is_initialized();
    if (!is_disp && !use_d3d) {
        return;
    }
    if (cb0_base == 0) {
        ++s_rstats.skipped_cb0;
        return;
    }
    // En mode GPU D3D11, on n'écrit pas dans cb0_base sur CPU (évite aussi de rejeter un display buffer 720p)
    if (!use_d3d && !is_writable_gpu_ptr(cb0_base, 1920ULL * 1080ULL * 4ULL)) {
        return;
    }

    float xscale = 960.0f, xoff = 960.0f, yscale = -540.0f, yoff = 540.0f;
    std::memcpy(&xscale, &m_state.context_regs[CTX_PA_SC_VPORT_XSCALE_0], 4);
    std::memcpy(&xoff,   &m_state.context_regs[CTX_PA_SC_VPORT_XOFFSET_0], 4);
    std::memcpy(&yscale, &m_state.context_regs[CTX_PA_SC_VPORT_YSCALE_0], 4);
    std::memcpy(&yoff,   &m_state.context_regs[CTX_PA_SC_VPORT_YOFFSET_0], 4);
    if (!std::isfinite(xscale) || !std::isfinite(xoff) ||
        !std::isfinite(yscale) || !std::isfinite(yoff) ||
        xscale == 0.0f || yscale == 0.0f) {
        xscale = 960.0f; xoff = 960.0f; yscale = -540.0f; yoff = 540.0f;
    }

    if (use_d3d) {
        if (is_disp) {
            active_render_backend().set_render_target(0, 0, 0);
        } else {
            // Taille de la SURFACE (registres CB_COLOR0_PITCH/SLICE), pas du viewport : un draw
            // dans une sous-zone recreait et effacait le RT (post-process 3D casse).
            uint32_t rt_w = static_cast<uint32_t>(std::clamp<long>(std::lround(std::fabs(xscale) * 2.0f), 64L, 4096L));
            uint32_t rt_h = static_cast<uint32_t>(std::clamp<long>(std::lround(std::fabs(yscale) * 2.0f), 64L, 4096L));
            const uint32_t pitch_tiles = (m_state.context_regs[CTX_CB_COLOR0_PITCH] & 0x7FFU) + 1U;
            const uint64_t slice_tiles = (m_state.context_regs[CTX_CB_COLOR0_SLICE] & 0x3FFFFFU) + 1ULL;
            const uint32_t surf_w = pitch_tiles * 8U;
            const uint32_t surf_h = static_cast<uint32_t>((slice_tiles * 64ULL) / surf_w);
            if (surf_w >= 8 && surf_w <= 4096 && surf_h >= 8 && surf_h <= 4096 &&
                surf_w >= rt_w && surf_h + 8 >= rt_h) {
                // Taille logique : retirer le padding d'alignement tuile PS4 (64/128 px) si le viewport
                // couvre >= 75% de la surface, tout en preservant les vrais sous-viewports (<= 50%).
                uint32_t h = surf_h;
                if (rt_h <= surf_h && (surf_h - rt_h <= 128U) && (rt_h * 4U >= surf_h * 3U)) h = rt_h;
                uint32_t w = surf_w;
                if (rt_w <= surf_w && (surf_w - rt_w <= 128U) && (rt_w * 4U >= surf_w * 3U)) w = rt_w;
                rt_w = w;
                rt_h = h;
            }
            struct RtDimEntry { uint32_t rt_w, rt_h, surf_w, surf_h; };
            static std::unordered_map<uint64_t, RtDimEntry> s_rt_dims;
            auto it_dim = s_rt_dims.find(cb0_base);
            if (it_dim != s_rt_dims.end() &&
                it_dim->second.surf_w == surf_w && it_dim->second.surf_h == surf_h) {
                // Meme surface physique (ex: sous-viewport sur un RT existant) : conserver sa taille logique
                rt_w = it_dim->second.rt_w;
                rt_h = it_dim->second.rt_h;
            } else {
                // Nouvelle surface ou adresse memoire reutilisee avec un pitch/slice different
                s_rt_dims[cb0_base] = {rt_w, rt_h, surf_w, surf_h};
            }
            uint64_t mrt_bases[8]{};
            uint32_t mrt_infos[8]{};
            uint32_t mrt_cnt = 0;
            const uint32_t col_fmt_reg = m_state.context_regs[0x1C5];
            for (uint32_t r = 0; r < 8; ++r) {
                const uint64_t rb = static_cast<uint64_t>(m_state.context_regs[CTX_CB_COLOR0_BASE + r * 15]) << 8;
                const uint32_t ri = m_state.context_regs[CTX_CB_COLOR0_INFO + r * 15];
                const uint32_t rf = (ri >> 2) & 0x1FU;
                const uint32_t cf = (col_fmt_reg >> (r * 4)) & 0xFU;
                if (rb == 0 || rf == 0 || (r > 0 && cf == 0)) break;
                mrt_bases[mrt_cnt] = rb;
                mrt_infos[mrt_cnt] = ri;
                ++mrt_cnt;
            }
            if (mrt_cnt > 0) {
                active_render_backend().set_render_targets(mrt_bases, mrt_infos, mrt_cnt, rt_w, rt_h);
            } else {
                active_render_backend().set_render_target_format(m_state.context_regs[CTX_CB_COLOR0_INFO]);
                active_render_backend().set_render_target(cb0_base, rt_w, rt_h);
            }
            uint64_t db_z_base = (static_cast<uint64_t>(m_state.context_regs[CTX_DB_Z_READ_BASE]) << 8) |
                                 (static_cast<uint64_t>(m_state.context_regs[0x013] & 0xFFU) << 40);
            if (db_z_base == 0) {
                db_z_base = (static_cast<uint64_t>(m_state.context_regs[CTX_DB_Z_WRITE_BASE]) << 8) |
                            (static_cast<uint64_t>(m_state.context_regs[0x015] & 0xFFU) << 40);
            }
            if (db_z_base != 0) active_render_backend().set_depth_target(db_z_base);
        }
    }

    uint32_t* fb = reinterpret_cast<uint32_t*>(cb0_base);
    static std::vector<float> s_zbuf(1920 * 1080, 1.0f);

    // Détecter la texture T# (table udPS[8..9] en priorité, sinon inline udPS[0..7])
    uint32_t tsharp_local[8]{};
    const uint32_t* tsharp_ptr = nullptr;
    uint32_t tsharp_uv_local[8]{};
    const uint32_t* tsharp_uv_ptr = nullptr;
    auto is_supported_tsharp = [](const uint32_t* ts) -> bool {
        uint64_t ta = (static_cast<uint64_t>(ts[0]) << 8) |
                      (static_cast<uint64_t>(ts[1] & 0x3FU) << 40);
        uint32_t df = (ts[1] >> 20) & 0x3FU;
        uint32_t w  = (ts[2] & 0x3FFFU) + 1U;
        uint32_t h  = ((ts[2] >> 14) & 0x3FFFU) + 1U;
        if (ta == 0 || w > 16384 || h > 16384) return false;
        if (!(df == 1 || df == 3 || df == 9 || df == 10 || df == 12 || df == 14 ||
              df == 16 || df == 19 || df == 20 || df == 21 || df == 35 || df == 36 || df == 37 ||
              df == 38 || df == 39 || df == 41)) return false;
        return is_valid_gpu_ptr(ta, 4);
    };
    // 1) Source prioritaire : le T# que le pixel shader echantillonne reellement (analyse du code).
    //    L'heuristique ci-dessous choisissait la plus GRANDE texture de la table, souvent la mauvaise
    //    (logo de l'ecran titre dessine a la place du decor dans Persona 4 Dancing).
    //    Plan Y video (R8) exclu : l'heuristique sait apparier son plan UV.
    {
        const uint64_t ps_pc_code = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_PS] & 0xFFU) << 40) |
                                    (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_PS]) << 8);
        uint32_t ud_ps_code[16];
        for (int k = 0; k < 16; ++k) ud_ps_code[k] = m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + k];
        uint32_t code_ts[8]{};
        // Opt-in : sur les shaders Unity multi-textures, le premier IMAGE_SAMPLE n'est pas toujours
        // l'albedo (regression Pinball). Le repli plus bas reste actif par defaut.
        static const bool s_code_tsharp = std::getenv("ORBIS_CODE_TSHARP") != nullptr;
        if (s_code_tsharp && find_ps_tsharp_from_code(ps_pc_code, ud_ps_code, code_ts) &&
            is_supported_tsharp(code_ts) && ((code_ts[1] >> 20) & 0x3FU) != 1U) {
            std::memcpy(tsharp_local, code_ts, 32);
            tsharp_ptr = tsharp_local;
        }
    }
    // 2) Heuristique historique (table udPS[8..9] puis T# inline)
    if (!tsharp_ptr) {
        uint64_t tt = static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + 8]) |
                      (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + 9] & 0xFFFFU) << 32);
        if (is_valid_gpu_ptr(tt, 32)) {
            uint64_t best_score = 0;
            // Candidats plan UV (R8G8) : on attend d'avoir choisi le plan Y pour apparier
            // celui dont la taille vaut la moitie de Y (NV12), au lieu de prendre le premier venu.
            uint32_t uv_cands[16][8];
            uint32_t uv_cand_n = 0;
            for (uint32_t s = 0; s < 16; ++s) {
                if (!is_valid_gpu_ptr(tt + s * 32ULL, 32)) break;
                const uint32_t* cand = reinterpret_cast<const uint32_t*>(tt + s * 32ULL);
                if (is_supported_tsharp(cand)) {
                    uint64_t w = (cand[2] & 0x3FFFU) + 1U;
                    uint64_t h = ((cand[2] >> 14) & 0x3FFFU) + 1U;
                    uint32_t df = (cand[1] >> 20) & 0x3FU;
                    uint32_t nf = (cand[1] >> 26) & 0xFU;
                    if (df == 3 && w > 4 && h > 4 && uv_cand_n < 16) {
                        std::memcpy(uv_cands[uv_cand_n++], cand, 32);
                    }
                    // Ignorer BC4/BC5 (normal/mask maps) et formats masque/HDR pour le choix de l'albedo
                    uint64_t area = w * h;
                    uint64_t score = area;
                    if (w > 4 && h > 4) {
                        if (nf == 9) score += (1ULL << 40); // Priorité aux textures sRGB (Albedo)
                        if (df == 38 || df == 39 || df == 1 || df == 3 || df == 12 || df == 14) {
                            score = area / 16ULL;
                        }
                    }
                    if (!tsharp_ptr || score > best_score) {
                        std::memcpy(tsharp_local, cand, 32);
                        tsharp_ptr = tsharp_local;
                        best_score = score;
                    }
                }
            }
            const uint32_t ytile = tsharp_ptr ? ((tsharp_ptr[3] >> 20) & 0x1FU) : 0U;
            if (tsharp_ptr && ((tsharp_ptr[1] >> 20) & 0x3FU) == 1 && (ytile == 8 || ytile == 31) && uv_cand_n > 0) {
                const uint32_t yw = (tsharp_ptr[2] & 0x3FFFU) + 1U;
                const uint32_t yh = ((tsharp_ptr[2] >> 14) & 0x3FFFU) + 1U;
                int pick = -1;
                for (uint32_t i = 0; i < uv_cand_n; ++i) {
                    const uint32_t uw = (uv_cands[i][2] & 0x3FFFU) + 1U;
                    const uint32_t uh = ((uv_cands[i][2] >> 14) & 0x3FFFU) + 1U;
                    const uint32_t utile = (uv_cands[i][3] >> 20) & 0x1FU;
                    if ((utile == 8 || utile == 31) && uw == (yw + 1U) / 2U && uh == (yh + 1U) / 2U) {
                        pick = static_cast<int>(i);
                        break;
                    }
                }
                if (pick >= 0) {
                    std::memcpy(tsharp_uv_local, uv_cands[pick], 32);
                    tsharp_uv_ptr = tsharp_uv_local;
                } else {
                    tsharp_uv_ptr = nullptr;
                }
            } else {
                tsharp_uv_ptr = nullptr;
            }
        }
        if (!tsharp_ptr) {
            for (int off = 0; off <= 8 && !tsharp_ptr; ++off) {
                uint32_t inline_ts[8];
                for (int k = 0; k < 8; ++k) inline_ts[k] = m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + off + k];
                if (is_supported_tsharp(inline_ts)) {
                    std::memcpy(tsharp_local, inline_ts, 32);
                    tsharp_ptr = tsharp_local;
                    if (((inline_ts[1] >> 20) & 0x3FU) == 1 && off == 0) {
                        uint32_t inline_uv[8];
                        for (int k = 0; k < 8; ++k) inline_uv[k] = m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + 8 + k];
                        if (is_supported_tsharp(inline_uv) && ((inline_uv[1] >> 20) & 0x3FU) == 3) {
                            std::memcpy(tsharp_uv_local, inline_uv, 32);
                            tsharp_uv_ptr = tsharp_uv_local;
                        }
                    }
                }
            }
        }
    }

    // Repli : T# trouve en analysant le code du pixel shader (premier IMAGE_SAMPLE)
    if (!tsharp_ptr) {
        const uint64_t ps_pc_t = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_PS] & 0xFFU) << 40) |
                                 (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_PS]) << 8);
        uint32_t ud_ps[16];
        for (int k = 0; k < 16; ++k) ud_ps[k] = m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + k];
        uint32_t code_ts[8]{};
        if (find_ps_tsharp_from_code(ps_pc_t, ud_ps, code_ts) && is_supported_tsharp(code_ts)) {
            std::memcpy(tsharp_local, code_ts, 32);
            tsharp_ptr = tsharp_local;
        }
    }

    // Video NV12 : le jeu ne fournit pas de T# pour le plan UV (le plan Y seul, en R8, serait
    // dessine en rouge). Le decodeur produit toujours Y puis UV entrelace (R8G8) juste apres,
    // a pitch * hauteur octets : on reconstruit donc le T# UV a partir du T# Y, uniquement si
    // le plan Y a exactement la surface du decodeur actif (lineaire, 8 bits).
    bool uv_synth = false;
    if (tsharp_ptr && !tsharp_uv_ptr && ((tsharp_ptr[1] >> 20) & 0x3FU) == 1) {
        uint32_t surf_w = 0, surf_h = 0, surf_pitch = 0;
        const uint32_t yw = (tsharp_ptr[2] & 0x3FFFU) + 1U;
        const uint32_t yh = ((tsharp_ptr[2] >> 14) & 0x3FFFU) + 1U;
        uint32_t ypitch = ((tsharp_ptr[4] >> 13) & 0x3FFFU) + 1U;
        if (ypitch < yw) ypitch = yw;
        const uint32_t ytile = (tsharp_ptr[3] >> 20) & 0x1FU;
        if (videodec_active_surface(surf_w, surf_h, surf_pitch) &&
            (ytile == 8 || ytile == 31) &&
            yw == surf_w && yh == surf_h && ypitch == surf_pitch) {
            const uint64_t y_base = (static_cast<uint64_t>(tsharp_ptr[0]) << 8) |
                                    (static_cast<uint64_t>(tsharp_ptr[1] & 0xFFU) << 40);
            const uint64_t uv_base = y_base + static_cast<uint64_t>(ypitch) * yh;
            const uint32_t uw = (yw + 1U) / 2U;
            const uint32_t uh = (yh + 1U) / 2U;
            const uint32_t upitch = (ypitch + 1U) / 2U; // en texels R8G8 (2 octets chacun)
            if ((uv_base & 0xFFULL) == 0 &&
                is_valid_gpu_ptr(uv_base, static_cast<size_t>(ypitch) * uh)) {
                uint32_t* u = tsharp_uv_local;
                std::memcpy(u, tsharp_ptr, 32);
                u[0] = static_cast<uint32_t>(uv_base >> 8);
                u[1] = (u[1] & ~0xFFU) | static_cast<uint32_t>((uv_base >> 40) & 0xFFU);
                u[1] = (u[1] & ~(0x3FU << 20)) | (3U << 20);                 // data format 8_8
                u[2] = (u[2] & ~0x0FFFFFFFU) | ((uw - 1U) & 0x3FFFU) | (((uh - 1U) & 0x3FFFU) << 14);
                u[3] = (u[3] & ~0xFFFU) | 4U | (5U << 3) | (0U << 6) | (1U << 9); // (R, G, 0, 1)
                u[4] = (u[4] & ~(0x3FFFU << 13)) | (((upitch - 1U) & 0x3FFFU) << 13);
                tsharp_uv_ptr = tsharp_uv_local;
                uv_synth = true;
            }
        }
    }

    // Diagnostic video : un plan Y (R8) sans plan UV est dessine comme une texture R8 brute,
    // c'est-a-dire en rouge. On logge a chaque changement de configuration Y/UV.
    if (tsharp_ptr && ((tsharp_ptr[1] >> 20) & 0x3FU) == 1) {
        static uint64_t s_last_yuv_key = ~0ULL;
        const uint64_t y_base = static_cast<uint64_t>(tsharp_ptr[0]) << 8;
        const uint64_t uv_base = tsharp_uv_ptr ? (static_cast<uint64_t>(tsharp_uv_ptr[0]) << 8) : 0ULL;
        // La base du plan Y change a chaque frame (pool de buffers) : elle n'entre pas dans la cle.
        const uint64_t key = (static_cast<uint64_t>(tsharp_ptr[2]) << 8) ^ (tsharp_uv_ptr ? 1ULL : 0ULL) ^
                             (uv_synth ? 2ULL : 0ULL) ^ (static_cast<uint64_t>(tsharp_ptr[3] & 0xFFFU) << 40);
        if (key != s_last_yuv_key) {
            s_last_yuv_key = key;
            auto dim_w = [](const uint32_t* t) { return (t[2] & 0x3FFFU) + 1U; };
            auto dim_h = [](const uint32_t* t) { return ((t[2] >> 14) & 0x3FFFU) + 1U; };
            auto pitch_of = [](const uint32_t* t) { return ((t[4] >> 13) & 0x3FFFU) + 1U; };
            auto tile_of = [](const uint32_t* t) { return (t[3] >> 20) & 0x1FU; };
            std::cout << std::hex << "[GNM] Video Y: base=0x" << y_base << std::dec
                      << " " << dim_w(tsharp_ptr) << "x" << dim_h(tsharp_ptr)
                      << " pitch=" << pitch_of(tsharp_ptr) << " tile=" << tile_of(tsharp_ptr)
                      << std::hex << " dst_sel=0x" << (tsharp_ptr[3] & 0xFFFU) << std::dec;
            if (tsharp_uv_ptr) {
                std::cout << std::hex << " | UV: base=0x" << uv_base << std::dec
                          << " " << dim_w(tsharp_uv_ptr) << "x" << dim_h(tsharp_uv_ptr)
                          << " pitch=" << pitch_of(tsharp_uv_ptr) << " tile=" << tile_of(tsharp_uv_ptr)
                          << std::hex << " dst_sel=0x" << (tsharp_uv_ptr[3] & 0xFFFU) << std::dec
                          << " (UV-Y=" << static_cast<int64_t>(uv_base - y_base) << ", attendu "
                          << static_cast<uint64_t>(pitch_of(tsharp_ptr)) * dim_h(tsharp_ptr) << ")"
                          << (uv_synth ? " [UV reconstruit depuis le decodeur]" : "");
            } else {
                std::cout << " | UV: ABSENT -> le backend dessinera Y seul (rouge)";
            }
            std::cout << "\n";
        }
    }

    // Skip uniquement les passes materielles CB (CB_ELIMINATE_FAST_CLEAR / CB_RESOLVE / CB_DECOMPRESS)
    const uint32_t cb_mode = (m_state.context_regs[CTX_CB_COLOR_CONTROL] >> 4) & 0x7U;
    if (m_state.primitive_type == 17 && cb_mode >= 2 && !tsharp_ptr) {
        return;
    }

    auto rectlist_clear_or_drop_fallback = [&]() -> bool {
        if (!(m_state.primitive_type == 17 && index_count == 3)) return false;
        if (!tsharp_ptr && cb_mode == 0 && m_state.context_regs[CTX_CB_COLOR_CONTROL] != 0) {
            return true;
        }
        bool already_cleared = (std::find(m_cleared_rts_this_submit.begin(),
                                          m_cleared_rts_this_submit.end(),
                                          cb0_base) != m_cleared_rts_this_submit.end());
        const bool already_drawn = (std::find(m_drawn_rts_this_submit.begin(),
                                              m_drawn_rts_this_submit.end(),
                                              cb0_base) != m_drawn_rts_this_submit.end());
        static const bool s_skip_redraw_clear = std::getenv("ORBIS_SKIP_LATE_CLEAR") != nullptr;
        if (s_skip_redraw_clear && already_drawn && !tsharp_ptr) {
            const uint64_t ps_pc_c = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_PS] & 0xFFU) << 40) |
                                     (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_PS]) << 8);
            static const bool s_const_ps = std::getenv("ORBIS_CONST_PS") != nullptr;
            if (s_const_ps && use_d3d && ps_pc_c != 0 && gcn_is_valid_ptr(ps_pc_c, 8)) {
                static const float s_zero_params[16][4] = {};
                const PsOutput po = GcnVm::run_pixel_shader(m_state, ps_pc_c, s_zero_params, 0, 960.0f, 540.0f);
                bool finite = po.exported && !po.discarded;
                for (int k = 0; k < 4 && finite; ++k) finite = std::isfinite(po.color[k]);
                if (finite) {
                    for (int k = 0; k < 4; ++k) m_const_ps_color[k] = std::clamp(po.color[k], 0.0f, 1.0f);
                    m_has_const_ps_color = true;
                }
            }
            if (log_this_frame) {
                std::cout << "[RECT_NOTEX] cb0=0x" << std::hex << cb0_base << " udPS:";
                for (int k = 0; k < 16; ++k) std::cout << " " << m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + k];
                std::cout << " | udVS:";
                for (int k = 0; k < 16; ++k) std::cout << " " << m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + k];
                std::cout << std::dec << " constPS=" << m_has_const_ps_color << "\n";
            }
            if (!m_has_const_ps_color) return true;
        }
        if (!already_cleared && !tsharp_ptr && !m_has_const_ps_color) {
            m_cleared_rts_this_submit.push_back(cb0_base);
            if (std::find(m_zbuf_needs_init_rts.begin(), m_zbuf_needs_init_rts.end(), cb0_base) == m_zbuf_needs_init_rts.end()) {
                m_zbuf_needs_init_rts.push_back(cb0_base);
            }
            if (use_d3d) {
                uint32_t dctl = m_state.context_regs[CTX_DB_DEPTH_CONTROL];
                uint32_t zf = (dctl >> 4) & 0x7U;
                float cz = (zf == 6 || zf == 4) ? 0.0f : 1.0f;
                if (is_disp) active_render_backend().clear(0.08f, 0.11f, 0.16f, 1.0f, cz);
                else         active_render_backend().clear(0.0f, 0.0f, 0.0f, 0.0f, cz);
            } else {
                const uint32_t clear_rgba = 0xFF281C14U;
                std::fill_n(fb, 1920ULL * 1080ULL, clear_rgba);
            }
            return true;
        }
        if (!tsharp_ptr && !m_has_const_ps_color) return true;
        return false;
    };
    if (m_state.primitive_type == 6 && index_count == 3 && !tsharp_ptr) {
        if (std::find(m_zbuf_needs_init_rts.begin(), m_zbuf_needs_init_rts.end(), cb0_base) == m_zbuf_needs_init_rts.end()) {
            m_zbuf_needs_init_rts.push_back(cb0_base);
        }
        if (use_d3d) {
            uint32_t dctl = m_state.context_regs[CTX_DB_DEPTH_CONTROL];
            uint32_t zf = (dctl >> 4) & 0x7U;
            float cz = (zf == 6 || zf == 4) ? 0.0f : 1.0f;
            active_render_backend().clear_depth(cz);
        }
    }

    // Géométrie Triangle List (4), Triangle Fan (5), Triangle Strip (6), Rect List (17),
    // Quad List (19), Quad Strip (20) ou Polygon (21). Les quads etaient rejetes : Unity
    // s'en sert pour la copie finale camera -> ecran (ecran vide sauf l'interface).
    const uint32_t prim = m_state.primitive_type;
    const bool prim_ok = (prim == 1 || prim == 2 || prim == 3 || prim == 4 || prim == 5 ||
                          prim == 6 || prim == 17 || prim == 19 || prim == 20 || prim == 21);
    const uint32_t min_idx = (prim == 1) ? 1U : (prim == 2 || prim == 3) ? 2U : (prim == 19 || prim == 20) ? 4U : 3U;
    if (!prim_ok || index_count < min_idx) {
        ++s_rstats.skipped_prim;
        return;
    }

    // Extraire les matrices Unity (ObjectToWorld dans CB_TBL[1] v0..3, MatrixVP dans CB_TBL[2] v17..20)
    bool has_mvp = false;
    float m_obj[16]{};
    float m_vp[16]{};
    uint64_t cb_table = static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + 12]) |
                        (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + 13] & 0xFFFFU) << 32);
    if (is_valid_gpu_ptr(cb_table, 48)) {
        const uint32_t* tbl = reinterpret_cast<const uint32_t*>(cb_table);
        uint64_t obj_addr = static_cast<uint64_t>(tbl[4]) | (static_cast<uint64_t>(tbl[5] & 0xFFFFU) << 32);
        uint32_t obj_nrec = tbl[6];
        uint64_t vp_addr  = static_cast<uint64_t>(tbl[8]) | (static_cast<uint64_t>(tbl[9] & 0xFFFFU) << 32);
        uint32_t vp_nrec  = tbl[10];
        if (obj_nrec >= 4 && vp_nrec >= 21 &&
            is_valid_gpu_ptr(obj_addr, 64) && is_valid_gpu_ptr(vp_addr, 21 * 16)) {
            std::memcpy(m_obj, reinterpret_cast<const void*>(obj_addr), 64);
            std::memcpy(m_vp, reinterpret_cast<const float*>(vp_addr) + 17 * 4, 64);
            // Vérifier que la matrice VP est non-nulle et finie
            float vp_sum = 0.0f;
            bool finite_ok = true;
            for (int k = 0; k < 16; ++k) {
                if (!std::isfinite(m_vp[k]) || !std::isfinite(m_obj[k])) { finite_ok = false; break; }
                vp_sum += std::fabs(m_vp[k]);
            }
            if (finite_ok && vp_sum > 1e-4f) {
                has_mvp = true;
            }
        }
    }

    // Lire le descripteur V#0 depuis la table pointée par USER_DATA_VS[2..3]
    uint64_t vs_pc = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_VS] & 0xFFU) << 40) |
                     (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_VS]) << 8);
    uint64_t ps_pc = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_PS] & 0xFFU) << 40) |
                     (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_PS]) << 8);
    if (vs_pc) GcnShaderCompiler::compile_and_cache(vs_pc, false);
    if (ps_pc) GcnShaderCompiler::compile_and_cache(ps_pc, true);
    // Le VS est execute par la VM meme quand des matrices Unity sont reconnues (has_mvp) :
    // l'ancien calcul MVP approche donnait des positions invalides pour l'interface des Unity
    // recents (Soul Hackers 2 : ni logo ni texte au menu). ORBIS_VS_VM_ALWAYS=0 = ancien comportement.
    static const bool s_vs_vm_always = [] { const char* e = std::getenv("ORBIS_VS_VM_ALWAYS"); return !(e && *e == '0'); }();
    bool use_vs_vm = ((s_vs_vm_always || !has_mvp) && vs_pc != 0 && gcn_is_valid_ptr(vs_pc, 8));

    uint64_t vtable_addr = static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + 2]) |
                           (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + 3] & 0xFFFFU) << 32);
    uint64_t vb_addr = 0;
    uint32_t vb_stride = 0;
    uint32_t vb_num_records = 0;
    bool has_vb = false;
    auto try_vtable = [&](uint64_t vt) -> bool {
        if (!is_valid_gpu_ptr(vt, 16)) return false;
        const uint32_t* vdesc = reinterpret_cast<const uint32_t*>(vt);
        uint64_t a = static_cast<uint64_t>(vdesc[0]) | (static_cast<uint64_t>(vdesc[1] & 0xFFFU) << 32);
        uint32_t s = (vdesc[1] >> 16) & 0x3FFFU;
        uint32_t nr = vdesc[2];
        if (s >= 12 && nr > 0 && is_valid_gpu_ptr(a, s)) {
            vb_addr = a; vb_stride = s; vb_num_records = nr;
            return true;
        }
        return false;
    };
    has_vb = try_vtable(vtable_addr);
    if (!has_vb) {
        static const uint32_t kAltSlots[] = { 4, 6, 8, 10, 0 };
        for (uint32_t slot : kAltSlots) {
            uint64_t cand_vt = static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + slot]) |
                               (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + slot + 1] & 0xFFFFU) << 32);
            if (try_vtable(cand_vt)) {
                vtable_addr = cand_vt;
                has_vb = true;
                break;
            }
        }
    }
    if (!has_vb) {
        if (!use_vs_vm) {
            ++s_rstats.skipped_vb;
            if (log_this_frame) {
                std::cout << "[DRAW_SKIP_VB] idx=" << index_count << " vtbl=0x" << std::hex << vtable_addr
                          << " vb=0x" << vb_addr << std::dec << " stride=" << vb_stride
                          << " nrec=" << vb_num_records << " vs_pc=0x" << std::hex << vs_pc << std::dec << "\n";
            }
            return;
        }
        vb_num_records = index_count;
    }

    if (!auto_index) {
        size_t idx_elem_sz = (m_state.index_type == 1) ? 4U : 2U;
        if (index_addr == 0 || !is_valid_gpu_ptr(index_addr, static_cast<size_t>(index_count) * idx_elem_sz)) {
            ++s_rstats.skipped_idx;
            return;
        }
    }

    uint32_t base_vtx = m_state.context_regs[CTX_VGT_INDX_OFFSET];
    auto fetch_index = [&](uint32_t i) -> uint32_t {
        if (auto_index) return i + base_vtx;
        if (m_state.index_type == 1) {
            return reinterpret_cast<const uint32_t*>(index_addr)[i] + base_vtx;
        }
        return static_cast<uint32_t>(reinterpret_cast<const uint16_t*>(index_addr)[i]) + base_vtx;
    };

    // Extraire V#1..V#5 (Couleur RGBA8, Normale FLOAT3/SNORM4, UV float2/float16x2) si présents dans la table V#
    uint64_t col_addr  = 0; uint32_t col_stride  = 0; uint32_t col_dfmt  = 0; uint32_t col_nrec  = 0;
    uint64_t norm_addr = 0; uint32_t norm_stride = 0; uint32_t norm_dfmt = 0; uint32_t norm_nfmt = 7; uint32_t norm_nrec = 0;
    uint64_t uv_addr   = 0; uint32_t uv_stride   = 0; uint32_t uv_dfmt   = 0; uint32_t uv_nfmt   = 7; uint32_t uv_nrec   = 0;
    if (has_vb) {
        for (uint32_t k = 1; k <= 5; ++k) {
            if (!is_valid_gpu_ptr(vtable_addr + k * 16ULL, 16)) break;
            const uint32_t* vk = reinterpret_cast<const uint32_t*>(vtable_addr + k * 16ULL);
            uint64_t a = static_cast<uint64_t>(vk[0]) | (static_cast<uint64_t>(vk[1] & 0xFFFU) << 32);
            uint32_t s = (vk[1] >> 16) & 0x3FFFU;
            uint32_t nr = vk[2];
            uint32_t d = (vk[3] >> 15) & 0xFU;
            uint32_t n = (vk[3] >> 12) & 0x7U;
            if (col_addr == 0 && d == 10 && n == 0 && s >= 4 && is_valid_gpu_ptr(a, s)) {
                col_addr = a; col_stride = s; col_dfmt = d; col_nrec = nr;
            } else if (norm_addr == 0 && (((d == 13 || (d == 14 && k == 1)) && n == 7 && s >= 12) || (d == 10 && n == 1 && s >= 4)) && is_valid_gpu_ptr(a, s)) {
                norm_addr = a; norm_stride = s; norm_dfmt = d; norm_nfmt = n; norm_nrec = nr;
            } else if (uv_addr == 0 && (d == 11 || d == 13 || d == 14) && s >= 8 && is_valid_gpu_ptr(a, s)) {
                uv_addr = a; uv_stride = s; uv_dfmt = d; uv_nfmt = n; uv_nrec = nr;
            } else if (uv_addr == 0 && d == 5 && s >= 4 && is_valid_gpu_ptr(a, s)) {
                uv_addr = a; uv_stride = s; uv_dfmt = d; uv_nfmt = n; uv_nrec = nr;
            }
        }
    }

    const uint32_t* tex_pixels = nullptr;
    uint32_t tex_w = 0, tex_h = 0;
    if (!use_d3d && tsharp_ptr) {
        tex_pixels = GcnVm::get_decoded_texture(tsharp_ptr, tex_w, tex_h);
    }
    bool has_tex = (tex_pixels != nullptr && tex_w > 0 && tex_h > 0);

    // État Blend (CB_BLEND0_CONTROL bit 30) & Depth (DB_DEPTH_CONTROL)
    uint32_t blend0 = m_state.context_regs[CTX_CB_BLEND0_CONTROL];
    bool blend_en   = (blend0 & (1U << 30)) != 0;
    uint32_t depth_ctl = m_state.context_regs[CTX_DB_DEPTH_CONTROL];
    bool z_test_en  = (depth_ctl & (1U << 1)) != 0;
    bool z_write_en = (depth_ctl & (1U << 2)) != 0;
    uint32_t z_func = (depth_ctl >> 4) & 0x7U; // 3=LEQUAL, 6=GEQUAL (Reversed-Z), 7=ALWAYS
    if (depth_ctl == 0) { z_test_en = true; z_write_en = true; z_func = 3; }
    if (z_func == 7) z_test_en = false;

    auto zinit_it = std::find(m_zbuf_needs_init_rts.begin(), m_zbuf_needs_init_rts.end(), cb0_base);
    if (zinit_it != m_zbuf_needs_init_rts.end() && z_test_en) {
        m_zbuf_needs_init_rts.erase(zinit_it);
        float z_clear = (z_func == 6 || z_func == 4) ? 0.0f : 1.0f;
        if (use_d3d) {
            active_render_backend().clear_depth(z_clear);
        } else {
            std::fill(s_zbuf.begin(), s_zbuf.end(), z_clear);
        }
    }

    // Cache plat de sommets (Position clip + UV + Couleur + Normale)
    struct SimpleVert { float x, y, z, w, u, v, r, g, b, a, nx, ny, nz; };
    static std::vector<SimpleVert> s_vcache;
    static std::vector<uint32_t>   s_vstamp;
    static uint32_t s_draw_stamp = 1;
    if (++s_draw_stamp == 0) {
        std::fill(s_vstamp.begin(), s_vstamp.end(), 0);
        s_draw_stamp = 1;
    }
    // Sorties PARAM du VS (VM) par sommet, pour le pipeline GCN (pixel shader traduit)
    struct VsParams { float p[16][4]; };
    static std::vector<VsParams> s_vparams;
    static std::vector<uint32_t> s_vparam_stamp; // == s_draw_stamp si params valides pour ce draw
    if (vb_num_records > s_vcache.size() && vb_num_records <= 4194304U) {
        s_vcache.resize(vb_num_records);
        s_vstamp.resize(vb_num_records, 0);
    }
    if (s_vparams.size() < s_vcache.size()) {
        s_vparams.resize(s_vcache.size());
        s_vparam_stamp.resize(s_vcache.size(), 0);
    }

    // Validation des buffers de sommets UNE fois par draw (avant : is_valid_gpu_ptr par sommet
    // et par attribut, soit des millions d'appels par seconde sur les scenes 3D).
    auto range_ok = [&](uint64_t base, uint32_t stride, uint32_t nrec, uint32_t elem) -> bool {
        if (!base || !stride || !nrec) return false;
        const uint64_t bytes = static_cast<uint64_t>(nrec - 1) * stride + elem;
        return bytes < (1ULL << 31) && is_valid_gpu_ptr(base, static_cast<size_t>(bytes));
    };
    const bool vb_all_ok   = has_vb && range_ok(vb_addr, vb_stride, vb_num_records, 12);
    const bool uv_all_ok   = uv_addr && uv_nrec && range_ok(uv_addr, uv_stride, uv_nrec, 8);
    const bool col_all_ok  = col_addr && col_nrec && range_ok(col_addr, col_stride, col_nrec, 4);
    const bool norm_all_ok = norm_addr && norm_nrec && range_ok(norm_addr, norm_stride, norm_nrec, 12);

    auto compute_vert = [&](uint32_t v_idx, uint64_t& ok_cnt, uint64_t& fail_cnt, uint32_t inst_id = 0) -> SimpleVert {
        SimpleVert sv{0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f};
        bool vm_ok = false;
        if (use_vs_vm) {
            VsOutput vo = GcnVm::run_vertex_shader(m_state, vs_pc, v_idx, inst_id);
            if (std::isfinite(vo.pos[3]) && std::fabs(vo.pos[3]) > 1e-6f &&
                !(vo.pos[0] == 0.0f && vo.pos[1] == 0.0f && vo.pos[2] == 0.0f && vo.pos[3] == 1.0f)) {
                sv.x = vo.pos[0]; sv.y = vo.pos[1]; sv.z = vo.pos[2]; sv.w = vo.pos[3];
                if (!uv_addr && std::isfinite(vo.params[0][0]) && std::isfinite(vo.params[0][1])) {
                    sv.u = vo.params[0][0];
                    sv.v = vo.params[0][1];
                }
                vm_ok = true;
                ++ok_cnt;
                if (v_idx < s_vparams.size()) {
                    std::memcpy(s_vparams[v_idx].p, vo.params, sizeof(VsParams));
                    s_vparam_stamp[v_idx] = s_draw_stamp;
                }
            } else {
                ++fail_cnt;
            }
        }
        if (!vm_ok && has_vb) {
            uint64_t p_addr = vb_addr + static_cast<uint64_t>(v_idx) * vb_stride;
            if ((vb_all_ok && v_idx < vb_num_records) || is_valid_gpu_ptr(p_addr, 12)) {
                const float* p = reinterpret_cast<const float*>(p_addr);
                float x = p[0], y = p[1], z = p[2];
                if (std::isfinite(x) && std::isfinite(y) && std::isfinite(z)) {
                    if (has_mvp) {
                        float wx = m_obj[0]*x + m_obj[4]*y + m_obj[8]*z  + m_obj[12];
                        float wy = m_obj[1]*x + m_obj[5]*y + m_obj[9]*z  + m_obj[13];
                        float wz = m_obj[2]*x + m_obj[6]*y + m_obj[10]*z + m_obj[14];
                        float ww = m_obj[3]*x + m_obj[7]*y + m_obj[11]*z + m_obj[15];
                        sv.x = m_vp[0]*wx + m_vp[4]*wy + m_vp[8]*wz  + m_vp[12]*ww;
                        sv.y = m_vp[1]*wx + m_vp[5]*wy + m_vp[9]*wz  + m_vp[13]*ww;
                        sv.z = m_vp[2]*wx + m_vp[6]*wy + m_vp[10]*wz + m_vp[14]*ww;
                        sv.w = m_vp[3]*wx + m_vp[7]*wy + m_vp[11]*wz + m_vp[15]*ww;
                    } else {
                        sv.x = x; sv.y = y; sv.z = z; sv.w = 1.0f;
                    }
                }
            }
        }
        if (uv_addr && (uv_nrec == 0 || v_idx < uv_nrec)) {
            uint64_t ua = uv_addr + static_cast<uint64_t>(v_idx) * uv_stride;
            const bool ua_ok = (uv_all_ok && v_idx < uv_nrec);
            if ((uv_dfmt == 11 || uv_dfmt == 13 || uv_dfmt == 14) && (ua_ok || is_valid_gpu_ptr(ua, 8))) {
                const float* uv = reinterpret_cast<const float*>(ua);
                if (std::isfinite(uv[0]) && std::isfinite(uv[1])) { sv.u = uv[0]; sv.v = uv[1]; }
            } else if (uv_dfmt == 5 && (ua_ok || is_valid_gpu_ptr(ua, 4))) {
                const uint16_t* uv = reinterpret_cast<const uint16_t*>(ua);
                auto decode_u16 = [uv_nfmt](uint16_t h) -> float {
                    if (uv_nfmt == 0) return static_cast<float>(h) / 65535.0f;
                    if (uv_nfmt == 1) return static_cast<float>(static_cast<int16_t>(h)) / 32767.0f;
                    uint32_t sign = (h & 0x8000U) << 16;
                    uint32_t exp  = (h >> 10) & 0x1FU;
                    uint32_t mant = h & 0x3FFU;
                    uint32_t bits = 0;
                    if (exp == 0) {
                        if (mant == 0) bits = sign;
                        else {
                            exp = 113;
                            while ((mant & 0x400U) == 0) { mant <<= 1; --exp; }
                            mant &= 0x3FFU;
                            bits = sign | (exp << 23) | (mant << 13);
                        }
                    } else if (exp == 31) {
                        bits = sign | 0x7F800000U | (mant << 13);
                    } else {
                        bits = sign | ((exp + 112U) << 23) | (mant << 13);
                    }
                    float f;
                    std::memcpy(&f, &bits, 4);
                    return f;
                };
                float u = decode_u16(uv[0]), v = decode_u16(uv[1]);
                if (std::isfinite(u) && std::isfinite(v)) { sv.u = u; sv.v = v; }
            }
        }
        if (col_addr && col_dfmt == 10 && (col_nrec == 0 || v_idx < col_nrec)) {
            uint64_t ca = col_addr + static_cast<uint64_t>(v_idx) * col_stride;
            if ((col_all_ok && v_idx < col_nrec) || is_valid_gpu_ptr(ca, 4)) {
                const uint8_t* c = reinterpret_cast<const uint8_t*>(ca);
                sv.r = c[0] / 255.0f; sv.g = c[1] / 255.0f; sv.b = c[2] / 255.0f; sv.a = c[3] / 255.0f;
            }
        }
        if (norm_addr && (norm_nrec == 0 || v_idx < norm_nrec)) {
            uint64_t na = norm_addr + static_cast<uint64_t>(v_idx) * norm_stride;
            float lx = 0.0f, ly = 0.0f, lz = 0.0f;
            const bool na_ok = (norm_all_ok && v_idx < norm_nrec);
            if ((norm_dfmt == 13 || norm_dfmt == 14) && (na_ok || is_valid_gpu_ptr(na, 12))) {
                const float* n = reinterpret_cast<const float*>(na);
                if (std::isfinite(n[0]) && std::isfinite(n[1]) && std::isfinite(n[2])) {
                    lx = n[0]; ly = n[1]; lz = n[2];
                }
            } else if (norm_dfmt == 10 && norm_nfmt == 1 && (na_ok || is_valid_gpu_ptr(na, 4))) {
                const int8_t* n = reinterpret_cast<const int8_t*>(na);
                lx = n[0] / 127.0f; ly = n[1] / 127.0f; lz = n[2] / 127.0f;
            }
            if (has_mvp) {
                sv.nx = m_obj[0]*lx + m_obj[4]*ly + m_obj[8]*lz;
                sv.ny = m_obj[1]*lx + m_obj[5]*ly + m_obj[9]*lz;
                sv.nz = m_obj[2]*lx + m_obj[6]*ly + m_obj[10]*lz;
            } else {
                sv.nx = lx; sv.ny = ly; sv.nz = lz;
            }
        }
        if (v_idx < s_vcache.size()) {
            s_vcache[v_idx] = sv;
            s_vstamp[v_idx] = s_draw_stamp;
        }
        return sv;
    };

    uint32_t cur_inst_id = 0;
    auto transform_vert = [&](uint32_t v_idx) -> SimpleVert {
        if (v_idx < s_vcache.size() && s_vstamp[v_idx] == s_draw_stamp) {
            return s_vcache[v_idx];
        }
        return compute_vert(v_idx, s_rstats.vm_ok_verts, s_rstats.vm_fail_verts, cur_inst_id);
    };

    bool vs_vm_prepass_done = false;
    auto run_vs_vm_prepass = [&]() {
        if (vs_vm_prepass_done) return;
        vs_vm_prepass_done = true;
        if (use_vs_vm && index_count >= 64 && !s_vcache.empty()) {
        static std::vector<uint32_t> s_qstamp;
        static std::vector<uint32_t> s_uniq;
        if (s_qstamp.size() < s_vcache.size()) s_qstamp.resize(s_vcache.size(), 0);
        s_uniq.clear();
        for (uint32_t i = 0; i < index_count; ++i) {
            uint32_t vi = fetch_index(i);
            if (vi < s_vcache.size() && s_qstamp[vi] != s_draw_stamp) {
                s_qstamp[vi] = s_draw_stamp;
                s_uniq.push_back(vi);
            }
        }
        if (s_uniq.size() >= 32) {
            struct VsPool {
                uint32_t nworkers = 0;
                std::vector<std::thread> threads;
                std::mutex mtx;
                std::condition_variable cv_work, cv_done;
                std::function<void(uint32_t)> task;
                uint32_t gen = 0;
                uint32_t active = 0;
                bool stop = false;
                VsPool() {
                    uint32_t hc = std::thread::hardware_concurrency();
                    nworkers = std::min(15u, std::max(2u, hc > 1 ? (hc - 1) : 2u));
                    threads.reserve(nworkers);
                    for (uint32_t w = 0; w < nworkers; ++w) {
                        threads.emplace_back([this, w]() {
                            uint32_t my_gen = 0;
                            for (;;) {
                                std::function<void(uint32_t)> fn;
                                {
                                    std::unique_lock<std::mutex> lk(mtx);
                                    cv_work.wait(lk, [&]() { return stop || gen != my_gen; });
                                    if (stop) return;
                                    my_gen = gen;
                                    fn = task;
                                }
                                fn(w);
                                {
                                    std::lock_guard<std::mutex> lk(mtx);
                                    if (--active == 0) cv_done.notify_one();
                                }
                            }
                        });
                    }
                }
                ~VsPool() {
                    {
                        std::lock_guard<std::mutex> lk(mtx);
                        stop = true;
                    }
                    cv_work.notify_all();
                    for (auto& t : threads) if (t.joinable()) t.join();
                }
            };
            static VsPool s_pool;
            const uint32_t nw = s_pool.nworkers;
            const uint32_t total = static_cast<uint32_t>(s_uniq.size());
            std::vector<uint64_t> wok(nw, 0), wfail(nw, 0);
            {
                std::lock_guard<std::mutex> lk(s_pool.mtx);
                s_pool.task = [&](uint32_t w) {
                    const uint32_t beg = static_cast<uint32_t>((static_cast<uint64_t>(total) * w) / nw);
                    const uint32_t end = static_cast<uint32_t>((static_cast<uint64_t>(total) * (w + 1)) / nw);
                    uint64_t ok = 0, fail = 0;
                    for (uint32_t j = beg; j < end; ++j) {
                        compute_vert(s_uniq[j], ok, fail);
                    }
                    wok[w] = ok;
                    wfail[w] = fail;
                };
                s_pool.active = nw;
                ++s_pool.gen;
            }
            s_pool.cv_work.notify_all();
            {
                std::unique_lock<std::mutex> lk(s_pool.mtx);
                s_pool.cv_done.wait(lk, [&]() { return s_pool.active == 0; });
            }
            for (uint32_t w = 0; w < nw; ++w) {
                s_rstats.vm_ok_verts += wok[w];
                s_rstats.vm_fail_verts += wfail[w];
            }
        }
        }
    };

    uint32_t h = static_cast<uint32_t>(m_state.total_draws * 2654435761U);
    uint8_t base_r = 80 + ((h >> 0) & 0x9F);
    uint8_t base_g = 80 + ((h >> 8) & 0x9F);
    uint8_t base_b = 80 + ((h >> 16) & 0x9F);

    const uint32_t clip_cntl = m_state.context_regs[CTX_PA_CL_CLIP_CNTL];
    const bool dx_clip = (clip_cntl & (1u << 19)) != 0;
    float zscale = 1.0f, zoffset = 0.0f;
    std::memcpy(&zscale,  &m_state.context_regs[CTX_PA_SC_VPORT_ZSCALE_0], 4);
    std::memcpy(&zoffset, &m_state.context_regs[CTX_PA_SC_VPORT_ZOFFSET_0], 4);
    const bool gl_clip_z = !dx_clip && std::isfinite(zscale) && std::isfinite(zoffset) &&
                           std::fabs(std::fabs(zscale) - 0.5f) < 0.05f && std::fabs(zoffset - 0.5f) < 0.05f;

    // Reconstruit les 4 coins (a, b, c, v3) d'un RECTLIST à partir de 3 sommets
    auto build_rect_quad = [](const SimpleVert& v0, const SimpleVert& v1, const SimpleVert& v2,
                              SimpleVert& a, SimpleVert& b, SimpleVert& c, SimpleVert& v3) {
        float d0 = std::fabs((v1.x - v0.x)*(v2.x - v0.x) + (v1.y - v0.y)*(v2.y - v0.y));
        float d1 = std::fabs((v0.x - v1.x)*(v2.x - v1.x) + (v0.y - v1.y)*(v2.y - v1.y));
        float d2 = std::fabs((v0.x - v2.x)*(v1.x - v2.x) + (v0.y - v2.y)*(v1.y - v2.y));
        if (d0 <= d1 && d0 <= d2) {
            a = v0; b = v1; c = v2;
        } else if (d1 <= d0 && d1 <= d2) {
            a = v1; b = v0; c = v2;
        } else {
            a = v2; b = v0; c = v1;
        }
        v3 = SimpleVert{
            b.x + c.x - a.x, b.y + c.y - a.y, b.z + c.z - a.z, b.w + c.w - a.w,
            b.u + c.u - a.u, b.v + c.v - a.v,
            std::clamp(b.r + c.r - a.r, 0.0f, 1.0f),
            std::clamp(b.g + c.g - a.g, 0.0f, 1.0f),
            std::clamp(b.b + c.b - a.b, 0.0f, 1.0f),
            std::clamp(b.a + c.a - a.a, 0.0f, 1.0f),
            b.nx + c.nx - a.nx, b.ny + c.ny - a.ny, b.nz + c.nz - a.nz
        };
    };

    const uint32_t raw_tris = (prim == 1)  ? (index_count * 2U)
                            : (prim == 2)  ? ((index_count / 2U) * 2U)
                            : (prim == 3)  ? ((index_count - 1U) * 2U)
                            : (prim == 4)  ? (index_count / 3U)
                            : (prim == 17) ? ((index_count / 3U) * 2U)
                            : (prim == 19) ? ((index_count / 4U) * 2U)
                            : (prim == 20) ? (((index_count - 2U) / 2U) * 2U)
                                           : (index_count - 2U); // strip / fan / polygon
    const uint32_t num_tris = std::min<uint32_t>(raw_tris, 2000000U);

    auto get_tri_indices = [&](uint32_t t, uint32_t& i0, uint32_t& i1, uint32_t& i2) {
        if (prim == 5 || prim == 21) { // TRIFAN / POLYGON (meme decoupage en eventail)
            i0 = fetch_index(0);
            i1 = fetch_index(t + 1);
            i2 = fetch_index(t + 2);
        } else if (prim == 19) { // QUADLIST : quad q = (0,1,2) + (0,2,3)
            const uint32_t q = (t >> 1) * 4U;
            if ((t & 1U) == 0) { i0 = fetch_index(q); i1 = fetch_index(q + 1); i2 = fetch_index(q + 2); }
            else               { i0 = fetch_index(q); i1 = fetch_index(q + 2); i2 = fetch_index(q + 3); }
        } else if (prim == 20) { // QUADSTRIP : quad q = sommets 2q..2q+3 -> (0,1,3) + (0,3,2)
            const uint32_t q = (t >> 1) * 2U;
            if ((t & 1U) == 0) { i0 = fetch_index(q); i1 = fetch_index(q + 1); i2 = fetch_index(q + 3); }
            else               { i0 = fetch_index(q); i1 = fetch_index(q + 3); i2 = fetch_index(q + 2); }
        } else if (prim == 6) { // TRISTRIP
            if ((t & 1U) == 0) {
                i0 = fetch_index(t + 0);
                i1 = fetch_index(t + 1);
                i2 = fetch_index(t + 2);
            } else {
                i0 = fetch_index(t + 1);
                i1 = fetch_index(t + 0);
                i2 = fetch_index(t + 2);
            }
        } else { // TRILIST
            i0 = fetch_index(t * 3 + 0);
            i1 = fetch_index(t * 3 + 1);
            i2 = fetch_index(t * 3 + 2);
        }
    };

    const uint32_t color_write_mask = m_state.context_regs[CTX_CB_TARGET_MASK] & 0xFU;
    const bool color_write_en = (color_write_mask != 0);

    // ---------------------------------------------------------------------
    // Pipeline GCN : le PIXEL SHADER DU JEU, traduit en HLSL, est execute par le GPU.
    // Positions et parametres viennent du VS execute par la VM. Les textures et constantes
    // sont celles que le shader lit reellement (plus d'heuristique "plus grande texture").
    // Repli automatique sur l'ancien chemin si le shader n'est pas traduisible.
    // ORBIS_GCN_PS=0 pour desactiver.
    // ---------------------------------------------------------------------
    static const bool s_gcn_ps = []() { const char* e = std::getenv("ORBIS_GCN_PS"); return !(e && *e == '0'); }();
    if (s_gcn_ps && use_d3d && use_vs_vm) {
        const uint64_t ps_pc = (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_HI_PS] & 0xFFU) << 40) |
                               (static_cast<uint64_t>(m_state.sh_regs[SH_SPI_SHADER_PGM_LO_PS]) << 8);
        GcnPsConfig cfg;
        cfg.input_ena = m_state.context_regs[0x1B3];
        cfg.input_addr = m_state.context_regs[0x1B4] ? m_state.context_regs[0x1B4] : cfg.input_ena;
        cfg.col_format = m_state.context_regs[0x1C5] & 0xFu;
        uint32_t attr_src[GCN_PS_MAX_ATTRS];
        for (uint32_t n = 0; n < GCN_PS_MAX_ATTRS; ++n) {
            const uint32_t cntl = m_state.context_regs[0x191 + n];
            attr_src[n] = cntl;
            if ((cntl >> 10) & 1u) cfg.flat_mask |= (1u << n);
        }
        static thread_local std::vector<uint32_t> s_slots;
        uint32_t ud[16];
        for (int k = 0; k < 16; ++k) ud[k] = m_state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + k];
        auto pt0 = std::chrono::steady_clock::now();
        const GcnPsProgram* prog = (ps_pc != 0 && gcn_is_valid_ptr(ps_pc, 8)) ? gcn_get_ps_program(ps_pc, cfg, ud) : nullptr;
        g_gnm_prof.ps_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - pt0).count());
        if (prog && prog->ok && gcn_ps_eval_scalars(*prog, ps_pc, ud, s_slots)) {
            ++g_gnm_prof.ps_ok;
            GcnDrawParams gp;
            gp.prog = prog;
            gp.slots = s_slots.data();
            gp.num_slots = static_cast<uint32_t>(s_slots.size());
            gp.num_tex = static_cast<uint32_t>(std::min<size_t>(prog->tex.size(), GCN_PS_MAX_TEX));
            for (uint32_t t = 0; t < gp.num_tex; ++t) {
                for (int d = 0; d < 8; ++d) { const int sl = prog->tex[t].ts_slot[d]; gp.tsharp[t][d] = (sl >= 0) ? s_slots[sl] : 0u; }
                for (int d = 0; d < 4; ++d) { const int sl = prog->tex[t].ss_slot[d]; gp.ssharp[t][d] = (sl >= 0) ? s_slots[sl] : 0u; }
            }
            gp.num_ps_bufs = static_cast<uint32_t>(std::min<size_t>(prog->bufs.size(), GCN_PS_MAX_BUFS));
            for (uint32_t b = 0; b < gp.num_ps_bufs; ++b) {
                for (int d = 0; d < 4; ++d) { const int sl = prog->bufs[b].ts_slot[d]; gp.ps_bufs[b][d] = (sl >= 0) ? s_slots[sl] : 0u; }
            }
            int sc_rect[4]{};
            const int* sc_ptr = nullptr;
            {
                const uint32_t wtl = m_state.context_regs[CTX_PA_SC_WINDOW_SCISSOR_TL];
                const uint32_t wbr = m_state.context_regs[CTX_PA_SC_WINDOW_SCISSOR_BR];
                int sl = static_cast<int>(wtl & 0x7FFFU), st = static_cast<int>((wtl >> 16) & 0x7FFFU);
                int sr = static_cast<int>(wbr & 0x7FFFU), sb = static_cast<int>((wbr >> 16) & 0x7FFFU);
                if (sr > sl && sb > st) {
                    const int vpw = static_cast<int>(std::lround(std::fabs(xscale) * 2.0f));
                    const int vph = static_cast<int>(std::lround(std::fabs(yscale) * 2.0f));
                    if (is_disp && vpw > 0 && vph > 0 && (vpw != 1280 || vph != 720)) {
                        sl = (sl * 1280) / vpw; sr = (sr * 1280) / vpw; st = (st * 720) / vph; sb = (sb * 720) / vph;
                    }
                    sc_rect[0] = sl; sc_rect[1] = st; sc_rect[2] = sr; sc_rect[3] = sb;
                    sc_ptr = sc_rect;
                }
            }
            float vp_rect[4] = { xoff - std::fabs(xscale), yoff - std::fabs(yscale), std::fabs(xscale) * 2.0f, std::fabs(yscale) * 2.0f };
            gp.blend_en = blend_en;
            gp.z_test_en = z_test_en;
            gp.z_write_en = z_write_en;
            gp.z_func = z_func;
            gp.color_write_mask = prog->exports_color ? color_write_mask : 0u;
            gp.cb_target_mask = prog->exports_color ? m_state.context_regs[CTX_CB_TARGET_MASK] : 0u;
            gp.scissor_rect = sc_ptr;
            gp.blend0_reg = blend0;
            for (uint32_t m = 0; m < 8; ++m) gp.mrt_blend_regs[m] = m_state.context_regs[CTX_CB_BLEND0_CONTROL + m];
            for (uint32_t c = 0; c < 4; ++c) {
                float fv = 1.0f;
                std::memcpy(&fv, &m_state.context_regs[CTX_CB_BLEND_RED + c], 4);
                gp.blend_factor[c] = std::isfinite(fv) ? fv : 1.0f;
            }
            gp.cull_mode = m_state.context_regs[CTX_PA_SU_SC_MODE_CNTL] & 0x7U;
            gp.viewport_rect = is_disp ? nullptr : vp_rect;
            if (std::isfinite(zscale) && std::isfinite(zoffset) && zscale != 0.0f) {
                const float z0 = gl_clip_z ? (zoffset - zscale) : zoffset;
                const float z1 = zoffset + zscale;
                gp.vp_min_z = std::clamp(z0, 0.0f, 1.0f);
                gp.vp_max_z = std::clamp(z1, 0.0f, 1.0f);
            }
            gp.depth_clip_en = ((clip_cntl & ((1u << 26) | (1u << 27))) == 0u);
            {
                const uint32_t su_ctl = m_state.context_regs[CTX_PA_SU_SC_MODE_CNTL];
                if ((su_ctl & ((1u << 11) | (1u << 12))) != 0u) {
                    float fscale = 0.0f, foff = 0.0f, pclamp = 0.0f;
                    std::memcpy(&fscale, &m_state.context_regs[CTX_PA_SU_POLY_OFFSET_FRONT_SCALE], 4);
                    std::memcpy(&foff,   &m_state.context_regs[CTX_PA_SU_POLY_OFFSET_FRONT_OFFSET], 4);
                    std::memcpy(&pclamp, &m_state.context_regs[CTX_PA_SU_POLY_OFFSET_CLAMP], 4);
                    gp.slope_depth_bias = std::isfinite(fscale) ? fscale : 0.0f;
                    gp.depth_bias       = std::isfinite(foff) ? static_cast<int32_t>(std::lround(foff)) : 0;
                    gp.depth_bias_clamp = std::isfinite(pclamp) ? pclamp : 0.0f;
                }
            }
            gp.db_depth_control = depth_ctl;
            gp.db_stencil_control = m_state.context_regs[CTX_DB_STENCIL_CONTROL];
            gp.db_stencil_ref_mask = m_state.context_regs[CTX_DB_STENCILREFMASK];

            const uint32_t inst_count = std::min<uint32_t>(std::max<uint32_t>(m_state.num_instances, 1u), 4096u);
            static const bool s_gcn_vs = []() { const char* e = std::getenv("ORBIS_GCN_VS"); return !(e && *e == '0'); }();
            if (s_gcn_vs && prim > 3 && prim != 17 && num_tris > 0) {
                GcnVsConfig vcfg;
                vcfg.num_ps_attrs = std::min<uint32_t>(prog->num_attrs, GCN_VS_MAX_ATTRS);
                for (uint32_t n = 0; n < vcfg.num_ps_attrs; ++n) vcfg.ps_attr_cntl[n] = attr_src[n];
                vcfg.gl_clip_z = gl_clip_z;
                vcfg.vgpr_comp_cnt = (m_state.sh_regs[SH_SPI_SHADER_PGM_RSRC1_VS] >> 24) & 0x3U;
                uint32_t vs_ud[16];
                for (int k = 0; k < 16; ++k) vs_ud[k] = m_state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + k];
                static thread_local std::vector<uint32_t> s_vs_slots;
                const GcnVsProgram* vs_prog = gcn_get_vs_program(vs_pc, vcfg, vs_ud);
                const bool eval_ok = (vs_prog && vs_prog->ok) ? gcn_vs_eval_scalars(*vs_prog, vs_pc, vs_ud, s_vs_slots) : false;
                if (vs_prog && vs_prog->ok && eval_ok) {
                    uint32_t vs_bufs[GCN_VS_MAX_BUFS][4]{};
                    const uint32_t nbuf = static_cast<uint32_t>(std::min<size_t>(vs_prog->bufs.size(), GCN_VS_MAX_BUFS));
                    for (uint32_t b = 0; b < nbuf; ++b) {
                        for (int d = 0; d < 4; ++d) {
                            const int sl = vs_prog->bufs[b].vs_slot[d];
                            vs_bufs[b][d] = (sl >= 0 && static_cast<size_t>(sl) < s_vs_slots.size()) ? s_vs_slots[sl] : 0u;
                        }
                    }
                    gp.num_vs_tex = static_cast<uint32_t>(std::min<size_t>(vs_prog->tex.size(), GCN_VS_MAX_TEX));
                    for (uint32_t vt = 0; vt < gp.num_vs_tex; ++vt) {
                        for (int d = 0; d < 8; ++d) { const int sl = vs_prog->tex[vt].ts_slot[d]; gp.vs_tsharp[vt][d] = (sl >= 0 && static_cast<size_t>(sl) < s_vs_slots.size()) ? s_vs_slots[sl] : 0u; }
                        for (int d = 0; d < 4; ++d) { const int sl = vs_prog->tex[vt].ss_slot[d]; gp.vs_ssharp[vt][d] = (sl >= 0 && static_cast<size_t>(sl) < s_vs_slots.size()) ? s_vs_slots[sl] : 0u; }
                    }
                    static thread_local std::vector<uint32_t> s_gpu_idx;
                    const bool direct_auto = (auto_index && prim == 4 && fetch_index(0) == 0);
                    const uint32_t* idx_ptr = nullptr;
                    uint32_t idx_cnt = num_tris * 3U;
                    if (!direct_auto) {
                        if (!auto_index && prim == 4 && m_state.index_type == 1 && base_vtx == 0) {
                            idx_ptr = reinterpret_cast<const uint32_t*>(index_addr);
                        } else {
                            s_gpu_idx.clear();
                            s_gpu_idx.reserve(idx_cnt);
                            for (uint32_t t = 0; t < num_tris; ++t) {
                                uint32_t i0 = 0, i1 = 0, i2 = 0;
                                get_tri_indices(t, i0, i1, i2);
                                s_gpu_idx.push_back(i0); s_gpu_idx.push_back(i1); s_gpu_idx.push_back(i2);
                            }
                            idx_ptr = s_gpu_idx.data();
                        }
                    }
                    if (active_render_backend().draw_gcn_gpu_vs(idx_ptr, idx_cnt, inst_count,
                                                                vs_prog, s_vs_slots.data(),
                                                                static_cast<uint32_t>(s_vs_slots.size()),
                                                                vs_bufs, nbuf, gp)) {
                        if (std::find(m_drawn_rts_this_submit.begin(), m_drawn_rts_this_submit.end(), cb0_base) ==
                            m_drawn_rts_this_submit.end()) {
                            m_drawn_rts_this_submit.push_back(cb0_base);
                        }
                        ++s_rstats.draws_submitted;
                        s_rstats.verts_submitted += static_cast<uint64_t>(idx_cnt) * inst_count;
                        return;
                    }
                    if (std::getenv("ORBIS_GCN_DEBUG")) {
                        static std::unordered_set<uint64_t> s_logged_fb;
                        if (s_logged_fb.insert(vs_pc).second) {
                            LOG_INFO(GPU, "GCN_VS_FALLBACK @0x%llX: draw_gcn_gpu_vs returned false (nbuf=%u)", static_cast<unsigned long long>(vs_pc), nbuf);
                        }
                    }
                } else if (vs_prog && vs_prog->ok && !eval_ok) {
                    if (std::getenv("ORBIS_GCN_DEBUG")) {
                        static std::unordered_set<uint64_t> s_logged_ev;
                        if (s_logged_ev.insert(vs_pc).second) {
                            LOG_INFO(GPU, "GCN_VS_FALLBACK @0x%llX: gcn_vs_eval_scalars returned false", static_cast<unsigned long long>(vs_pc));
                        }
                    }
                } else if (vs_prog && !vs_prog->ok) {
                    static const bool s_vs_dbg = std::getenv("ORBIS_GCN_DEBUG") != nullptr;
                    if (s_vs_dbg) {
                        static std::unordered_set<uint64_t> s_logged_vs_fails;
                        if (s_logged_vs_fails.insert(vs_pc).second) {
                            LOG_INFO(GPU, "GCN_VS_FAIL @0x%llX: %s", static_cast<unsigned long long>(vs_pc), vs_prog->fail_reason.c_str());
                        }
                    }
                }
            }

            // Construction des sommets (position clip + attributs remappes par SPI_PS_INPUT_CNTL)
            run_vs_vm_prepass();
            static std::vector<GcnVertex> s_gv;
            static std::vector<uint32_t> s_gidx;
            static std::vector<uint32_t> s_vremap;
            static std::vector<uint32_t> s_vremap_stamp;
            static uint32_t s_remap_gen = 0;
            s_gv.clear();
            s_gidx.clear();
            bool params_ok = true;
            const uint32_t na = std::min<uint32_t>(prog->num_attrs, GCN_PS_MAX_ATTRS);
            auto make_vert = [&](uint32_t idx, GcnVertex& o) {
                const SimpleVert sv = transform_vert(idx);
                o.pos[0] = sv.x; o.pos[1] = sv.y; o.pos[2] = gl_clip_z ? (sv.z + sv.w) * 0.5f : sv.z; o.pos[3] = sv.w;
                if (idx >= s_vparam_stamp.size() || s_vparam_stamp[idx] != s_draw_stamp) { params_ok = false; return; }
                for (uint32_t n = 0; n < na; ++n) {
                    const uint32_t cntl = attr_src[n];
                    const uint32_t off = cntl & 0x3Fu;
                    if (off & 0x20u) { // valeur par defaut
                        const uint32_t dv = (cntl >> 8) & 3u;
                        const float c = (dv >= 2) ? 1.0f : 0.0f;
                        o.attr[n][0] = c; o.attr[n][1] = c; o.attr[n][2] = c; o.attr[n][3] = (dv == 1 || dv == 3) ? 1.0f : 0.0f;
                    } else {
                        std::memcpy(o.attr[n], s_vparams[idx].p[off & 15u], 16);
                    }
                }
            };
            auto emit_gcn_instance = [&]() {
                if (prim == 17) {
                    const uint32_t num_rects = std::min<uint32_t>(index_count / 3U, 1000000U);
                    for (uint32_t r = 0; r < num_rects && params_ok; ++r) {
                        const uint32_t i0 = fetch_index(r * 3U), i1 = fetch_index(r * 3U + 1U), i2 = fetch_index(r * 3U + 2U);
                        if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;
                        GcnVertex v[3];
                        make_vert(i0, v[0]); make_vert(i1, v[1]); make_vert(i2, v[2]);
                        auto dotc = [&](int ia, int ib, int ic) {
                            return std::fabs((v[ib].pos[0] - v[ia].pos[0]) * (v[ic].pos[0] - v[ia].pos[0]) +
                                             (v[ib].pos[1] - v[ia].pos[1]) * (v[ic].pos[1] - v[ia].pos[1]));
                        };
                        const float d0 = dotc(0, 1, 2), d1 = dotc(1, 0, 2), d2 = dotc(2, 0, 1);
                        int ai = 0, bi = 1, ci = 2;
                        if (d1 <= d0 && d1 <= d2) { ai = 1; bi = 0; ci = 2; }
                        else if (d2 < d0 && d2 < d1) { ai = 2; bi = 0; ci = 1; }
                        GcnVertex v3;
                        for (int k = 0; k < 4; ++k) v3.pos[k] = v[bi].pos[k] + v[ci].pos[k] - v[ai].pos[k];
                        for (uint32_t n = 0; n < na; ++n) for (int k = 0; k < 4; ++k) v3.attr[n][k] = v[bi].attr[n][k] + v[ci].attr[n][k] - v[ai].attr[n][k];
                        s_gv.push_back(v[ai]); s_gv.push_back(v[bi]); s_gv.push_back(v[ci]);
                        s_gv.push_back(v[bi]); s_gv.push_back(v3);    s_gv.push_back(v[ci]);
                    }
                } else if (inst_count == 1) {
                    if (++s_remap_gen == 0) {
                        std::fill(s_vremap_stamp.begin(), s_vremap_stamp.end(), 0);
                        s_remap_gen = 1;
                    }
                    if (vb_num_records > s_vremap.size() && vb_num_records <= 4194304U) {
                        s_vremap.resize(vb_num_records, 0);
                        s_vremap_stamp.resize(vb_num_records, 0);
                    }
                    s_gidx.reserve(static_cast<size_t>(num_tris) * 3U);
                    auto emit_idx = [&](uint32_t vi) -> uint32_t {
                        if (vi < s_vremap.size()) {
                            if (s_vremap_stamp[vi] == s_remap_gen) return s_vremap[vi];
                            const uint32_t out_i = static_cast<uint32_t>(s_gv.size());
                            s_vremap[vi] = out_i;
                            s_vremap_stamp[vi] = s_remap_gen;
                            s_gv.emplace_back();
                            make_vert(vi, s_gv.back());
                            return out_i;
                        }
                        const uint32_t out_i = static_cast<uint32_t>(s_gv.size());
                        s_gv.emplace_back();
                        make_vert(vi, s_gv.back());
                        return out_i;
                    };
                    for (uint32_t t = 0; t < num_tris && params_ok; ++t) {
                        uint32_t i0 = 0, i1 = 0, i2 = 0;
                        get_tri_indices(t, i0, i1, i2);
                        if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;
                        const uint32_t r0 = emit_idx(i0);
                        const uint32_t r1 = emit_idx(i1);
                        const uint32_t r2 = emit_idx(i2);
                        if (!params_ok) break;
                        s_gidx.push_back(r0);
                        s_gidx.push_back(r1);
                        s_gidx.push_back(r2);
                    }
                } else {
                    s_gv.reserve(s_gv.size() + static_cast<size_t>(num_tris) * 3U);
                    for (uint32_t t = 0; t < num_tris && params_ok; ++t) {
                        uint32_t i0 = 0, i1 = 0, i2 = 0;
                        get_tri_indices(t, i0, i1, i2);
                        if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;
                        GcnVertex v[3];
                        make_vert(i0, v[0]); make_vert(i1, v[1]); make_vert(i2, v[2]);
                        s_gv.push_back(v[0]); s_gv.push_back(v[1]); s_gv.push_back(v[2]);
                    }
                }
            };
            for (uint32_t inst = 0; inst < inst_count && params_ok; ++inst) {
                cur_inst_id = inst;
                if (inst > 0) {
                    if (++s_draw_stamp == 0) {
                        std::fill(s_vstamp.begin(), s_vstamp.end(), 0);
                        std::fill(s_vparam_stamp.begin(), s_vparam_stamp.end(), 0);
                        s_draw_stamp = 1;
                    }
                }
                emit_gcn_instance();
            }
            if (params_ok && !s_gv.empty()) {
                const bool draw_ok = !s_gidx.empty()
                    ? active_render_backend().draw_gcn_indexed(s_gv.data(), static_cast<uint32_t>(s_gv.size()),
                                                               s_gidx.data(), static_cast<uint32_t>(s_gidx.size()), gp)
                    : active_render_backend().draw_gcn(s_gv.data(), static_cast<uint32_t>(s_gv.size()), gp);
                if (draw_ok) {
                    if (std::find(m_drawn_rts_this_submit.begin(), m_drawn_rts_this_submit.end(), cb0_base) ==
                        m_drawn_rts_this_submit.end()) {
                        m_drawn_rts_this_submit.push_back(cb0_base);
                    }
                    if (prim == 17 && !tsharp_ptr && !z_write_en &&
                        std::find(m_zbuf_needs_init_rts.begin(), m_zbuf_needs_init_rts.end(), cb0_base) ==
                            m_zbuf_needs_init_rts.end()) {
                        m_zbuf_needs_init_rts.push_back(cb0_base);
                    }
                    ++s_rstats.draws_submitted;
                    s_rstats.verts_submitted += s_gidx.empty() ? s_gv.size() : s_gidx.size();
                    return;
                }
            }
        } else {
            ++g_gnm_prof.ps_fail;
            static const bool s_ps_dbg = std::getenv("ORBIS_GCN_DEBUG") != nullptr;
            if (s_ps_dbg && prog && !prog->ok) {
                static std::unordered_set<uint64_t> s_logged_fails;
                if (s_logged_fails.insert(ps_pc).second) {
                    LOG_INFO(GPU, "GCN_PS_FAIL @0x%llX: %s", static_cast<unsigned long long>(ps_pc), prog->fail_reason.c_str());
                }
            }
        }
    }

    if (rectlist_clear_or_drop_fallback()) return;

    // Fast-path GPU matériel Direct3D 12
    if (use_d3d) {
        run_vs_vm_prepass();
        const uint32_t inst_count = std::min<uint32_t>(std::max<uint32_t>(m_state.num_instances, 1u), 4096u);
        static std::vector<RenderVertex> s_d3d_verts;
        s_d3d_verts.clear();
        s_d3d_verts.reserve(static_cast<size_t>(num_tris) * 3U * inst_count);

        const float dr = base_r / 255.0f, dg = base_g / 255.0f, db = base_b / 255.0f;
        for (uint32_t inst = 0; inst < inst_count; ++inst) {
            cur_inst_id = inst;
            if (inst > 0) {
                if (++s_draw_stamp == 0) {
                    std::fill(s_vstamp.begin(), s_vstamp.end(), 0);
                    std::fill(s_vparam_stamp.begin(), s_vparam_stamp.end(), 0);
                    s_draw_stamp = 1;
                }
            }
            if (prim == 17) {
                const uint32_t num_rects = std::min<uint32_t>(index_count / 3U, 1000000U);
                for (uint32_t r = 0; r < num_rects; ++r) {
                    uint32_t i0 = fetch_index(r * 3U + 0U);
                    uint32_t i1 = fetch_index(r * 3U + 1U);
                    uint32_t i2 = fetch_index(r * 3U + 2U);
                    if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;
                    SimpleVert a{}, b{}, c{}, v3{};
                    build_rect_quad(transform_vert(i0), transform_vert(i1), transform_vert(i2), a, b, c, v3);
                    if (m_has_const_ps_color) {
                        for (SimpleVert* sv : {&a, &b, &c, &v3}) {
                            sv->r = m_const_ps_color[0]; sv->g = m_const_ps_color[1];
                            sv->b = m_const_ps_color[2]; sv->a = m_const_ps_color[3];
                        }
                    }
                    if (tsharp_ptr &&
                        std::fabs(b.u - a.u) < 0.1f && std::fabs(c.u - a.u) < 0.1f &&
                        std::fabs(b.v - a.v) < 0.1f && std::fabs(c.v - a.v) < 0.1f) {
                        auto synth_uv = [](SimpleVert& sv) {
                            if (std::fabs(sv.w) > 1e-6f) {
                                sv.u = (sv.x / sv.w) * 0.5f + 0.5f;
                                sv.v = 0.5f - (sv.y / sv.w) * 0.5f;
                            }
                        };
                        synth_uv(a); synth_uv(b); synth_uv(c); synth_uv(v3);
                    }
                    if (gl_clip_z) {
                        a.z = (a.z + a.w) * 0.5f; b.z = (b.z + b.w) * 0.5f;
                        c.z = (c.z + c.w) * 0.5f; v3.z = (v3.z + v3.w) * 0.5f;
                    }
                    s_d3d_verts.push_back({a.x, a.y, a.z, a.w, a.u, a.v, a.r, a.g, a.b, a.a, 0.0f, 0.0f, 0.0f});
                    s_d3d_verts.push_back({b.x, b.y, b.z, b.w, b.u, b.v, b.r, b.g, b.b, b.a, 0.0f, 0.0f, 0.0f});
                    s_d3d_verts.push_back({c.x, c.y, c.z, c.w, c.u, c.v, c.r, c.g, c.b, c.a, 0.0f, 0.0f, 0.0f});
                    s_d3d_verts.push_back({b.x, b.y, b.z, b.w, b.u, b.v, b.r, b.g, b.b, b.a, 0.0f, 0.0f, 0.0f});
                    s_d3d_verts.push_back({v3.x, v3.y, v3.z, v3.w, v3.u, v3.v, v3.r, v3.g, v3.b, v3.a, 0.0f, 0.0f, 0.0f});
                    s_d3d_verts.push_back({c.x, c.y, c.z, c.w, c.u, c.v, c.r, c.g, c.b, c.a, 0.0f, 0.0f, 0.0f});
                }
            } else if (prim == 1 || prim == 2 || prim == 3) {
                // Expand POINTLIST / LINELIST / LINESTRIP to thin screen-space quads (2 tris each)
                auto push_sv = [&](const SimpleVert& sv, float dx, float dy) {
                    float z = gl_clip_z ? (sv.z + sv.w) * 0.5f : sv.z;
                    float r = sv.r, g = sv.g, b = sv.b;
                    if (!tsharp_ptr) { r *= dr; g *= dg; b *= db; }
                    s_d3d_verts.push_back({sv.x + dx * sv.w, sv.y + dy * sv.w, z, sv.w,
                                           sv.u, sv.v, r, g, b, sv.a, sv.nx, sv.ny, sv.nz});
                };
                if (prim == 1) {
                    const uint32_t np = std::min<uint32_t>(index_count, 500000U);
                    const float hw = 1.5f / 1280.0f, hh = 1.5f / 720.0f;
                    for (uint32_t p = 0; p < np; ++p) {
                        uint32_t i0 = fetch_index(p);
                        if (i0 >= vb_num_records) continue;
                        SimpleVert v0 = transform_vert(i0);
                        push_sv(v0, -hw, -hh); push_sv(v0,  hw, -hh); push_sv(v0,  hw,  hh);
                        push_sv(v0, -hw, -hh); push_sv(v0,  hw,  hh); push_sv(v0, -hw,  hh);
                    }
                } else {
                    const uint32_t nl = (prim == 2) ? (index_count / 2U) : (index_count - 1U);
                    const uint32_t cap = std::min<uint32_t>(nl, 500000U);
                    for (uint32_t l = 0; l < cap; ++l) {
                        uint32_t i0 = fetch_index(prim == 2 ? l * 2U : l);
                        uint32_t i1 = fetch_index(prim == 2 ? l * 2U + 1U : l + 1U);
                        if (i0 >= vb_num_records || i1 >= vb_num_records) continue;
                        SimpleVert a = transform_vert(i0), b = transform_vert(i1);
                        float ax = (std::fabs(a.w) > 1e-6f) ? (a.x / a.w) : a.x;
                        float ay = (std::fabs(a.w) > 1e-6f) ? (a.y / a.w) : a.y;
                        float bx = (std::fabs(b.w) > 1e-6f) ? (b.x / b.w) : b.x;
                        float by = (std::fabs(b.w) > 1e-6f) ? (b.y / b.w) : b.y;
                        float ex = bx - ax, ey = by - ay;
                        float len = std::sqrt(ex * ex + ey * ey);
                        float nx = (len > 1e-6f) ? (-ey / len) * (1.5f / 1280.0f) : 0.0f;
                        float ny = (len > 1e-6f) ? ( ex / len) * (1.5f / 720.0f) : (1.5f / 720.0f);
                        push_sv(a, -nx, -ny); push_sv(b, -nx, -ny); push_sv(b,  nx,  ny);
                        push_sv(a, -nx, -ny); push_sv(b,  nx,  ny); push_sv(a,  nx,  ny);
                    }
                }
            } else {
                for (uint32_t t = 0; t < num_tris; ++t) {
                    uint32_t i0 = 0, i1 = 0, i2 = 0;
                    get_tri_indices(t, i0, i1, i2);
                    if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;

                    SimpleVert v0 = transform_vert(i0);
                    SimpleVert v1 = transform_vert(i1);
                    SimpleVert v2 = transform_vert(i2);
                    if (gl_clip_z) {
                        v0.z = (v0.z + v0.w) * 0.5f;
                        v1.z = (v1.z + v1.w) * 0.5f;
                        v2.z = (v2.z + v2.w) * 0.5f;
                    }
                    if (!tsharp_ptr) {
                        v0.r *= dr; v0.g *= dg; v0.b *= db;
                        v1.r *= dr; v1.g *= dg; v1.b *= db;
                        v2.r *= dr; v2.g *= dg; v2.b *= db;
                    }
                    s_d3d_verts.push_back({v0.x, v0.y, v0.z, v0.w, v0.u, v0.v, v0.r, v0.g, v0.b, v0.a, v0.nx, v0.ny, v0.nz});
                    s_d3d_verts.push_back({v1.x, v1.y, v1.z, v1.w, v1.u, v1.v, v1.r, v1.g, v1.b, v1.a, v1.nx, v1.ny, v1.nz});
                    s_d3d_verts.push_back({v2.x, v2.y, v2.z, v2.w, v2.u, v2.v, v2.r, v2.g, v2.b, v2.a, v2.nx, v2.ny, v2.nz});
                }
            }
        }
        if (log_this_frame) {
            float v0x = s_d3d_verts.empty() ? 0.0f : s_d3d_verts[0].x;
            float v0y = s_d3d_verts.empty() ? 0.0f : s_d3d_verts[0].y;
            float v0z = s_d3d_verts.empty() ? 0.0f : s_d3d_verts[0].z;
            float v0w = s_d3d_verts.empty() ? 0.0f : s_d3d_verts[0].w;
            uint64_t ta = 0;
            uint32_t df = 0, tw = 0, th = 0;
            if (tsharp_ptr) {
                ta = (static_cast<uint64_t>(tsharp_ptr[0]) << 8) | (static_cast<uint64_t>(tsharp_ptr[1] & 0x3FU) << 40);
                df = (tsharp_ptr[1] >> 20) & 0x3FU;
                tw = (tsharp_ptr[2] & 0x3FFFU) + 1U;
                th = ((tsharp_ptr[2] >> 14) & 0x3FFFU) + 1U;
            }
            std::cout << "[DRAW_LOG] idx=" << index_count << " prim=" << prim
                      << " cb0=0x" << std::hex << cb0_base << (is_disp ? "(DISP)" : "(RT)")
                      << " vs=0x" << vs_pc << " useVM=" << use_vs_vm
                      << " hasVB=" << has_vb << " hasMVP=" << has_mvp
                      << " verts=" << std::dec << s_d3d_verts.size()
                      << " v0=(" << v0x << "," << v0y << "," << v0z << "," << v0w << ")"
                      << " tex=0x" << std::hex << ta << "(df=" << std::dec << df << " " << tw << "x" << th << ")"
                      << " zTest=" << z_test_en << " zWrite=" << z_write_en << " zFunc=" << z_func
                      << " blend=" << blend_en << " cw=" << color_write_en << "\n";
        }
        if (!s_d3d_verts.empty()) {
            // Viewport reel du jeu en pixels du RT (ORBIS_NO_VIEWPORT=1 : ancien comportement, RT entier)
            static const bool s_no_viewport = std::getenv("ORBIS_NO_VIEWPORT") != nullptr;
            float vp_rect[4] = { xoff - std::fabs(xscale), yoff - std::fabs(yscale),
                                 std::fabs(xscale) * 2.0f, std::fabs(yscale) * 2.0f };
            int sc_rect[4]{};
            const int* sc_ptr = nullptr;
            uint32_t wtl = m_state.context_regs[CTX_PA_SC_WINDOW_SCISSOR_TL];
            uint32_t wbr = m_state.context_regs[CTX_PA_SC_WINDOW_SCISSOR_BR];
            int sl = static_cast<int>(wtl & 0x7FFFU);
            int st = static_cast<int>((wtl >> 16) & 0x7FFFU);
            int sr = static_cast<int>(wbr & 0x7FFFU);
            int sb = static_cast<int>((wbr >> 16) & 0x7FFFU);
            if (sr > sl && sb > st) {
                int vp_w = static_cast<int>(std::lround(std::fabs(xscale) * 2.0f));
                int vp_h = static_cast<int>(std::lround(std::fabs(yscale) * 2.0f));
                if (is_disp && vp_w > 0 && vp_h > 0 && (vp_w != 1280 || vp_h != 720)) {
                    sl = (sl * 1280) / vp_w;
                    sr = (sr * 1280) / vp_w;
                    st = (st * 720)  / vp_h;
                    sb = (sb * 720)  / vp_h;
                }
                sc_rect[0] = sl; sc_rect[1] = st; sc_rect[2] = sr; sc_rect[3] = sb;
                sc_ptr = sc_rect;
            }
            if (log_this_frame) {
                const auto& v0 = s_d3d_verts[0];
                std::cout << "[DRAW_SUB] verts=" << s_d3d_verts.size()
                          << " is_disp=" << is_disp << " has_mvp=" << has_mvp
                          << " use_vs_vm=" << use_vs_vm << " has_tex=" << (tsharp_ptr != nullptr)
                          << " v0=(" << v0.x << "," << v0.y << "," << v0.z << "," << v0.w << ")\n";
            }
            ++s_rstats.draws_submitted;
            s_rstats.verts_submitted += s_d3d_verts.size();
            if (std::find(m_drawn_rts_this_submit.begin(), m_drawn_rts_this_submit.end(), cb0_base) ==
                m_drawn_rts_this_submit.end()) {
                m_drawn_rts_this_submit.push_back(cb0_base);
            }
            auto dt0 = std::chrono::steady_clock::now();
            active_render_backend().draw_triangles(
                s_d3d_verts.data(),
                static_cast<uint32_t>(s_d3d_verts.size()),
                tsharp_ptr,
                blend_en,
                z_test_en,
                z_write_en,
                z_func,
                tsharp_uv_ptr,
                color_write_mask,
                sc_ptr,
                blend0,
                m_state.context_regs[CTX_PA_SU_SC_MODE_CNTL] & 0x7U,
                (is_disp || s_no_viewport) ? nullptr : vp_rect
            );
            g_gnm_prof.d3d_us += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - dt0).count());
        }
        return;
    }

    // Fallback rasterizer CPU (1920x1080)
    int sc_min_x = 0, sc_min_y = 0, sc_max_x = 1919, sc_max_y = 1079;
    {
        uint32_t wtl = m_state.context_regs[CTX_PA_SC_WINDOW_SCISSOR_TL];
        uint32_t wbr = m_state.context_regs[CTX_PA_SC_WINDOW_SCISSOR_BR];
        int sl = static_cast<int>(wtl & 0x7FFFU);
        int st = static_cast<int>((wtl >> 16) & 0x7FFFU);
        int sr = static_cast<int>(wbr & 0x7FFFU);
        int sb = static_cast<int>((wbr >> 16) & 0x7FFFU);
        if (sr > sl && sb > st) {
            sc_min_x = std::clamp(sl, 0, 1919);
            sc_min_y = std::clamp(st, 0, 1079);
            sc_max_x = std::clamp(sr - 1, sc_min_x, 1919);
            sc_max_y = std::clamp(sb - 1, sc_min_y, 1079);
        }
    }

    auto raster_tri = [&](SimpleVert v0, SimpleVert v1, SimpleVert v2, uint32_t i0, uint32_t i1, uint32_t i2) {
        if (gl_clip_z) {
            v0.z = (v0.z + v0.w) * 0.5f;
            v1.z = (v1.z + v1.w) * 0.5f;
            v2.z = (v2.z + v2.w) * 0.5f;
        }
        if (v0.w <= 0.01f || v1.w <= 0.01f || v2.w <= 0.01f) return;

        float iw0 = 1.0f / v0.w, iw1 = 1.0f / v1.w, iw2 = 1.0f / v2.w;
        float ndc_z0 = v0.z * iw0, ndc_z1 = v1.z * iw1, ndc_z2 = v2.z * iw2;
        if (ndc_z0 < 0.0f || ndc_z0 > 1.0f || ndc_z1 < 0.0f || ndc_z1 > 1.0f || ndc_z2 < 0.0f || ndc_z2 > 1.0f) {
            return;
        }

        float x0 = xoff + (v0.x * iw0) * xscale;
        float y0 = yoff + (v0.y * iw0) * yscale;
        float x1 = xoff + (v1.x * iw1) * xscale;
        float y1 = yoff + (v1.y * iw1) * yscale;
        float x2 = xoff + (v2.x * iw2) * xscale;
        float y2 = yoff + (v2.y * iw2) * yscale;

        int min_x = std::max(sc_min_x, static_cast<int>(std::floor(std::min({x0, x1, x2}))));
        int max_x = std::min(sc_max_x, static_cast<int>(std::ceil(std::max({x0, x1, x2}))));
        int min_y = std::max(sc_min_y, static_cast<int>(std::floor(std::min({y0, y1, y2}))));
        int max_y = std::min(sc_max_y, static_cast<int>(std::ceil(std::max({y0, y1, y2}))));
        if (min_x > max_x || min_y > max_y) return;

        float area = (x1 - x0) * (y2 - y0) - (y1 - y0) * (x2 - x0);
        if (std::fabs(area) < 0.01f) return;
        float inv_area = 1.0f / area;

        // Ombrage directionnel si pas de texture
        uint32_t flat_col = 0xFF000000U;
        if (!has_tex) {
            float shade = 0.55f;
            if (has_vb) {
                uint64_t a0 = vb_addr + static_cast<uint64_t>(i0) * vb_stride;
                uint64_t a1 = vb_addr + static_cast<uint64_t>(i1) * vb_stride;
                uint64_t a2 = vb_addr + static_cast<uint64_t>(i2) * vb_stride;
                if (is_valid_gpu_ptr(a0, 12) && is_valid_gpu_ptr(a1, 12) && is_valid_gpu_ptr(a2, 12)) {
                    const float* p0 = reinterpret_cast<const float*>(a0);
                    const float* p1 = reinterpret_cast<const float*>(a1);
                    const float* p2 = reinterpret_cast<const float*>(a2);
                    float ux = p1[0] - p0[0], uy = p1[1] - p0[1], uz = p1[2] - p0[2];
                    float vx = p2[0] - p0[0], vy = p2[1] - p0[1], vz = p2[2] - p0[2];
                    float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
                    float nlen = std::sqrt(nx * nx + ny * ny + nz * nz);
                    if (nlen > 1e-6f) {
                        shade = 0.35f + 0.65f * std::min(1.0f, std::fabs((nx * 0.3f + ny * 0.7f + nz * 0.6f) / nlen));
                    }
                }
            }
            flat_col = 0xFF000000U |
                       (static_cast<uint32_t>(base_b * shade) << 16) |
                       (static_cast<uint32_t>(base_g * shade) << 8) |
                       static_cast<uint32_t>(base_r * shade);
        }

        // Rendu 1x1 net pour les scènes légères / 2D, 2x2 pour les très grands triangles 3D
        int bw = max_x - min_x;
        int bh = max_y - min_y;
        int step_xy = (index_count <= 2000) ? 1 : ((bw > 96 || bh > 96) ? 2 : 1);

        const float dx01 = x1 - x0, dy01 = y1 - y0;
        const float dx12 = x2 - x1, dy12 = y2 - y1;
        const float dx20 = x0 - x2, dy20 = y0 - y2;
        const float dw0_dx = -dy01 * inv_area * step_xy, dw0_dy = dx01 * inv_area * step_xy;
        const float dw1_dx = -dy12 * inv_area * step_xy, dw1_dy = dx12 * inv_area * step_xy;
        const float dw2_dx = -dy20 * inv_area * step_xy, dw2_dy = dx20 * inv_area * step_xy;
        const float start_fx = static_cast<float>(min_x) + 0.5f;
        const float start_fy = static_cast<float>(min_y) + 0.5f;
        float row_w0 = (dx01 * (start_fy - y0) - dy01 * (start_fx - x0)) * inv_area;
        float row_w1 = (dx12 * (start_fy - y1) - dy12 * (start_fx - x1)) * inv_area;
        float row_w2 = (dx20 * (start_fy - y2) - dy20 * (start_fx - x2)) * inv_area;

        const bool affine_uv = (std::fabs(iw0 - iw1) < 1e-4f && std::fabs(iw0 - iw2) < 1e-4f);
        const bool uniform_vcol = (v0.r == v1.r && v0.r == v2.r && v0.g == v1.g && v0.g == v2.g &&
                                   v0.b == v1.b && v0.b == v2.b && v0.a == v1.a && v0.a == v2.a);
        const uint32_t ur0 = static_cast<uint32_t>(std::clamp(v0.r, 0.0f, 1.0f) * 255.0f);
        const uint32_t ug0 = static_cast<uint32_t>(std::clamp(v0.g, 0.0f, 1.0f) * 255.0f);
        const uint32_t ub0 = static_cast<uint32_t>(std::clamp(v0.b, 0.0f, 1.0f) * 255.0f);
        const uint32_t ua0 = static_cast<uint32_t>(std::clamp(v0.a, 0.0f, 1.0f) * 255.0f);
        const float ftex_w = static_cast<float>(tex_w);
        const float ftex_h = static_cast<float>(tex_h);

        for (int py = min_y; py <= max_y; py += step_xy) {
            float w0 = row_w0, w1 = row_w1, w2 = row_w2;
            for (int px = min_x; px <= max_x; px += step_xy) {
                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                    float z = w1 * ndc_z0 + w2 * ndc_z1 + w0 * ndc_z2;
                    size_t pidx = static_cast<size_t>(py) * 1920U + static_cast<size_t>(px);
                    bool z_pass = !z_test_en || eval_z_test(z_func, z, s_zbuf[pidx]);
                    if (z_pass) {
                        uint32_t out_col = flat_col;
                        bool skip_pix = false;
                        if (has_tex) {
                            float u, v;
                            uint32_t vr = ur0, vg = ug0, vb = ub0, va = ua0;
                            if (affine_uv) {
                                u = w1 * v0.u + w2 * v1.u + w0 * v2.u;
                                v = w1 * v0.v + w2 * v1.v + w0 * v2.v;
                                if (!uniform_vcol) {
                                    vr = static_cast<uint32_t>(std::clamp(w1 * v0.r + w2 * v1.r + w0 * v2.r, 0.0f, 1.0f) * 255.0f);
                                    vg = static_cast<uint32_t>(std::clamp(w1 * v0.g + w2 * v1.g + w0 * v2.g, 0.0f, 1.0f) * 255.0f);
                                    vb = static_cast<uint32_t>(std::clamp(w1 * v0.b + w2 * v1.b + w0 * v2.b, 0.0f, 1.0f) * 255.0f);
                                    va = static_cast<uint32_t>(std::clamp(w1 * v0.a + w2 * v1.a + w0 * v2.a, 0.0f, 1.0f) * 255.0f);
                                }
                            } else {
                                float inv_wi = w1 * iw0 + w2 * iw1 + w0 * iw2;
                                float wi = (inv_wi > 1e-6f) ? (1.0f / inv_wi) : 1.0f;
                                u = (w1 * v0.u * iw0 + w2 * v1.u * iw1 + w0 * v2.u * iw2) * wi;
                                v = (w1 * v0.v * iw0 + w2 * v1.v * iw1 + w0 * v2.v * iw2) * wi;
                                if (!uniform_vcol) {
                                    vr = static_cast<uint32_t>(std::clamp((w1 * v0.r * iw0 + w2 * v1.r * iw1 + w0 * v2.r * iw2) * wi, 0.0f, 1.0f) * 255.0f);
                                    vg = static_cast<uint32_t>(std::clamp((w1 * v0.g * iw0 + w2 * v1.g * iw1 + w0 * v2.g * iw2) * wi, 0.0f, 1.0f) * 255.0f);
                                    vb = static_cast<uint32_t>(std::clamp((w1 * v0.b * iw0 + w2 * v1.b * iw1 + w0 * v2.b * iw2) * wi, 0.0f, 1.0f) * 255.0f);
                                    va = static_cast<uint32_t>(std::clamp((w1 * v0.a * iw0 + w2 * v1.a * iw1 + w0 * v2.a * iw2) * wi, 0.0f, 1.0f) * 255.0f);
                                }
                            }
                            u = std::isfinite(u) ? (u - std::floor(u)) : 0.0f;
                            v = std::isfinite(v) ? (v - std::floor(v)) : 0.0f;
                            uint32_t tx = std::min(tex_w - 1U, static_cast<uint32_t>(std::clamp(u, 0.0f, 0.999999f) * ftex_w));
                            uint32_t ty = std::min(tex_h - 1U, static_cast<uint32_t>(std::clamp(v, 0.0f, 0.999999f) * ftex_h));
                            uint32_t tc = tex_pixels[static_cast<size_t>(ty) * tex_w + tx];

                            uint32_t r = ((tc & 0xFFU) * vr + 127U) / 255U;
                            uint32_t g = (((tc >> 8) & 0xFFU) * vg + 127U) / 255U;
                            uint32_t b = (((tc >> 16) & 0xFFU) * vb + 127U) / 255U;
                            uint32_t a = (((tc >> 24) & 0xFFU) * va + 127U) / 255U;

                            if (blend_en) {
                                if (a < 3U) {
                                    skip_pix = true;
                                } else if (a < 252U) {
                                    uint32_t dst = fb[pidx];
                                    uint32_t ia = 255U - a;
                                    r = (r * a + (dst & 0xFFU) * ia + 127U) / 255U;
                                    g = (g * a + ((dst >> 8) & 0xFFU) * ia + 127U) / 255U;
                                    b = (b * a + ((dst >> 16) & 0xFFU) * ia + 127U) / 255U;
                                }
                            }
                            out_col = (a << 24) | (b << 16) | (g << 8) | r;
                        }
                        if (!skip_pix) {
                            if (step_xy == 1) {
                                if (z_write_en) s_zbuf[pidx] = z;
                                if (color_write_en) fb[pidx] = out_col;
                            } else {
                                for (int sy = 0; sy < step_xy && (py + sy) <= max_y; ++sy) {
                                    for (int sx = 0; sx < step_xy && (px + sx) <= max_x; ++sx) {
                                        size_t dst_idx = static_cast<size_t>(py + sy) * 1920U + static_cast<size_t>(px + sx);
                                        if (z_write_en) s_zbuf[dst_idx] = z;
                                        if (color_write_en) fb[dst_idx] = out_col;
                                    }
                                }
                            }
                        }
                    }
                }
                w0 += dw0_dx; w1 += dw1_dx; w2 += dw2_dx;
            }
            row_w0 += dw0_dy; row_w1 += dw1_dy; row_w2 += dw2_dy;
        }
    };

    if (prim == 17) {
        const uint32_t num_rects = std::min<uint32_t>(index_count / 3U, 1000000U);
        for (uint32_t r = 0; r < num_rects; ++r) {
            uint32_t i0 = fetch_index(r * 3U + 0U);
            uint32_t i1 = fetch_index(r * 3U + 1U);
            uint32_t i2 = fetch_index(r * 3U + 2U);
            if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;
            SimpleVert a{}, b{}, c{}, v3{};
            build_rect_quad(transform_vert(i0), transform_vert(i1), transform_vert(i2), a, b, c, v3);
            raster_tri(a, b, c, i0, i1, i2);
            raster_tri(b, v3, c, i1, i2, i0);
        }
    } else if (prim > 3) {
        for (uint32_t t = 0; t < num_tris; ++t) {
            uint32_t i0 = 0, i1 = 0, i2 = 0;
            get_tri_indices(t, i0, i1, i2);
            if (i0 >= vb_num_records || i1 >= vb_num_records || i2 >= vb_num_records) continue;
            raster_tri(transform_vert(i0), transform_vert(i1), transform_vert(i2), i0, i1, i2);
        }
    }
}

} // namespace Kernel