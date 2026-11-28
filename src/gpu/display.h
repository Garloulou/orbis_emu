#pragma once

#include "loader/elf.h"
#include <cstdint>
#include <cstddef>
#include <atomic>
#include <chrono>
#include <mutex>
#include <thread>
#include <condition_variable>
#include <vector>

namespace Kernel {

class DisplayManager {
public:
    static DisplayManager& instance();

    bool initialize(int width = 1280, int height = 720, const char* title = "Orbis PS4 Emulator");
    void shutdown();

    void register_buffers(void* const* addresses, int count);
    void submit_flip(int buffer_index);
    void get_pad_data(ScePadData* out_data);

    bool is_running() const { return m_running.load(std::memory_order_relaxed); }
    uint64_t get_frame_count() const { return m_frame_count.load(std::memory_order_relaxed); }

private:
    DisplayManager();
    ~DisplayManager();

    DisplayManager(const DisplayManager&) = delete;
    DisplayManager& operator=(const DisplayManager&) = delete;

    // Thread UI dédié : crée la fenêtre + pompe les messages
    void ui_thread_func(int width, int height, const char* title);

    std::atomic<bool> m_initialized{false};
    std::mutex m_init_mutex; // initialize() peut etre appele depuis plusieurs threads PS4
    std::atomic<bool> m_running{true};

    int m_window_width  = 1280;
    int m_window_height = 720;

    std::atomic<uint64_t> m_frame_count{0};
    std::atomic<uint32_t> m_fps_x10{0}; // FPS * 10 pour affichage 0.1 pres (ex: 600 = 60.0)

    std::chrono::steady_clock::time_point m_last_fps_time{};
    uint64_t m_last_fps_frames = 0;
    bool m_fps_window_initialized = false;

    std::chrono::steady_clock::time_point m_next_vsync{};
    bool m_vsync_initialized = false;

    void* m_buffers[16] = {nullptr};
    int   m_buffer_count = 0;

    // Boutons pad (écrits par le thread UI, lus par le thread PS4)
    std::atomic<uint32_t> m_current_buttons{0};

    // Synchronisation buffers et double-buffer CPU
    std::mutex m_frame_mutex;

#ifdef _WIN32
    // Fenêtre créée sur le thread UI
    std::atomic<void*> m_hwnd{nullptr};

    // Double-buffer : le thread PS4 écrit ici, le thread UI lit
    std::vector<uint8_t>    m_pending_frame;   // BGRA converti, 1920x1080x4
    std::atomic<bool>       m_frame_ready{false};
    std::atomic<int>        m_pending_buffer_w{1920};
    std::atomic<int>        m_pending_buffer_h{1080};

    // Thread UI
    std::thread             m_ui_thread;
    std::condition_variable m_hwnd_ready_cv;
    std::mutex              m_hwnd_ready_mutex;
    bool                    m_hwnd_created = false;

    // Conversion RGBA->BGRA (alloué une fois)
    std::vector<uint8_t>    m_converted_frame;
#endif
};

} // namespace Kernel
