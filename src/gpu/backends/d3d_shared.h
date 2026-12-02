#pragma once
// =========================================================================
// Elements communs aux backends Direct3D 11 et Direct3D 12 :
//  - shaders HLSL du pipeline "simple" (sommets D3D11Vertex) et VS passe-plat GCN
//  - rendu CPU du compteur FPS (overlay)
//  - ecriture BMP pour les dumps de frame / render targets
// =========================================================================
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace Kernel {
namespace d3d_shared {

inline constexpr const char* kLegacyHlsl = R"(
cbuffer DrawCB : register(b0) {
    uint hasTex;
    uint flags;
    uint dstSel;
    uint yuvMatrix;
};

struct VSIn {
    float4 pos  : POSITION;
    float2 uv   : TEXCOORD0;
    float4 col  : COLOR0;
    float3 norm : NORMAL0;
};

struct PSIn {
    float4 pos  : SV_POSITION;
    float2 uv   : TEXCOORD0;
    float4 col  : COLOR0;
    float3 norm : NORMAL0;
};

PSIn VSMain(VSIn input) {
    PSIn o;
    o.pos  = input.pos;
    o.uv   = input.uv;
    o.col  = input.col;
    o.norm = input.norm;
    return o;
}

Texture2D    g_tex  : register(t0);
Texture2D    g_tex2 : register(t1);
SamplerState g_samp : register(s0);

float swiz_chan(float4 v, uint sel) {
    if (sel == 0u) return 0.0;
    if (sel == 1u) return 1.0;
    if (sel == 4u) return v.r;
    if (sel == 5u) return v.g;
    if (sel == 6u) return v.b;
    if (sel == 7u) return v.a;
    return 1.0;
}

float4 PSMain(PSIn input) : SV_TARGET {
    if (hasTex == 2u) {
        float y = g_tex.Sample(g_samp, input.uv).r;
        float2 uv = g_tex2.Sample(g_samp, input.uv).rg;
        y  = (y - 16.0 / 255.0) * (255.0 / 219.0);
        uv = (uv - 128.0 / 255.0) * (255.0 / 224.0);
        float3 rgb;
        if (yuvMatrix == 1u) {
            rgb = float3(
                y + 1.5748 * uv.y,
                y - 0.187324 * uv.x - 0.468124 * uv.y,
                y + 1.8556 * uv.x
            );
        } else {
            rgb = float3(
                y + 1.402 * uv.y,
                y - 0.344136 * uv.x - 0.714136 * uv.y,
                y + 1.772 * uv.x
            );
        }
        return float4(saturate(rgb), 1.0) * input.col;
    }
    float4 c = input.col;
    if (hasTex != 0u) {
        float4 t = g_tex.Sample(g_samp, input.uv);
        if (hasTex == 3u) {
            if (dstSel == 0u) {
                t = float4(t.r, t.r, t.r, 1.0);
            } else {
                t = float4(
                    swiz_chan(t, dstSel & 7u),
                    swiz_chan(t, (dstSel >> 3) & 7u),
                    swiz_chan(t, (dstSel >> 6) & 7u),
                    swiz_chan(t, (dstSel >> 9) & 7u)
                );
            }
        }
        float4 col = ((flags & 2u) != 0u) ? float4(1.0, 1.0, 1.0, 1.0) : input.col;
        c = t * col;
        // FIX #2 : seuil alpha discard remonte a 0.1 (0.01 laissait passer les bords)
        if (((flags & 1u) != 0u) && c.a < 0.1) discard;
        if ((flags & 4u) != 0u) c.a = 1.0;
    }
    // FIX #1 : HLE lighting opt-in uniquement (flag 0x80000000 via ORBIS_HLE_LIGHTING=1)
    if ((flags & 0x80000000u) != 0u) {
        float nlen = dot(input.norm, input.norm);
        if (nlen > 0.01) {
            float3 N = input.norm * rsqrt(nlen);
            float3 L = normalize(float3(0.35, 0.85, -0.40));
            float3 V = normalize(float3(0.0, 0.45, -0.90));
            float3 H = normalize(L + V);
            float ndotl = saturate(dot(N, L));
            float hemi = 0.5 + 0.5 * N.y;
            float spec = pow(saturate(dot(N, H)), 28.0) * 0.22;
            float3 lit = lerp(float3(0.32, 0.34, 0.40), float3(0.60, 0.60, 0.63), hemi) + ndotl * float3(0.62, 0.60, 0.55);
            c.rgb = c.rgb * lit + spec;
        }
    }
    return c;
}
)";

// VS passe-plat du pipeline GCN : position clip + 16 attributs interpoles
inline constexpr const char* kGcnVsHlsl = R"(
struct VSIn  { float4 pos : POSITION; float4 a0 : ATTR0; float4 a1 : ATTR1; float4 a2 : ATTR2; float4 a3 : ATTR3;
               float4 a4 : ATTR4; float4 a5 : ATTR5; float4 a6 : ATTR6; float4 a7 : ATTR7;
               float4 a8 : ATTR8; float4 a9 : ATTR9; float4 a10 : ATTR10; float4 a11 : ATTR11;
               float4 a12 : ATTR12; float4 a13 : ATTR13; float4 a14 : ATTR14; float4 a15 : ATTR15; };
struct VSOut { float4 pos : SV_Position; float4 a0 : ATTR0; float4 a1 : ATTR1; float4 a2 : ATTR2; float4 a3 : ATTR3;
               float4 a4 : ATTR4; float4 a5 : ATTR5; float4 a6 : ATTR6; float4 a7 : ATTR7;
               float4 a8 : ATTR8; float4 a9 : ATTR9; float4 a10 : ATTR10; float4 a11 : ATTR11;
               float4 a12 : ATTR12; float4 a13 : ATTR13; float4 a14 : ATTR14; float4 a15 : ATTR15; };
VSOut VSMain(VSIn i) { VSOut o; o.pos = i.pos;
                       o.a0 = i.a0; o.a1 = i.a1; o.a2 = i.a2; o.a3 = i.a3;
                       o.a4 = i.a4; o.a5 = i.a5; o.a6 = i.a6; o.a7 = i.a7;
                       o.a8 = i.a8; o.a9 = i.a9; o.a10 = i.a10; o.a11 = i.a11;
                       o.a12 = i.a12; o.a13 = i.a13; o.a14 = i.a14; o.a15 = i.a15; return o; }
)";

