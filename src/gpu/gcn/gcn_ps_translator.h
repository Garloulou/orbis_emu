#pragma once
// =========================================================================
// Traducteur de pixel shaders AMD GCN -> HLSL (Shader Model 5)
//
// Principe :
//  - Les instructions VECTORIELLES (VOP1/VOP2/VOP3/VOPC, VINTRP, MIMG, EXP) sont
//    traduites en HLSL et executees par le GPU, par pixel.
//  - Les instructions SCALAIRES (SALU, SMRD : descripteurs de textures, constantes)
//    sont uniformes : elles sont evaluees sur le CPU a chaque draw. Chaque ecriture
//    scalaire recoit un "slot" ; le HLSL lit ces slots dans un constant buffer.
//  - Traduction et evaluation utilisent le MEME parcours du code, donc la meme
//    numerotation des slots.
// Les shaders utilisant des constructions non gerees (branches, manipulation de
// EXEC, lectures memoire vectorielles...) sont refuses : l'ancien chemin est utilise.
// =========================================================================

#include <cstdint>
#include <string>
#include <vector>

namespace Kernel {

struct GcnPsConfig {
    uint32_t input_addr = 0;   // SPI_PS_INPUT_ADDR (disposition des VGPR d'entree)
    uint32_t input_ena  = 0;   // SPI_PS_INPUT_ENA (entrees actives)
    uint32_t col_format = 0;   // SPI_SHADER_COL_FORMAT (format d'export MRT0, 4 bits)
    uint32_t flat_mask  = 0;   // bit n : attribut n en interpolation "flat"
};

enum class GcnTexDim : uint8_t {
    Tex2D      = 0,
    Tex2DArray = 1,
    TexCube    = 2,
    Tex3D      = 3,
    Tex1D      = 4,
};

struct GcnPsTexBinding {
    int       ts_slot[8];      // slots scalaires du T# (descripteur de texture)
    int       ss_slot[4];      // slots scalaires du S# (sampler), -1 si absent
    bool      is_load = false; // IMAGE_LOAD (coordonnees entieres)
    bool      is_array = false;// da=1 : Texture2DArray
    GcnTexDim dim = GcnTexDim::Tex2D;
};

struct GcnPsBufBinding {
    int ts_slot[4] = {-1, -1, -1, -1}; // slots scalaires du V# (4 DWORDs)
};

struct GcnPsProgram {
    bool        ok = false;
    std::string fail_reason;
    std::string hlsl;
    uint64_t    key = 0;
    uint32_t    num_slots = 0;
    uint32_t    num_attrs = 0;          // attributs interpoles lus (ATTR0..N-1)
    std::vector<GcnPsTexBinding> tex;   // textures echantillonnees (max 16)
    std::vector<GcnPsBufBinding> bufs;  // buffers V# lus par MUBUF/MTBUF (max 8)
    std::vector<uint8_t> branch_dec;
    bool        exports_color = true;    // false : aucun export MRT0 -> ecritures couleur desactivees
};

static constexpr uint32_t GCN_PS_MAX_SLOTS = 4096;
static constexpr uint32_t GCN_PS_MAX_TEX   = 16;
static constexpr uint32_t GCN_PS_MAX_BUFS  = 8;
static constexpr uint32_t GCN_PS_MAX_ATTRS = 16;

// Traduit (avec cache) le PS a l'adresse pc pour une configuration donnee.
const GcnPsProgram* gcn_get_ps_program(uint64_t pc, const GcnPsConfig& cfg, const uint32_t user_data[16]);

// Evalue les instructions scalaires du PS pour les user data courantes.
// Remplit slots (num_slots valeurs). Retourne false si l'evaluation echoue.
bool gcn_ps_eval_scalars(const GcnPsProgram& prog, uint64_t pc, const uint32_t user_data[16],
                         std::vector<uint32_t>& slots);

} // namespace Kernel
