// =========================================================================
// libScePad : manette DualShock 4
// =========================================================================

#include "hle/hle_internal.h"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <array>
#include <thread>
#include <atomic>
#include <mutex>
#include <vector>

namespace Kernel {

namespace {
struct XInputGamepad {
    uint16_t wButtons;
    uint8_t  bLeftTrigger;
    uint8_t  bRightTrigger;
    int16_t  sThumbLX;
    int16_t  sThumbLY;
    int16_t  sThumbRX;
    int16_t  sThumbRY;
};
struct XInputState {
    uint32_t      dwPacketNumber;
    XInputGamepad Gamepad;
};
struct XInputVibration {
    uint16_t wLeftMotorSpeed;
    uint16_t wRightMotorSpeed;
};
using PFN_XInputGetState = uint32_t(WINAPI*)(uint32_t dwUserIndex, XInputState* pState);
using PFN_XInputSetState = uint32_t(WINAPI*)(uint32_t dwUserIndex, XInputVibration* pVibration);

struct XInputApi {
    PFN_XInputGetState get_state = nullptr;
    PFN_XInputSetState set_state = nullptr;
    XInputApi() {
        HMODULE mod = LoadLibraryA("xinput1_4.dll");
        if (!mod) mod = LoadLibraryA("xinput9_1_0.dll");
        if (mod) {
            get_state = reinterpret_cast<PFN_XInputGetState>(reinterpret_cast<void*>(GetProcAddress(mod, "XInputGetState")));
            set_state = reinterpret_cast<PFN_XInputSetState>(reinterpret_cast<void*>(GetProcAddress(mod, "XInputSetState")));
        }
    }
};
static XInputApi& xinput_api() {
    static XInputApi api;
    return api;
}

static bool is_xinput_connected(uint32_t port) {
    auto fn = xinput_api().get_state;
    if (!fn) return false;
    XInputState st{};
    return fn(port, &st) == 0; // ERROR_SUCCESS
}

struct ScePadVibrationParam {
    uint8_t largeMotor;
    uint8_t smallMotor;
};
struct ScePadLightBarParam {
    uint8_t r, g, b, reserve;
};

static constexpr int MAX_PAD_PORTS = 4;
static std::mutex g_pad_mtx;
static std::array<bool, MAX_PAD_PORTS> g_pad_opened{};
static std::array<int32_t, MAX_PAD_PORTS> g_pad_user_id{0x10000001, 0x10000002, 0x10000003, 0x10000004};
static std::array<ScePadLightBarParam, MAX_PAD_PORTS> g_pad_lightbar{{{0, 0, 255, 0}, {255, 0, 0, 0}, {0, 255, 0, 0}, {255, 0, 255, 0}}};

static int pad_index_from_handle(int32_t handle) {
    if (handle >= 0x100 && handle < 0x100 + MAX_PAD_PORTS) return handle - 0x100;
    return -1;
}

// -------------------------------------------------------------------------
// Native DualShock 4 Windows HID backend (USB/BT: gyro, accel, touch, LED, rumble)
// Dynamically loads hid.dll and setupapi.dll so no extra link libs are needed.
// -------------------------------------------------------------------------
struct Ds4State {
    bool connected = false;
    bool has_report = false;
    uint32_t buttons = 0;
    uint8_t lx = 128, ly = 128, rx = 128, ry = 128, l2 = 0, r2 = 0;
    float accel_x = 0.0f, accel_y = 1.0f, accel_z = 0.0f;
    float gyro_x = 0.0f, gyro_y = 0.0f, gyro_z = 0.0f;
    uint8_t touch_num = 0;
    uint16_t tx[2]{}, ty[2]{};
    uint8_t tid[2]{};
};

class Ds4HidManager {
public:
    static Ds4HidManager& instance() {
        static Ds4HidManager s_inst;
        return s_inst;
    }

    void init_once() {
        bool expected = false;
        if (!inited_.compare_exchange_strong(expected, true)) return;
        scan_devices();
    }

    bool is_connected(int idx) {
        if (idx < 0 || idx >= MAX_PAD_PORTS) return false;
        std::lock_guard<std::mutex> lk(ports_[idx].mtx);
        return ports_[idx].connected && ports_[idx].handle != INVALID_HANDLE_VALUE;
    }

    bool get_state(int idx, Ds4State& out) {
        if (idx < 0 || idx >= MAX_PAD_PORTS) return false;
        std::lock_guard<std::mutex> lk(ports_[idx].mtx);
        if (!ports_[idx].connected || !ports_[idx].state.has_report) return false;
        out = ports_[idx].state;
        return true;
    }

