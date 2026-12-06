#include "gpu/gcn/gcn_vm.h"
#include "gpu/gnm.h"
#include <cstring>
#include <cmath>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <mutex>
#include <vector>
#include <iostream>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <thread>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace Kernel {

// Plage ecrite par les stores des compute shaders VM (pour invalider les caches du backend)
static std::atomic<uint64_t> s_cs_wr_lo{UINT64_MAX};
static std::atomic<uint64_t> s_cs_wr_hi{0};
static inline void note_cs_write(uint64_t lo, uint64_t hi) {
    uint64_t cur = s_cs_wr_lo.load(std::memory_order_relaxed);
    while (lo < cur && !s_cs_wr_lo.compare_exchange_weak(cur, lo, std::memory_order_relaxed)) {}
    cur = s_cs_wr_hi.load(std::memory_order_relaxed);
    while (hi > cur && !s_cs_wr_hi.compare_exchange_weak(cur, hi, std::memory_order_relaxed)) {}
}

bool gcn_is_valid_ptr(uint64_t addr, size_t size) {
    if (addr < 0x400000ULL || addr > 0x7FFFFFFFFFFFULL) return false;
#ifdef _WIN32
    struct RegionCache { uintptr_t b, e; };
    static thread_local RegionCache s_cache[8]{};
    static thread_local int s_next = 0;
    for (int i = 0; i < 8; ++i) {
        if (addr >= s_cache[i].b && addr + size <= s_cache[i].e) return true;
    }

    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT) return false;
    uintptr_t b = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t e = b + mbi.RegionSize;
    if (addr + size > e) return false;
    DWORD p = mbi.Protect & 0xFF;
    if ((mbi.Protect & PAGE_GUARD) != 0) return false;
    if (p == PAGE_READWRITE || p == PAGE_READONLY || p == PAGE_EXECUTE_READ || p == PAGE_EXECUTE_READWRITE ||
        p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY) {
        s_cache[s_next] = {b, e};
        s_next = (s_next + 1) & 7;
        return true;
    }
    // Page commitee mais illisible (PAGE_NOACCESS...) : la lire ferait crasher l'emulateur
    return false;
#else
    (void)size;
    return true;
#endif
}

static bool gcn_is_writable_ptr(uint64_t addr, size_t size) {
    if (addr < 0x400000ULL || addr > 0x7FFFFFFFFFFFULL || size == 0) return false;
#ifdef _WIN32
    struct RegionCache { uintptr_t b, e; };
    static thread_local RegionCache s_wcache[8]{};
    static thread_local int s_wnext = 0;
    for (int i = 0; i < 8; ++i) {
        if (addr >= s_wcache[i].b && addr + size <= s_wcache[i].e) return true;
    }
    MEMORY_BASIC_INFORMATION mbi{};
    if (VirtualQuery(reinterpret_cast<const void*>(addr), &mbi, sizeof(mbi)) == 0) return false;
    if (mbi.State != MEM_COMMIT || (mbi.Protect & PAGE_GUARD) != 0) return false;
    uintptr_t b = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
    uintptr_t e = b + mbi.RegionSize;
    if (addr + size > e) return false;
    DWORD p = mbi.Protect & 0xFF;
    if (p == PAGE_READWRITE || p == PAGE_EXECUTE_READWRITE || p == PAGE_WRITECOPY || p == PAGE_EXECUTE_WRITECOPY) {
        s_wcache[s_wnext] = {b, e};
        s_wnext = (s_wnext + 1) & 7;
        return true;
    }
    return false;
#else
    (void)size;
    return true;
#endif
}

