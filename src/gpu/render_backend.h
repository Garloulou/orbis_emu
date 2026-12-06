#pragma once

#include <cstddef>
#include <cstdint>

namespace Kernel {

struct RenderVertex {
    float x, y, z, w;
    float u, v;
    float r, g, b, a;
    float nx = 0.0f, ny = 0.0f, nz = 0.0f;
};

// Sommet du pipeline "GCN" : position clip + 16 attributs interpoles (sorties PARAM du VS)
struct GcnVertex {
    float pos[4];
    float attr[16][4];
};

struct GcnPsProgram;
struct GcnVsProgram;
struct GcnCsProgram;

// Parametres d'un draw execute avec le pixel shader GCN traduit en HLSL
struct GcnDrawParams {
    const GcnPsProgram* prog = nullptr;
    const uint32_t*     slots = nullptr;      // valeurs scalaires evaluees (prog->num_slots)
    uint32_t            num_slots = 0;
    uint32_t            tsharp[16][8]{};      // T# PS (max 16)
    uint32_t            ssharp[16][4]{};      // S# PS (max 16)
    uint32_t            num_tex = 0;
    uint32_t            ps_bufs[8][4]{};      // V# buffers PS (PB0..PB7)
    uint32_t            num_ps_bufs = 0;
    uint32_t            vs_tsharp[8][8]{};    // T# VS (VT0..VT7)
    uint32_t            vs_ssharp[8][4]{};    // S# VS (VS_S0..VS_S7)
    uint32_t            num_vs_tex = 0;
    bool     blend_en = false;
    bool     z_test_en = false;
    bool     z_write_en = false;
    uint32_t z_func = 7;
    uint32_t color_write_mask = 0xF;
    uint32_t cb_target_mask = 0xFFFFFFFFu;
    const int*   scissor_rect = nullptr;
    uint32_t     blend0_reg = 0;
    uint32_t     mrt_blend_regs[8]{};
    float        blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    uint32_t     cull_mode = 0;
    const float* viewport_rect = nullptr;
    float        vp_min_z = 0.0f;
    float        vp_max_z = 1.0f;
    bool         depth_clip_en = true;
    int32_t      depth_bias = 0;
    float        slope_depth_bias = 0.0f;
    float        depth_bias_clamp = 0.0f;
    uint32_t     db_depth_control = 0;
    uint32_t     db_stencil_control = 0;
    uint32_t     db_stencil_ref_mask = 0x00FFFF00u;
};

class IRenderBackend {
public:
    virtual ~IRenderBackend() = default;

    virtual const char* name() const = 0;

    virtual bool initialize(void* hwnd, int width, int height) = 0;
    virtual void shutdown() = 0;

    virtual bool is_initialized() const = 0;
    virtual bool has_gpu_draws() const = 0;

    virtual void set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) = 0;
    // Format de la prochaine cible hors ecran (registre CB_COLOR0_INFO brut). Optionnel.
    virtual void set_render_target_format(uint32_t cb_color_info) { (void)cb_color_info; }
    // Cibles MRT (jusqu'a 8 RTV simultanes). Par defaut, ne lie que cb_bases[0].
    virtual void set_render_targets(const uint64_t* cb_bases, const uint32_t* cb_infos, uint32_t count,
                                    uint32_t width, uint32_t height) {
        if (count > 0 && cb_bases && cb_infos) {
            set_render_target_format(cb_infos[0]);
            set_render_target(cb_bases[0], width, height);
        } else {
            set_render_target(0, 0, 0);
        }
    }
    // Associe l'adresse GPU du depth buffer actif (DB_Z_READ/WRITE_BASE) au RT actif.
    virtual void set_depth_target(uint64_t db_z_base) { (void)db_z_base; }
    virtual void clear(float r, float g, float b, float a, float clear_z) = 0;
    virtual void clear_depth(float clear_z) = 0;

    virtual void draw_triangles(const RenderVertex* verts,
                                uint32_t vert_count,
                                const uint32_t* tsharp,
                                bool blend_en,
                                bool z_test_en,
                                bool z_write_en,
                                uint32_t z_func,
                                const uint32_t* tsharp_uv = nullptr,
                                uint32_t color_write_mask = 0xFU,
                                const int* scissor_rect = nullptr,
                                uint32_t blend0_reg = 0,
                                uint32_t cull_mode = 0,
                                const float* viewport_rect = nullptr) = 0;

    // Draw avec le PS GCN traduit. false = non supporte par ce backend / echec (le
    // code appelant retombe alors sur draw_triangles).
    virtual bool draw_gcn(const GcnVertex* verts, uint32_t vert_count, const GcnDrawParams& p) {
        (void)verts; (void)vert_count; (void)p;
        return false;
    }
    virtual bool draw_gcn_indexed(const GcnVertex* verts, uint32_t vert_count,
                                  const uint32_t* indices, uint32_t index_count, const GcnDrawParams& p) {
        (void)verts; (void)vert_count; (void)indices; (void)index_count; (void)p;
        return false;
    }

    // Draw 100% GPU : VS + PS GCN traduits en HLSL (aucun vertex shader CPU).
    virtual bool draw_gcn_gpu_vs(const uint32_t* indices, uint32_t index_count, uint32_t inst_count,
                                 const GcnVsProgram* vs_prog, const uint32_t* vs_slots, uint32_t vs_num_slots,
                                 const uint32_t vs_bufs[8][4], uint32_t num_vs_bufs, const GcnDrawParams& p) {
        (void)indices; (void)index_count; (void)inst_count;
        (void)vs_prog; (void)vs_slots; (void)vs_num_slots; (void)vs_bufs; (void)num_vs_bufs; (void)p;
        return false;
    }

    // Dispatch Compute Shader 100% GPU (cs_5_0). false = repli VM CPU.
    virtual bool dispatch_compute(uint32_t tg_x, uint32_t tg_y, uint32_t tg_z,
                                  const GcnCsProgram* cs_prog, const uint32_t* cs_slots, uint32_t cs_num_slots,
                                  const uint32_t cs_bufs[8][4], uint32_t num_cs_bufs) {
        (void)tg_x; (void)tg_y; (void)tg_z;
        (void)cs_prog; (void)cs_slots; (void)cs_num_slots; (void)cs_bufs; (void)num_cs_bufs;
        return false;
    }

    virtual void present(uint32_t fps_x10) = 0;
    virtual uint64_t frame_count() const = 0;

    virtual void invalidate_texture_range(uint64_t addr, size_t size) = 0;
};

// Retourne le backend actif (Direct3D 12).
IRenderBackend& active_render_backend();

} // namespace Kernel