    void set_rumble(int idx, uint8_t large, uint8_t small) {
        if (idx < 0 || idx >= MAX_PAD_PORTS) return;
        std::lock_guard<std::mutex> lk(ports_[idx].mtx);
        ports_[idx].large_motor = large;
        ports_[idx].small_motor = small;
        send_output_locked(ports_[idx]);
    }

    void set_lightbar(int idx, uint8_t r, uint8_t g, uint8_t b) {
        if (idx < 0 || idx >= MAX_PAD_PORTS) return;
        std::lock_guard<std::mutex> lk(ports_[idx].mtx);
        ports_[idx].lb_r = r;
        ports_[idx].lb_g = g;
        ports_[idx].lb_b = b;
        send_output_locked(ports_[idx]);
    }

    ~Ds4HidManager() {
        for (auto& p : ports_) {
            p.stop = true;
            if (p.handle != INVALID_HANDLE_VALUE) {
                CancelIoEx(p.handle, nullptr);
                CloseHandle(p.handle);
                p.handle = INVALID_HANDLE_VALUE;
            }
            if (p.reader.joinable()) p.reader.join();
        }
    }

private:
    struct Port {
        std::mutex mtx;
        HANDLE handle = INVALID_HANDLE_VALUE;
        bool connected = false;
        bool is_bt = false;
        uint8_t large_motor = 0, small_motor = 0;
        uint8_t lb_r = 0, lb_g = 0, lb_b = 255;
        Ds4State state{};
        std::atomic<bool> stop{false};
        std::thread reader;
    };

    std::atomic<bool> inited_{false};
    std::array<Port, MAX_PAD_PORTS> ports_{};

    static void send_output_locked(Port& p) {
        if (p.handle == INVALID_HANDLE_VALUE || !p.connected || p.is_bt) return;
        uint8_t rep[32]{};
        rep[0] = 0x05;
        rep[1] = 0xFF;
        rep[4] = p.small_motor;
        rep[5] = p.large_motor;
        rep[6] = p.lb_r;
        rep[7] = p.lb_g;
        rep[8] = p.lb_b;
        DWORD written = 0;
        WriteFile(p.handle, rep, sizeof(rep), &written, nullptr);
    }

    static int16_t read_i16(const uint8_t* b) {
        uint16_t u = static_cast<uint16_t>(b[0]) | (static_cast<uint16_t>(b[1]) << 8);
        return static_cast<int16_t>(u);
    }

    static void decode_report(Port& p, const uint8_t* buf, DWORD len) {
        const uint8_t* d = nullptr;
        if (len >= 64 && buf[0] == 0x01) {
            d = buf;
            p.is_bt = false;
        } else if (len >= 78 && buf[0] == 0x11) {
            d = buf + 2;
            p.is_bt = true;
        } else {
            return;
        }
        uint32_t btns = 0;
        uint8_t hat = d[5] & 0x0F;
        if (hat == 0 || hat == 1 || hat == 7) btns |= 0x00000010U; // UP
        if (hat == 1 || hat == 2 || hat == 3) btns |= 0x00000020U; // RIGHT
        if (hat == 3 || hat == 4 || hat == 5) btns |= 0x00000040U; // DOWN
        if (hat == 5 || hat == 6 || hat == 7) btns |= 0x00000080U; // LEFT
        if (d[5] & 0x10) btns |= 0x00008000U; // SQUARE
        if (d[5] & 0x20) btns |= 0x00004000U; // CROSS
        if (d[5] & 0x40) btns |= 0x00002000U; // CIRCLE
        if (d[5] & 0x80) btns |= 0x00001000U; // TRIANGLE
        if (d[6] & 0x01) btns |= 0x00000400U; // L1
        if (d[6] & 0x02) btns |= 0x00000800U; // R1
        if (d[6] & 0x04) btns |= 0x00000100U; // L2
        if (d[6] & 0x08) btns |= 0x00000200U; // R2
        if (d[6] & 0x20) btns |= 0x00000008U; // OPTIONS
        if (d[6] & 0x40) btns |= 0x00000002U; // L3
        if (d[6] & 0x80) btns |= 0x00000004U; // R3
        if (d[7] & 0x02) btns |= 0x00100000U; // TOUCH_PAD

        std::lock_guard<std::mutex> lk(p.mtx);
        p.state.connected = true;
        p.state.has_report = true;
        p.state.buttons = btns;
        p.state.lx = d[1];
        p.state.ly = d[2];
        p.state.rx = d[3];
        p.state.ry = d[4];
        p.state.l2 = d[8];
        p.state.r2 = d[9];
        // DS4 gyro: ~0.0010647 rad/s/LSB; accel: 1/8192 G/LSB
        constexpr float kGyroScale = 0.001064724f;
        constexpr float kAccelScale = 1.0f / 8192.0f;
        p.state.gyro_x  = static_cast<float>(read_i16(d + 13)) * kGyroScale;
        p.state.gyro_y  = static_cast<float>(read_i16(d + 15)) * kGyroScale;
        p.state.gyro_z  = static_cast<float>(read_i16(d + 17)) * kGyroScale;
        p.state.accel_x = static_cast<float>(read_i16(d + 19)) * kAccelScale;
        p.state.accel_y = static_cast<float>(read_i16(d + 21)) * kAccelScale;
        p.state.accel_z = static_cast<float>(read_i16(d + 23)) * kAccelScale;

        uint8_t tnum = 0;
        for (int t = 0; t < 2; ++t) {
            const uint8_t* tp = d + 35 + t * 4;
            if ((tp[0] & 0x80U) == 0) {
                p.state.tid[tnum] = tp[0] & 0x7FU;
                p.state.tx[tnum] = static_cast<uint16_t>(tp[1]) | (static_cast<uint16_t>(tp[2] & 0x0FU) << 8);
                p.state.ty[tnum] = static_cast<uint16_t>(tp[2] >> 4) | (static_cast<uint16_t>(tp[3]) << 4);
                ++tnum;
            }
        }
        p.state.touch_num = tnum;
    }

