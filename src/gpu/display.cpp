#include "gpu/display.h"
#include "gpu/render_backend.h"
#include "gpu/backends/opengl_backend.h"
#include <iostream>
#include <chrono>
#include <thread>
#include <cstring>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <string>
#include <cmath>
#include <mutex>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

// ─────────────────────────────────────────────────────────────
//  Overlay bitmap 5x7 pour le compteur FPS (BGRA 1920x1080)
// ─────────────────────────────────────────────────────────────
static void draw_fps_overlay_bgra(uint32_t* buf, int width, int height, uint32_t fps_x10) {
    if (!buf || width < 200 || height < 60) return;

    char text[32];
    uint32_t whole = fps_x10 / 10;
    uint32_t frac  = fps_x10 % 10;
    if (whole >= 10) {
        std::snprintf(text, sizeof(text), "FPS: %u", whole);
    } else {
        std::snprintf(text, sizeof(text), "FPS: %u.%u", whole, frac);
    }

    auto get_glyph = [](char c, uint8_t rows[7]) {
        static const uint8_t G_EMPTY[7] = {0,0,0,0,0,0,0};
        static const uint8_t G_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
        static const uint8_t G_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
        static const uint8_t G_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
        static const uint8_t G_COLON[7] = {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
        static const uint8_t G_DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x06,0x06};
        static const uint8_t G_DIGITS[10][7] = {
            {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, // 0
            {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}, // 1
            {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, // 2
            {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E}, // 3
            {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, // 4
            {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}, // 5
            {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, // 6
            {0x1F,0x01,0x02,0x04,0x08,0x08,0x08}, // 7
            {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, // 8
            {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C}, // 9
        };
        const uint8_t* src = G_EMPTY;
        if (c == 'F') src = G_F;
        else if (c == 'P') src = G_P;
        else if (c == 'S') src = G_S;
        else if (c == ':') src = G_COLON;
        else if (c == '.') src = G_DOT;
        else if (c >= '0' && c <= '9') src = G_DIGITS[c - '0'];
        std::memcpy(rows, src, 7);
    };

    const int scale = 3;
    const int pad_x = 12, pad_y = 8;
    const int start_x = 16, start_y = 16;
    const int len = static_cast<int>(std::strlen(text));
    const int box_w = len * (6 * scale) + pad_x * 2 - scale;
    const int box_h = 7 * scale + pad_y * 2;

    // Fond sombre semi-opaque (BGRA)
    for (int y = start_y; y < start_y + box_h && y < height; ++y) {
        for (int x = start_x; x < start_x + box_w && x < width; ++x) {
            uint32_t bg = buf[y * width + x];
            uint32_t b = ((bg >> 0) & 0xFF) >> 2;
            uint32_t g = ((bg >> 8) & 0xFF) >> 2;
            uint32_t r = ((bg >> 16) & 0xFF) >> 2;
            buf[y * width + x] = 0xFF000000U | (r << 16) | (g << 8) | b;
        }
    }

    // Texte vert vif (#20FF60 en BGRA = 0xFF20FF60)
    const uint32_t fg_col = 0xFF20FF60U;
    for (int i = 0; i < len; ++i) {
        uint8_t glyph[7];
        get_glyph(text[i], glyph);
        int gx0 = start_x + pad_x + i * (6 * scale);
        int gy0 = start_y + pad_y;
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (glyph[row] & (1 << (4 - col))) {
                    for (int sy = 0; sy < scale; ++sy) {
                        for (int sx = 0; sx < scale; ++sx) {
                            int px = gx0 + col * scale + sx;
                            int py = gy0 + row * scale + sy;
                            if (px < width && py < height) {
                                buf[py * width + px] = fg_col;
                            }
                        }
                    }
                }
            }
        }
    }
}

// WndProc : vit sur le thread UI
static LRESULT CALLBACK emulator_wndproc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
    switch (msg) {
        case WM_CLOSE:
            std::cout << "\n[Display] Fermeture demandee par l'utilisateur.\n" << std::flush;
            DestroyWindow(hwnd);
            ExitProcess(0);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        default:
            return DefWindowProcA(hwnd, msg, wparam, lparam);
    }
}

// ─────────────────────────────────────────────────────────────
//  Lecture manette physique (XInput + fallback WinMM DualShock 4)
// ─────────────────────────────────────────────────────────────
enum Ps4PadButton : uint32_t {
    PS4_BTN_L3        = 0x00000002,
    PS4_BTN_R3        = 0x00000004,
    PS4_BTN_OPTIONS   = 0x00000008,
    PS4_BTN_UP        = 0x00000010,
    PS4_BTN_RIGHT     = 0x00000020,
    PS4_BTN_DOWN      = 0x00000040,
    PS4_BTN_LEFT      = 0x00000080,
    PS4_BTN_L2        = 0x00000100,
    PS4_BTN_R2        = 0x00000200,
    PS4_BTN_L1        = 0x00000400,
    PS4_BTN_R1        = 0x00000800,
    PS4_BTN_TRIANGLE  = 0x00001000,
    PS4_BTN_CIRCLE    = 0x00002000,
    PS4_BTN_CROSS     = 0x00004000,
    PS4_BTN_SQUARE    = 0x00008000,
    PS4_BTN_TOUCH_PAD = 0x00100000,
};

struct RawXInputGamepad {
    uint16_t wButtons;
    uint8_t  bLeftTrigger;
    uint8_t  bRightTrigger;
    int16_t  sThumbLX;
    int16_t  sThumbLY;
    int16_t  sThumbRX;
    int16_t  sThumbRY;
};

struct RawXInputState {
    uint32_t         dwPacketNumber;
    RawXInputGamepad Gamepad;
};

struct RawJoyInfoEx {
    uint32_t dwSize;
    uint32_t dwFlags;
    uint32_t dwXpos;
    uint32_t dwYpos;
    uint32_t dwZpos;
    uint32_t dwRpos;
    uint32_t dwUpos;
    uint32_t dwVpos;
    uint32_t dwButtons;
    uint32_t dwButtonNumber;
    uint32_t dwPOV;
    uint32_t dwReserved1;
    uint32_t dwReserved2;
};

// Zone morte radiale + anti-rebond au relachement (dx, dy centres sur 0, +dy = bas)
static void apply_radial_deadzone(
    int dx, int dy, int max_range, int deadzone,
    uint8_t& out_x, uint8_t& out_y)
{
    double dist_sq = static_cast<double>(dx) * dx + static_cast<double>(dy) * dy;
    double dz = static_cast<double>(deadzone);

    if (dist_sq <= dz * dz) {
        out_x = 128;
        out_y = 128;
        return;
    }

    double dist = std::sqrt(dist_sq);
    double range = static_cast<double>(max_range) - dz;
    double norm = (dist - dz) / range;
    if (norm > 1.0) norm = 1.0;

    double nx = (dx / dist) * norm;
    double ny = (dy / dist) * norm;

    // Verrouillage cardinal pour eviter les diagonales involontaires
    if (nx > -0.18 && nx < 0.18) nx = 0.0;
    if (ny > -0.18 && ny < 0.18) ny = 0.0;

    long sx = 128 + std::lround(nx * 127.0);
    long sy = 128 + std::lround(ny * 127.0);
    if (sx < 0) sx = 0; else if (sx > 255) sx = 255;
    if (sy < 0) sy = 0; else if (sy > 255) sy = 255;

    out_x = static_cast<uint8_t>(sx);
    out_y = static_cast<uint8_t>(sy);
}

static bool poll_physical_gamepad(
    uint32_t& out_buttons,
    uint8_t& out_lx, uint8_t& out_ly,
    uint8_t& out_rx, uint8_t& out_ry,
    uint8_t& out_l2, uint8_t& out_r2)
{
    static int s_logged_backend = 0; // 0 = aucun, 1 = XInput, 2 = WinMM
    static int s_active_xinput_port = -1;
    static int s_active_winmm_port = -1;
    static auto s_last_scan = std::chrono::steady_clock::time_point{};

    bool do_full_scan = false;
    if (s_active_xinput_port < 0 && s_active_winmm_port < 0) {
        auto now = std::chrono::steady_clock::now();
        if (s_last_scan.time_since_epoch().count() == 0 ||
            std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last_scan).count() >= 2000) {
            do_full_scan = true;
            s_last_scan = now;
        } else {
            return false;
        }
    }

    using PFN_XInputGetState = uint32_t (WINAPI*)(uint32_t, RawXInputState*);
    static PFN_XInputGetState pXInputGetState = []() -> PFN_XInputGetState {
        const char* dlls[] = { "xinput1_4.dll", "xinput9_1_0.dll", "xinput1_3.dll" };
        for (const char* name : dlls) {
            if (HMODULE mod = LoadLibraryA(name)) {
                auto fn = reinterpret_cast<PFN_XInputGetState>(
                    reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetState")));
                if (fn) return fn;
            }
        }
        return nullptr;
    }();

    // 1. Priorite XInput (Xbox / DS4Windows / Steam)
    if (pXInputGetState && (do_full_scan || s_active_xinput_port >= 0)) {
        uint32_t start_idx = (s_active_xinput_port >= 0) ? static_cast<uint32_t>(s_active_xinput_port) : 0u;
        uint32_t end_idx   = (s_active_xinput_port >= 0) ? (start_idx + 1u) : 4u;
        for (uint32_t pad_idx = start_idx; pad_idx < end_idx; ++pad_idx) {
            RawXInputState state{};
            if (pXInputGetState(pad_idx, &state) == 0) {
                s_active_xinput_port = static_cast<int>(pad_idx);
                s_active_winmm_port = -1;
                if (s_logged_backend != 1) {
                    std::cout << "[Pad] Manette XInput active (port " << pad_idx << ").\n";
                    s_logged_backend = 1;
                }

                const auto& gp = state.Gamepad;
                uint32_t btns = 0;

                if (gp.wButtons & 0x0001) btns |= PS4_BTN_UP;
                if (gp.wButtons & 0x0002) btns |= PS4_BTN_DOWN;
                if (gp.wButtons & 0x0004) btns |= PS4_BTN_LEFT;
                if (gp.wButtons & 0x0008) btns |= PS4_BTN_RIGHT;
                if (gp.wButtons & 0x0010) btns |= PS4_BTN_OPTIONS;
                if (gp.wButtons & 0x0020) btns |= PS4_BTN_TOUCH_PAD;
                if (gp.wButtons & 0x0040) btns |= PS4_BTN_L3;
                if (gp.wButtons & 0x0080) btns |= PS4_BTN_R3;
                if (gp.wButtons & 0x0100) btns |= PS4_BTN_L1;
                if (gp.wButtons & 0x0200) btns |= PS4_BTN_R1;
                if (gp.wButtons & 0x1000) btns |= PS4_BTN_CROSS;
                if (gp.wButtons & 0x2000) btns |= PS4_BTN_CIRCLE;
                if (gp.wButtons & 0x4000) btns |= PS4_BTN_SQUARE;
                if (gp.wButtons & 0x8000) btns |= PS4_BTN_TRIANGLE;

                if (gp.bLeftTrigger > 30)  btns |= PS4_BTN_L2;
                if (gp.bRightTrigger > 30) btns |= PS4_BTN_R2;

                out_buttons |= btns;
                apply_radial_deadzone(gp.sThumbLX, -static_cast<int>(gp.sThumbLY), 32767, 10500, out_lx, out_ly);
                apply_radial_deadzone(gp.sThumbRX, -static_cast<int>(gp.sThumbRY), 32767, 10500, out_rx, out_ry);
                out_l2 = gp.bLeftTrigger;
                out_r2 = gp.bRightTrigger;
                return true;
            }
        }
        s_active_xinput_port = -1;
    }

    // 2. Fallback WinMM (DualShock 4 / DualSense native USB ou Bluetooth)
    using PFN_joyGetPosEx = uint32_t (WINAPI*)(uint32_t, RawJoyInfoEx*);
    static PFN_joyGetPosEx pJoyGetPosEx = []() -> PFN_joyGetPosEx {
        if (HMODULE mod = LoadLibraryA("winmm.dll")) {
            return reinterpret_cast<PFN_joyGetPosEx>(
                reinterpret_cast<void*>(GetProcAddress(mod, "joyGetPosEx")));
        }
        return nullptr;
    }();

    if (pJoyGetPosEx && (do_full_scan || s_active_winmm_port >= 0)) {
        uint32_t start_joy = (s_active_winmm_port >= 0) ? static_cast<uint32_t>(s_active_winmm_port) : 0u;
        uint32_t end_joy   = (s_active_winmm_port >= 0) ? (start_joy + 1u) : 16u;

        for (uint32_t joy_id = start_joy; joy_id < end_joy; ++joy_id) {
            RawJoyInfoEx joy{};
            joy.dwSize = sizeof(RawJoyInfoEx);
            joy.dwFlags = 0x000000FF;
            // Pre-initialiser au centre exact pour eviter qu'un axe absent ne lise 0
            joy.dwXpos = 32768;
            joy.dwYpos = 32768;
            joy.dwZpos = 32768;
            joy.dwRpos = 32768;
            joy.dwUpos = 0;
            joy.dwVpos = 0;

            if (pJoyGetPosEx(joy_id, &joy) == 0) {
                s_active_winmm_port = static_cast<int>(joy_id);
                if (s_logged_backend != 2) {
                    std::cout << "[Pad] Manette WinMM/HID active (port " << joy_id << ").\n";
                    s_logged_backend = 2;
                }

                uint32_t btns = 0;
                if (joy.dwButtons & (1u << 0))  btns |= PS4_BTN_SQUARE;
                if (joy.dwButtons & (1u << 1))  btns |= PS4_BTN_CROSS;
                if (joy.dwButtons & (1u << 2))  btns |= PS4_BTN_CIRCLE;
                if (joy.dwButtons & (1u << 3))  btns |= PS4_BTN_TRIANGLE;
                if (joy.dwButtons & (1u << 4))  btns |= PS4_BTN_L1;
                if (joy.dwButtons & (1u << 5))  btns |= PS4_BTN_R1;
                if (joy.dwButtons & (1u << 6))  btns |= PS4_BTN_L2;
                if (joy.dwButtons & (1u << 7))  btns |= PS4_BTN_R2;
                if (joy.dwButtons & (1u << 9))  btns |= PS4_BTN_OPTIONS;
                if (joy.dwButtons & (1u << 10)) btns |= PS4_BTN_L3;
                if (joy.dwButtons & (1u << 11)) btns |= PS4_BTN_R3;
                if (joy.dwButtons & (1u << 13)) btns |= PS4_BTN_TOUCH_PAD;

                // En WinMM, les angles POV valides vont de 0 a 35900 (neutre = 0xFFFF ou 0xFFFFFFFF)
                if (joy.dwPOV < 36000) {
                    if (joy.dwPOV >= 31500 || joy.dwPOV <= 4500)   btns |= PS4_BTN_UP;
                    if (joy.dwPOV >= 4500  && joy.dwPOV <= 13500)  btns |= PS4_BTN_RIGHT;
                    if (joy.dwPOV >= 13500 && joy.dwPOV <= 22500)  btns |= PS4_BTN_DOWN;
                    if (joy.dwPOV >= 22500 && joy.dwPOV <= 31500)  btns |= PS4_BTN_LEFT;
                }

                uint8_t l2_val = static_cast<uint8_t>(joy.dwUpos >> 8);
                uint8_t r2_val = static_cast<uint8_t>(joy.dwVpos >> 8);
                if (l2_val > 30) btns |= PS4_BTN_L2;
                if (r2_val > 30) btns |= PS4_BTN_R2;
                if ((btns & PS4_BTN_L2) && l2_val == 0) l2_val = 255;
                if ((btns & PS4_BTN_R2) && r2_val == 0) r2_val = 255;

                out_buttons |= btns;
                apply_radial_deadzone(
                    static_cast<int>(joy.dwXpos) - 32768,
                    static_cast<int>(joy.dwYpos) - 32768,
                    32767, 10500, out_lx, out_ly);
                // Sur HID DualShock 4/DualSense : Z = Stick Droit X, R = Stick Droit Y
                apply_radial_deadzone(
                    static_cast<int>(joy.dwZpos) - 32768,
                    static_cast<int>(joy.dwRpos) - 32768,
                    32767, 10500, out_rx, out_ry);
                out_l2 = l2_val;
                out_r2 = r2_val;
                return true;
            }
        }
        s_active_winmm_port = -1;
    }

    return false;
}
#endif

namespace Kernel {

DisplayManager& DisplayManager::instance() {
    static DisplayManager s_instance;
    return s_instance;
}

DisplayManager::DisplayManager() = default;

DisplayManager::~DisplayManager() {
    shutdown();
}

// ─────────────────────────────────────────────────────────────
//  initialize : lancé depuis le thread PS4 principal
// ─────────────────────────────────────────────────────────────
bool DisplayManager::initialize(int width, int height, const char* title) {
    std::lock_guard<std::mutex> init_lk(m_init_mutex);
    if (m_initialized.load()) return true;

    m_window_width  = width;
    m_window_height = height;
    m_running.store(true, std::memory_order_relaxed);
    m_current_buttons.store(0, std::memory_order_relaxed);
    m_fps_x10.store(0, std::memory_order_relaxed);
    m_fps_window_initialized = false;
    m_vsync_initialized = false;

#ifdef _WIN32
    if (m_ui_thread.joinable()) {
        m_ui_thread.join();
    }

    m_converted_frame.resize(1920 * 1080 * 4);
    m_pending_frame.assign(1920 * 1080 * 4, 0);
    m_frame_ready.store(false, std::memory_order_relaxed);
    m_hwnd.store(nullptr, std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(m_hwnd_ready_mutex);
        m_hwnd_created = false;
    }

    std::string title_str(title ? title : "Orbis PS4 Emulator");

    m_ui_thread = std::thread([this, w = width, h = height, t = title_str]() {
        ui_thread_func(w, h, t.c_str());
    });

    {
        std::unique_lock<std::mutex> lock(m_hwnd_ready_mutex);
        m_hwnd_ready_cv.wait(lock, [this]{ return m_hwnd_created; });
    }

    if (!m_hwnd.load(std::memory_order_acquire)) {
        m_running.store(false, std::memory_order_relaxed);
        if (m_ui_thread.joinable()) {
            m_ui_thread.join();
        }
        std::cerr << "[Display] Echec creation fenetre.\n";
        return false;
    }
#else
    (void)title;
#endif

    m_initialized = true;
    std::cout << "[Display] Fenetre d'affichage initialisee ("
              << m_window_width << "x" << m_window_height << ").\n";
    return true;
}

// ─────────────────────────────────────────────────────────────
//  ui_thread_func : tourne entièrement sur le thread UI
// ─────────────────────────────────────────────────────────────
#ifdef _WIN32
void DisplayManager::ui_thread_func(int width, int height, const char* title) {
    HINSTANCE hinst = GetModuleHandleA(nullptr);

    WNDCLASSEXA wc = {};
    wc.cbSize        = sizeof(WNDCLASSEXA);
    wc.style         = CS_HREDRAW | CS_VREDRAW | CS_OWNDC;
    wc.lpfnWndProc   = emulator_wndproc;
    wc.hInstance     = hinst;
    wc.hCursor       = LoadCursorA(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = "OrbisEmulatorWindowClass";
    RegisterClassExA(&wc);

    RECT wr = {0, 0, width, height};
    AdjustWindowRect(&wr, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX, FALSE);

    HWND hwnd = CreateWindowExA(
        0,
        wc.lpszClassName,
        title,
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
        CW_USEDEFAULT, CW_USEDEFAULT,
        wr.right - wr.left, wr.bottom - wr.top,
        nullptr, nullptr, hinst, nullptr
    );

    if (hwnd) {
        if (!active_render_backend().initialize(hwnd, width, height)) {
            set_prefer_opengl_backend(true);
            OpenGLBackend::instance().initialize(hwnd, width, height);
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_hwnd_ready_mutex);
        m_hwnd.store(hwnd, std::memory_order_release);
        m_hwnd_created = true;
    }
    m_hwnd_ready_cv.notify_one();

    if (!hwnd) return;

    HDC hdc = GetDC(hwnd);

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth       = 1920;
    bmi.bmiHeader.biHeight      = -1080; // top-down
    bmi.bmiHeader.biPlanes      = 1;
    bmi.bmiHeader.biBitCount    = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    while (m_running.load(std::memory_order_relaxed)) {
        MSG msg;
        while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                m_running.store(false, std::memory_order_relaxed);
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageA(&msg);
        }

        if (!m_running.load(std::memory_order_relaxed)) {
            break;
        }

        uint32_t buttons = 0;
        HWND fg = GetForegroundWindow();
        if (fg == hwnd || (fg && IsChild(hwnd, fg))) {
            if ((GetAsyncKeyState(VK_UP) & 0x8000) || (GetAsyncKeyState('W') & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_UP;
            if ((GetAsyncKeyState(VK_DOWN) & 0x8000) || (GetAsyncKeyState('S') & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_DOWN;
            if ((GetAsyncKeyState(VK_LEFT) & 0x8000) || (GetAsyncKeyState('A') & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_LEFT;
            if ((GetAsyncKeyState(VK_RIGHT) & 0x8000) || (GetAsyncKeyState('D') & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_RIGHT;
            if ((GetAsyncKeyState(VK_RETURN) & 0x8000) || (GetAsyncKeyState(VK_SPACE) & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_CROSS;
            if (GetAsyncKeyState(VK_ESCAPE) & 0x8000)
                buttons |= ORBIS_PAD_BUTTON_OPTIONS;
            if ((GetAsyncKeyState('K') & 0x8000) || (GetAsyncKeyState('Z') & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_CIRCLE;
            if ((GetAsyncKeyState('J') & 0x8000) || (GetAsyncKeyState('X') & 0x8000))
                buttons |= ORBIS_PAD_BUTTON_SQUARE;
            if ((GetAsyncKeyState('T') & 0x8000) || (GetAsyncKeyState(VK_TAB) & 0x8000))
                buttons |= PS4_BTN_TOUCH_PAD;
            if (GetAsyncKeyState('Q') & 0x8000) buttons |= PS4_BTN_L1;
            if (GetAsyncKeyState('E') & 0x8000) buttons |= PS4_BTN_R1;
            if ((GetAsyncKeyState('I') & 0x8000) || (GetAsyncKeyState('C') & 0x8000))
                buttons |= PS4_BTN_TRIANGLE;
        }
        m_current_buttons.store(buttons, std::memory_order_relaxed);

        // 3. Si un frame CPU est disponible (2048/aoni), le blitter via GDI (inactif si D3D11 GPU actif)
        if (!active_render_backend().has_gpu_draws() &&
            m_frame_ready.exchange(false, std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(m_frame_mutex);
                if (m_converted_frame.size() == m_pending_frame.size()) {
                    m_pending_frame.swap(m_converted_frame); // O(1), mutex libere aussitot
                } else if (m_converted_frame.size() > m_pending_frame.size()) {
                    std::memcpy(m_converted_frame.data(), m_pending_frame.data(),
                                m_pending_frame.size());
                }
            }
            if (!IsIconic(hwnd) && hdc) {
                draw_fps_overlay_bgra(
                    reinterpret_cast<uint32_t*>(m_converted_frame.data()),
                    1920, 1080,
                    m_fps_x10.load(std::memory_order_relaxed)
                );
                StretchDIBits(
                    hdc,
                    0, 0, width, height,
                    0, 0, 1920, 1080,
                    m_converted_frame.data(),
                    &bmi,
                    DIB_RGB_COLORS,
                    SRCCOPY
                );
            }
        }

        // Attente reveillee par les messages Windows (moins de CPU qu'un sleep 1 ms)
        MsgWaitForMultipleObjects(0, nullptr, FALSE, 2, QS_ALLINPUT);
    }

    if (hdc && IsWindow(hwnd)) {
        ReleaseDC(hwnd, hdc);
    }
    if (IsWindow(hwnd)) {
        DestroyWindow(hwnd);
    }
    m_hwnd.store(nullptr, std::memory_order_release);
}
#else
void DisplayManager::ui_thread_func(int /*w*/, int /*h*/, const char* /*t*/) {}
#endif

// ─────────────────────────────────────────────────────────────
//  shutdown
// ─────────────────────────────────────────────────────────────
void DisplayManager::shutdown() {
    m_running.store(false, std::memory_order_relaxed);
#ifdef _WIN32
    if (m_ui_thread.joinable() && m_ui_thread.get_id() != std::this_thread::get_id()) {
        m_ui_thread.join();
    }
#endif
    m_initialized = false;
}

// ─────────────────────────────────────────────────────────────
//  register_buffers
// ─────────────────────────────────────────────────────────────
void DisplayManager::register_buffers(void* const* addresses, int count) {
    if (!addresses || count <= 0) return;

    int clamped = (count > 16) ? 16 : count;
    {
        std::lock_guard<std::mutex> lock(m_frame_mutex);
        m_buffer_count = clamped;
        for (int i = 0; i < m_buffer_count; ++i) {
            m_buffers[i] = addresses[i];
        }
        for (int i = m_buffer_count; i < 16; ++i) {
            m_buffers[i] = nullptr;
        }
    }

    std::cout << "[Display] " << clamped
              << " tampons de rendu video 1080p connectes a l'afficheur.\n";
}

// ─────────────────────────────────────────────────────────────
//  submit_flip
// ─────────────────────────────────────────────────────────────
void DisplayManager::submit_flip(int buffer_index) {
    if (!m_initialized) {
        if (!initialize()) {
            return;
        }
    }

    uint64_t fc = m_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;

    // Calcul des FPS réels (fenêtre de 250 ms)
    {
        auto now = std::chrono::steady_clock::now();
        if (!m_fps_window_initialized) {
            m_last_fps_time = now;
            m_last_fps_frames = fc;
            m_fps_window_initialized = true;
        } else {
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - m_last_fps_time).count();
            if (elapsed_ms >= 250) {
                uint64_t df = fc - m_last_fps_frames;
                uint32_t fps10 = static_cast<uint32_t>((df * 10000ULL) / static_cast<uint64_t>(elapsed_ms));
                m_fps_x10.store(fps10, std::memory_order_relaxed);
                m_last_fps_time = now;
                m_last_fps_frames = fc;
            }
        }
    }

#ifdef _WIN32
    if (active_render_backend().is_initialized() && active_render_backend().has_gpu_draws()) {
        active_render_backend().present(m_fps_x10.load(std::memory_order_relaxed));
    } else {
        std::lock_guard<std::mutex> lock(m_frame_mutex);
        if (buffer_index >= 0 && buffer_index < m_buffer_count && m_buffers[buffer_index] &&
            m_pending_frame.size() >= 1920u * 1080u * 4u) {
            const uint32_t* __restrict rsrc = static_cast<const uint32_t*>(m_buffers[buffer_index]);
            uint32_t* __restrict dst = reinterpret_cast<uint32_t*>(m_pending_frame.data());
            for (size_t i = 0; i < 1920 * 1080; ++i) {
                uint32_t p = rsrc[i];
                dst[i] = (p & 0xFF00FF00U) | ((p & 0xFFU) << 16) | ((p >> 16) & 0xFFU);
            }
            m_frame_ready.store(true, std::memory_order_release);
        }
    }
#else
    (void)buffer_index;
#endif

    if (fc % 60 == 0) {
        std::cout << "[Display] Frame #" << fc << " rendue (VSync 60 FPS).\n" << std::flush;
    }

    // Pacing VSync 60 FPS : completer jusqu'a 16.6 ms sans ajouter de delai si la frame est deja >= 16 ms
    auto now_vs = std::chrono::steady_clock::now();
    if (!m_vsync_initialized) {
        m_next_vsync = now_vs;
        m_vsync_initialized = true;
    }
    m_next_vsync += std::chrono::microseconds(16667);
    if (m_next_vsync > now_vs) {
        // Sommeil grossier puis attente active fine : sleep_until seul derive de plusieurs ms sous Windows
        auto coarse = m_next_vsync - std::chrono::milliseconds(2);
        if (coarse > now_vs) std::this_thread::sleep_until(coarse);
        while (std::chrono::steady_clock::now() < m_next_vsync) std::this_thread::yield();
    } else {
        m_next_vsync = now_vs;
    }
}

// ─────────────────────────────────────────────────────────────
//  get_pad_data : fusion clavier (m_current_buttons) + manette
// ─────────────────────────────────────────────────────────────
void DisplayManager::get_pad_data(ScePadData* pData) {
    if (!pData) return;

    std::memset(pData, 0, sizeof(ScePadData));

    uint32_t buttons = m_current_buttons.load(std::memory_order_relaxed);
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128, l2 = 0, r2 = 0;

#ifdef _WIN32
    {
        // Les jeux lisent le pad plusieurs fois par frame depuis plusieurs threads :
        // on serialise (les statics de poll_physical_gamepad ne sont pas thread-safe)
        // et on met en cache 2 ms pour eviter des appels XInput/WinMM redondants.
        static std::mutex s_pad_mtx;
        static std::chrono::steady_clock::time_point s_last{};
        static uint32_t s_pb = 0;
        static uint8_t s_lx = 128, s_ly = 128, s_rx = 128, s_ry = 128, s_l2 = 0, s_r2 = 0;
        std::lock_guard<std::mutex> lk(s_pad_mtx);
        auto now = std::chrono::steady_clock::now();
        if (now - s_last >= std::chrono::milliseconds(2)) {
            s_pb = 0; s_lx = s_ly = s_rx = s_ry = 128; s_l2 = s_r2 = 0;
            poll_physical_gamepad(s_pb, s_lx, s_ly, s_rx, s_ry, s_l2, s_r2);
            s_last = now;
        }
        buttons |= s_pb;
        lx = s_lx; ly = s_ly; rx = s_rx; ry = s_ry; l2 = s_l2; r2 = s_r2;
    }
#endif

    auto* raw = reinterpret_cast<uint8_t*>(pData);
    std::memcpy(raw + 0x00, &buttons, sizeof(uint32_t));
    raw[0x04] = lx;
    raw[0x05] = ly;
    raw[0x06] = rx;
    raw[0x07] = ry;
    raw[0x08] = l2;
    raw[0x09] = r2;
}

} // namespace Kernel