static inline float f16_to_f32(uint16_t h) {
    uint32_t sign = (h & 0x8000U) << 16;
    uint32_t exp  = (h >> 10) & 0x1FU;
    uint32_t mant = h & 0x3FFU;
    uint32_t f32;
    if (exp == 0) {
        if (mant == 0) {
            f32 = sign;
        } else {
            exp = 1;
            while ((mant & 0x400U) == 0) { mant <<= 1; --exp; }
            mant &= 0x3FFU;
            f32 = sign | ((exp + 112U) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        f32 = sign | 0x7F800000U | (mant << 13);
    } else {
        f32 = sign | ((exp + 112U) << 23) | (mant << 13);
    }
    float out;
    std::memcpy(&out, &f32, 4);
    return out;
}

static inline uint32_t f32_to_u32(float v) {
    uint32_t r; std::memcpy(&r, &v, 4); return r;
}

static inline float u32_to_f32(uint32_t v) {
    float r; std::memcpy(&r, &v, 4); return r;
}

// =========================================================================
// Décodage & Sampling des textures PS4 (T# 8-dwords)
// =========================================================================

static void decode_bc1_block(const uint8_t* blk, int lx, int ly, float out_rgba[4]) {
    uint16_t c0 = static_cast<uint16_t>(blk[0] | (blk[1] << 8));
    uint16_t c1 = static_cast<uint16_t>(blk[2] | (blk[3] << 8));
    uint32_t idx_bits = blk[4] | (blk[5] << 8) | (blk[6] << 16) | (blk[7] << 24);
    int code = (idx_bits >> ((ly * 4 + lx) * 2)) & 3;

    auto rgb565 = [](uint16_t c, float rgb[3]) {
        rgb[0] = ((c >> 11) & 0x1F) / 31.0f;
        rgb[1] = ((c >> 5)  & 0x3F) / 63.0f;
        rgb[2] = (c & 0x1F) / 31.0f;
    };
    float p0[3], p1[3];
    rgb565(c0, p0);
    rgb565(c1, p1);
    out_rgba[3] = 1.0f;
    if (c0 > c1) {
        if (code == 0) { for (int i=0;i<3;++i) out_rgba[i]=p0[i]; }
        else if (code == 1) { for (int i=0;i<3;++i) out_rgba[i]=p1[i]; }
        else if (code == 2) { for (int i=0;i<3;++i) out_rgba[i]=(2.0f*p0[i]+p1[i])/3.0f; }
        else { for (int i=0;i<3;++i) out_rgba[i]=(p0[i]+2.0f*p1[i])/3.0f; }
    } else {
        if (code == 0) { for (int i=0;i<3;++i) out_rgba[i]=p0[i]; }
        else if (code == 1) { for (int i=0;i<3;++i) out_rgba[i]=p1[i]; }
        else if (code == 2) { for (int i=0;i<3;++i) out_rgba[i]=(p0[i]+p1[i])*0.5f; }
        else { out_rgba[0]=out_rgba[1]=out_rgba[2]=out_rgba[3]=0.0f; }
    }
}

static void decode_bc3_block(const uint8_t* blk, int lx, int ly, float out_rgba[4]) {
    decode_bc1_block(blk + 8, lx, ly, out_rgba);
    uint8_t a0 = blk[0], a1 = blk[1];
    uint64_t abits = 0;
    for (int i = 0; i < 6; ++i) abits |= (static_cast<uint64_t>(blk[2 + i]) << (i * 8));
    int acode = static_cast<int>((abits >> ((ly * 4 + lx) * 3)) & 7ULL);
    float fa0 = a0 / 255.0f, fa1 = a1 / 255.0f;
    if (a0 > a1) {
        if (acode == 0) out_rgba[3] = fa0;
        else if (acode == 1) out_rgba[3] = fa1;
        else out_rgba[3] = ((8 - acode) * fa0 + (acode - 1) * fa1) / 7.0f;
    } else {
        if (acode == 0) out_rgba[3] = fa0;
        else if (acode == 1) out_rgba[3] = fa1;
        else if (acode == 6) out_rgba[3] = 0.0f;
        else if (acode == 7) out_rgba[3] = 1.0f;
        else out_rgba[3] = ((6 - acode) * fa0 + (acode - 1) * fa1) / 5.0f;
    }
}

struct DecodedTex {
    uint32_t width = 0, height = 0;
    uint32_t dfmt = 0, tile = 0;
    uint64_t content_hash = 0;
    std::vector<uint32_t> pixels; // RGBA8888 (R in low byte)
};

static uint64_t compute_fast_tex_hash(uint64_t addr, uint32_t approx_bytes) {
    if (!addr || approx_bytes < 4 || !gcn_is_valid_ptr(addr, approx_bytes)) return 0ULL;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
    uint64_t h = 14695981039346656037ULL;
    uint32_t step = std::max<uint32_t>(4U, approx_bytes / 32U);
    for (uint32_t off = 0; off + 4 <= approx_bytes; off += step) {
        uint32_t v = 0;
        std::memcpy(&v, p + off, 4);
        h ^= v;
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static std::mutex g_tex_cache_mutex;
static std::unordered_map<uint64_t, DecodedTex> g_tex_cache;
// Incremente a chaque dispatch / draw / invalidation : invalide les caches de sampling par thread
static std::atomic<uint64_t> g_sample_generation{1};

static inline uint32_t pack_rgba_f(const float rgba[4]) {
    uint32_t r = static_cast<uint32_t>(std::clamp(rgba[0], 0.0f, 1.0f) * 255.0f);
    uint32_t g = static_cast<uint32_t>(std::clamp(rgba[1], 0.0f, 1.0f) * 255.0f);
    uint32_t b = static_cast<uint32_t>(std::clamp(rgba[2], 0.0f, 1.0f) * 255.0f);
    uint32_t a = static_cast<uint32_t>(std::clamp(rgba[3], 0.0f, 1.0f) * 255.0f);
    return (a << 24) | (b << 16) | (g << 8) | r;
}

static uint32_t ps4_micro_tile_index(uint32_t x, uint32_t y, uint32_t bpp_bits, uint32_t micro_mode) {
    uint32_t x0 = x & 1U, x1 = (x >> 1) & 1U, x2 = (x >> 2) & 1U;
    uint32_t y0 = y & 1U, y1 = (y >> 1) & 1U, y2 = (y >> 2) & 1U;
    if (micro_mode == 0) { // ADDR_SURF_DISPLAY_MICRO_TILING
        if (bpp_bits == 8) {
            return x0 | (x1 << 1) | (x2 << 2) | (y1 << 3) | (y0 << 4) | (y2 << 5);
        } else if (bpp_bits == 16) {
            return x0 | (x1 << 1) | (x2 << 2) | (y0 << 3) | (y1 << 4) | (y2 << 5);
        } else if (bpp_bits == 32) {
            return x0 | (x1 << 1) | (y0 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
        } else if (bpp_bits == 64) {
            return x0 | (y0 << 1) | (x1 << 2) | (x2 << 3) | (y1 << 4) | (y2 << 5);
        }
    }
    // ADDR_SURF_THIN_MICRO_TILING / DEPTH / Display 128bpp
    return x0 | (y0 << 1) | (x1 << 2) | (y1 << 3) | (x2 << 4) | (y2 << 5);
}

static uint64_t ps4_tiled_byte_offset(uint32_t x, uint32_t y,
                                      uint32_t elem_pitch, uint32_t elem_height,
                                      uint32_t bpp_bits, uint32_t tile_mode) {
    uint32_t bytes_per_elem = bpp_bits >> 3;
    if (tile_mode == 8 || tile_mode == 31) {
        return (static_cast<uint64_t>(y) * elem_pitch + x) * bytes_per_elem;
    }

    uint32_t micro_mode = 1; // Thin
    if (tile_mode >= 8 && tile_mode <= 12) micro_mode = 0; // Display
    else if (tile_mode <= 7) micro_mode = 2; // Depth

    bool is_macro = (tile_mode <= 4 || tile_mode == 6 || tile_mode == 7 ||
                     tile_mode == 10 || tile_mode == 12 ||
                     tile_mode == 14 || tile_mode == 15 || tile_mode == 17 || tile_mode == 18 ||
                     tile_mode == 20 || tile_mode == 21 || (tile_mode >= 23 && tile_mode <= 26));

    auto micro_offset = [&]() -> uint64_t {
        uint32_t tiles_per_row = (elem_pitch + 7U) >> 3;
        uint32_t idx = ps4_micro_tile_index(x & 7U, y & 7U, bpp_bits, micro_mode);
        return ((static_cast<uint64_t>(y >> 3) * tiles_per_row + (x >> 3)) * 64ULL + idx) * bytes_per_elem;
    };

    if (!is_macro) {
        return micro_offset();
    }

    uint32_t sample_split = (tile_mode == 10 || tile_mode == 11 || tile_mode == 12 ||
                             (tile_mode >= 14 && tile_mode <= 18)) ? 2U : 1U;
    uint32_t tile_bytes_1x = bpp_bits * 8U;
    uint32_t tile_split = std::min(1024U, std::max(256U, sample_split * tile_bytes_1x));
    uint32_t tile_bytes = std::min(tile_split, tile_bytes_1x);

    uint32_t bank_h = 1, num_banks = 16, num_bank_bits = 4, aspect = 2;
    if (tile_bytes <= 64U)       { bank_h = 4; num_banks = 16; num_bank_bits = 4; aspect = 4; }
    else if (tile_bytes <= 128U) { bank_h = 2; num_banks = 16; num_bank_bits = 4; aspect = 2; }
    else if (tile_bytes <= 512U) { bank_h = 1; num_banks = 16; num_bank_bits = 4; aspect = 2; }
    else                         { bank_h = 1; num_banks = 8;  num_bank_bits = 3; aspect = 1; }

    constexpr uint32_t num_pipes = 8U;
    constexpr uint32_t num_pipe_bits = 3U;
    constexpr uint32_t bank_w = 1U;
    uint32_t macro_pitch  = (8U * bank_w * num_pipes) * aspect;
    uint32_t macro_height = (8U * bank_h * num_banks) / aspect;

    if (elem_pitch < macro_pitch || elem_height < macro_height) {
        return micro_offset();
    }

    uint32_t pixel_index = ps4_micro_tile_index(x & 7U, y & 7U, bpp_bits, micro_mode);
    uint32_t elem_off = (pixel_index * bpp_bits) >> 3;
    uint32_t micro_tile_bytes = tile_bytes_1x;
    uint32_t tile_split_slice = 0;
    if (micro_tile_bytes > tile_split) {
        tile_split_slice = elem_off / tile_split;
        elem_off %= tile_split;
        micro_tile_bytes = tile_split;
    }

    uint32_t aligned_pitch = (elem_pitch + macro_pitch - 1U) & ~(macro_pitch - 1U);
    uint32_t macro_tile_bytes = micro_tile_bytes * (macro_pitch >> 3) * (macro_height >> 3) / (num_pipes * num_banks);
    uint32_t macro_tiles_per_row = aligned_pitch / macro_pitch;
    uint32_t macro_tile_off = ((y / macro_height) * macro_tiles_per_row + (x / macro_pitch)) * macro_tile_bytes;

    uint32_t aligned_height = (elem_height + macro_height - 1U) & ~(macro_height - 1U);
    uint64_t slice_bytes = static_cast<uint64_t>(macro_tiles_per_row) * (aligned_height / macro_height) * macro_tile_bytes;
    uint64_t slice_off = slice_bytes * tile_split_slice;

    uint32_t tile_row_idx = (y >> 3) % bank_h;
    uint32_t tile_col_idx = ((x >> 3) / num_pipes) % bank_w;
    uint64_t tile_off = static_cast<uint64_t>(tile_row_idx * bank_w + tile_col_idx) * micro_tile_bytes;
    uint64_t total_off = slice_off + macro_tile_off + elem_off + tile_off;

    // Pipe (P8_32x32_16x16 par défaut, P8_32x32_8x16 pour Thin3DThin / DisplayThinPrt)
    uint32_t ptx = x >> 3, pty = y >> 3;
    uint32_t px3 = ptx & 1U, px4 = (ptx >> 1) & 1U, px5 = (ptx >> 2) & 1U;
    uint32_t py3 = pty & 1U, py4 = (pty >> 1) & 1U, py5 = (pty >> 2) & 1U;
    bool alt_pipe = (tile_mode == 11 || tile_mode == 15 || tile_mode == 16);
    uint32_t p0 = alt_pipe ? (px4 ^ py3 ^ px5) : (px3 ^ py3 ^ px4);
    uint32_t p1 = alt_pipe ? (px3 ^ py4)       : (px4 ^ py4);
    uint32_t p2 = px5 ^ py5;
    uint32_t pipe = p0 | (p1 << 1) | (p2 << 2);

    // Bank
    uint32_t btx = (x >> 3) / (bank_w * num_pipes);
    uint32_t bty = (y >> 3) / bank_h;
    uint32_t bx3 = btx & 1U, bx4 = (btx >> 1) & 1U, bx5 = (btx >> 2) & 1U, bx6 = (btx >> 3) & 1U;
    uint32_t by3 = bty & 1U, by4 = (bty >> 1) & 1U, by5 = (bty >> 2) & 1U, by6 = (bty >> 3) & 1U;
    uint32_t bank = 0;
    if (num_banks == 16) {
        bank = (bx3 ^ by6) | ((bx4 ^ by5 ^ by6) << 1) | ((bx5 ^ by4) << 2) | ((bx6 ^ by3) << 3);
    } else {
        bank = (bx3 ^ by5) | ((bx4 ^ by4 ^ by5) << 1) | ((bx5 ^ by3) << 2);
    }
    bank ^= ((num_banks >> 1) + 1U) * tile_split_slice;
    bank &= (num_banks - 1U);

    uint64_t pipe_interleave_off = total_off & 0xFFULL;
    uint64_t high_off = total_off >> 8;
    return pipe_interleave_off |
           (static_cast<uint64_t>(pipe) << 8) |
           (static_cast<uint64_t>(bank) << (8U + num_pipe_bits)) |
           (high_off << (8U + num_pipe_bits + num_bank_bits));
}

static thread_local bool t_tex_range_ok = false;

const uint32_t* GcnVm::get_decoded_texture(const uint32_t tsharp[8], uint32_t& out_w, uint32_t& out_h) {
    out_w = 0; out_h = 0;
    if (!tsharp) return nullptr;

    uint64_t base_addr = (static_cast<uint64_t>(tsharp[0]) << 8) |
                         (static_cast<uint64_t>(tsharp[1] & 0x3FU) << 40);
    uint32_t dfmt      = (tsharp[1] >> 20) & 0x3FU;
    uint32_t width     = (tsharp[2] & 0x3FFFU) + 1U;
    uint32_t height    = ((tsharp[2] >> 14) & 0x3FFFU) + 1U;
    uint32_t tile_mode = (tsharp[3] >> 20) & 0x1FU;
    uint32_t pitch     = ((tsharp[4] >> 13) & 0x3FFFU) + 1U;
    if (pitch < width) pitch = width;

    if (base_addr == 0 || width == 0 || height == 0 || width > 16384 || height > 16384) return nullptr;

    // FIX #1 : clé incluant swizzle + tile_mode (evite les collisions entre T# differents)
    const uint32_t dst_sel = tsharp[3] & 0xFFFU;
    const bool is_linear = (tile_mode == 8 || tile_mode == 31);
    // Validation de la plage memoire UNE fois (avant : gcn_is_valid_ptr par texel, tres lent)
    {
        uint32_t bpp_x2 = 8;
        switch (dfmt) { case 1: bpp_x2 = 2; break; case 3: case 16: case 17: case 18: case 19: bpp_x2 = 4; break;
                        case 35: case 38: bpp_x2 = 1; break; case 36: case 37: case 39: case 40: case 41: bpp_x2 = 2; break;
                        case 11: case 12: bpp_x2 = 16; break; case 13: bpp_x2 = 24; break; case 14: bpp_x2 = 32; break; default: break; }
        const uint64_t ap = (static_cast<uint64_t>(pitch) + 127ULL) & ~127ULL, ah = (static_cast<uint64_t>(height) + 127ULL) & ~127ULL;
        const uint64_t foot = ap * ah * bpp_x2 / 2;
        t_tex_range_ok = foot > 0 && foot < (1ULL << 31) && gcn_is_valid_ptr(base_addr, static_cast<size_t>(foot));
    }

    // Textures lineaires = dynamiques (frames video, RT) -> pas de cache
    if (is_linear) {
        static thread_local DecodedTex s_linear;
        DecodedTex dt;
        dt.width = width; dt.height = height; dt.dfmt = dfmt; dt.tile = tile_mode;
        dt.pixels.resize(static_cast<size_t>(width) * height, 0xFFCCCCCCU);

        // BC1/BC3 uniquement dans le fallback CPU (BC2/BC5/BC7 -> untile_bc_texture)
        if (dfmt == 19 || dfmt == 21 || dfmt == 35 || dfmt == 37) {
            bool is_bc1 = (dfmt == 19 || dfmt == 35);
            bool is_bc3 = (dfmt == 21 || dfmt == 37);
            uint32_t bpitch = (pitch + 3U) >> 2;
            uint32_t bpp = is_bc1 ? 8U : 16U;
            uint32_t bw = (width + 3U) >> 2;
            uint32_t bh = (height + 3U) >> 2;
            for (uint32_t by = 0; by < bh; ++by) {
                for (uint32_t bx = 0; bx < bw; ++bx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(bx, by, bpitch, bh, bpp * 8U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, bpp)) continue;
                    const uint8_t* blk = reinterpret_cast<const uint8_t*>(ptr);
                    uint32_t base_y = by << 2;
                    uint32_t base_x = bx << 2;
                    uint32_t max_ly = std::min(4U, height - base_y);
                    uint32_t max_lx = std::min(4U, width - base_x);
                    for (uint32_t ly = 0; ly < max_ly; ++ly) {
                        uint32_t* row = &dt.pixels[static_cast<size_t>(base_y + ly) * width + base_x];
                        for (uint32_t lx = 0; lx < max_lx; ++lx) {
                            float tmp[4];
                            if (is_bc1) decode_bc1_block(blk, lx, ly, tmp);
                            else if (is_bc3) decode_bc3_block(blk, lx, ly, tmp);
                            else decode_bc1_block(blk + 8, lx, ly, tmp);
                            row[lx] = pack_rgba_f(tmp);
                        }
                    }
                }
            }
        } else if (dfmt == 10) {
            uint32_t sel[4] = {
                tsharp[3] & 7U, (tsharp[3] >> 3) & 7U,
                (tsharp[3] >> 6) & 7U, (tsharp[3] >> 9) & 7U
            };
            bool default_swizzle = (sel[0] == 4 && sel[1] == 5 && sel[2] == 6 && sel[3] == 7) ||
                                   (sel[0] == 0 && sel[1] == 0 && sel[2] == 0 && sel[3] == 0);
            auto pick_c = [](uint32_t s, const uint8_t* p) -> uint32_t {
                if (s == 0) return 0U;
                if (s == 1) return 255U;
                if (s >= 4 && s <= 7) return p[s - 4];
                return p[0];
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 32U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 4)) continue;
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
                    if (default_swizzle) {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            (static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[2]) << 16) |
                            (static_cast<uint32_t>(p[1]) << 8)  | static_cast<uint32_t>(p[0]);
                    } else {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            (pick_c(sel[3], p) << 24) | (pick_c(sel[2], p) << 16) |
                            (pick_c(sel[1], p) << 8)  | pick_c(sel[0], p);
                    }
                }
            }
        } else if (dfmt == 1) {
            uint32_t sel_x = tsharp[3] & 7U, sel_y = (tsharp[3] >> 3) & 7U;
            uint32_t sel_z = (tsharp[3] >> 6) & 7U, sel_w = (tsharp[3] >> 9) & 7U;
            auto map_r8 = [](uint32_t sel, uint8_t r) -> uint32_t {
                if (sel == 0) return 0U;
                if (sel == 1) return 255U;
                if (sel == 4) return r;
                return r;
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 8U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 1)) continue;
                    uint8_t v8 = *reinterpret_cast<const uint8_t*>(ptr);
                    uint32_t r = map_r8(sel_x, v8), g = map_r8(sel_y, v8);
                    uint32_t b = map_r8(sel_z, v8), a = (sel_w == 0) ? 0U : ((sel_w == 4) ? v8 : 255U);
                    dt.pixels[static_cast<size_t>(ty) * width + tx] =
                        (a << 24) | (b << 16) | (g << 8) | r;
                }
            }
        } else if (dfmt == 3) {
            uint32_t sel[4] = {
                tsharp[3] & 7U, (tsharp[3] >> 3) & 7U,
                (tsharp[3] >> 6) & 7U, (tsharp[3] >> 9) & 7U
            };
            bool has_swizzle = !(sel[0] == 0 && sel[1] == 0 && sel[2] == 0 && sel[3] == 0);
            auto pick_rg = [](uint32_t s, const uint8_t* p) -> uint32_t {
                if (s == 0) return 0U;
                if (s == 1) return 255U;
                if (s == 4) return p[0];
                if (s == 5) return p[1];
                return 0U;
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 16U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 2)) continue;
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
                    if (has_swizzle) {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            (pick_rg(sel[3], p) << 24) | (pick_rg(sel[2], p) << 16) |
                            (pick_rg(sel[1], p) << 8)  | pick_rg(sel[0], p);
                    } else {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            0xFF000000U | (static_cast<uint32_t>(p[1]) << 8) | static_cast<uint32_t>(p[0]);
                    }
                }
            }
        } else if (dfmt == 16) {
            uint32_t sel[4] = {
                tsharp[3] & 7U, (tsharp[3] >> 3) & 7U,
                (tsharp[3] >> 6) & 7U, (tsharp[3] >> 9) & 7U
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 16U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 2)) continue;
                    uint16_t v = *reinterpret_cast<const uint16_t*>(ptr);
                    uint32_t c0 = ((v & 0x1FU) * 255U + 15U) / 31U;
                    uint32_t c1 = (((v >> 5) & 0x3FU) * 255U + 31U) / 63U;
                    uint32_t c2 = (((v >> 11) & 0x1FU) * 255U + 15U) / 31U;
                    uint32_t ch[4] = {0U, 0U, 0U, 255U};
                    for (int i = 0; i < 4; ++i) {
                        uint32_t s = sel[i];
                        if (s == 0) ch[i] = 0U;
                        else if (s == 1) ch[i] = 255U;
                        else if (s == 4) ch[i] = c0;
                        else if (s == 5) ch[i] = c1;
                        else if (s == 6) ch[i] = c2;
                    }
                    dt.pixels[static_cast<size_t>(ty) * width + tx] =
                        ch[0] | (ch[1] << 8) | (ch[2] << 16) | (ch[3] << 24);
                }
            }
        } else if (dfmt == 9) {
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 32U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 4)) continue;
                    uint32_t v = *reinterpret_cast<const uint32_t*>(ptr);
                    uint32_t r = ((v & 0x3FFU) * 255U) / 1023U;
                    uint32_t g = (((v >> 10) & 0x3FFU) * 255U) / 1023U;
                    uint32_t b = (((v >> 20) & 0x3FFU) * 255U) / 1023U;
                    uint32_t a = (((v >> 30) & 0x3U) * 255U) / 3U;
                    dt.pixels[static_cast<size_t>(ty) * width + tx] =
                        (a << 24) | (b << 16) | (g << 8) | r;
                }
            }
        } else if (dfmt == 12 || dfmt == 14) {
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 64U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 8)) continue;
                    const uint16_t* p = reinterpret_cast<const uint16_t*>(ptr);
                    float tmp[4] = { f16_to_f32(p[0]), f16_to_f32(p[1]), f16_to_f32(p[2]), f16_to_f32(p[3]) };
                    dt.pixels[static_cast<size_t>(ty) * width + tx] = pack_rgba_f(tmp);
                }
            }
        }
        s_linear = std::move(dt);
        out_w = s_linear.width;
        out_h = s_linear.height;
        return s_linear.pixels.data();
    }

    // Texture tilee : cache avec cle incluant swizzle
    const uint64_t key = base_addr
                       ^ (static_cast<uint64_t>(dst_sel) << 48)
                       ^ (static_cast<uint64_t>(tile_mode & 0x1F) << 60);

    const bool check_hash = (dfmt == 1 || dfmt == 3 || dfmt == 10 || dfmt == 16);
    const uint32_t bpp_est = (dfmt == 1) ? 1U : ((dfmt == 3 || dfmt == 16) ? 2U : 4U);
    const uint64_t cur_hash = check_hash ? compute_fast_tex_hash(base_addr, pitch * height * bpp_est) : 0ULL;

    std::lock_guard<std::mutex> lock(g_tex_cache_mutex);
    auto it = g_tex_cache.find(key);
    if (it == g_tex_cache.end() || it->second.width != width ||
        it->second.height != height || it->second.dfmt != dfmt ||
        (check_hash && cur_hash != 0 && it->second.content_hash != cur_hash)) {
        DecodedTex dt;
        dt.width = width; dt.height = height; dt.dfmt = dfmt; dt.tile = tile_mode; dt.content_hash = cur_hash;
        dt.pixels.resize(static_cast<size_t>(width) * height, 0xFFCCCCCCU);

        // FIX #2 : BC1/BC3 uniquement. BC2/BC5/BC7 -> untile_bc_texture (GPU).
        if (dfmt == 19 || dfmt == 21 || dfmt == 35 || dfmt == 37) {
            bool is_bc1 = (dfmt == 19 || dfmt == 35);
            bool is_bc3 = (dfmt == 21 || dfmt == 37);
            uint32_t bpitch = (pitch + 3U) >> 2;
            uint32_t bpp = is_bc1 ? 8U : 16U;
            uint32_t bw = (width + 3U) >> 2;
            uint32_t bh = (height + 3U) >> 2;
            for (uint32_t by = 0; by < bh; ++by) {
                for (uint32_t bx = 0; bx < bw; ++bx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(bx, by, bpitch, bh, bpp * 8U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, bpp)) continue;
                    const uint8_t* blk = reinterpret_cast<const uint8_t*>(ptr);
                    uint32_t base_y = by << 2;
                    uint32_t base_x = bx << 2;
                    uint32_t max_ly = std::min(4U, height - base_y);
                    uint32_t max_lx = std::min(4U, width - base_x);
                    for (uint32_t ly = 0; ly < max_ly; ++ly) {
                        uint32_t* row = &dt.pixels[static_cast<size_t>(base_y + ly) * width + base_x];
                        for (uint32_t lx = 0; lx < max_lx; ++lx) {
                            float tmp[4];
                            if (is_bc1) decode_bc1_block(blk, lx, ly, tmp);
                            else if (is_bc3) decode_bc3_block(blk, lx, ly, tmp);
                            else decode_bc1_block(blk + 8, lx, ly, tmp);
                            row[lx] = pack_rgba_f(tmp);
                        }
                    }
                }
            }
        } else if (dfmt == 10) {
            uint32_t sel[4] = {
                tsharp[3] & 7U, (tsharp[3] >> 3) & 7U,
                (tsharp[3] >> 6) & 7U, (tsharp[3] >> 9) & 7U
            };
            bool default_swizzle = (sel[0] == 4 && sel[1] == 5 && sel[2] == 6 && sel[3] == 7) ||
                                   (sel[0] == 0 && sel[1] == 0 && sel[2] == 0 && sel[3] == 0);
            auto pick_c = [](uint32_t s, const uint8_t* p) -> uint32_t {
                if (s == 0) return 0U;
                if (s == 1) return 255U;
                if (s >= 4 && s <= 7) return p[s - 4];
                return p[0];
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 32U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 4)) continue;
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
                    if (default_swizzle) {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            (static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[2]) << 16) |
                            (static_cast<uint32_t>(p[1]) << 8)  | static_cast<uint32_t>(p[0]);
                    } else {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            (pick_c(sel[3], p) << 24) | (pick_c(sel[2], p) << 16) |
                            (pick_c(sel[1], p) << 8)  | pick_c(sel[0], p);
                    }
                }
            }
        } else if (dfmt == 1) {
            uint32_t sel_x = tsharp[3] & 7U, sel_y = (tsharp[3] >> 3) & 7U;
            uint32_t sel_z = (tsharp[3] >> 6) & 7U, sel_w = (tsharp[3] >> 9) & 7U;
            auto map_r8 = [](uint32_t sel, uint8_t r) -> uint32_t {
                if (sel == 0) return 0U;
                if (sel == 1) return 255U;
                if (sel == 4) return r;
                return r;
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 8U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 1)) continue;
                    uint8_t v8 = *reinterpret_cast<const uint8_t*>(ptr);
                    uint32_t r = map_r8(sel_x, v8), g = map_r8(sel_y, v8);
                    uint32_t b = map_r8(sel_z, v8), a = (sel_w == 0) ? 0U : ((sel_w == 4) ? v8 : 255U);
                    dt.pixels[static_cast<size_t>(ty) * width + tx] =
                        (a << 24) | (b << 16) | (g << 8) | r;
                }
            }
        } else if (dfmt == 3) {
            uint32_t sel[4] = {
                tsharp[3] & 7U, (tsharp[3] >> 3) & 7U,
                (tsharp[3] >> 6) & 7U, (tsharp[3] >> 9) & 7U
            };
            bool has_swizzle = !(sel[0] == 0 && sel[1] == 0 && sel[2] == 0 && sel[3] == 0);
            auto pick_rg = [](uint32_t s, const uint8_t* p) -> uint32_t {
                if (s == 0) return 0U;
                if (s == 1) return 255U;
                if (s == 4) return p[0];
                if (s == 5) return p[1];
                return 0U;
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 16U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 2)) continue;
                    const uint8_t* p = reinterpret_cast<const uint8_t*>(ptr);
                    if (has_swizzle) {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            (pick_rg(sel[3], p) << 24) | (pick_rg(sel[2], p) << 16) |
                            (pick_rg(sel[1], p) << 8)  | pick_rg(sel[0], p);
                    } else {
                        dt.pixels[static_cast<size_t>(ty) * width + tx] =
                            0xFF000000U | (static_cast<uint32_t>(p[1]) << 8) | static_cast<uint32_t>(p[0]);
                    }
                }
            }
        } else if (dfmt == 16) {
            uint32_t sel[4] = {
                tsharp[3] & 7U, (tsharp[3] >> 3) & 7U,
                (tsharp[3] >> 6) & 7U, (tsharp[3] >> 9) & 7U
            };
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 16U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 2)) continue;
                    uint16_t v = *reinterpret_cast<const uint16_t*>(ptr);
                    uint32_t c0 = ((v & 0x1FU) * 255U + 15U) / 31U;
                    uint32_t c1 = (((v >> 5) & 0x3FU) * 255U + 31U) / 63U;
                    uint32_t c2 = (((v >> 11) & 0x1FU) * 255U + 15U) / 31U;
                    uint32_t ch[4] = {0U, 0U, 0U, 255U};
                    for (int i = 0; i < 4; ++i) {
                        uint32_t s = sel[i];
                        if (s == 0) ch[i] = 0U;
                        else if (s == 1) ch[i] = 255U;
                        else if (s == 4) ch[i] = c0;
                        else if (s == 5) ch[i] = c1;
                        else if (s == 6) ch[i] = c2;
                    }
                    dt.pixels[static_cast<size_t>(ty) * width + tx] =
                        ch[0] | (ch[1] << 8) | (ch[2] << 16) | (ch[3] << 24);
                }
            }
        } else if (dfmt == 9) {
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 32U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 4)) continue;
                    uint32_t v = *reinterpret_cast<const uint32_t*>(ptr);
                    uint32_t r = ((v & 0x3FFU) * 255U) / 1023U;
                    uint32_t g = (((v >> 10) & 0x3FFU) * 255U) / 1023U;
                    uint32_t b = (((v >> 20) & 0x3FFU) * 255U) / 1023U;
                    uint32_t a = (((v >> 30) & 0x3U) * 255U) / 3U;
                    dt.pixels[static_cast<size_t>(ty) * width + tx] =
                        (a << 24) | (b << 16) | (g << 8) | r;
                }
            }
        } else if (dfmt == 12 || dfmt == 14) {
            for (uint32_t ty = 0; ty < height; ++ty) {
                for (uint32_t tx = 0; tx < width; ++tx) {
                    uint64_t ptr = base_addr + ps4_tiled_byte_offset(tx, ty, pitch, height, 64U, tile_mode);
                    if (!t_tex_range_ok && !gcn_is_valid_ptr(ptr, 8)) continue;
                    const uint16_t* p = reinterpret_cast<const uint16_t*>(ptr);
                    float tmp[4] = { f16_to_f32(p[0]), f16_to_f32(p[1]), f16_to_f32(p[2]), f16_to_f32(p[3]) };
                    dt.pixels[static_cast<size_t>(ty) * width + tx] = pack_rgba_f(tmp);
                }
            }
        }
        it = g_tex_cache.insert_or_assign(key, std::move(dt)).first;
    }

    out_w = it->second.width;
    out_h = it->second.height;
    return it->second.pixels.data();
}