    void scan_devices() {
        HMODULE hid = LoadLibraryA("hid.dll");
        HMODULE setup = LoadLibraryA("setupapi.dll");
        if (!hid || !setup) return;

        struct HiddAttrs { ULONG Size; USHORT VendorID; USHORT ProductID; USHORT VersionNumber; };
        struct SpDevIfData { DWORD cbSize; GUID InterfaceClassGuid; DWORD Flags; ULONG_PTR Reserved; };
        using FnGetHidGuid = void(WINAPI*)(GUID*);
        using FnGetAttrs = BOOLEAN(WINAPI*)(HANDLE, HiddAttrs*);
        using FnGetClassDevsW = void*(WINAPI*)(const GUID*, LPCWSTR, HWND, DWORD);
        using FnEnumDevIf = BOOL(WINAPI*)(void*, void*, const GUID*, DWORD, SpDevIfData*);
        using FnGetDevDetailW = BOOL(WINAPI*)(void*, SpDevIfData*, void*, DWORD, DWORD*, void*);
        using FnDestroyInfo = BOOL(WINAPI*)(void*);

        auto load_fn = [](HMODULE m, const char* name, auto& out) {
            FARPROC p = GetProcAddress(m, name);
            std::memcpy(&out, &p, sizeof(p));
        };
        FnGetHidGuid fn_guid = nullptr;
        FnGetAttrs fn_attrs = nullptr;
        FnGetClassDevsW fn_devs = nullptr;
        FnEnumDevIf fn_enum = nullptr;
        FnGetDevDetailW fn_detail = nullptr;
        FnDestroyInfo fn_destroy = nullptr;
        load_fn(hid, "HidD_GetHidGuid", fn_guid);
        load_fn(hid, "HidD_GetAttributes", fn_attrs);
        load_fn(setup, "SetupDiGetClassDevsW", fn_devs);
        load_fn(setup, "SetupDiEnumDeviceInterfaces", fn_enum);
        load_fn(setup, "SetupDiGetDeviceInterfaceDetailW", fn_detail);
        load_fn(setup, "SetupDiDestroyDeviceInfoList", fn_destroy);
        if (!fn_guid || !fn_attrs || !fn_devs || !fn_enum || !fn_detail || !fn_destroy) return;

        GUID hid_guid{};
        fn_guid(&hid_guid);
        void* dev_info = fn_devs(&hid_guid, nullptr, nullptr, 0x02 | 0x10); // DIGCF_PRESENT | DIGCF_DEVICEINTERFACE
        if (!dev_info || dev_info == INVALID_HANDLE_VALUE) return;

        int slot = 0;
        for (DWORD i = 0; slot < MAX_PAD_PORTS; ++i) {
            SpDevIfData ifd{};
            ifd.cbSize = sizeof(ifd);
            if (!fn_enum(dev_info, nullptr, &hid_guid, i, &ifd)) break;
            DWORD req = 0;
            fn_detail(dev_info, &ifd, nullptr, 0, &req, nullptr);
            if (req < 8 || req > 4096) continue;
            std::vector<uint8_t> buf(req, 0);
            DWORD cb = sizeof(DWORD) + sizeof(WCHAR); // SP_DEVICE_INTERFACE_DETAIL_DATA_W::cbSize = 8 on x64
            std::memcpy(buf.data(), &cb, sizeof(DWORD));
            if (!fn_detail(dev_info, &ifd, buf.data(), req, nullptr, nullptr)) continue;
            const wchar_t* path = reinterpret_cast<const wchar_t*>(buf.data() + sizeof(DWORD));

            HANDLE h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                   FILE_ATTRIBUTE_NORMAL, nullptr);
            if (h == INVALID_HANDLE_VALUE) continue;
            HiddAttrs attrs{};
            attrs.Size = sizeof(attrs);
            if (fn_attrs(h, &attrs) && attrs.VendorID == 0x054C &&
                (attrs.ProductID == 0x05C4 || attrs.ProductID == 0x09CC || attrs.ProductID == 0x0BA0)) {
                Port& p = ports_[slot];
                p.handle = h;
                p.connected = true;
                p.stop = false;
                std::cout << "[Pad] DualShock 4 HID natif detecte (port " << slot
                          << ", PID=0x" << std::hex << attrs.ProductID << std::dec << ").\n";
                p.reader = std::thread([&p]() {
                    uint8_t rep[128]{};
                    while (!p.stop.load(std::memory_order_relaxed)) {
                        DWORD nread = 0;
                        if (!ReadFile(p.handle, rep, sizeof(rep), &nread, nullptr)) break;
                        if (nread > 0) decode_report(p, rep, nread);
                    }
                    std::lock_guard<std::mutex> lk(p.mtx);
                    p.connected = false;
                });
                ++slot;
            } else {
                CloseHandle(h);
            }
        }
        fn_destroy(dev_info);
    }
};
} // namespace

