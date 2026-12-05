#pragma once
// =========================================================================
// Traducteur de Compute Shaders AMD GCN -> HLSL (cs_5_0)
//
// Prend en charge :
//  - SALU + SMRD uniformes (evalues CPU a chaque dispatch -> cbuffer b0)
//  - Identifiants de groupe (SV_GroupID -> SGPR user_sgpr+0..2 en vecteur)
//  - VALU (VOP1 / VOP2 / VOP3 / VOPC) et masques EXEC
//  - MUBUF / MTBUF en lecture (ByteAddressBuffer) et ecriture (RWByteAddressBuffer)
//  - LDS (DS_READ / DS_WRITE -> groupshared uint LDS[16384]) & S_BARRIER
// =========================================================================

#include <cstdint>
#include <string>
#include <vector>

namespace Kernel {

static constexpr uint32_t GCN_CS_MAX_SLOTS = 4096;
static constexpr uint32_t GCN_CS_MAX_BUFS  = 8;

struct GcnCsConfig {
    uint32_t ntx       = 64;
    uint32_t nty       = 1;
    uint32_t ntz       = 1;
    uint32_t user_sgpr = 16;
    uint32_t rsrc2     = 0;
};

struct GcnCsBufBinding {
    int  cs_slot[4] = {-1, -1, -1, -1};
    bool is_write   = false;
};

struct GcnCsProgram {
    bool        ok = false;
    std::string fail_reason;
    std::string hlsl;
    uint64_t    key = 0;
    uint32_t    num_slots = 0;
    uint32_t    ntx = 64, nty = 1, ntz = 1;
    std::vector<GcnCsBufBinding> bufs;
    std::vector<uint8_t>         branch_dec;
};

// Traduit (avec cache) le Compute Shader a l'adresse pc.
const GcnCsProgram* gcn_get_cs_program(uint64_t pc, const GcnCsConfig& cfg, const uint32_t user_data[16]);

// Evalue les instructions scalaires uniformes du CS pour le dispatch courant.
bool gcn_cs_eval_scalars(const GcnCsProgram& prog, uint64_t pc, const GcnCsConfig& cfg,
                         const uint32_t user_data[16], std::vector<uint32_t>& slots);

} // namespace Kernel
