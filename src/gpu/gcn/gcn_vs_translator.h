#pragma once
// =========================================================================
// Traducteur de vertex shaders AMD GCN -> HLSL (Shader Model 5)
//
// Meme principe que gcn_ps_translator :
//  - Les instructions vectorielles (VOP*, MUBUF/MTBUF, EXP) sont traduites
//    en HLSL vs_5_0 et executees par le GPU (SV_VertexID / SV_InstanceID).
//  - Les instructions scalaires (SALU, SMRD) uniformes sont evaluees sur CPU
//    a chaque draw et passees dans cbuffer GcnVsCB : register(b0).
//  - S_SWAPPC_B64 / S_SETPC_B64 (Fetch Shader) est suivi en ligne.
//  - Les buffers V# (vertex buffers, bone matrices) lus par MUBUF/MTBUF sont
//    bindes en ByteAddressBuffer VB0..VB7 : register(t0..t7).
// =========================================================================

#include <cstdint>
#include <string>
#include <vector>

namespace Kernel {

static constexpr uint32_t GCN_VS_MAX_SLOTS = 4096;
static constexpr uint32_t GCN_VS_MAX_BUFS  = 8;
static constexpr uint32_t GCN_VS_MAX_TEX   = 8;
static constexpr uint32_t GCN_VS_MAX_ATTRS = 16;

struct GcnVsConfig {
    uint32_t num_ps_attrs  = 0;
    uint32_t ps_attr_cntl[GCN_VS_MAX_ATTRS] = {};
    bool     gl_clip_z     = false;
    uint32_t vgpr_comp_cnt = 0; // SPI_SHADER_PGM_RSRC1_VS [25:24]
};

struct GcnVsBufBinding {
    int vs_slot[4] = {-1, -1, -1, -1}; // slots scalaires du V# (4 DWORDs)
};

struct GcnVsTexBinding {
    int     ts_slot[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
    int     ss_slot[4] = {-1, -1, -1, -1};
    bool    is_load = false;
    uint8_t dim = 0; // 0=2D, 1=2DArray, 2=Cube, 3=3D
};

struct GcnVsProgram {
    bool        ok = false;
    std::string fail_reason;
    std::string hlsl;
    uint64_t    key = 0;
    uint32_t    num_slots = 0;
    uint32_t    max_param = 0;
    std::vector<GcnVsBufBinding> bufs; // buffers V# lus par le VS (max 8)
    std::vector<GcnVsTexBinding> tex;  // textures T# lues par le VS (max 8)
    std::vector<uint8_t> branch_dec;
};

// Traduit (avec cache) le VS a l'adresse pc pour une configuration donnee.
const GcnVsProgram* gcn_get_vs_program(uint64_t pc, const GcnVsConfig& cfg, const uint32_t user_data[16]);

// Evalue les instructions scalaires du VS pour les user data courantes.
bool gcn_vs_eval_scalars(const GcnVsProgram& prog, uint64_t pc, const uint32_t user_data[16],
                         std::vector<uint32_t>& slots);

} // namespace Kernel