static int SYSV_ABI hle_scePadInit() {
    Ds4HidManager::instance().init_once();
    std::cout << "[HLE - scePadInit] DualShock 4 initialise.\n";
    return 0;
}

static int SYSV_ABI hle_scePadOpen(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    (void)type; (void)pParam;
    Ds4HidManager::instance().init_once();
    if (index < 0 || index >= MAX_PAD_PORTS) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }
    if (index > 0 && !Ds4HidManager::instance().is_connected(index) && !is_xinput_connected(static_cast<uint32_t>(index))) {
        return static_cast<int>(0x80920007); // SCE_PAD_ERROR_DEVICE_NOT_CONNECTED
    }
    std::lock_guard<std::mutex> lock(g_pad_mtx);
    if (userId != 0 && userId != -1) {
        g_pad_user_id[index] = userId;
    }
    // Beaucoup de jeux (Unity/Mono) ouvrent la manette plusieurs fois : on renvoie le meme
    // handle au lieu d'une erreur ALREADY_OPENED qui laissait le jeu sans controle.
    if (g_pad_opened[index]) {
        return 0x100 + index;
    }
    g_pad_opened[index] = true;
    std::cout << "[HLE - scePadOpen] Manette " << index << " ouverte (handle=0x"
              << std::hex << (0x100 + index) << std::dec << ").\n";
    return 0x100 + index;
}

static int SYSV_ABI hle_scePadClose(int32_t handle) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) {
        return static_cast<int>(0x80920002); // SCE_PAD_ERROR_INVALID_HANDLE
    }
    {
        std::lock_guard<std::mutex> lock(g_pad_mtx);
        g_pad_opened[idx] = false;
    }
    if (auto fn = xinput_api().set_state) {
        XInputVibration vib{0, 0};
        fn(static_cast<uint32_t>(idx), &vib);
    }
    return 0;
}

