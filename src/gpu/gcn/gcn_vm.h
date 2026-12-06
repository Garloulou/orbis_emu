#pragma once

#include <cstdint>
#include <cstddef>
#include <array>
#include <functional>
#include <vector>

namespace Kernel {

struct GpuState;

// Attributs exportés par le Vertex Shader (jusqu'à 16 paramètres vec4)
struct VsOutput {
    float pos[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    float params[32][4]{};   // PS4 supporte PARAM0..31
};

// Résultat d'un Pixel Shader (MRT0 RGBA + discard)
struct PsOutput {
    float color[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    bool  discarded = false;
    bool  exported  = false; // true si le shader a reellement exporte MRT0
};

// Contexte d'exécution d'un shader AMD GCN (1 thread / invocation)
class GcnVm {
public:
    // Exécute un Vertex Shader (incluant les appels S_SWAPPC_B64 vers Fetch Shader)
    static VsOutput run_vertex_shader(const GpuState& state,
                                      uint64_t vs_pc,
                                      uint32_t vertex_id,
                                      uint32_t instance_id);

    static void trace_compute_shader(const GpuState& state, uint64_t cs_pc);
    static void run_compute_shader(const GpuState& state,
                                   uint64_t cs_pc,
                                   uint32_t tg_x,
                                   uint32_t tg_y,
                                   uint32_t tg_z);

    // Exécute un Pixel Shader avec paramètres interpolés (barycentriques perspectifs)
    static PsOutput run_pixel_shader(const GpuState& state,
                                     uint64_t ps_pc,
                                     const float params[16][4],
                                     uint32_t num_params,
                                     float frag_x,
                                     float frag_y);

    // Sample une texture T# (8 dwords) aux coordonnées (u, v) normalisées
    static void sample_texture_2d(const uint32_t tsharp[8], float u, float v, float out_rgba[4]);

    // Retourne un pointeur direct vers les pixels RGBA8888 pré-décodés (appelé 1 fois par draw)
    static const uint32_t* get_decoded_texture(const uint32_t tsharp[8], uint32_t& out_w, uint32_t& out_h);

    // Détile les blocs BCn (BC1..BC7) en mémoire linéaire pour upload direct D3D11/D3D12
    static bool untile_bc_texture(const uint32_t tsharp[8],
                                  std::vector<uint8_t>& out_data,
                                  uint32_t& out_w,
                                  uint32_t& out_h,
                                  uint32_t& out_dfmt,
                                  uint32_t& out_nfmt,
                                  uint32_t& out_row_pitch);

    // Detile une sous-ressource (mip, slice) depuis un T# (BC1..BC7 dont BC6H, et formats bruts 8..128 bpp)
    static bool untile_subresource(const uint32_t tsharp[8],
                                   uint32_t mip,
                                   uint32_t slice,
                                   std::vector<uint8_t>& out_data,
                                   uint32_t& out_w,
                                   uint32_t& out_h,
                                   uint32_t& out_row_pitch,
                                   uint32_t& out_dfmt,
                                   uint32_t& out_nfmt);

    // Invalide les textures en cache dans une plage mémoire (ex: frames vidéo)
    static void invalidate_texture_range(uint64_t addr, size_t size);

    // Plage memoire [lo, hi) ecrite par les stores des compute shaders VM depuis le dernier appel
    // (remise a zero). Retourne false si rien n'a ete ecrit.
    static bool take_cs_write_range(uint64_t& lo, uint64_t& hi);
};

// Helper de validation mémoire partagé
bool gcn_is_valid_ptr(uint64_t addr, size_t size = 4);

// Repartit [0, total) en tranches executees en parallele par le pool de threads GPU.
// fn(begin, end) doit etre thread-safe. Ne pas appeler depuis une tache du pool.
void gpu_parallel_for(uint32_t total, const std::function<void(uint32_t, uint32_t)>& fn);

} // namespace Kernel