bool GcnVm::take_cs_write_range(uint64_t& lo, uint64_t& hi) {
    lo = s_cs_wr_lo.exchange(UINT64_MAX, std::memory_order_relaxed);
    hi = s_cs_wr_hi.exchange(0, std::memory_order_relaxed);
    return hi > lo;
}

void GcnVm::invalidate_texture_range(uint64_t addr, size_t size) {
    if (addr == 0 || size == 0) return;
    g_sample_generation.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_tex_cache_mutex);
    for (auto it = g_tex_cache.begin(); it != g_tex_cache.end(); ) {
        if (it->first >= addr && it->first < addr + size) {
            it = g_tex_cache.erase(it);
        } else {
            ++it;
        }
    }
}

static uint32_t ps4_next_pow2(uint32_t v) {
    if (v <= 1U) return 1U;
    --v;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1U;
}

// Calcule l'encombrement d'une slice pour un niveau mip donne en elements (blocs BCn ou pixels).
static void ps4_mip_layout(uint32_t ew, uint32_t eh, uint32_t bpp_bits, uint32_t tile_mode,
                           uint32_t& aligned_ew, uint32_t& aligned_eh, uint64_t& slice_bytes) {
    const uint32_t bytes_per_elem = bpp_bits >> 3;
    if (tile_mode == 8 || tile_mode == 31) {
        aligned_ew = ew;
        aligned_eh = eh;
        const uint64_t raw = static_cast<uint64_t>(aligned_ew) * aligned_eh * bytes_per_elem;
        slice_bytes = (raw + 255ULL) & ~255ULL;
        return;
    }

    const bool is_macro = (tile_mode <= 4 || tile_mode == 6 || tile_mode == 7 ||
                           tile_mode == 10 || tile_mode == 12 ||
                           tile_mode == 14 || tile_mode == 15 || tile_mode == 17 || tile_mode == 18 ||
                           tile_mode == 20 || tile_mode == 21 || (tile_mode >= 23 && tile_mode <= 26));

    uint32_t macro_pitch = 0, macro_height = 0;
    if (is_macro) {
        const uint32_t sample_split = (tile_mode == 10 || tile_mode == 11 || tile_mode == 12 ||
                                       (tile_mode >= 14 && tile_mode <= 18)) ? 2U : 1U;
        const uint32_t tile_bytes_1x = bpp_bits * 8U;
        const uint32_t tile_split = std::min(1024U, std::max(256U, sample_split * tile_bytes_1x));
        const uint32_t tile_bytes = std::min(tile_split, tile_bytes_1x);
        uint32_t bank_h = 1, num_banks = 16, aspect = 2;
        if (tile_bytes <= 64U)       { bank_h = 4; num_banks = 16; aspect = 4; }
        else if (tile_bytes <= 128U) { bank_h = 2; num_banks = 16; aspect = 2; }
        else if (tile_bytes <= 512U) { bank_h = 1; num_banks = 16; aspect = 2; }
        else                         { bank_h = 1; num_banks = 8;  aspect = 1; }
        macro_pitch  = (8U * 1U * 8U) * aspect;
        macro_height = (8U * bank_h * num_banks) / aspect;
    }

    if (is_macro && ew >= macro_pitch && eh >= macro_height) {
        aligned_ew = (ew + macro_pitch - 1U) & ~(macro_pitch - 1U);
        aligned_eh = (eh + macro_height - 1U) & ~(macro_height - 1U);
    } else {
        aligned_ew = (ew + 7U) & ~7U;
        aligned_eh = (eh + 7U) & ~7U;
    }
    const uint64_t raw = static_cast<uint64_t>(aligned_ew) * aligned_eh * bytes_per_elem;
    slice_bytes = (raw + 255ULL) & ~255ULL;
}