static void write_safe_ps4_pad_data(ScePadData* guest_pData, const ScePadData& host_pad, int idx = 0) {
    // Taille stricte sur SDK 0x1000051 : 112 octets (0x70) pour proteger le stack canary
    constexpr size_t SAFE_PAD_DATA_SIZE = 0x70;
    std::memset(guest_pData, 0, SAFE_PAD_DATA_SIZE);

    auto* dst = reinterpret_cast<uint8_t*>(guest_pData);
    const auto* src = reinterpret_cast<const uint8_t*>(&host_pad);

    // Copie buttons (0x00..0x03), leftStick (0x04..0x05), rightStick (0x06..0x07), analogButtons (0x08..0x09)
    std::memcpy(dst, src, 10);

    // Quaternion d'orientation identite (x,y,z,w) @0x0C
    const float qw = 1.0f;
    std::memcpy(dst + 0x18, &qw, sizeof(float));

    Ds4State ds4{};
    if (Ds4HidManager::instance().get_state(idx, ds4)) {
        // Real DS4 HID buttons/sticks/triggers merged with host keyboard/auto-pad
        uint32_t host_btns = 0;
        std::memcpy(&host_btns, dst, sizeof(uint32_t));
        uint32_t merged = host_btns | ds4.buttons;
        std::memcpy(dst, &merged, sizeof(uint32_t));
        if (ds4.lx != 128 || ds4.ly != 128 || ds4.rx != 128 || ds4.ry != 128) {
            dst[4] = ds4.lx; dst[5] = ds4.ly;
            dst[6] = ds4.rx; dst[7] = ds4.ry;
        }
        if (ds4.l2 > dst[8]) dst[8] = ds4.l2;
        if (ds4.r2 > dst[9]) dst[9] = ds4.r2;
        std::memcpy(dst + 0x1C, &ds4.accel_x, sizeof(float));
        std::memcpy(dst + 0x20, &ds4.accel_y, sizeof(float));
        std::memcpy(dst + 0x24, &ds4.accel_z, sizeof(float));
        std::memcpy(dst + 0x28, &ds4.gyro_x, sizeof(float));
        std::memcpy(dst + 0x2C, &ds4.gyro_y, sizeof(float));
        std::memcpy(dst + 0x30, &ds4.gyro_z, sizeof(float));
        dst[0x34] = ds4.touch_num;
        for (uint8_t t = 0; t < ds4.touch_num && t < 2; ++t) {
            const size_t off = 0x3C + t * 8;
            std::memcpy(dst + off + 0, &ds4.tx[t], sizeof(uint16_t));
            std::memcpy(dst + off + 2, &ds4.ty[t], sizeof(uint16_t));
            dst[off + 4] = ds4.tid[t];
        }
    } else {
        // Acceleration (x,y,z @0x1C) : gravite sur Y pour un pad immobile.
        const float gy = 1.0f;
        std::memcpy(dst + 0x20, &gy, sizeof(float));

        // Remplir touchData (0x34..0x4B) si TOUCH_PAD (0x00100000) est presse
        uint32_t btns = 0;
        std::memcpy(&btns, src, sizeof(uint32_t));
        if (btns & 0x00100000U) {
            dst[0x34] = 1; // touchNum = 1
            uint16_t tx = 960;
            uint16_t ty = 471;
            std::memcpy(dst + 0x3C, &tx, sizeof(uint16_t)); // touch[0].x
            std::memcpy(dst + 0x3E, &ty, sizeof(uint16_t)); // touch[0].y
            dst[0x40] = 1; // touch[0].id = 1
        }
    }

    // Offsets officiels Orbis SDK 1.00 (0x1000051)
    dst[0x4C] = 1; // connected = true (offset exact apres touchData[0x34..0x4B])
    dst[0x68] = 1; // connectedCount = 1

    // Timestamp croissant (~60 Hz)
    static uint64_t pad_timestamp = 1000;
    pad_timestamp += 16666;
    std::memcpy(dst + 0x50, &pad_timestamp, sizeof(uint64_t));
}

