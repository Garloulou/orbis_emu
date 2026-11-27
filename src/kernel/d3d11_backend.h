#pragma once

#include "kernel/render_backend.h"

struct ID3D11ShaderResourceView; // interface D3D11 (d3d11.h), declaree hors du namespace
#include <atomic>
#include <mutex>

namespace Kernel {

class D3D11Backend final : public IRenderBackend {
public:
    static D3D11Backend& instance();

    const char* name() const override { return "D3D11"; }

    bool initialize(void* hwnd, int width, int height) override;
    void shutdown() override;

    bool is_initialized() const override { return m_initialized.load(std::memory_order_acquire); }
    bool has_gpu_draws() const override { return m_has_gpu_draws.load(std::memory_order_acquire); }

    // Sélectionne le Render Target actif (cb_base == 0 => backbuffer principal)
    void set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) override;
    void set_render_target_format(uint32_t cb_color_info) override { m_pending_cb_info.store(cb_color_info, std::memory_order_relaxed); }

    // Efface le Render Target et le Depth Buffer (Standard-Z ou Reversed-Z)
    void clear(float r, float g, float b, float a, float clear_z) override;
    void clear_depth(float clear_z) override;

    // Dessine une liste de triangles sur le GPU D3D11
    void draw_triangles(const D3D11Vertex* verts,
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
                        const float* viewport_rect = nullptr) override;

    // Draw avec le pixel shader GCN traduit en HLSL (voir gcn_ps_translator.h)
    bool draw_gcn(const GcnVertex* verts, uint32_t vert_count, const GcnDrawParams& p) override;

    // Dessine le compteur FPS en overlay GPU puis présente l'image à l'écran
    void present(uint32_t fps_x10) override;
    uint64_t frame_count() const override { return m_frame_count.load(std::memory_order_relaxed); }

    // Invalide les textures en cache dans une plage mémoire (ex: frames vidéo)
    void invalidate_texture_range(uint64_t addr, size_t size) override;

private:
    D3D11Backend() = default;
    ~D3D11Backend() override;

    D3D11Backend(const D3D11Backend&) = delete;
    D3D11Backend& operator=(const D3D11Backend&) = delete;

    void shutdown_locked();
    // Resout le T# en SRV D3D11 (RT hors ecran, cache, BCn, YUV...). Appele avec m_mtx tenu.
    ::ID3D11ShaderResourceView* resolve_tsharp_srv(const uint32_t* ts, const uint32_t* tsharp_uv,
                                                        bool* out_is_rt, bool* out_is_bc4, bool gcn_raw = false);

    std::mutex        m_mtx;
    std::atomic<bool> m_initialized{false};
    std::atomic<bool> m_has_gpu_draws{false};
    std::atomic<uint64_t> m_frame_count{0};
    std::atomic<uint32_t> m_pending_cb_info{0};
    int               m_width = 1280;
    int               m_height = 720;

    struct Impl;
    Impl* m_impl = nullptr;
};

} // namespace Kernel