bool GcnVm::untile_subresource(const uint32_t tsharp[8],
                               uint32_t mip,
                               uint32_t slice,
                               std::vector<uint8_t>& out_data,
                               uint32_t& out_w,
                               uint32_t& out_h,
                               uint32_t& out_row_pitch,
                               uint32_t& out_dfmt,
                               uint32_t& out_nfmt) {
    if (!tsharp) return false;
    const uint64_t base_addr = (static_cast<uint64_t>(tsharp[0]) << 8) |
                               (static_cast<uint64_t>(tsharp[1] & 0x3FU) << 40);
    const uint32_t dfmt      = (tsharp[1] >> 20) & 0x3FU;
    const uint32_t nfmt      = (tsharp[1] >> 26) & 0xFU;
    const uint32_t width     = (tsharp[2] & 0x3FFFU) + 1U;
    const uint32_t height    = ((tsharp[2] >> 14) & 0x3FFFU) + 1U;
    const uint32_t tile_mode = (tsharp[3] >> 20) & 0x1FU;
    const bool pow2_pad      = ((tsharp[3] >> 25) & 1U) != 0;
    const uint32_t ttype     = (tsharp[3] >> 28) & 0xFU;
    const uint32_t depth_t4  = (tsharp[4] & 0x1FFFU) + 1U;
    uint32_t pitch_t4        = ((tsharp[4] >> 13) & 0x3FFFU) + 1U;
    if (pitch_t4 < width) pitch_t4 = width;
    const uint32_t base_array = tsharp[5] & 0x1FFFU;
    const uint32_t last_array = (tsharp[5] >> 13) & 0x1FFFU;

    if (base_addr == 0 || width == 0 || height == 0 || width > 16384 || height > 16384 || mip > 15U) {
        return false;
    }

    uint32_t blk_w = 1U, blk_h = 1U, bpp = 0U;
    switch (dfmt) {
        case 19: case 35: case 38: blk_w = 4U; blk_h = 4U; bpp = 8U; break;                       // BC1 / BC4
        case 20: case 21: case 36: case 37: case 39: case 40: case 41:
            blk_w = 4U; blk_h = 4U; bpp = 16U; break;                                             // BC2/3/5/6H/7
        case 1: bpp = 1U; break;                                                                  // 8
        case 2: case 3: case 16: bpp = 2U; break;                                                 // 16 / 8_8 / 5_6_5
        case 4: case 5: case 7: case 8: case 9: case 10: bpp = 4U; break;                         // 32 / 16_16 / 10_11_11 / 10_10_10_2 / 8_8_8_8
        case 11: case 12: bpp = 8U; break;                                                        // 32_32 / 16_16_16_16
        case 14: bpp = 16U; break;                                                                // 32_32_32_32
        default: return false;
    }
    if (!gcn_is_valid_ptr(base_addr, bpp)) return false;

    const bool is_bc = (blk_w == 4U);
    uint32_t total_slices = 1U;
    uint32_t abs_slice = slice;
    if (ttype == 10U) {
        total_slices = depth_t4;
    } else if (ttype == 11U || ttype == 12U || ttype == 13U || ttype == 14U) {
        const uint32_t view_slices = (last_array >= base_array && last_array > 0)
                                         ? (last_array - base_array + 1U)
                                         : (ttype == 11U ? std::max(6U, depth_t4) : depth_t4);
        total_slices = std::max(view_slices, depth_t4);
        abs_slice = base_array + slice;
    }

    uint64_t mip_offset = 0;
    uint32_t mip_src_ew = 1U, mip_src_eh = 1U;
    uint64_t mip_slice_bytes = 0;
    for (uint32_t m = 0; m <= mip; ++m) {
        const uint32_t mw = std::max(1U, width >> m);
        const uint32_t mh = std::max(1U, height >> m);
        const uint32_t lw = (m == 0) ? (pow2_pad ? ps4_next_pow2(std::max(mw, pitch_t4)) : std::max(mw, pitch_t4))
                                     : (pow2_pad ? ps4_next_pow2(mw) : mw);
        const uint32_t lh = pow2_pad ? ps4_next_pow2(mh) : mh;
        const uint32_t ew = (lw + blk_w - 1U) / blk_w;
        const uint32_t eh = (lh + blk_h - 1U) / blk_h;
        uint32_t aew = 0, aeh = 0;
        uint64_t sbytes = 0;
        ps4_mip_layout(ew, eh, bpp * 8U, tile_mode, aew, aeh, sbytes);
        if (m == mip) {
            mip_src_ew = (tile_mode == 8 || tile_mode == 31) ? ew : aew;
            mip_src_eh = eh;
            mip_slice_bytes = sbytes;
        } else {
            const uint32_t m_slices = (ttype == 10U) ? std::max(1U, depth_t4 >> m) : total_slices;
            mip_offset += sbytes * m_slices;
        }
    }

    const uint32_t mw = std::max(1U, width >> mip);
    const uint32_t mh = std::max(1U, height >> mip);
    out_w = is_bc ? ((mw + 3U) & ~3U) : mw;
    out_h = is_bc ? ((mh + 3U) & ~3U) : mh;
    const uint32_t ew_out = is_bc ? (out_w >> 2) : out_w;
    const uint32_t eh_out = is_bc ? (out_h >> 2) : out_h;
    out_dfmt = dfmt;
    out_nfmt = nfmt;
    out_row_pitch = ew_out * bpp;
    out_data.assign(static_cast<size_t>(eh_out) * out_row_pitch, 0);

    const uint64_t slice_base = base_addr + mip_offset + static_cast<uint64_t>(abs_slice) * mip_slice_bytes;
    const bool range_ok = mip_slice_bytes > 0 && mip_slice_bytes < (1ULL << 31) &&
                          gcn_is_valid_ptr(slice_base, static_cast<size_t>(mip_slice_bytes));
    if (!range_ok && !gcn_is_valid_ptr(slice_base, bpp)) return false;

    for (uint32_t ey = 0; ey < eh_out; ++ey) {
        for (uint32_t ex = 0; ex < ew_out; ++ex) {
            const uint64_t ptr = slice_base + ps4_tiled_byte_offset(ex, ey, mip_src_ew, mip_src_eh, bpp * 8U, tile_mode);
            if (!range_ok && !gcn_is_valid_ptr(ptr, bpp)) continue;
            std::memcpy(&out_data[(static_cast<size_t>(ey) * ew_out + ex) * bpp],
                        reinterpret_cast<const void*>(ptr), bpp);
        }
    }
    return true;
}

bool GcnVm::untile_bc_texture(const uint32_t tsharp[8],
                              std::vector<uint8_t>& out_data,
                              uint32_t& out_w,
                              uint32_t& out_h,
                              uint32_t& out_dfmt,
                              uint32_t& out_nfmt,
                              uint32_t& out_row_pitch) {
    if (!tsharp) return false;
    const uint32_t dfmt = (tsharp[1] >> 20) & 0x3FU;
    const bool is_bc = (dfmt == 19 || dfmt == 20 || dfmt == 21 ||
                        dfmt == 35 || dfmt == 36 || dfmt == 37 ||
                        dfmt == 38 || dfmt == 39 || dfmt == 40 || dfmt == 41);
    if (!is_bc) return false;
    return untile_subresource(tsharp, 0U, 0U, out_data, out_w, out_h, out_row_pitch, out_dfmt, out_nfmt);
}

void GcnVm::sample_texture_2d(const uint32_t tsharp[8], float u, float v, float out_rgba[4]) {
    out_rgba[0] = out_rgba[1] = out_rgba[2] = 0.8f;
    out_rgba[3] = 1.0f;
    // Cache par thread du dernier T# echantillonne : avant, chaque echantillon rappelait
    // get_decoded_texture(), qui re-decodait TOUTE la texture pour les textures lineaires.
    struct SampleCache { uint32_t ts[8]; uint64_t gen; const uint32_t* px; uint32_t w, h; };
    static thread_local SampleCache s_sc{{}, 0, nullptr, 0, 0};
    const uint64_t gen = g_sample_generation.load(std::memory_order_relaxed);
    if (s_sc.gen != gen || std::memcmp(s_sc.ts, tsharp, 32) != 0) {
        s_sc.px = get_decoded_texture(tsharp, s_sc.w, s_sc.h);
        std::memcpy(s_sc.ts, tsharp, 32);
        s_sc.gen = gen;
    }
    const uint32_t* px = s_sc.px;
    const uint32_t w = s_sc.w, h = s_sc.h;
    if (!px || w == 0 || h == 0) return;

    u = u - std::floor(u);
    v = v - std::floor(v);
    float fx = u * w - 0.5f;
    float fy = v * h - 0.5f;
    int x0 = static_cast<int>(std::floor(fx));
    int y0 = static_cast<int>(std::floor(fy));
    int x1 = x0 + 1, y1 = y0 + 1;
    float ax = fx - x0, ay = fy - y0;
    auto wrap = [](int i, int n) { i %= n; return i < 0 ? i + n : i; };
    x0 = wrap(x0, static_cast<int>(w)); x1 = wrap(x1, static_cast<int>(w));
    y0 = wrap(y0, static_cast<int>(h)); y1 = wrap(y1, static_cast<int>(h));
    auto c00 = px[static_cast<size_t>(y0) * w + x0];
    auto c10 = px[static_cast<size_t>(y0) * w + x1];
    auto c01 = px[static_cast<size_t>(y1) * w + x0];
    auto c11 = px[static_cast<size_t>(y1) * w + x1];
    // Interpolation en flottant : (b - a) en uint32 debordait quand b < a (couleurs fausses)
    auto lerp8 = [](uint32_t a, uint32_t b, float t) {
        const float fa = static_cast<float>(a), fb = static_cast<float>(b);
        return static_cast<uint32_t>(std::clamp(fa + (fb - fa) * t + 0.5f, 0.0f, 255.0f));
    };
    auto ch = [](uint32_t c, int shift) { return (c >> shift) & 0xFFU; };
    uint32_t r = lerp8(lerp8(ch(c00,0), ch(c10,0), ax), lerp8(ch(c01,0), ch(c11,0), ax), ay);
    uint32_t g = lerp8(lerp8(ch(c00,8), ch(c10,8), ax), lerp8(ch(c01,8), ch(c11,8), ax), ay);
    uint32_t b = lerp8(lerp8(ch(c00,16), ch(c10,16), ax), lerp8(ch(c01,16), ch(c11,16), ax), ay);
    uint32_t a = lerp8(lerp8(ch(c00,24), ch(c10,24), ax), lerp8(ch(c01,24), ch(c11,24), ax), ay);
    out_rgba[0] = r / 255.0f;
    out_rgba[1] = g / 255.0f;
    out_rgba[2] = b / 255.0f;
    out_rgba[3] = a / 255.0f;
}

// =========================================================================
// Pré-compilateur / Cache de Shaders AMD GCN en bytecode plat
// =========================================================================
enum class GcnInstKind : uint8_t {
    UNKNOWN = 0,
    VOP1, VOP2, VOPC,
    SOP1, SOP2, SOPK, SOPC, SOPP,
    SMRD, VINTRP, VOP3, MUBUF, MIMG, EXP
};

struct PreDecodedInst {
    GcnInstKind kind = GcnInstKind::UNKNOWN;
    uint8_t  len_dw  = 1;
    uint16_t op      = 0;
    uint16_t dst     = 0;
    uint16_t src0    = 0;
    uint16_t src1    = 0;
    uint16_t src2    = 0;
    uint32_t raw0    = 0;
    uint32_t raw1    = 0;
};

struct CompiledShader {
    uint64_t base_pc = 0;
    bool has_store = false;
    std::vector<PreDecodedInst> insts; // Indexé par (pc - base_pc) / 4
};

static std::mutex g_shader_cache_mutex;
static std::unordered_map<uint64_t, CompiledShader> g_shader_cache;

static const CompiledShader* get_or_compile_shader(uint64_t entry_pc) {
    {
        std::lock_guard<std::mutex> lock(g_shader_cache_mutex);
        auto it = g_shader_cache.find(entry_pc);
        if (it != g_shader_cache.end()) return &it->second;
    }
    if (!gcn_is_valid_ptr(entry_pc, 8)) return nullptr;

    CompiledShader cs;
    cs.base_pc = entry_pc;
    cs.insts.reserve(256);

    uint32_t off_dw = 0;
    const uint32_t max_dw = 16384;
    while (off_dw < max_dw && gcn_is_valid_ptr(entry_pc + off_dw * 4ULL, 8)) {
        uint32_t inst = *reinterpret_cast<const uint32_t*>(entry_pc + off_dw * 4ULL);
        uint32_t lit  = *reinterpret_cast<const uint32_t*>(entry_pc + off_dw * 4ULL + 4ULL);

        PreDecodedInst di{};
        di.raw0 = inst;
        di.raw1 = lit;

        if ((inst & 0x80000000U) == 0) {
            uint32_t top7 = (inst >> 25) & 0x7FU;
            if (top7 == 0x3FU) {
                di.kind = GcnInstKind::VOP1;
                di.dst  = (inst >> 17) & 0xFFU;
                di.op   = (inst >> 9) & 0xFFU;
                di.src0 = inst & 0x1FFU;
                di.len_dw = (di.src0 == 255) ? 2 : 1;
            } else if (top7 == 0x3EU) {
                di.kind = GcnInstKind::VOPC;
                di.op   = (inst >> 17) & 0xFFU;
                di.src1 = (inst >> 9) & 0xFFU;
                di.src0 = inst & 0x1FFU;
                di.len_dw = (di.src0 == 255) ? 2 : 1;
            } else {
                di.kind = GcnInstKind::VOP2;
                di.op   = (inst >> 25) & 0x3FU;
                di.dst  = (inst >> 17) & 0xFFU;
                di.src1 = (inst >> 9) & 0xFFU;
                di.src0 = inst & 0x1FFU;
                di.len_dw = (di.src0 == 255 || di.op == 0x20 || di.op == 0x21) ? 2 : 1;
            }
        } else {
            uint32_t top9 = (inst >> 23) & 0x1FFU;
            uint32_t enc6 = (inst >> 26) & 0x3FU;
            if (top9 == 0x17FU) {
                di.kind = GcnInstKind::SOPP;
                di.op   = (inst >> 16) & 0x7FU;
                di.src0 = inst & 0xFFFFU;
                di.len_dw = 1;
            } else if (top9 == 0x17DU) {
                di.kind = GcnInstKind::SOP1;
                di.dst  = (inst >> 16) & 0x7FU;
                di.op   = (inst >> 8) & 0xFFU;
                di.src0 = inst & 0xFFU;
                di.len_dw = (di.src0 == 255) ? 2 : 1;
            } else if (top9 == 0x17EU) {
                di.kind = GcnInstKind::SOPC;
                di.op   = (inst >> 16) & 0x7FU;
                di.src1 = (inst >> 8) & 0xFFU;
                di.src0 = inst & 0xFFU;
                di.len_dw = (di.src0 == 255 || di.src1 == 255) ? 2 : 1;
            } else if (((inst >> 28) & 0xFU) == 0xBU) {
                di.kind = GcnInstKind::SOPK;
                di.op   = (inst >> 23) & 0x1FU;
                di.dst  = (inst >> 16) & 0x7FU;
                di.src0 = inst & 0xFFFFU;
                di.len_dw = 1;
            } else if (((inst >> 30) & 0x3U) == 2U) {
                di.kind = GcnInstKind::SOP2;
                di.op   = (inst >> 23) & 0x7FU;
                di.dst  = (inst >> 16) & 0x7FU;
                di.src1 = (inst >> 8) & 0xFFU;
                di.src0 = inst & 0xFFU;
                di.len_dw = (di.src0 == 255 || di.src1 == 255) ? 2 : 1;
            } else if (((inst >> 27) & 0x1FU) == 0x18U) {
                di.kind = GcnInstKind::SMRD;
                di.op   = (inst >> 22) & 0x1FU;
                di.dst  = (inst >> 15) & 0x7FU;
                di.src0 = ((inst >> 9) & 0x3FU) << 1;
                di.src1 = inst & 0x1FFU;
                di.len_dw = 1;
            } else if (enc6 == 0x32U) {
                di.kind = GcnInstKind::VINTRP;
                di.dst  = (inst >> 18) & 0xFFU;
                di.op   = (inst >> 16) & 0x3U;
                di.src0 = (inst >> 10) & 0x3FU;
                di.src1 = (inst >> 8) & 0x3U;
                di.len_dw = 1;
            } else if (enc6 == 0x34U) {
                di.kind = GcnInstKind::VOP3;
                di.op   = (inst >> 17) & 0x1FFU;
                di.dst  = inst & 0xFFU;
                di.src0 = lit & 0x1FFU;
                di.src1 = (lit >> 9) & 0x1FFU;
                di.src2 = (lit >> 18) & 0x1FFU;
                di.len_dw = 2;
            } else if (enc6 == 0x38U || enc6 == 0x3AU) {
                di.kind = GcnInstKind::MUBUF;
                di.len_dw = 2;
                if (enc6 == 0x3AU) {
                    const uint32_t mop = (inst >> 16) & 0x7U;
                    if (mop >= 4 && mop <= 7) cs.has_store = true;
                } else {
                    const uint32_t mop = (inst >> 18) & 0x7FU;
                    if ((mop >= 4 && mop <= 7) || (mop >= 28 && mop <= 31)) cs.has_store = true;
                }
            } else if (enc6 == 0x3CU) {
                di.kind = GcnInstKind::MIMG;
                di.len_dw = 2;
                const uint32_t mop = (inst >> 18) & 0x7FU;
                if (mop >= 8 && mop <= 11) cs.has_store = true; // IMAGE_STORE_*
            } else if (enc6 == 0x3EU) {
                di.kind = GcnInstKind::EXP;
                di.len_dw = 2;
            } else {
                di.kind = GcnInstKind::UNKNOWN;
                di.len_dw = 1;
            }
        }

        cs.insts.push_back(di);
        if (di.len_dw == 2) {
            cs.insts.push_back(PreDecodedInst{}); // Slot de padding pour alignement index
        }
        off_dw += di.len_dw;

        // Arrêter le pré-décodage à S_ENDPGM ou S_SETPC_B64 (retour Fetch Shader)
        if (di.kind == GcnInstKind::SOPP && di.op == 1) break;
        if (di.kind == GcnInstKind::SOP1 && di.op == 32) break;
    }

    std::lock_guard<std::mutex> lock(g_shader_cache_mutex);
    auto res = g_shader_cache.insert_or_assign(entry_pc, std::move(cs));
    return &res.first->second;
}