// Etat courant de la manette hote (XInput / clavier) + injection ORBIS_AUTO_PAD.
// Commun a scePadReadState et scePadRead (avant, scePadRead ignorait ORBIS_AUTO_PAD).
static void read_host_pad(ScePadData& host_pad, int port = 0) {
    if (port == 0) {
        DisplayManager::instance().get_pad_data(&host_pad);
    } else {
        std::memset(&host_pad, 0, sizeof(host_pad));
        auto* bytes = reinterpret_cast<uint8_t*>(&host_pad);
        bytes[4] = 128; bytes[5] = 128; bytes[6] = 128; bytes[7] = 128;
        XInputState st{};
        if (auto fn = xinput_api().get_state; fn && fn(static_cast<uint32_t>(port), &st) == 0) {
            uint32_t btns = 0;
            uint16_t xb = st.Gamepad.wButtons;
            if (xb & 0x0001) btns |= 0x00000010U; // UP
            if (xb & 0x0002) btns |= 0x00000040U; // DOWN
            if (xb & 0x0004) btns |= 0x00000080U; // LEFT
            if (xb & 0x0008) btns |= 0x00000020U; // RIGHT
            if (xb & 0x0010) btns |= 0x00000008U; // OPTIONS (Start)
            if (xb & 0x0020) btns |= 0x00100000U; // TOUCH_PAD (Back)
            if (xb & 0x0040) btns |= 0x00000002U; // L3
            if (xb & 0x0080) btns |= 0x00000004U; // R3
            if (xb & 0x0100) btns |= 0x00000400U; // L1
            if (xb & 0x0200) btns |= 0x00000800U; // R1
            if (xb & 0x1000) btns |= 0x00004000U; // CROSS (A)
            if (xb & 0x2000) btns |= 0x00002000U; // CIRCLE (B)
            if (xb & 0x4000) btns |= 0x00008000U; // SQUARE (X)
            if (xb & 0x8000) btns |= 0x00001000U; // TRIANGLE (Y)
            if (st.Gamepad.bLeftTrigger > 30)  btns |= 0x00000100U; // L2
            if (st.Gamepad.bRightTrigger > 30) btns |= 0x00000200U; // R2
            std::memcpy(bytes, &btns, sizeof(uint32_t));
            bytes[4] = static_cast<uint8_t>((static_cast<int32_t>(st.Gamepad.sThumbLX) + 32768) >> 8);
            bytes[5] = static_cast<uint8_t>(255 - ((static_cast<int32_t>(st.Gamepad.sThumbLY) + 32768) >> 8));
            bytes[6] = static_cast<uint8_t>((static_cast<int32_t>(st.Gamepad.sThumbRX) + 32768) >> 8);
            bytes[7] = static_cast<uint8_t>(255 - ((static_cast<int32_t>(st.Gamepad.sThumbRY) + 32768) >> 8));
            bytes[8] = st.Gamepad.bLeftTrigger;
            bytes[9] = st.Gamepad.bRightTrigger;
        }
        return;
    }

    // ORBIS_AUTO_PAD est parse UNE seule fois (getenv + parsing a chaque lecture de pad
    // etait couteux : plusieurs centaines d'appels par seconde).
    // Format: "start-end:btn,start-end:btn" (ex: "180-190:right,210-220:cross")
    struct AutoPadEntry { uint64_t t0, t1; uint32_t mask; };
    static const std::vector<AutoPadEntry> s_auto_pad = [] {
        std::vector<AutoPadEntry> v;
        const char* auto_env = std::getenv("ORBIS_AUTO_PAD");
        if (!auto_env) return v;
        std::string spec(auto_env);
        size_t pos = 0;
        while (pos < spec.size()) {
            size_t comma = spec.find(',', pos);
            std::string item = (comma == std::string::npos) ? spec.substr(pos) : spec.substr(pos, comma - pos);
            size_t dash = item.find('-');
            size_t colon = item.find(':');
            if (dash != std::string::npos && colon != std::string::npos && dash < colon) {
                AutoPadEntry e{};
                e.t0 = std::strtoull(item.substr(0, dash).c_str(), nullptr, 10);
                e.t1 = std::strtoull(item.substr(dash + 1, colon - dash - 1).c_str(), nullptr, 10);
                std::string btn = item.substr(colon + 1);
                if (btn == "cross") e.mask = 0x00004000U;
                else if (btn == "circle") e.mask = 0x00002000U;
                else if (btn == "square") e.mask = 0x00008000U;
                else if (btn == "triangle") e.mask = 0x00001000U;
                else if (btn == "left") e.mask = 0x00000080U;
                else if (btn == "right") e.mask = 0x00000020U;
                else if (btn == "up") e.mask = 0x00000010U;
                else if (btn == "down") e.mask = 0x00000040U;
                else if (btn == "options") e.mask = 0x00000008U;
                else if (btn == "l1") e.mask = 0x00000400U;
                else if (btn == "r1") e.mask = 0x00000800U;
                else if (btn == "l2") e.mask = 0x00000100U;
                else if (btn == "r2") e.mask = 0x00000200U;
                if (e.mask) v.push_back(e);
            }
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        return v;
    }();
    if (!s_auto_pad.empty()) {
        uint64_t call_idx = active_render_backend().frame_count();
        uint32_t cur = 0;
        std::memcpy(&cur, &host_pad, sizeof(uint32_t));
        for (const auto& e : s_auto_pad) {
            if (call_idx >= e.t0 && call_idx <= e.t1) cur |= e.mask;
        }
        std::memcpy(&host_pad, &cur, sizeof(uint32_t));
    }
}

static int SYSV_ABI hle_scePadReadState(int32_t handle, ScePadData* pData) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) {
        return static_cast<int>(0x80920002); // SCE_PAD_ERROR_INVALID_HANDLE
    }
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadReadState] Premier appel (handle=0x" << std::hex << handle << std::dec << ")\n";
    if (!pData) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }
    ScePadData host_pad{};
    read_host_pad(host_pad, idx);
    write_safe_ps4_pad_data(pData, host_pad, idx);
    return 0;
}