// Dessine "FPS: xx" dans un buffer RGBA (police bitmap 5x7)
inline void render_fps_to_rgba(uint32_t* buf, int w, int h, uint32_t fps_x10) {
    std::fill_n(buf, static_cast<size_t>(w) * h, 0xCC101010U);
    char text[32];
    uint32_t whole = fps_x10 / 10, frac = fps_x10 % 10;
    if (whole >= 10) std::snprintf(text, sizeof(text), "FPS: %u", whole);
    else std::snprintf(text, sizeof(text), "FPS: %u.%u", whole, frac);

    auto get_glyph = [](char c, uint8_t rows[7]) {
        static const uint8_t G_EMPTY[7] = {0,0,0,0,0,0,0};
        static const uint8_t G_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
        static const uint8_t G_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
        static const uint8_t G_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
        static const uint8_t G_COLON[7] = {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
        static const uint8_t G_DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x06,0x06};
        static const uint8_t G_DIGITS[10][7] = {
            {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}, {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E},
            {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F}, {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E},
            {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}, {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E},
            {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E}, {0x1F,0x01,0x02,0x04,0x08,0x08,0x08},
            {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}, {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C},
        };
        const uint8_t* src = G_EMPTY;
        if (c == 'F') src = G_F; else if (c == 'P') src = G_P; else if (c == 'S') src = G_S;
        else if (c == ':') src = G_COLON; else if (c == '.') src = G_DOT;
        else if (c >= '0' && c <= '9') src = G_DIGITS[c - '0'];
        std::memcpy(rows, src, 7);
    };

    const int scale = 2, pad_x = 8, pad_y = 8;
    const int len = static_cast<int>(std::strlen(text));
    const uint32_t fg = 0xFF60FF20U;
    for (int i = 0; i < len; ++i) {
        uint8_t glyph[7];
        get_glyph(text[i], glyph);
        int gx0 = pad_x + i * (6 * scale);
        for (int row = 0; row < 7; ++row) {
            for (int col = 0; col < 5; ++col) {
                if (glyph[row] & (1 << (4 - col))) {
                    for (int sy = 0; sy < scale; ++sy) {
                        for (int sx = 0; sx < scale; ++sx) {
                            int px = gx0 + col * scale + sx;
                            int py = pad_y + row * scale + sy;
                            if (px >= 0 && py >= 0 && px < w && py < h) buf[py * w + px] = fg;
                        }
                    }
                }
            }
        }
    }
}

// Ecrit une image 32 bits (RGBA ou BGRA) en BMP 24 bits. false si le fichier n'a pas pu etre cree.
inline bool write_bmp_rgba(const char* path, uint32_t w, uint32_t h, const uint8_t* data,
                           size_t row_pitch, bool src_is_bgra) {
    FILE* fp = std::fopen(path, "wb");
    if (!fp) return false;
    const uint32_t rs = (w * 3 + 3) & ~3u, isz = rs * h;
    uint8_t hdr[54]{}; hdr[0] = 'B'; hdr[1] = 'M';
    uint32_t fsz = 54 + isz, o = 54, ih = 40; uint16_t pl = 1, bpp = 24;
    std::memcpy(hdr + 2, &fsz, 4); std::memcpy(hdr + 10, &o, 4); std::memcpy(hdr + 14, &ih, 4);
    std::memcpy(hdr + 18, &w, 4); std::memcpy(hdr + 22, &h, 4);
    std::memcpy(hdr + 26, &pl, 2); std::memcpy(hdr + 28, &bpp, 2); std::memcpy(hdr + 34, &isz, 4);
    std::fwrite(hdr, 1, 54, fp);
    std::vector<uint8_t> row(rs, 0);
    for (int y = static_cast<int>(h) - 1; y >= 0; --y) {
        const uint8_t* src = data + static_cast<size_t>(y) * row_pitch;
        for (uint32_t x = 0; x < w; ++x) {
            if (src_is_bgra) {
                row[x * 3 + 0] = src[x * 4 + 0]; row[x * 3 + 1] = src[x * 4 + 1]; row[x * 3 + 2] = src[x * 4 + 2];
            } else {
                row[x * 3 + 0] = src[x * 4 + 2]; row[x * 3 + 1] = src[x * 4 + 1]; row[x * 3 + 2] = src[x * 4 + 0];
            }
        }
        std::fwrite(row.data(), 1, rs, fp);
    }
    std::fclose(fp);
    return true;
}

} // namespace d3d_shared
} // namespace Kernel