// =========================================================================
// Machine Virtuelle AMD GCN ISA (1 thread / invocation)
// =========================================================================

struct GcnThread {
    uint32_t sgpr[104]{};
    uint32_t vgpr[256]{};
    uint32_t scc = 0;
    uint64_t vcc = 0;
    uint64_t exec = 1; // 1 lane actif
    uint64_t pc = 0;

    // Export buffers
    bool is_ps = false;
    VsOutput* vs_out = nullptr;
    PsOutput* ps_out = nullptr;
    const float (*ps_params)[4] = nullptr;
    uint32_t ps_num_params = 0;

    // Cache 2 pages 4 Ko en ligne pour eviter gcn_is_valid_ptr a chaque lecture buffer/SMRD
    uint64_t pg_b[2]{};
    uint64_t pg_e[2]{};
    int      pg_next = 0;
    inline bool fast_valid_ptr(uint64_t addr, size_t size) {
        if ((addr >= pg_b[0] && addr + size <= pg_e[0]) ||
            (addr >= pg_b[1] && addr + size <= pg_e[1])) return true;
        const uint64_t p0 = addr & ~0xFFFULL;
        if (addr + size <= p0 + 0x1000ULL && gcn_is_valid_ptr(p0, 0x1000ULL)) {
            pg_b[pg_next] = p0;
            pg_e[pg_next] = p0 + 0x1000ULL;
            pg_next ^= 1;
            return true;
        }
        return gcn_is_valid_ptr(addr, size);
    }

    uint32_t read_src(uint32_t src, uint32_t literal, bool* used_lit = nullptr) const {
        if (src < 104) return sgpr[src];
        if (src == 106) return static_cast<uint32_t>(vcc & 0xFFFFFFFFULL);
        if (src == 107) return static_cast<uint32_t>(vcc >> 32);
        if (src == 124) return 0; // M0
        if (src == 126) return static_cast<uint32_t>(exec & 0xFFFFFFFFULL);
        if (src == 127) return static_cast<uint32_t>(exec >> 32);
        if (src == 128) return 0;
        if (src >= 129 && src <= 192) return src - 128;
        if (src >= 193 && src <= 208) return static_cast<uint32_t>(-static_cast<int32_t>(src - 192));
        if (src == 240) return f32_to_u32(0.5f);
        if (src == 241) return f32_to_u32(-0.5f);
        if (src == 242) return f32_to_u32(1.0f);
        if (src == 243) return f32_to_u32(-1.0f);
        if (src == 244) return f32_to_u32(2.0f);
        if (src == 245) return f32_to_u32(-2.0f);
        if (src == 246) return f32_to_u32(4.0f);
        if (src == 247) return f32_to_u32(-4.0f);
        if (src == 248) return f32_to_u32(0.15915494f); // 1/(2*pi)
        if (src == 251) return static_cast<uint32_t>(vcc & 1ULL);
        if (src == 252) return static_cast<uint32_t>(exec & 1ULL);
        if (src == 253) return scc;
        if (src == 255) {
            if (used_lit) *used_lit = true;
            return literal;
        }
        if (src >= 256 && src < 512) return vgpr[src - 256];
        return 0;
    }

    float read_fsrc(uint32_t src, uint32_t literal, bool abs_f = false, bool neg_f = false, bool* used_lit = nullptr) const {
        float f = u32_to_f32(read_src(src, literal, used_lit));
        if (abs_f) f = std::fabs(f);
        if (neg_f) f = -f;
        return f;
    }

    void write_sgpr(uint32_t dst, uint32_t val) {
        if (dst < 104) sgpr[dst] = val;
        else if (dst == 106) vcc = (vcc & 0xFFFFFFFF00000000ULL) | val;
        else if (dst == 107) vcc = (vcc & 0x00000000FFFFFFFFULL) | (static_cast<uint64_t>(val) << 32);
        else if (dst == 126) exec = (exec & 0xFFFFFFFF00000000ULL) | val;
        else if (dst == 127) exec = (exec & 0x00000000FFFFFFFFULL) | (static_cast<uint64_t>(val) << 32);
    }

