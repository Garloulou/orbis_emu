#pragma once

#include "kernel/render_backend.h"
#include <atomic>
#include <mutex>

namespace Kernel {

class OpenGLBackend final : public IRenderBackend {
public:
    static OpenGLBackend& instance();

    const char* name() const override { return "OpenGL"; }

    bool initialize(void* hwnd, int width, int height) override;
    void shutdown() override;

    bool is_initialized() const override { return m_initialized.load(std::memory_order_acquire); }
    bool has_gpu_draws() const override { return m_has_gpu_draws.load(std::memory_order_acquire); }

    void set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) override;
    void clear(float r, float g, float b, float a, float clear_z) override;
    void clear_depth(float clear_z) override;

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

    void present(uint32_t fps_x10) override;
    uint64_t frame_count() const override { return m_frame_count.load(std::memory_order_relaxed); }

    void invalidate_texture_range(uint64_t addr, size_t size) override;

private:
    OpenGLBackend() = default;
    ~OpenGLBackend() override;

    OpenGLBackend(const OpenGLBackend&) = delete;
    OpenGLBackend& operator=(const OpenGLBackend&) = delete;

    void shutdown_locked();

    std::mutex            m_mtx;
    std::atomic<bool>     m_initialized{false};
    std::atomic<bool>     m_has_gpu_draws{false};
    std::atomic<uint64_t> m_frame_count{0};
    int                   m_width = 1280;
    int                   m_height = 720;

    struct Impl;
    Impl* m_impl = nullptr;
};

} // namespace Kernel
