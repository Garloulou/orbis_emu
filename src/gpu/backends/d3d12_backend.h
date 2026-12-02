#pragma once

#include "gpu/render_backend.h"

#include <atomic>
#include <mutex>

namespace Kernel {

// Backend Direct3D 12 :
// render targets hors ecran indexes par adresse GPU (y compris HDR), cache de textures
// par T#, pipeline "simple" (RenderVertex) et pipeline GCN (VS/PS du jeu traduits
// en HLSL). Les PSO sont crees a la demande et mis en cache selon l'etat du pipeline.
class D3D12Backend final : public IRenderBackend {
public:
    static D3D12Backend& instance();

    const char* name() const override { return "D3D12"; }

    bool initialize(void* hwnd, int width, int height) override;
    void shutdown() override;

    bool is_initialized() const override { return m_initialized.load(std::memory_order_acquire); }
    bool has_gpu_draws() const override { return m_has_gpu_draws.load(std::memory_order_acquire); }

    void set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) override;
    void set_render_target_format(uint32_t cb_color_info) override { m_pending_cb_info.store(cb_color_info, std::memory_order_relaxed); }
    void set_render_targets(const uint64_t* cb_bases, const uint32_t* cb_infos, uint32_t count,
                            uint32_t width, uint32_t height) override;
    void set_depth_target(uint64_t db_z_base) override;

    void clear(float r, float g, float b, float a, float clear_z) override;
    void clear_depth(float clear_z) override;

    void draw_triangles(const RenderVertex* verts,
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

    bool draw_gcn(const GcnVertex* verts, uint32_t vert_count, const GcnDrawParams& p) override;
    bool draw_gcn_indexed(const GcnVertex* verts, uint32_t vert_count,
                          const uint32_t* indices, uint32_t index_count, const GcnDrawParams& p) override;
    bool draw_gcn_gpu_vs(const uint32_t* indices, uint32_t index_count, uint32_t inst_count,
                         const GcnVsProgram* vs_prog, const uint32_t* vs_slots, uint32_t vs_num_slots,
                         const uint32_t vs_bufs[8][4], uint32_t num_vs_bufs, const GcnDrawParams& p) override;
    bool dispatch_compute(uint32_t tg_x, uint32_t tg_y, uint32_t tg_z,
                          const GcnCsProgram* cs_prog, const uint32_t* cs_slots, uint32_t cs_num_slots,
                          const uint32_t cs_bufs[8][4], uint32_t num_cs_bufs) override;

    void present(uint32_t fps_x10) override;
    uint64_t frame_count() const override { return m_frame_count.load(std::memory_order_relaxed); }

    void invalidate_texture_range(uint64_t addr, size_t size) override;

private:
    D3D12Backend() = default;
    ~D3D12Backend() override;

    D3D12Backend(const D3D12Backend&) = delete;
    D3D12Backend& operator=(const D3D12Backend&) = delete;

    void shutdown_locked();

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