    void write_sgpr64(uint32_t dst, uint64_t val) {
        write_sgpr(dst, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
        write_sgpr(dst + 1, static_cast<uint32_t>(val >> 32));
    }

    void exec_tbuffer_load(uint64_t base, uint32_t stride, uint32_t num_rec,
                           uint32_t dfmt, uint32_t nfmt, uint32_t vindex, uint32_t voffset,
                           uint32_t soffset, uint32_t vdata, uint32_t count) {
        uint64_t addr = base + static_cast<uint64_t>(vindex) * stride + voffset + soffset;
        if (trace_en) {
            std::cout << "[GCN_TBUF] base=0x" << std::hex << base << std::dec
                      << " stride=" << stride << " nrec=" << num_rec
                      << " dfmt=" << dfmt << " nfmt=" << nfmt
                      << " vidx=" << vindex << " voff=" << voffset << " soff=" << soffset
                      << " cnt=" << count << " addr=0x" << std::hex << addr << std::dec << "\n";
        }
        if (num_rec > 0 && vindex >= num_rec) {
            for (uint32_t c = 0; c < count; ++c) vgpr[(vdata + c) & 0xFF] = 0;
            return;
        }
        // Formats V# courants:
        // dfmt 14 = 32_32_32_32, 13 = 32_32_32, 11 = 32_32, 4 = 32, 10 = 8_8_8_8, 12 = 16_16_16_16
        if (dfmt == 10 /* 8_8_8_8 */) {
            if (fast_valid_ptr(addr, 4)) {
                const uint8_t* p = reinterpret_cast<const uint8_t*>(addr);
                for (uint32_t c = 0; c < count && c < 4; ++c) {
                    uint32_t out_v = 0;
                    if (nfmt == 4)      out_v = p[c];
                    else if (nfmt == 5) out_v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int8_t>(p[c])));
                    else if (nfmt == 2) out_v = f32_to_u32(static_cast<float>(p[c]));
                    else if (nfmt == 3) out_v = f32_to_u32(static_cast<float>(static_cast<int8_t>(p[c])));
                    else if (nfmt == 1) out_v = f32_to_u32(std::max(-1.0f, static_cast<int8_t>(p[c]) / 127.0f));
                    else                out_v = f32_to_u32(p[c] / 255.0f);
                    vgpr[(vdata + c) & 0xFF] = out_v;
                }
            }
            return;
        }
        if (dfmt == 12 /* 16_16_16_16 */ || dfmt == 5 /* 16_16 */ || dfmt == 2 /* 16 */) {
            uint32_t ncomp = (dfmt == 12) ? 4 : ((dfmt == 5) ? 2 : 1);
            if (fast_valid_ptr(addr, ncomp * 2)) {
                const uint16_t* p = reinterpret_cast<const uint16_t*>(addr);
                for (uint32_t c = 0; c < count && c < ncomp; ++c) {
                    uint32_t out_v = 0;
                    if (nfmt == 4)      out_v = p[c];
                    else if (nfmt == 5) out_v = static_cast<uint32_t>(static_cast<int32_t>(static_cast<int16_t>(p[c])));
                    else if (nfmt == 0) out_v = f32_to_u32(p[c] / 65535.0f);
                    else if (nfmt == 1) out_v = f32_to_u32(std::max(-1.0f, static_cast<int16_t>(p[c]) / 32767.0f));
                    else if (nfmt == 2) out_v = f32_to_u32(static_cast<float>(p[c]));
                    else if (nfmt == 3) out_v = f32_to_u32(static_cast<float>(static_cast<int16_t>(p[c])));
                    else                out_v = f32_to_u32(f16_to_f32(p[c]));
                    vgpr[(vdata + c) & 0xFF] = out_v;
                }
                for (uint32_t c = ncomp; c < count && c < 4; ++c) {
                    vgpr[(vdata + c) & 0xFF] = (c == 3) ? ((nfmt == 4 || nfmt == 5) ? 1U : f32_to_u32(1.0f)) : 0U;
                }
            }
            return;
        }
        // Formats 32-bit par canal : dfmt 14 = 32_32_32_32, 13 = 32_32_32, 11 = 32_32, 4 = 32
        uint32_t ncomp = (dfmt == 13) ? 3U : ((dfmt == 11) ? 2U : ((dfmt == 4) ? 1U : 4U));
        uint32_t nread = std::min(count, ncomp);
        if (fast_valid_ptr(addr, nread * 4)) {
            const uint32_t* p = reinterpret_cast<const uint32_t*>(addr);
            for (uint32_t c = 0; c < nread; ++c) {
                vgpr[(vdata + c) & 0xFF] = p[c];
            }
            for (uint32_t c = nread; c < count && c < 4; ++c) {
                vgpr[(vdata + c) & 0xFF] = (c == 3) ? ((nfmt == 4 || nfmt == 5) ? 1U : f32_to_u32(1.0f)) : 0U;
            }
        }
    }

    bool trace_en = false;
    void run(uint32_t max_steps = 16384) {
        const uint64_t code_lo = pc & ~0xFFFULL;
        const uint64_t code_hi = code_lo + 0x10000ULL;
        uint32_t step = 0;
        for (; step < max_steps; ++step) {
            if (pc < code_lo || pc >= code_hi) {
                if (!gcn_is_valid_ptr(pc, 8)) break;
            }
            uint32_t inst = *reinterpret_cast<const uint32_t*>(pc);
            uint32_t lit  = *reinterpret_cast<const uint32_t*>(pc + 4);
            if (trace_en && step < 120) {
                std::cout << "[GCN_TRC] step=" << step << " pc=0x" << std::hex << pc
                          << " inst=0x" << inst << " inst1=0x" << lit
                          << " v0=0x" << vgpr[0] << " v1=0x" << vgpr[1]
                          << " v2=0x" << vgpr[2] << " v3=0x" << vgpr[3]
                          << " scc=" << scc << " vcc=" << vcc << std::dec << "\n";
                if (step == 19) {
                    std::cout << "[GCN_TRC_V] v4..19:";
                    for (int k = 4; k < 20; ++k) std::cout << " v" << k << "=0x" << std::hex << vgpr[k];
                    std::cout << "\n[GCN_TRC_S] s16..31:";
                    for (int k = 16; k < 32; ++k) std::cout << " s" << k << "=0x" << std::hex << sgpr[k];
                    std::cout << std::dec << "\n";
                }
            }

            // --- VOP2 (bit 31 == 0, hors VOP1/VOPC) ---
            if ((inst & 0x80000000U) == 0) {
                uint32_t top7 = (inst >> 25) & 0x7FU;
                if (top7 == 0x3FU) {
                    // VOP1
                    uint32_t vdst = (inst >> 17) & 0xFFU;
                    uint32_t op   = (inst >> 9) & 0xFFU;
                    uint32_t src0 = inst & 0x1FFU;
                    bool used_lit = false;
                    uint32_t u0 = read_src(src0, lit, &used_lit);
                    float f0 = u32_to_f32(u0);
                    uint32_t res = u0;
                    switch (op) {
                        case 1: res = u0; break; // V_MOV_B32
                        case 5: res = f32_to_u32(static_cast<float>(static_cast<int32_t>(u0))); break; // V_CVT_F32_I32
                        case 6: res = f32_to_u32(static_cast<float>(u0)); break; // V_CVT_F32_U32
                        case 7: res = (f0 > 0.0f) ? static_cast<uint32_t>(f0) : 0U; break; // V_CVT_U32_F32
                        case 8: res = static_cast<uint32_t>(static_cast<int32_t>(f0)); break; // V_CVT_I32_F32
                        case 11: res = f32_to_u32(f16_to_f32(static_cast<uint16_t>(u0 & 0xFFFFU))); break; // V_CVT_F32_F16
                        case 32: res = f32_to_u32(f0 - std::floor(f0)); break; // V_FRACT_F32
                        case 33: res = f32_to_u32(std::trunc(f0)); break; // V_TRUNC_F32
                        case 34: res = f32_to_u32(std::ceil(f0)); break; // V_CEIL_F32
                        case 35: res = f32_to_u32(std::round(f0)); break; // V_RNDNE_F32
                        case 36: res = f32_to_u32(std::floor(f0)); break; // V_FLOOR_F32
                        case 37: res = f32_to_u32(std::exp2(f0)); break; // V_EXP_F32
                        case 39: res = f32_to_u32(f0 > 0.0f ? std::log2(f0) : -1000.0f); break; // V_LOG_F32
                        case 42: res = f32_to_u32(f0 != 0.0f ? 1.0f / f0 : 0.0f); break; // V_RCP_F32
                        case 46: res = f32_to_u32(f0 > 0.0f ? 1.0f / std::sqrt(f0) : 0.0f); break; // V_RSQ_F32
                        case 51: res = f32_to_u32(f0 >= 0.0f ? std::sqrt(f0) : 0.0f); break; // V_SQRT_F32
                        case 53: res = f32_to_u32(std::sin(f0 * 6.2831853f)); break; // V_SIN_F32
                        case 54: res = f32_to_u32(std::cos(f0 * 6.2831853f)); break; // V_COS_F32
                        case 55: res = ~u0; break; // V_NOT_B32
                        default: break;
                    }
                    if (exec & 1ULL) vgpr[vdst] = res;
                    pc += used_lit ? 8 : 4;
                    continue;
                }
                if (top7 == 0x3EU) {
                    // VOPC
                    uint32_t op    = (inst >> 17) & 0xFFU;
                    uint32_t vsrc1 = (inst >> 9) & 0xFFU;
                    uint32_t src0  = inst & 0x1FFU;
                    bool used_lit = false;
                    uint32_t u0 = read_src(src0, lit, &used_lit);
                    uint32_t u1 = vgpr[vsrc1];
                    float f0 = u32_to_f32(u0), f1 = u32_to_f32(u1);
                    uint32_t cmp_op = op & 0xFU;
                    bool is_int = (op >= 0x80);
                    bool cond = false;
                    if (!is_int) {
                        switch (cmp_op) {
                            case 1: cond = f0 < f1; break;
                            case 2: cond = f0 == f1; break;
                            case 3: cond = f0 <= f1; break;
                            case 4: cond = f0 > f1; break;
                            case 5: cond = f0 != f1; break;
                            case 6: cond = f0 >= f1; break;
                            default: cond = false; break;
                        }
                    } else {
                        int32_t i0 = static_cast<int32_t>(u0), i1 = static_cast<int32_t>(u1);
                        switch (cmp_op) {
                            case 1: cond = i0 < i1; break;
                            case 2: cond = i0 == i1; break;
                            case 3: cond = i0 <= i1; break;
                            case 4: cond = i0 > i1; break;
                            case 5: cond = i0 != i1; break;
                            case 6: cond = i0 >= i1; break;
                            default: cond = false; break;
                        }
                    }
                    vcc = cond ? 1ULL : 0ULL;
                    pc += used_lit ? 8 : 4;
                    continue;
                }
                // VOP2
                uint32_t op    = (inst >> 25) & 0x3FU;
                uint32_t vdst  = (inst >> 17) & 0xFFU;
                uint32_t vsrc1 = (inst >> 9) & 0xFFU;
                uint32_t src0  = inst & 0x1FFU;
                bool used_lit  = (op == 0x20 || op == 0x21); // V_MADMK_F32 / V_MADAK_F32
                uint32_t u0 = read_src(src0, lit, &used_lit);
                uint32_t u1 = vgpr[vsrc1];
                float f0 = u32_to_f32(u0), f1 = u32_to_f32(u1);
                uint32_t res = u0;
                switch (op) {
                    case 0x00: res = (vcc & 1ULL) ? u1 : u0; break; // V_CNDMASK_B32
                    case 0x03: res = f32_to_u32(f0 + f1); break; // V_ADD_F32
                    case 0x04: res = f32_to_u32(f0 - f1); break; // V_SUB_F32
                    case 0x05: res = f32_to_u32(f1 - f0); break; // V_SUBREV_F32
                    case 0x08: res = f32_to_u32(f0 * f1); break; // V_MUL_F32
                    case 0x09: res = f32_to_u32(static_cast<float>(static_cast<int32_t>(u0 & 0xFFFFFF)) * static_cast<float>(static_cast<int32_t>(u1 & 0xFFFFFF))); break;
                    case 0x0D: res = f32_to_u32(std::min(f0, f1)); break; // V_MIN_F32
                    case 0x0E: res = f32_to_u32(std::max(f0, f1)); break; // V_MAX_F32
                    case 0x16: res = u1 >> (u0 & 31U); break; // V_LSHRREV_B32
                    case 0x18: res = static_cast<uint32_t>(static_cast<int32_t>(u1) >> (u0 & 31U)); break; // V_ASHRREV_I32
                    case 0x1A: res = u1 << (u0 & 31U); break; // V_LSHLREV_B32
                    case 0x1B: res = u0 & u1; break; // V_AND_B32
                    case 0x1C: res = u0 | u1; break; // V_OR_B32
                    case 0x1D: res = u0 ^ u1; break; // V_XOR_B32
                    case 0x1F: res = f32_to_u32(f0 * f1 + u32_to_f32(vgpr[vdst])); break; // V_MAC_F32
                    case 0x20: res = f32_to_u32(f0 * u32_to_f32(lit) + f1); break; // V_MADMK_F32
                    case 0x21: res = f32_to_u32(f0 * f1 + u32_to_f32(lit)); break; // V_MADAK_F32
                    case 0x25: res = u0 + u1; break; // V_ADD_I32
                    case 0x26: res = u0 - u1; break; // V_SUB_I32
                    case 0x27: res = u1 - u0; break; // V_SUBREV_I32
                    default: break;
                }
                if (exec & 1ULL) vgpr[vdst] = res;
                pc += used_lit ? 8 : 4;
                continue;
            }

            // --- Scalar / 64-bit instructions (bit 31 == 1) ---
            uint32_t top9 = (inst >> 23) & 0x1FFU;
            if (top9 == 0x17FU) {
                // SOPP
                uint32_t op = (inst >> 16) & 0x7FU;
                int16_t simm = static_cast<int16_t>(inst & 0xFFFFU);
                if (op == 1) break; // S_ENDPGM
                if (op == 2) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_BRANCH
                if (op == 4 && scc == 0) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_CBRANCH_SCC0
                if (op == 5 && scc != 0) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_CBRANCH_SCC1
                if (op == 6 && vcc == 0) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_CBRANCH_VCCZ
                if (op == 7 && vcc != 0) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_CBRANCH_VCCNZ
                if (op == 8 && exec == 0) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_CBRANCH_EXECZ
                if (op == 9 && exec != 0) { pc += 4 + static_cast<int64_t>(simm) * 4; continue; } // S_CBRANCH_EXECNZ
                pc += 4;
                continue;
            }
            if (top9 == 0x17DU) {
                // SOP1
                uint32_t sdst  = (inst >> 16) & 0x7FU;
                uint32_t op    = (inst >> 8) & 0xFFU;
                uint32_t ssrc0 = inst & 0xFFU;
                bool used_lit = false;
                if (op == 3) { // S_MOV_B32
                    write_sgpr(sdst, read_src(ssrc0, lit, &used_lit));
                } else if (op == 4) { // S_MOV_B64
                    uint64_t v = read_src(ssrc0, lit, &used_lit) |
                                 (static_cast<uint64_t>(read_src(ssrc0 + 1, lit)) << 32);
                    write_sgpr64(sdst, v);
                } else if (op == 31) { // S_GETPC_B64
                    write_sgpr64(sdst, pc + 4);
                } else if (op == 7) { // S_NOT_B32
                    uint32_t r = ~read_src(ssrc0, lit, &used_lit);
                    write_sgpr(sdst, r);
                    scc = (r != 0) ? 1 : 0;
                } else if (op == 8) { // S_NOT_B64
                    uint64_t v = ~(read_src(ssrc0, lit, &used_lit) |
                                   (static_cast<uint64_t>(read_src(ssrc0 + 1, lit)) << 32));
                    write_sgpr64(sdst, v);
                    scc = (v != 0) ? 1 : 0;
                } else if (op == 33) { // S_SWAPPC_B64
                    uint64_t target = read_src(ssrc0, lit) |
                                      (static_cast<uint64_t>(read_src(ssrc0 + 1, lit)) << 32);
                    write_sgpr64(sdst, pc + 4);
                    pc = target;
                    continue;
                } else if (op == 32) { // S_SETPC_B64
                    uint64_t target = read_src(ssrc0, lit) |
                                      (static_cast<uint64_t>(read_src(ssrc0 + 1, lit)) << 32);
                    pc = target;
                    continue;
                } else if (op == 36) { // S_AND_SAVEEXEC_B64
                    uint64_t v = read_src(ssrc0, lit) | (static_cast<uint64_t>(read_src(ssrc0 + 1, lit)) << 32);
                    write_sgpr64(sdst, exec);
                    exec &= v;
                    scc = (exec != 0) ? 1 : 0;
                }
                pc += used_lit ? 8 : 4;
                continue;
            }
            if (top9 == 0x17EU) {
                // SOPC
                uint32_t op    = (inst >> 16) & 0x7FU;
                uint32_t ssrc1 = (inst >> 8) & 0xFFU;
                uint32_t ssrc0 = inst & 0xFFU;
                bool used_lit = false;
                uint32_t u0 = read_src(ssrc0, lit, &used_lit);
                uint32_t u1 = read_src(ssrc1, lit, &used_lit);
                int32_t i0 = static_cast<int32_t>(u0), i1 = static_cast<int32_t>(u1);
                switch (op) {
                    case 0: scc = (i0 == i1); break;
                    case 1: scc = (i0 != i1); break;
                    case 2: scc = (i0 > i1); break;
                    case 3: scc = (i0 >= i1); break;
                    case 4: scc = (i0 < i1); break;
                    case 5: scc = (i0 <= i1); break;
                    case 6: scc = (u0 == u1); break;
                    case 7: scc = (u0 != u1); break;
                    case 8: scc = (u0 > u1); break;
                    case 9: scc = (u0 >= u1); break;
                    case 10: scc = (u0 < u1); break;
                    case 11: scc = (u0 <= u1); break;
                    default: break;
                }
                pc += used_lit ? 8 : 4;
                continue;
            }
            if (((inst >> 28) & 0xFU) == 0xBU) {
                // SOPK
                uint32_t op   = (inst >> 23) & 0x1FU;
                uint32_t sdst = (inst >> 16) & 0x7FU;
                int16_t imm   = static_cast<int16_t>(inst & 0xFFFFU);
                if (op == 0) { // S_MOVK_I32
                    write_sgpr(sdst, static_cast<uint32_t>(static_cast<int32_t>(imm)));
                } else if (op == 15) { // FIX #3 : S_ADDK_I32 (met a jour SCC)
                    int32_t res = static_cast<int32_t>(sgpr[sdst]) + imm;
                    write_sgpr(sdst, static_cast<uint32_t>(res));
                    scc = (res != 0) ? 1 : 0;
                } else if (op == 16) { // FIX #3 : S_MULK_I32 (met a jour SCC)
                    int32_t res = static_cast<int32_t>(sgpr[sdst]) * imm;
                    write_sgpr(sdst, static_cast<uint32_t>(res));
                    scc = (res != 0) ? 1 : 0;
                }
                pc += 4;
                continue;
            }
            if (((inst >> 30) & 0x3U) == 2U) {
                // SOP2
                uint32_t op    = (inst >> 23) & 0x7FU;
                uint32_t sdst  = (inst >> 16) & 0x7FU;
                uint32_t ssrc1 = (inst >> 8) & 0xFFU;
                uint32_t ssrc0 = inst & 0xFFU;
                bool used_lit = false;
                uint32_t u0 = read_src(ssrc0, lit, &used_lit);
                uint32_t u1 = read_src(ssrc1, lit, &used_lit);
                uint32_t res = u0;
                switch (op) {
                    case 0: res = u0 + u1; scc = (res < u0); break;
                    case 1: res = u0 - u1; scc = (u0 < u1); break;
                    case 2: res = static_cast<uint32_t>(static_cast<int32_t>(u0) + static_cast<int32_t>(u1)); break;
                    case 3: res = static_cast<uint32_t>(static_cast<int32_t>(u0) - static_cast<int32_t>(u1)); break;
                    case 4: {
                        uint64_t sum = static_cast<uint64_t>(u0) + u1 + (scc & 1U);
                        res = static_cast<uint32_t>(sum);
                        scc = (sum >> 32) ? 1 : 0;
                        break;
                    }
                    case 5: {
                        uint32_t borrow = scc & 1U;
                        res = u0 - u1 - borrow;
                        scc = (static_cast<uint64_t>(u0) < static_cast<uint64_t>(u1) + borrow) ? 1 : 0;
                        break;
                    }
                    case 14: res = u0 & u1; scc = (res != 0); break;
                    case 16: res = u0 | u1; scc = (res != 0); break;
                    case 18: res = u0 ^ u1; scc = (res != 0); break;
                    case 20: res = u0 & ~u1; scc = (res != 0); break;
                    case 22: res = u0 | ~u1; scc = (res != 0); break;
                    case 24: res = ~(u0 & u1); scc = (res != 0); break;
                    case 26: res = ~(u0 | u1); scc = (res != 0); break;
                    case 28: res = ~(u0 ^ u1); scc = (res != 0); break;
                    case 15: case 17: case 19: case 21: case 23: case 25: case 27: case 29: {
                        auto hi32 = [&](uint32_t s) -> uint32_t {
                            if (s < 103 || s == 106 || s == 126) return read_src(s + 1, lit);
                            return (s >= 193 && s <= 208) ? 0xFFFFFFFFU : 0U;
                        };
                        uint64_t a = u0 | (static_cast<uint64_t>(hi32(ssrc0)) << 32);
                        uint64_t b = u1 | (static_cast<uint64_t>(hi32(ssrc1)) << 32);
                        uint64_t r64 = 0;
                        if (op == 15) r64 = a & b;
                        else if (op == 17) r64 = a | b;
                        else if (op == 19) r64 = a ^ b;
                        else if (op == 21) r64 = a & ~b;
                        else if (op == 23) r64 = a | ~b;
                        else if (op == 25) r64 = ~(a & b);
                        else if (op == 27) r64 = ~(a | b);
                        else r64 = ~(a ^ b);
                        write_sgpr64(sdst, r64);
                        scc = (r64 != 0) ? 1 : 0;
                        pc += used_lit ? 8 : 4;
                        continue;
                    }
                    case 30: res = u0 << (u1 & 31U); break;
                    case 32: res = u0 >> (u1 & 31U); break;
                    case 34: res = static_cast<uint32_t>(static_cast<int32_t>(u0) >> (u1 & 31U)); break;
                    case 38: res = u0 * u1; break;
                    default: break;
                }
                write_sgpr(sdst, res);
                pc += used_lit ? 8 : 4;
                continue;
            }
            if (((inst >> 27) & 0x1FU) == 0x18U) {
                // SMRD
                uint32_t op     = (inst >> 22) & 0x1FU;
                uint32_t sdst   = (inst >> 15) & 0x7FU;
                uint32_t sbase  = ((inst >> 9) & 0x3FU) << 1;
                uint32_t imm    = (inst >> 8) & 1U;
                uint32_t offset = inst & 0xFFU;
                uint64_t byte_off = imm ? (static_cast<uint64_t>(offset) * 4ULL) : sgpr[offset & 0x7FU];

                uint32_t dwords = 1;
                bool is_buf = (op >= 8 && op <= 12);
                if (op == 0 || op == 8) dwords = 1;
                else if (op == 1 || op == 9) dwords = 2;
                else if (op == 2 || op == 10) dwords = 4;
                else if (op == 3 || op == 11) dwords = 8;
                else if (op == 4 || op == 12) dwords = 16;

                uint64_t base = 0;
                if (is_buf) {
                    // V# : BASE_ADDRESS_HI sur 12 bits (bits 16+ = STRIDE / swizzle)
                    base = static_cast<uint64_t>(sgpr[sbase]) |
                           (static_cast<uint64_t>(sgpr[sbase + 1] & 0xFFFU) << 32);
                } else {
                    base = static_cast<uint64_t>(sgpr[sbase]) |
                           (static_cast<uint64_t>(sgpr[sbase + 1]) << 32);
                }
                uint64_t addr = base + byte_off;
                if (fast_valid_ptr(addr, dwords * 4)) {
                    const uint32_t* p = reinterpret_cast<const uint32_t*>(addr);
                    for (uint32_t d = 0; d < dwords && (sdst + d) < 104; ++d) {
                        sgpr[sdst + d] = p[d];
                    }
                }
                pc += 4;
                continue;
            }
            if (((inst >> 26) & 0x3FU) == 0x32U) {
                // VINTRP (32-bit)
                uint32_t vdst = (inst >> 18) & 0xFFU;
                uint32_t op   = (inst >> 16) & 0x3U;
                uint32_t attr = (inst >> 10) & 0x3FU;
                uint32_t chan = (inst >> 8) & 0x3U;
                if (op == 1 || op == 2) { // P2 ou MOV -> ecrire directement la valeur interpolee
                    float val = (ps_params && attr < ps_num_params) ? ps_params[attr][chan] : 0.0f;
                    vgpr[vdst] = f32_to_u32(val);
                }
                pc += 4;
                continue;
            }

            // --- Instructions 64-bit (inst0 = inst, inst1 = lit) ---
            uint32_t enc6 = (inst >> 26) & 0x3FU;
            uint32_t inst1 = lit;
            if (enc6 == 0x34U) {
                // VOP3
                uint32_t op   = (inst >> 17) & 0x1FFU;
                uint32_t vdst = inst & 0xFFU;
                uint32_t abs_m = (inst >> 8) & 0x7U;
                uint32_t clamp = (inst >> 11) & 0x1U;
                uint32_t s0 = inst1 & 0x1FFU;
                uint32_t s1 = (inst1 >> 9) & 0x1FFU;
                uint32_t s2 = (inst1 >> 18) & 0x1FFU;
                uint32_t neg_m = (inst1 >> 29) & 0x7U;

                auto farg = [&](uint32_t s, int idx) -> float {
                    return read_fsrc(s, 0, (abs_m >> idx) & 1, (neg_m >> idx) & 1);
                };

                if (op < 256) {
                    // VOPC encode en VOP3 (ecrit un masque 64-bit dans sdst = vdst & 0x7F)
                    uint32_t cmp_op = op & 0xFU;
                    bool is_int = (op >= 0x80 && op < 0xC0) || (op >= 0xC0);
                    bool cond = false;
                    if (!is_int) {
                        float f0 = farg(s0, 0), f1 = farg(s1, 1);
                        switch (cmp_op) {
                            case 1: cond = f0 < f1; break;
                            case 2: cond = f0 == f1; break;
                            case 3: cond = f0 <= f1; break;
                            case 4: cond = f0 > f1; break;
                            case 5: cond = f0 != f1; break;
                            case 6: cond = f0 >= f1; break;
                            case 7: cond = !std::isnan(f0) && !std::isnan(f1); break;
                            case 8: cond = std::isnan(f0) || std::isnan(f1); break;
                            case 9: cond = !(f0 >= f1); break;
                            case 10: cond = !(f0 > f1); break;
                            case 11: cond = !(f0 <= f1); break;
                            case 12: cond = !(f0 < f1); break;
                            case 13: cond = !(f0 < f1); break;
                            case 14: cond = !(f0 == f1); break;
                            case 15: cond = true; break;
                            default: cond = false; break;
                        }
                    } else {
                        int32_t i0 = static_cast<int32_t>(read_src(s0, 0));
                        int32_t i1 = static_cast<int32_t>(read_src(s1, 0));
                        switch (cmp_op) {
                            case 1: cond = i0 < i1; break;
                            case 2: cond = i0 == i1; break;
                            case 3: cond = i0 <= i1; break;
                            case 4: cond = i0 > i1; break;
                            case 5: cond = i0 != i1; break;
                            case 6: cond = i0 >= i1; break;
                            default: cond = false; break;
                        }
                    }
                    write_sgpr64(vdst & 0x7FU, cond ? 1ULL : 0ULL);
                } else if (op >= 256 && op < 320) {
                    // VOP2 en VOP3
                    uint32_t v2 = op - 256;
                    uint32_t u0 = read_src(s0, 0), u1 = read_src(s1, 0);
                    float f0 = farg(s0, 0), f1 = farg(s1, 1);
                    uint32_t res = u0;
                    if (v2 == 0) res = (read_src(s2, 0) & 1U) ? u1 : u0;
                    else if (v2 == 3) res = f32_to_u32(f0 + f1);
                    else if (v2 == 4) res = f32_to_u32(f0 - f1);
                    else if (v2 == 5) res = f32_to_u32(f1 - f0);
                    else if (v2 == 8) res = f32_to_u32(f0 * f1);
                    else if (v2 == 13) res = f32_to_u32(std::min(f0, f1));
                    else if (v2 == 14) res = f32_to_u32(std::max(f0, f1));
                    else if (v2 == 15) res = static_cast<uint32_t>(std::min(static_cast<int32_t>(u0), static_cast<int32_t>(u1)));
                    else if (v2 == 16) res = static_cast<uint32_t>(std::max(static_cast<int32_t>(u0), static_cast<int32_t>(u1)));
                    else if (v2 == 17) res = std::min(u0, u1);
                    else if (v2 == 18) res = std::max(u0, u1);
                    else if (v2 == 21) res = u0 >> (u1 & 31U);
                    else if (v2 == 22) res = u1 >> (u0 & 31U);
                    else if (v2 == 23) res = static_cast<uint32_t>(static_cast<int32_t>(u0) >> (u1 & 31U));
                    else if (v2 == 24) res = static_cast<uint32_t>(static_cast<int32_t>(u1) >> (u0 & 31U));
                    else if (v2 == 25) res = u0 << (u1 & 31U);
                    else if (v2 == 26) res = u1 << (u0 & 31U);
                    else if (v2 == 27) res = u0 & u1;
                    else if (v2 == 28) res = u0 | u1;
                    else if (v2 == 29) res = u0 ^ u1;
                    else if (v2 == 31) res = f32_to_u32(f0 * f1 + u32_to_f32(vgpr[vdst]));
                    else if (v2 == 37) res = u0 + u1;
                    else if (v2 == 38) res = u0 - u1;
                    else if (v2 == 39) res = u1 - u0;
                    if (clamp) {
                        float fc = std::clamp(u32_to_f32(res), 0.0f, 1.0f);
                        res = f32_to_u32(fc);
                    }
                    vgpr[vdst] = res;
                } else if (op >= 320 && op < 384) {
                    // VOP3 purs
                    float f0 = farg(s0, 0), f1 = farg(s1, 1), f2 = farg(s2, 2);
                    float fres = 0.0f;
                    bool is_f = true;
                    uint32_t ures = 0;
                    if (op == 320 || op == 321 || op == 352) fres = f0 * f1 + f2;
                    else if (op == 322) { // V_MAD_I32_I24
                        int32_t a = static_cast<int32_t>(read_src(s0, 0) << 8) >> 8;
                        int32_t b = static_cast<int32_t>(read_src(s1, 0) << 8) >> 8;
                        int32_t c = static_cast<int32_t>(read_src(s2, 0));
                        ures = static_cast<uint32_t>(a * b + c);
                        is_f = false;
                    } else if (op == 323) { // V_MAD_U32_U24
                        uint32_t a = read_src(s0, 0) & 0xFFFFFFU;
                        uint32_t b = read_src(s1, 0) & 0xFFFFFFU;
                        uint32_t c = read_src(s2, 0);
                        ures = a * b + c;
                        is_f = false;
                    } else if (op == 328) { // V_BFE_U32
                        uint32_t val = read_src(s0, 0);
                        uint32_t off = read_src(s1, 0) & 31U;
                        uint32_t wid = read_src(s2, 0) & 31U;
                        ures = (wid == 0) ? 0U : ((wid >= 32) ? (val >> off) : ((val >> off) & ((1U << wid) - 1U)));
                        is_f = false;
                    } else if (op == 329) { // V_BFE_I32
                        int32_t val = static_cast<int32_t>(read_src(s0, 0));
                        uint32_t off = read_src(s1, 0) & 31U;
                        uint32_t wid = read_src(s2, 0) & 31U;
                        if (wid == 0) ures = 0;
                        else {
                            uint32_t sh = 32U - wid;
                            ures = static_cast<uint32_t>((val << (sh - off)) >> sh);
                        }
                        is_f = false;
                    } else if (op == 330) { // V_BFI_B32
                        uint32_t m = read_src(s0, 0), a = read_src(s1, 0), b = read_src(s2, 0);
                        ures = (m & a) | (~m & b);
                        is_f = false;
                    } else if (op == 333) fres = std::min({f0, f1, f2});
                    else if (op == 334) fres = std::max({f0, f1, f2});
                    else if (op == 335) fres = std::max(std::min(f0, f1), std::min(std::max(f0, f1), f2));
                    else if (op == 361) { // V_MUL_LO_U32
                        ures = read_src(s0, 0) * read_src(s1, 0);
                        is_f = false;
                    } else if (op == 362) { // V_MUL_HI_U32
                        uint64_t p = static_cast<uint64_t>(read_src(s0, 0)) * read_src(s1, 0);
                        ures = static_cast<uint32_t>(p >> 32);
                        is_f = false;
                    }
                    if (is_f) {
                        if (clamp) fres = std::clamp(fres, 0.0f, 1.0f);
                        vgpr[vdst] = f32_to_u32(fres);
                    } else {
                        vgpr[vdst] = ures;
                    }
                } else if (op >= 384) {
                    uint32_t v1 = op - 384;
                    uint32_t u0 = read_src(s0, 0);
                    float f0 = farg(s0, 0);
                    bool is_f = true;
                    float fres = f0;
                    uint32_t ures = u0;
                    if (v1 == 1) { ures = u0; is_f = false; }
                    else if (v1 == 5) fres = static_cast<float>(static_cast<int32_t>(u0));
                    else if (v1 == 6) fres = static_cast<float>(u0);
                    else if (v1 == 7) { ures = static_cast<uint32_t>(std::max(0.0f, f0)); is_f = false; }
                    else if (v1 == 8) { ures = static_cast<uint32_t>(static_cast<int32_t>(f0)); is_f = false; }
                    else if (v1 == 32) fres = f0 - std::floor(f0);
                    else if (v1 == 36) fres = std::floor(f0);
                    else if (v1 == 42) fres = (f0 != 0.0f) ? 1.0f / f0 : 0.0f;
                    else if (v1 == 46) fres = (f0 > 0.0f) ? 1.0f / std::sqrt(f0) : 0.0f;
                    else if (v1 == 51) fres = (f0 >= 0.0f) ? std::sqrt(f0) : 0.0f;
                    else if (v1 == 55) { ures = ~u0; is_f = false; }
                    if (is_f) {
                        if (clamp) fres = std::clamp(fres, 0.0f, 1.0f);
                        vgpr[vdst] = f32_to_u32(fres);
                    } else {
                        vgpr[vdst] = ures;
                    }
                }
                pc += 8;
                continue;
            }
            if (enc6 == 0x38U || enc6 == 0x3AU) {
                // MUBUF (0x38) / MTBUF (0x3A)
                uint32_t offset  = inst & 0xFFFU;
                bool     offen   = (inst >> 12) & 1U;
                bool     idxen   = (inst >> 13) & 1U;
                uint32_t vaddr   = inst1 & 0xFFU;
                uint32_t vdata   = (inst1 >> 8) & 0xFFU;
                uint32_t srsrc   = ((inst1 >> 16) & 0x1FU) << 2;
                uint32_t soff    = (inst1 >> 24) & 0xFFU;

                uint32_t op = (enc6 == 0x3AU) ? ((inst >> 16) & 0x7U) : ((inst >> 18) & 0x7FU);
                uint32_t dfmt = (enc6 == 0x3AU) ? ((inst >> 19) & 0xFU) : ((sgpr[srsrc + 3] >> 15) & 0xFU);
                uint32_t nfmt = (enc6 == 0x3AU) ? ((inst >> 23) & 0x7U) : ((sgpr[srsrc + 3] >> 12) & 0x7U);
                bool is_store = false;
                uint32_t count = 4;
                if (enc6 == 0x3AU) {
                    if (op <= 3) count = op + 1;
                    else if (op >= 4 && op <= 7) { count = op - 3; is_store = true; }
                    else count = 4;
                } else {
                    if (op <= 3) count = op + 1;
                    else if (op >= 4 && op <= 7) { count = op - 3; is_store = true; }
                    else if (op >= 12 && op <= 15) { count = op - 11; dfmt = 14; }
                    else if (op >= 28 && op <= 31) { count = op - 27; is_store = true; }
                }

                uint64_t base = static_cast<uint64_t>(sgpr[srsrc]) |
                                (static_cast<uint64_t>(sgpr[srsrc + 1] & 0xFFFU) << 32);
                uint32_t stride = (sgpr[srsrc + 1] >> 16) & 0x3FFFU;
                uint32_t nrec   = sgpr[srsrc + 2];

                uint32_t vindex = idxen ? vgpr[vaddr] : 0;
                uint32_t voff   = offen ? vgpr[(vaddr + (idxen ? 1 : 0)) & 0xFF] : 0;
                uint32_t s_off  = read_src(soff, 0);
                if (is_store) {
                    if (base != 0 && !(stride > 0 && nrec > 0 && vindex >= nrec)) {
                        uint64_t addr = base + static_cast<uint64_t>(vindex) * stride +
                                        static_cast<uint64_t>(offset) + static_cast<uint64_t>(voff) +
                                        static_cast<uint64_t>(s_off);
                        if (gcn_is_writable_ptr(addr, static_cast<size_t>(count) * 4U)) {
                            note_cs_write(addr, addr + static_cast<uint64_t>(count) * 4U);
                            auto* dst = reinterpret_cast<uint32_t*>(addr);
                            for (uint32_t i = 0; i < count; ++i) {
                                dst[i] = vgpr[(vdata + i) & 0xFFU];
                            }
                        }
                    }
                } else {
                    exec_tbuffer_load(base, stride, nrec, dfmt, nfmt, vindex, offset + voff, s_off, vdata, count);
                }
                pc += 8;
                continue;
            }
            if (enc6 == 0x3CU) {
                // MIMG (IMAGE_SAMPLE / IMAGE_LOAD)
                uint32_t dmask = (inst >> 8) & 0xFU;
                uint32_t vaddr = inst1 & 0xFFU;
                uint32_t vdata = (inst1 >> 8) & 0xFFU;
                uint32_t srsrc = ((inst1 >> 16) & 0x1FU) << 2;

                float u = u32_to_f32(vgpr[vaddr]);
                float v = u32_to_f32(vgpr[(vaddr + 1) & 0xFF]);
                float rgba[4]{};
                GcnVm::sample_texture_2d(&sgpr[srsrc], u, v, rgba);

                uint32_t reg_idx = 0;
                for (int c = 0; c < 4; ++c) {
                    if (dmask & (1U << c)) {
                        vgpr[(vdata + reg_idx) & 0xFF] = f32_to_u32(rgba[c]);
                        ++reg_idx;
                    }
                }
                pc += 8;
                continue;
            }
            if (enc6 == 0x3EU) {
                // EXP
                uint32_t en     = inst & 0xFU;
                uint32_t target = (inst >> 4) & 0x3FU;
                bool     compr  = (inst >> 10) & 1U;
                bool     done   = (inst >> 11) & 1U;
                uint32_t vs0 = inst1 & 0xFFU;
                uint32_t vs1 = (inst1 >> 8) & 0xFFU;
                uint32_t vs2 = (inst1 >> 16) & 0xFFU;
                uint32_t vs3 = (inst1 >> 24) & 0xFFU;

                float vals[4] = {0.0f, 0.0f, 0.0f, 1.0f};
                if (compr) {
                    uint32_t a = vgpr[vs0], b = vgpr[vs1];
                    vals[0] = f16_to_f32(static_cast<uint16_t>(a & 0xFFFFU));
                    vals[1] = f16_to_f32(static_cast<uint16_t>(a >> 16));
                    vals[2] = f16_to_f32(static_cast<uint16_t>(b & 0xFFFFU));
                    vals[3] = f16_to_f32(static_cast<uint16_t>(b >> 16));
                } else {
                    if (en & 1) vals[0] = u32_to_f32(vgpr[vs0]);
                    if (en & 2) vals[1] = u32_to_f32(vgpr[vs1]);
                    if (en & 4) vals[2] = u32_to_f32(vgpr[vs2]);
                    if (en & 8) vals[3] = u32_to_f32(vgpr[vs3]);
                }

                if (!is_ps && vs_out) {
                    if (target == 12) { // POS0
                        std::memcpy(vs_out->pos, vals, 16);
                    } else if (target >= 32 && target < 64) { // FIX #4 : PARAM0..31
                        std::memcpy(vs_out->params[target - 32], vals, 16);
                    }
                } else if (is_ps && ps_out) {
                    if (target == 0) { // MRT0
                        std::memcpy(ps_out->color, vals, 16);
                        ps_out->exported = true;
                    }
                }
                // "done" marque le dernier export de SON type : un VS exporte souvent la position
                // (done) AVANT les parametres -> continuer jusqu'a S_ENDPGM pour les VS.
                if (done && (is_ps || target >= 32)) break;
                pc += 8;
                continue;
            }

            // Instruction non reconnue -> avancer de 4 octets
            {
                static std::mutex s_unk_mtx;
                static std::unordered_map<uint32_t, uint32_t> s_unk_seen;
                if (s_unk_seen.size() < 64) {
                    std::lock_guard<std::mutex> lk(s_unk_mtx);
                    if (s_unk_seen.size() < 64 && s_unk_seen.emplace(inst, 1).second) {
                        std::cout << "[GCN_VM] Unknown " << (is_ps ? "PS" : "VS")
                                  << " instr @ 0x" << std::hex << pc
                                  << " : inst=0x" << inst << std::dec << "\n";
                    }
                }
            }
            pc += 4;
        }
    }
};