static int SYSV_ABI hle_scePadRead(int32_t handle, ScePadData* pData, int32_t num) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) {
        return static_cast<int>(0x80920002); // SCE_PAD_ERROR_INVALID_HANDLE
    }
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadRead] Premier appel (handle=0x" << std::hex << handle << std::dec << ")\n";
    if (!pData || num <= 0) {
        return 0;
    }
    ScePadData host_pad{};
    read_host_pad(host_pad, idx);
    write_safe_ps4_pad_data(&pData[0], host_pad, idx);
    return 1; // 1 echantillon lu
}
static int SYSV_ABI hle_scePadGetControllerInformation(int32_t handle, void* info) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) {
        return static_cast<int>(0x80920002); // SCE_PAD_ERROR_INVALID_HANDLE
    }
    if (!info) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }

    // Taille officielle ScePadControllerInformation = 28 octets (0x1C)
    std::memset(info, 0, 28);
    auto* bytes = reinterpret_cast<uint8_t*>(info);

    // touchPadInfo (0x00..0x07) : pixelDensity = 44.86f, res = 1920x943
    float density = 44.86f;
    uint16_t res_x = 1920;
    uint16_t res_y = 943;
    std::memcpy(bytes + 0x00, &density, sizeof(float));
    std::memcpy(bytes + 0x04, &res_x, sizeof(uint16_t));
    std::memcpy(bytes + 0x06, &res_y, sizeof(uint16_t));

    // stickInfo (0x08..0x0B) : deadzones par defaut DualShock 4
    bytes[0x08] = 13; // deadZoneLeft
    bytes[0x09] = 13; // deadZoneRight

    bool conn = (idx == 0) || Ds4HidManager::instance().is_connected(idx) || is_xinput_connected(static_cast<uint32_t>(idx));
    uint8_t count = 1;
    for (int p = 1; p < MAX_PAD_PORTS; ++p) {
        if (Ds4HidManager::instance().is_connected(p) || is_xinput_connected(static_cast<uint32_t>(p))) ++count;
    }

    // Layout SDK : touchPadInfo (8) | stickInfo (2) | connectionType @0x0A | connectedCount @0x0B |
    // connected @0x0C | (pad) | deviceClass @0x10.
    bytes[0x0A] = 0; // connectionType = LOCAL
    bytes[0x0B] = count; // connectedCount
    bytes[0x0C] = conn ? 1 : 0; // connected
    // deviceClass (0x10..0x13) = 0 (STANDARD, deja a 0 via memset)

    return 0;
}

static int SYSV_ABI hle_scePadGetHandle(int32_t userId, int32_t type, int32_t index) {
    (void)userId; (void)type;
    if (index < 0 || index >= MAX_PAD_PORTS) {
        return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    }
    if (index > 0 && !Ds4HidManager::instance().is_connected(index) && !is_xinput_connected(static_cast<uint32_t>(index))) {
        return static_cast<int>(0x80920007); // SCE_PAD_ERROR_DEVICE_NOT_CONNECTED
    }
    static std::atomic<bool> s_logged{false};
    if (!s_logged.exchange(true)) std::cout << "[HLE - scePadGetHandle] userId=0x" << std::hex << userId << std::dec << " -> 0x" << std::hex << (0x100 + index) << std::dec << "\n";
    return 0x100 + index;
}

static int SYSV_ABI hle_scePadOpenExt(int32_t userId, int32_t type, int32_t index, const void* pParam) {
    return hle_scePadOpen(userId, type, index, pParam);
}

static int SYSV_ABI hle_scePadReadExt(int32_t handle, ScePadData* pData, int32_t num, void* pExt) {
    (void)pExt;
    return hle_scePadRead(handle, pData, num);
}

static int SYSV_ABI hle_scePadReadStateExt(int32_t handle, ScePadData* pData, void* pExt) {
    (void)pExt;
    return hle_scePadReadState(handle, pData);
}

static int SYSV_ABI hle_scePadGetUserId(int32_t handle, int32_t* pUserId) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) return static_cast<int>(0x80920002);
    if (!pUserId) return static_cast<int>(0x80920001);
    std::lock_guard<std::mutex> lock(g_pad_mtx);
    *pUserId = g_pad_user_id[idx];
    return 0;
}

