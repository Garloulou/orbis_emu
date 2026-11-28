#include "common/names.h"

#include <cstdio>
#include <mutex>
#include <unordered_map>

namespace OrbisNames {

namespace {
std::mutex g_nid_mtx;
std::unordered_map<uint64_t, std::string> g_nid_map;
} // namespace

void register_nid_name(uint64_t nid, const char* name) {
    if (!name || !*name) return;
    std::lock_guard<std::mutex> lk(g_nid_mtx);
    g_nid_map.emplace(nid, name);
}

const char* nid_name(uint64_t nid) {
    std::lock_guard<std::mutex> lk(g_nid_mtx);
    auto it = g_nid_map.find(nid);
    if (it != g_nid_map.end()) return it->second.c_str();
    return nullptr;
}

const char* sce_error_name(int64_t code) {
    if (code == 0) return "SCE_OK";
    const uint32_t u = static_cast<uint32_t>(code);
    switch (u) {
        // libkernel errno (0x80020000 + errno)
        case 0x80020001: return "SCE_KERNEL_ERROR_EPERM";
        case 0x80020002: return "SCE_KERNEL_ERROR_ENOENT";
        case 0x80020003: return "SCE_KERNEL_ERROR_ESRCH";
        case 0x80020004: return "SCE_KERNEL_ERROR_EINTR";
        case 0x80020005: return "SCE_KERNEL_ERROR_EIO";
        case 0x80020009: return "SCE_KERNEL_ERROR_EBADF";
        case 0x8002000B: return "SCE_KERNEL_ERROR_EDEADLK";
        case 0x8002000C: return "SCE_KERNEL_ERROR_ENOMEM";
        case 0x8002000D: return "SCE_KERNEL_ERROR_EACCES";
        case 0x8002000E: return "SCE_KERNEL_ERROR_EFAULT";
        case 0x80020010: return "SCE_KERNEL_ERROR_EBUSY";
        case 0x80020011: return "SCE_KERNEL_ERROR_EEXIST";
        case 0x80020013: return "SCE_KERNEL_ERROR_ENODEV";
        case 0x80020014: return "SCE_KERNEL_ERROR_ENOTDIR";
        case 0x80020015: return "SCE_KERNEL_ERROR_EISDIR";
        case 0x80020016: return "SCE_KERNEL_ERROR_EINVAL";
        case 0x80020018: return "SCE_KERNEL_ERROR_EMFILE";
        case 0x8002001C: return "SCE_KERNEL_ERROR_ENOSPC";
        case 0x80020023: return "SCE_KERNEL_ERROR_EAGAIN";
        case 0x8002002D: return "SCE_KERNEL_ERROR_ENOTSUP";
        case 0x8002003C: return "SCE_KERNEL_ERROR_ETIMEDOUT";
        case 0x8002004E: return "SCE_KERNEL_ERROR_ENOSYS";
        // Sysmodule
        case 0x805A1000: return "SCE_SYSMODULE_ERROR_INVALID_VALUE";
        case 0x805A1001: return "SCE_SYSMODULE_ERROR_UNLOADED_MOD";
        case 0x805A1002: return "SCE_SYSMODULE_ERROR_UNLOADED";
        // VideoOut
        case 0x802B0001: return "SCE_VIDEO_OUT_ERROR_INVALID_VALUE";
        case 0x802B0002: return "SCE_VIDEO_OUT_ERROR_INVALID_ADDRESS";
        case 0x802B0003: return "SCE_VIDEO_OUT_ERROR_INVALID_PIXEL_FORMAT";
        case 0x802B0004: return "SCE_VIDEO_OUT_ERROR_INVALID_PITCH";
        case 0x802B0009: return "SCE_VIDEO_OUT_ERROR_FLIP_QUEUE_FULL";
        case 0x802B000A: return "SCE_VIDEO_OUT_ERROR_INVALID_HANDLE";
        // AudioOut
        case 0x80260001: return "SCE_AUDIO_OUT_ERROR_NOT_OPENED";
        case 0x80260002: return "SCE_AUDIO_OUT_ERROR_BUSY";
        case 0x80260003: return "SCE_AUDIO_OUT_ERROR_INVALID_PORT";
        case 0x80260004: return "SCE_AUDIO_OUT_ERROR_INVALID_POINTER";
        case 0x80260008: return "SCE_AUDIO_OUT_ERROR_INVALID_PARAM";
        // Pad
        case 0x80920001: return "SCE_PAD_ERROR_INVALID_ARG";
        case 0x80920002: return "SCE_PAD_ERROR_INVALID_HANDLE";
        case 0x80920007: return "SCE_PAD_ERROR_DEVICE_NOT_CONNECTED";
        // SaveData
        case 0x809F0001: return "SCE_SAVE_DATA_ERROR_PARAMETER";
        case 0x809F0008: return "SCE_SAVE_DATA_ERROR_NOT_FOUND";
        case 0x809F000A: return "SCE_SAVE_DATA_ERROR_EXISTS";
        // UserService
        case 0x80960003: return "SCE_USER_SERVICE_ERROR_NOT_INITIALIZED";
        case 0x80960006: return "SCE_USER_SERVICE_ERROR_INVALID_USER_ID";
        // Net / NP
        case 0x80410101: return "SCE_NET_ERROR_EPERM";
        case 0x80550001: return "SCE_NP_ERROR_NOT_INITIALIZED";
        default: return nullptr;
    }
}

const char* gcn_reg_name(uint32_t r) {
    switch (r) {
        // Context regs (0x28000+)
        case 0x28030: return "PA_SC_SCREEN_SCISSOR_TL";
        case 0x28034: return "PA_SC_SCREEN_SCISSOR_BR";
        case 0x28040: return "DB_Z_INFO";
        case 0x28044: return "DB_STENCIL_INFO";
        case 0x28048: return "DB_Z_READ_BASE";
        case 0x28050: return "DB_Z_WRITE_BASE";
        case 0x28204: return "PA_SC_WINDOW_SCISSOR_TL";
        case 0x28208: return "PA_SC_WINDOW_SCISSOR_BR";
        case 0x28238: return "CB_TARGET_MASK";
        case 0x2823C: return "CB_SHADER_MASK";
        case 0x28408: return "VGT_INDX_OFFSET";
        case 0x2842C: return "DB_STENCIL_CONTROL";
        case 0x28430: return "DB_STENCILREFMASK";
        case 0x28434: return "DB_STENCILREFMASK_BF";
        case 0x2843C: return "PA_SC_VPORT_XSCALE_0";
        case 0x28440: return "PA_SC_VPORT_XOFFSET_0";
        case 0x28444: return "PA_SC_VPORT_YSCALE_0";
        case 0x28448: return "PA_SC_VPORT_YOFFSET_0";
        case 0x2844C: return "PA_SC_VPORT_ZSCALE_0";
        case 0x28450: return "PA_SC_VPORT_ZOFFSET_0";
        case 0x28644: return "SPI_PS_INPUT_CNTL_0";
        case 0x286CC: return "SPI_PS_INPUT_ENA";
        case 0x286D0: return "SPI_PS_INPUT_ADDR";
        case 0x28714: return "SPI_SHADER_COL_FORMAT";
        case 0x28780: return "CB_BLEND0_CONTROL";
        case 0x28800: return "DB_DEPTH_CONTROL";
        case 0x28808: return "CB_COLOR_CONTROL";
        case 0x28814: return "PA_SU_SC_MODE_CNTL";
        case 0x28818: return "PA_CL_VTE_CNTL";
        case 0x28C60: return "CB_COLOR0_BASE";
        case 0x28C64: return "CB_COLOR0_PITCH";
        case 0x28C68: return "CB_COLOR0_SLICE";
        case 0x28C6C: return "CB_COLOR0_VIEW";
        case 0x28C70: return "CB_COLOR0_INFO";
        // SH regs (0x2C00+)
        case 0x2C08: return "SPI_SHADER_PGM_LO_PS";
        case 0x2C0C: return "SPI_SHADER_PGM_HI_PS";
        case 0x2C30: return "SPI_SHADER_USER_DATA_PS_0";
        case 0x2C88: return "SPI_SHADER_PGM_LO_VS";
        case 0x2C8C: return "SPI_SHADER_PGM_HI_VS";
        case 0x2CB0: return "SPI_SHADER_USER_DATA_VS_0";
        case 0x2E00: return "COMPUTE_PGM_LO";
        case 0x2E04: return "COMPUTE_PGM_HI";
        case 0x2E40: return "COMPUTE_USER_DATA_0";
        // UConfig regs (0x30000+)
        case 0x30908: return "VGT_PRIMITIVE_TYPE";
        default: return nullptr;
    }
}

const char* pm4_opcode_name(uint8_t op) {
    switch (op) {
        case 0x10: return "IT_NOP";
        case 0x12: return "IT_SET_BASE";
        case 0x15: return "IT_CLEAR_STATE";
        case 0x18: return "IT_INDEX_BUFFER_SIZE";
        case 0x1D: return "IT_DISPATCH_DIRECT";
        case 0x1E: return "IT_DISPATCH_INDIRECT";
        case 0x27: return "IT_DRAW_INDEX_2";
        case 0x28: return "IT_DRAW_INDEX_AUTO";
        case 0x2A: return "IT_DRAW_INDEX_INDIRECT";
        case 0x2D: return "IT_NUM_INSTANCES";
        case 0x2F: return "IT_DRAW_INDEX_MULTI_AUTO";
        case 0x37: return "IT_WRITE_DATA";
        case 0x3C: return "IT_WAIT_REG_MEM";
        case 0x3F: return "IT_INDIRECT_BUFFER";
        case 0x43: return "IT_EVENT_WRITE";
        case 0x44: return "IT_EVENT_WRITE_EOP";
        case 0x45: return "IT_EVENT_WRITE_EOS";
        case 0x49: return "IT_RELEASE_MEM";
        case 0x50: return "IT_DMA_DATA";
        case 0x58: return "IT_ACQUIRE_MEM";
        case 0x68: return "IT_SET_CONFIG_REG";
        case 0x69: return "IT_SET_CONTEXT_REG";
        case 0x76: return "IT_SET_SH_REG";
        case 0x79: return "IT_SET_UCONFIG_REG";
        default: return "IT_UNKNOWN";
    }
}

std::string decode_prot_flags(uint32_t prot) {
    if (prot == 0) return "NONE";
    std::string s;
    if (prot & 1u) s += "R";
    if (prot & 2u) s += "W";
    if (prot & 4u) s += "X";
    if (prot & 0x10u) { if (!s.empty()) s += "|"; s += "GPU_R"; }
    if (prot & 0x20u) { if (!s.empty()) s += "|"; s += "GPU_W"; }
    return s.empty() ? "UNKNOWN" : s;
}

std::string decode_open_flags(int flags) {
    std::string s;
    const int acc = flags & 3;
    if (acc == 0) s = "O_RDONLY";
    else if (acc == 1) s = "O_WRONLY";
    else if (acc == 2) s = "O_RDWR";
    if (flags & 0x0008) s += "|O_APPEND";
    if (flags & 0x0200) s += "|O_CREAT";
    if (flags & 0x0400) s += "|O_TRUNC";
    if (flags & 0x0800) s += "|O_EXCL";
    return s;
}

std::string decode_mmap_flags(int flags) {
    std::string s;
    if (flags & 0x0001) s += "MAP_SHARED|";
    if (flags & 0x0002) s += "MAP_PRIVATE|";
    if (flags & 0x0010) s += "MAP_FIXED|";
    if (flags & 0x1000) s += "MAP_ANON|";
    if (flags & 0x0008) s += "MAP_NO_COALESCE|";
    if (!s.empty()) s.pop_back();
    return s.empty() ? "0" : s;
}

} // namespace OrbisNames