// =========================================================================
// Pool de threads pour les dispatchs compute (un dispatch a la fois)
// =========================================================================
namespace {
class ComputePool {
public:
    static ComputePool& get() {
        static ComputePool* s_pool = new ComputePool(); // jamais detruit : threads detaches
        return *s_pool;
    }

    void parallel_for(uint32_t total, const std::function<void(uint32_t, uint32_t)>& fn) {
        if (m_workers == 0) { fn(0, total); return; }
        std::lock_guard<std::mutex> run_lk(m_run_mtx);
        const uint32_t chunk = std::max<uint32_t>(64U, total / ((m_workers + 1U) * 8U));
        {
            std::lock_guard<std::mutex> lk(m_mtx);
            m_fn = &fn;
            m_total = total;
            m_chunk = chunk;
            m_next.store(0, std::memory_order_relaxed);
            m_busy = m_workers;
            ++m_job_id;
        }
        m_cv.notify_all();
        work();
        std::unique_lock<std::mutex> lk(m_mtx);
        m_done_cv.wait(lk, [&]() { return m_busy == 0; });
        m_fn = nullptr;
    }

private:
    ComputePool() {
        unsigned n = std::thread::hardware_concurrency();
        n = (n > 1) ? (n - 1) : 0;
        n = std::min(n, 15U);
        m_workers = n;
        for (unsigned i = 0; i < n; ++i) {
            std::thread([this]() { loop(); }).detach();
        }
    }