static int SYSV_ABI hle_scePadSetVibration(int32_t handle, const ScePadVibrationParam* pParam) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) return static_cast<int>(0x80920002); // SCE_PAD_ERROR_INVALID_HANDLE
    if (!pParam) return static_cast<int>(0x80920001); // SCE_PAD_ERROR_INVALID_ARG
    Ds4HidManager::instance().set_rumble(idx, pParam->largeMotor, pParam->smallMotor);
    if (auto fn = xinput_api().set_state) {
        XInputVibration vib{};
        vib.wLeftMotorSpeed = static_cast<uint16_t>(pParam->largeMotor) * 257U;
        vib.wRightMotorSpeed = static_cast<uint16_t>(pParam->smallMotor) * 257U;
        fn(static_cast<uint32_t>(idx), &vib);
    }
    return 0;
}

static int SYSV_ABI hle_scePadSetLightBar(int32_t handle, const ScePadLightBarParam* pParam) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) return static_cast<int>(0x80920002);
    if (!pParam) return static_cast<int>(0x80920001);
    {
        std::lock_guard<std::mutex> lock(g_pad_mtx);
        g_pad_lightbar[idx] = *pParam;
    }
    Ds4HidManager::instance().set_lightbar(idx, pParam->r, pParam->g, pParam->b);
    return 0;
}

static int SYSV_ABI hle_scePadResetLightBar(int32_t handle) {
    int idx = pad_index_from_handle(handle);
    if (idx < 0) return static_cast<int>(0x80920002);
    static constexpr ScePadLightBarParam defaults[MAX_PAD_PORTS] = {
        {0, 0, 255, 0}, {255, 0, 0, 0}, {0, 255, 0, 0}, {255, 0, 255, 0}
    };
    {
        std::lock_guard<std::mutex> lock(g_pad_mtx);
        g_pad_lightbar[idx] = defaults[idx];
    }
    Ds4HidManager::instance().set_lightbar(idx, defaults[idx].r, defaults[idx].g, defaults[idx].b);
    return 0;
}

static int SYSV_ABI hle_scePadGetExtControllerInformation(int32_t handle, void* info) {
    (void)handle;
    if (info) {
        std::memset(info, 0, 36);
        auto* bytes = reinterpret_cast<uint8_t*>(info);
        bytes[0x08] = 13;
        bytes[0x09] = 13;
        bytes[0x0A] = 0; // connectionType = LOCAL
        bytes[0x0B] = 1; // connectedCount = 1
        bytes[0x0C] = 1; // connected = true (meme layout que ScePadControllerInformation)
    }
    return 0;
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_sce_pad(SyscallManager& mgr) {
    REG_HLE("scePadInit", hle_scePadInit);
    REG_HLE("scePadOpen", hle_scePadOpen);
    REG_HLE("scePadOpenExt", hle_scePadOpenExt);
    REG_HLE("scePadGetHandle", hle_scePadGetHandle);
    REG_HLE("scePadReadState", hle_scePadReadState);
    REG_HLE("scePadReadStateExt", hle_scePadReadStateExt);
    REG_HLE("scePadRead", hle_scePadRead);
    REG_HLE("scePadReadExt", hle_scePadReadExt);
    REG_HLE("scePadGetUserId", hle_scePadGetUserId);
    REG_HLE("scePadClose", hle_scePadClose);
    REG_HLE("scePadGetControllerInformation", hle_scePadGetControllerInformation);
    REG_HLE("scePadGetExtControllerInformation", hle_scePadGetExtControllerInformation);
    REG_HLE("scePadDeviceClassGetExtendedInformation", hle_sceCommonStubZero);
    REG_HLE("scePadDeviceClassParseData", hle_sceCommonStubZero);
    REG_HLE("scePadResetOrientation", hle_sceCommonStubZero);
    REG_HLE("scePadResetLightBar", hle_scePadResetLightBar);
    REG_HLE("scePadSetAngularVelocityDeadbandState", hle_sceCommonStubZero);
    REG_HLE("scePadSetLightBar", hle_scePadSetLightBar);
    REG_HLE("scePadSetMotionSensorState", hle_sceCommonStubZero);
    REG_HLE("scePadSetTiltCorrectionState", hle_sceCommonStubZero);
    REG_HLE("scePadSetVibration", hle_scePadSetVibration);
    REG_HLE("scePadSetProcessFocus", hle_sceCommonStubZero);
    REG_HLE("scePadSetProcessPrivilege", hle_sceCommonStubZero);
    REG_HLE("scePadEnableAutoDetect", hle_sceCommonStubZero);
    REG_HLE("scePadDisableAutoDetect", hle_sceCommonStubZero);
    REG_HLE("scePadIsSupportedAudioFunction", hle_sceCommonStubZero);
}

} // namespace Kernel
