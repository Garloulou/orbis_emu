#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace Kernel {

struct D3D11Vertex {
    float x, y, z, w;
    float u, v;
    float r, g, b, a;
    float nx = 0.0f, ny = 0.0f, nz = 0.0f;
};

class D3D11Backend {
public:
    static D3D11Backend& instance();

    bool initialize(void* hwnd, int width, int height);
    void shutdown();

    bool is_initialized() const { return m_initialized.load(std::memory_order_acquire); }
    bool has_gpu_draws() const { return m_has_gpu_draws.load(std::memory_order_acquire); }

    // Sélectionne le Render Target actif (cb_base == 0 => backbuffer principal)
    void set_render_target(uint64_t cb_base, uint32_t width, uint32_t height);

    // Efface le Render Target et le Depth Buffer (Standard-Z ou Reversed-Z)
    void clear(float r, float g, float b, float a, float clear_z);
    void clear_depth(float clear_z);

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
                        uint32_t cull_mode = 0);

    // Dessine le compteur FPS en overlay GPU puis présente l'image à l'écran
    void present(uint32_t fps_x10);
    uint64_t frame_count() const { return m_frame_count.load(std::memory_order_relaxed); }

    // Invalide les textures en cache dans une plage mémoire (ex: frames vidéo)
    void invalidate_texture_range(uint64_t addr, size_t size);

private:
    D3D11Backend() = default;
    ~D3D11Backend();

    D3D11Backend(const D3D11Backend&) = delete;
    D3D11Backend& operator=(const D3D11Backend&) = delete;

    void shutdown_locked();

    std::mutex        m_mtx;
    std::atomic<bool> m_initialized{false};
    std::atomic<bool> m_has_gpu_draws{false};
    std::atomic<uint64_t> m_frame_count{0};
    int               m_width = 1280;
    int               m_height = 720;

    struct Impl;
    Impl* m_impl = nullptr;
};

} // namespace Kernel