    void work() {
        for (;;) {
            const uint32_t b = m_next.fetch_add(m_chunk, std::memory_order_relaxed);
            if (b >= m_total) break;
            (*m_fn)(b, std::min(b + m_chunk, m_total));
        }
    }

    void loop() {
        uint64_t seen = 0;
        for (;;) {
            {
                std::unique_lock<std::mutex> lk(m_mtx);
                m_cv.wait(lk, [&]() { return m_job_id != seen; });
                seen = m_job_id;
            }
            work();
            std::lock_guard<std::mutex> lk(m_mtx);
            if (--m_busy == 0) m_done_cv.notify_all();
        }
    }

    unsigned m_workers = 0;
    std::mutex m_run_mtx;
    std::mutex m_mtx;
    std::condition_variable m_cv;
    std::condition_variable m_done_cv;
    const std::function<void(uint32_t, uint32_t)>* m_fn = nullptr;
    uint32_t m_total = 0;
    uint32_t m_chunk = 64;
    std::atomic<uint32_t> m_next{0};
    unsigned m_busy = 0;
    uint64_t m_job_id = 0;
};
} // namespace

void gpu_parallel_for(uint32_t total, const std::function<void(uint32_t, uint32_t)>& fn) {
    if (total == 0) return;
    ComputePool::get().parallel_for(total, fn);
}

template <typename Fn>
static void compute_pool_parallel_for(uint32_t total, Fn& fn) {
    std::function<void(uint32_t, uint32_t)> f = [&fn](uint32_t b, uint32_t e) { fn(b, e); };
    ComputePool::get().parallel_for(total, f);
}

void GcnVm::trace_compute_shader(const GpuState& state, uint64_t cs_pc) {
    const CompiledShader* cs = get_or_compile_shader(cs_pc);
    if (!cs || !cs->has_store) return;
    GcnThread th;
    th.pc = cs_pc;
    th.is_ps = false;
    th.trace_en = true;
    for (int i = 0; i < 16; ++i) th.sgpr[i] = state.sh_regs[SH_SPI_SHADER_USER_DATA_CS0 + i];
    th.run(80);
}

void GcnVm::run_compute_shader(const GpuState& state,
                               uint64_t cs_pc,
                               uint32_t tg_x,
                               uint32_t tg_y,
                               uint32_t tg_z) {
    if (cs_pc == 0 || tg_x == 0 || tg_y == 0 || tg_z == 0) return;
    const CompiledShader* cs = get_or_compile_shader(cs_pc);

    uint32_t ntx = state.sh_regs[0x207] & 0xFFFFU;
    uint32_t nty = state.sh_regs[0x208] & 0xFFFFU;
    uint32_t ntz = state.sh_regs[0x209] & 0xFFFFU;
    if (ntx == 0 || ntx > 1024) ntx = 64;
    if (nty == 0 || nty > 1024) nty = 1;
    if (ntz == 0 || ntz > 1024) ntz = 1;

    uint32_t rsrc2 = state.sh_regs[0x213];
    uint32_t user_sgpr = (rsrc2 >> 1) & 0x1FU;
    if (user_sgpr == 0 || user_sgpr > 16) user_sgpr = 16;

    const uint64_t total64 = static_cast<uint64_t>(tg_x) * tg_y * tg_z * ntx * nty * ntz;
    static const bool s_trace_cs = std::getenv("ORBIS_TRACE_CS") != nullptr;
    if (s_trace_cs && cs) {
        static std::mutex s_cs_log_mtx;
        static std::unordered_set<uint64_t> s_cs_seen;
        std::lock_guard<std::mutex> lk(s_cs_log_mtx);
        if (s_cs_seen.insert(cs_pc).second) {
            uint32_t n_mubuf = 0, n_mimg = 0, n_ds = 0, n_bar = 0, n_br = 0;
            for (const auto& di : cs->insts) {
                if (di.len_dw == 0) continue;
                if (di.kind == GcnInstKind::MUBUF) ++n_mubuf;
                else if (di.kind == GcnInstKind::MIMG) ++n_mimg;
                else if (di.kind == GcnInstKind::SOPP && di.op == 10) ++n_bar;
                else if (di.kind == GcnInstKind::SOPP && (di.op >= 2 && di.op <= 9)) ++n_br;
                else if (di.kind == GcnInstKind::UNKNOWN && ((di.raw0 >> 26) & 0x3FU) == 0x36U) ++n_ds;
            }
            std::cout << "[CS_INFO] pc=0x" << std::hex << cs_pc << std::dec
                      << " tg=(" << tg_x << "," << tg_y << "," << tg_z << ")"
                      << " nt=(" << ntx << "," << nty << "," << ntz << ")"
                      << " total=" << total64 << " has_store=" << cs->has_store
                      << " insts=" << cs->insts.size()
                      << " mubuf=" << n_mubuf << " mimg=" << n_mimg
                      << " ds=" << n_ds << " bar=" << n_bar << " br=" << n_br << "\n";
        }
    }
    if (!cs || !cs->has_store) return;
    if (total64 > 4194304U) return; // Garde-fou anti-boucle infinie (chemin CPU, jusqu'a ~2048x2048)
    const uint32_t total_threads = static_cast<uint32_t>(total64);

    uint32_t user_regs[16];
    for (int i = 0; i < 16; ++i) user_regs[i] = state.sh_regs[SH_SPI_SHADER_USER_DATA_CS0 + i];
    g_sample_generation.fetch_add(1, std::memory_order_relaxed);

    const uint32_t per_group = ntx * nty * ntz;
    // Execute les invocations [begin, end) : index lineaire -> (groupe, thread local)
    auto run_range = [&](uint32_t begin, uint32_t end) {
        static thread_local GcnThread th;
        for (uint32_t idx = begin; idx < end; ++idx) {
            const uint32_t g  = idx / per_group;
            const uint32_t l  = idx % per_group;
            const uint32_t gx = g % tg_x;
            const uint32_t gy = (g / tg_x) % tg_y;
            const uint32_t gz = g / (tg_x * tg_y);
            const uint32_t lx = l % ntx;
            const uint32_t ly = (l / ntx) % nty;
            const uint32_t lz = l / (ntx * nty);
            th.pc = cs_pc;
            th.is_ps = false;
            th.vs_out = nullptr;
            th.ps_out = nullptr;
            th.scc = 0;
            th.vcc = 0;
            th.exec = 1;
            th.trace_en = false;
            std::memcpy(th.sgpr, user_regs, sizeof(user_regs));
            th.sgpr[user_sgpr] = gx;
            if (user_sgpr + 1 < 104) th.sgpr[user_sgpr + 1] = gy;
            if (user_sgpr + 2 < 104) th.sgpr[user_sgpr + 2] = gz;
            th.vgpr[0] = lx;
            th.vgpr[1] = ly;
            th.vgpr[2] = lz;
            th.run(4096);
        }
    };

    // Les invocations sont independantes (la VM n'emule ni LDS ni barrieres) : on les
    // repartit sur tous les coeurs. Avant, tout tournait sur un seul thread.
    if (total_threads < 64U) {
        run_range(0, total_threads);
        return;
    }
    compute_pool_parallel_for(total_threads, run_range);
}

VsOutput GcnVm::run_vertex_shader(const GpuState& state,
                                  uint64_t vs_pc,
                                  uint32_t vertex_id,
                                  uint32_t instance_id) {
    VsOutput out;
    static thread_local uint64_t s_last_vs_pc = 0;
    if (vs_pc != s_last_vs_pc) {
        if (!get_or_compile_shader(vs_pc)) return out;
        s_last_vs_pc = vs_pc;
    }

    static thread_local GcnThread th;
    th.pc = vs_pc;
    th.is_ps = false;
    th.vs_out = &out;
    th.scc = 0;
    th.vcc = 0;
    th.exec = 1;

    // Initialiser USER_DATA_VS (SGPR 0..15)
    for (int i = 0; i < 16; ++i) {
        th.sgpr[i] = state.sh_regs[SH_SPI_SHADER_USER_DATA_VS0 + i];
    }
    // VGPR0 = vertex_id, VGPR1 = instance_id
    th.vgpr[0] = vertex_id;
    th.vgpr[1] = instance_id;
    th.vgpr[2] = instance_id;

    th.trace_en = false;
    th.run(8192);
    th.trace_en = false;
    return out;
}

PsOutput GcnVm::run_pixel_shader(const GpuState& state,
                                 uint64_t ps_pc,
                                 const float params[16][4],
                                 uint32_t num_params,
                                 float frag_x,
                                 float frag_y) {
    PsOutput out;
    const CompiledShader* cs = get_or_compile_shader(ps_pc);
    if (!cs) return out;
    (void)cs;

    GcnThread th;
    th.pc = ps_pc;
    th.is_ps = true;
    th.ps_out = &out;
    th.ps_params = params;
    th.ps_num_params = num_params;

    for (int i = 0; i < 16; ++i) {
        th.sgpr[i] = state.sh_regs[SH_SPI_SHADER_USER_DATA_PS0 + i];
    }
    // M0 / VGPR init pour PS (coord écran dans v0/v1 si besoin, barycentriques dans v0..v1)
    th.vgpr[0] = f32_to_u32(frag_x);
    th.vgpr[1] = f32_to_u32(frag_y);
    th.vgpr[8] = f32_to_u32(frag_x);
    th.vgpr[9] = f32_to_u32(frag_y);

    th.run(2048);
    return out;
}

} // namespace Kernel
