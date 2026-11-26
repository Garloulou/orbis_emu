#include "kernel/d3d11_backend.h"
#include "kernel/gcn_vm.h"
#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <new>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <d3dcompiler.h>

namespace Kernel {

namespace {
constexpr uint32_t CB_FLAG_ALPHA_DISCARD = 1u << 0;
constexpr uint32_t CB_FLAG_FORCE_WHITE   = 1u << 1;
constexpr uint32_t CB_FLAG_FORCE_OPAQUE  = 1u << 2;
constexpr uint32_t CB_FLAG_HLE_LIGHTING  = 1u << 31; // FIX lighting : opt-in
constexpr uint32_t MAX_D3D11_TEX_DIM     = 16384u;
constexpr size_t   MAX_FRAME_TEMP_SRVS   = 64;
} // namespace

static const char* g_hlsl_source = R"(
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

struct D3D11Backend::Impl {
    ID3D11Device*           device = nullptr;
    ID3D11DeviceContext*    ctx = nullptr;
    IDXGISwapChain*         swap_chain = nullptr;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3D11DepthStencilView* dsv = nullptr;

    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader*  ps = nullptr;
    ID3D11InputLayout*  layout = nullptr;
    ID3D11Buffer*       cb = nullptr;
    ID3D11Buffer*       vb = nullptr;
    uint32_t            vb_cap = 0;

    ID3D11RasterizerState*   rs_nocull = nullptr;
    ID3D11RasterizerState*   rs_cull_back_ccw = nullptr;
    ID3D11RasterizerState*   rs_cull_back_cw = nullptr;
    ID3D11RasterizerState*   rs_cull_front_ccw = nullptr;
    ID3D11RasterizerState*   rs_cull_front_cw = nullptr;
    ID3D11BlendState*        bs_opaque = nullptr;
    ID3D11BlendState*        bs_alpha = nullptr;
    ID3D11BlendState*        bs_nowrite = nullptr;
    ID3D11DepthStencilState* dss_off = nullptr;
    ID3D11DepthStencilState* dss_table[8][2] = {};
    ID3D11SamplerState*      sampler = nullptr;
    ID3D11SamplerState*      sampler_clamp = nullptr;

    struct CachedTex {
        ID3D11ShaderResourceView* srv = nullptr;
        uint32_t w = 0;
        uint32_t h = 0;
        uint32_t dfmt = 0;
        uint32_t tile = 0;
        bool     is_bc4_native = false;
    };
    std::unordered_map<uint64_t, CachedTex> tex_cache;
    std::unordered_map<uint32_t, ID3D11BlendState*> blend_cache;
    std::vector<ID3D11ShaderResourceView*> frame_temp_srvs;

    struct OffscreenRT {
        ID3D11Texture2D*          tex = nullptr;
        ID3D11RenderTargetView*   rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        ID3D11DepthStencilView*   dsv = nullptr;
        uint32_t w = 0, h = 0;
    };
    std::unordered_map<uint64_t, OffscreenRT> offscreen_rts;
    uint64_t active_rt_base = 0;
    uint32_t active_rt_w = 0;
    uint32_t active_rt_h = 0;

    ID3D11Texture2D*          fps_tex = nullptr;
    ID3D11ShaderResourceView* fps_srv = nullptr;
    uint32_t                  last_fps_x10 = 0xFFFFFFFFU;
    std::vector<uint32_t>     fps_buf;

    void push_frame_temp_srv(ID3D11ShaderResourceView* srv) {
        if (!srv) return;
        if (frame_temp_srvs.size() >= MAX_FRAME_TEMP_SRVS) {
            auto* old = frame_temp_srvs.front();
            frame_temp_srvs.erase(frame_temp_srvs.begin());
            if (old) old->Release();
        }
        frame_temp_srvs.push_back(srv);
    }

    bool ensure_vb(uint32_t needed_verts) {
        if (vb && needed_verts <= vb_cap) return true;
        constexpr uint64_t max_bytes = static_cast<uint64_t>(std::numeric_limits<UINT>::max());
        constexpr uint64_t max_verts = max_bytes / static_cast<uint64_t>(sizeof(D3D11Vertex));
        if (needed_verts == 0 || static_cast<uint64_t>(needed_verts) > max_verts) return false;

        if (vb) { vb->Release(); vb = nullptr; }
        vb_cap = 0;

        uint64_t new_cap64 = std::max<uint64_t>(needed_verts, 8192ULL);
        if (new_cap64 > max_verts) new_cap64 = max_verts;
        uint32_t new_cap = static_cast<uint32_t>(new_cap64);

        D3D11_BUFFER_DESC vbd{};
        vbd.ByteWidth = static_cast<UINT>(new_cap64 * sizeof(D3D11Vertex));
        vbd.Usage = D3D11_USAGE_DYNAMIC;
        vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
        vbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        if (FAILED(device->CreateBuffer(&vbd, nullptr, &vb)) || !vb) {
            vb = nullptr;
            return false;
        }
        vb_cap = new_cap;
        return true;
    }
};

D3D11Backend& D3D11Backend::instance() {
    static D3D11Backend s_inst;
    return s_inst;
}

D3D11Backend::~D3D11Backend() {
    shutdown();
}

bool D3D11Backend::initialize(void* hwnd, int width, int height) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (m_initialized.load(std::memory_order_relaxed)) return true;
    if (!hwnd || width <= 0 || height <= 0 ||
        static_cast<uint32_t>(width) > MAX_D3D11_TEX_DIM ||
        static_cast<uint32_t>(height) > MAX_D3D11_TEX_DIM) {
        return false;
    }

    m_width = width;
    m_height = height;
    m_impl = new (std::nothrow) Impl();
    if (!m_impl) return false;
    m_impl->active_rt_w = static_cast<uint32_t>(width);
    m_impl->active_rt_h = static_cast<uint32_t>(height);

    DXGI_SWAP_CHAIN_DESC scd{};
    scd.BufferCount = 2;
    scd.BufferDesc.Width = static_cast<UINT>(width);
    scd.BufferDesc.Height = static_cast<UINT>(height);
    scd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.OutputWindow = static_cast<HWND>(hwnd);
    scd.SampleDesc.Count = 1;
    scd.Windowed = TRUE;
    scd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;

    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(
        nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1,
        D3D11_SDK_VERSION, &scd, &m_impl->swap_chain, &m_impl->device, nullptr, &m_impl->ctx);
    if (FAILED(hr) || !m_impl->swap_chain || !m_impl->device || !m_impl->ctx) {
        std::cerr << "[D3D11] Echec D3D11CreateDeviceAndSwapChain (hr=0x" << std::hex << hr << std::dec << ")\n";
        shutdown_locked();
        return false;
    }

    ID3D11Texture2D* backbuf = nullptr;
    hr = m_impl->swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf));
    if (FAILED(hr) || !backbuf ||
        FAILED(m_impl->device->CreateRenderTargetView(backbuf, nullptr, &m_impl->rtv)) || !m_impl->rtv) {
        if (backbuf) backbuf->Release();
        std::cerr << "[D3D11] Echec creation RenderTargetView principal.\n";
        shutdown_locked();
        return false;
    }
    backbuf->Release();

    D3D11_TEXTURE2D_DESC dsd{};
    dsd.Width = static_cast<UINT>(width);
    dsd.Height = static_cast<UINT>(height);
    dsd.MipLevels = 1;
    dsd.ArraySize = 1;
    dsd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
    dsd.SampleDesc.Count = 1;
    dsd.Usage = D3D11_USAGE_DEFAULT;
    dsd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
    ID3D11Texture2D* ds_tex = nullptr;
    if (SUCCEEDED(m_impl->device->CreateTexture2D(&dsd, nullptr, &ds_tex)) && ds_tex) {
        m_impl->device->CreateDepthStencilView(ds_tex, nullptr, &m_impl->dsv);
        ds_tex->Release();
    }
    if (!m_impl->dsv) {
        std::cerr << "[D3D11] Echec creation DepthStencilView principal.\n";
        shutdown_locked();
        return false;
    }

    ID3DBlob* vs_blob = nullptr;
    ID3DBlob* ps_blob = nullptr;
    ID3DBlob* err_blob = nullptr;
    hr = D3DCompile(g_hlsl_source, std::strlen(g_hlsl_source), nullptr, nullptr, nullptr,
                    "VSMain", "vs_4_0", 0, 0, &vs_blob, &err_blob);
    if (FAILED(hr) || !vs_blob) {
        if (err_blob) {
            std::cerr << "[D3D11] VS Compile: " << static_cast<const char*>(err_blob->GetBufferPointer()) << "\n";
            err_blob->Release();
        }
        shutdown_locked();
        return false;
    }
    if (err_blob) { err_blob->Release(); err_blob = nullptr; }

    hr = D3DCompile(g_hlsl_source, std::strlen(g_hlsl_source), nullptr, nullptr, nullptr,
                    "PSMain", "ps_4_0", 0, 0, &ps_blob, &err_blob);
    if (FAILED(hr) || !ps_blob) {
        if (err_blob) {
            std::cerr << "[D3D11] PS Compile: " << static_cast<const char*>(err_blob->GetBufferPointer()) << "\n";
            err_blob->Release();
        }
        vs_blob->Release();
        shutdown_locked();
        return false;
    }
    if (err_blob) { err_blob->Release(); err_blob = nullptr; }

    HRESULT hr_vs = m_impl->device->CreateVertexShader(vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), nullptr, &m_impl->vs);
    HRESULT hr_ps = m_impl->device->CreatePixelShader(ps_blob->GetBufferPointer(), ps_blob->GetBufferSize(), nullptr, &m_impl->ps);

    D3D11_INPUT_ELEMENT_DESC ied[] = {
        {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(D3D11Vertex, x)),  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, static_cast<UINT>(offsetof(D3D11Vertex, u)),  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(D3D11Vertex, r)),  D3D11_INPUT_PER_VERTEX_DATA, 0},
        {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, static_cast<UINT>(offsetof(D3D11Vertex, nx)), D3D11_INPUT_PER_VERTEX_DATA, 0},
    };
    HRESULT hr_il = m_impl->device->CreateInputLayout(ied, 4, vs_blob->GetBufferPointer(), vs_blob->GetBufferSize(), &m_impl->layout);
    vs_blob->Release();
    ps_blob->Release();

    if (FAILED(hr_vs) || FAILED(hr_ps) || FAILED(hr_il) || !m_impl->vs || !m_impl->ps || !m_impl->layout) {
        std::cerr << "[D3D11] Echec creation shaders ou InputLayout.\n";
        shutdown_locked();
        return false;
    }

    D3D11_BUFFER_DESC cbd{};
    cbd.ByteWidth = 16;
    cbd.Usage = D3D11_USAGE_DYNAMIC;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(m_impl->device->CreateBuffer(&cbd, nullptr, &m_impl->cb)) || !m_impl->cb) {
        std::cerr << "[D3D11] Echec creation ConstantBuffer.\n";
        shutdown_locked();
        return false;
    }

    D3D11_RASTERIZER_DESC rd{};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.ScissorEnable = TRUE;
    m_impl->device->CreateRasterizerState(&rd, &m_impl->rs_nocull);
    rd.CullMode = D3D11_CULL_BACK;  rd.FrontCounterClockwise = TRUE;  m_impl->device->CreateRasterizerState(&rd, &m_impl->rs_cull_back_ccw);
    rd.CullMode = D3D11_CULL_BACK;  rd.FrontCounterClockwise = FALSE; m_impl->device->CreateRasterizerState(&rd, &m_impl->rs_cull_back_cw);
    rd.CullMode = D3D11_CULL_FRONT; rd.FrontCounterClockwise = TRUE;  m_impl->device->CreateRasterizerState(&rd, &m_impl->rs_cull_front_ccw);
    rd.CullMode = D3D11_CULL_FRONT; rd.FrontCounterClockwise = FALSE; m_impl->device->CreateRasterizerState(&rd, &m_impl->rs_cull_front_cw);

    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = FALSE;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    m_impl->device->CreateBlendState(&bd, &m_impl->bs_opaque);

    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA;
    bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    m_impl->device->CreateBlendState(&bd, &m_impl->bs_alpha);

    D3D11_BLEND_DESC bd_nw{};
    bd_nw.RenderTarget[0].BlendEnable = FALSE;
    bd_nw.RenderTarget[0].RenderTargetWriteMask = 0;
    m_impl->device->CreateBlendState(&bd_nw, &m_impl->bs_nowrite);

    auto make_dss = [&](bool en, bool wr, D3D11_COMPARISON_FUNC fn) {
        D3D11_DEPTH_STENCIL_DESC d{};
        d.DepthEnable = en ? TRUE : FALSE;
        d.DepthWriteMask = wr ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
        d.DepthFunc = fn;
        ID3D11DepthStencilState* out = nullptr;
        m_impl->device->CreateDepthStencilState(&d, &out);
        return out;
    };
    static const D3D11_COMPARISON_FUNC kGcnZFuncs[8] = {
        D3D11_COMPARISON_NEVER,
        D3D11_COMPARISON_LESS,
        D3D11_COMPARISON_EQUAL,
        D3D11_COMPARISON_LESS_EQUAL,
        D3D11_COMPARISON_GREATER,
        D3D11_COMPARISON_NOT_EQUAL,
        D3D11_COMPARISON_GREATER_EQUAL,
        D3D11_COMPARISON_ALWAYS
    };
    m_impl->dss_off = make_dss(false, false, D3D11_COMPARISON_ALWAYS);
    for (int f = 0; f < 8; ++f) {
        m_impl->dss_table[f][0] = make_dss(true, false, kGcnZFuncs[f]);
        m_impl->dss_table[f][1] = make_dss(true, true,  kGcnZFuncs[f]);
    }

    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_ANISOTROPIC;
    sd.MaxAnisotropy = 8;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    m_impl->device->CreateSamplerState(&sd, &m_impl->sampler);
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    m_impl->device->CreateSamplerState(&sd, &m_impl->sampler_clamp);

    D3D11_TEXTURE2D_DESC ftd{};
    ftd.Width = 192; ftd.Height = 36; ftd.MipLevels = 1; ftd.ArraySize = 1;
    ftd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ftd.SampleDesc.Count = 1;
    ftd.Usage = D3D11_USAGE_DEFAULT;
    ftd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (SUCCEEDED(m_impl->device->CreateTexture2D(&ftd, nullptr, &m_impl->fps_tex)) && m_impl->fps_tex) {
        m_impl->device->CreateShaderResourceView(m_impl->fps_tex, nullptr, &m_impl->fps_srv);
    }
    m_impl->fps_buf.resize(192 * 36, 0xCC101010U);

    m_initialized.store(true, std::memory_order_release);
    std::cout << "[D3D11] Backend GPU Direct3D 11 initialise (" << width << "x" << height << ").\n";
    return true;
}

void D3D11Backend::shutdown() {
    std::lock_guard<std::mutex> lock(m_mtx);
    shutdown_locked();
}

void D3D11Backend::shutdown_locked() {
    if (!m_impl) {
        m_initialized.store(false, std::memory_order_release);
        return;
    }
    for (auto* s : m_impl->frame_temp_srvs) if (s) s->Release();
    m_impl->frame_temp_srvs.clear();
    for (auto& kv : m_impl->tex_cache) if (kv.second.srv) kv.second.srv->Release();
    m_impl->tex_cache.clear();
    for (auto& kv : m_impl->blend_cache) if (kv.second) kv.second->Release();
    m_impl->blend_cache.clear();
    for (auto& kv : m_impl->offscreen_rts) {
        if (kv.second.dsv) kv.second.dsv->Release();
        if (kv.second.srv) kv.second.srv->Release();
        if (kv.second.rtv) kv.second.rtv->Release();
        if (kv.second.tex) kv.second.tex->Release();
    }
    m_impl->offscreen_rts.clear();

    auto rel = [](auto*& p) { if (p) { p->Release(); p = nullptr; } };
    rel(m_impl->fps_srv); rel(m_impl->fps_tex);
    rel(m_impl->sampler); rel(m_impl->sampler_clamp);
    rel(m_impl->dss_off);
    for (int f = 0; f < 8; ++f) {
        rel(m_impl->dss_table[f][0]);
        rel(m_impl->dss_table[f][1]);
    }
    rel(m_impl->bs_opaque); rel(m_impl->bs_alpha); rel(m_impl->bs_nowrite);
    rel(m_impl->rs_nocull); rel(m_impl->rs_cull_back_ccw); rel(m_impl->rs_cull_back_cw);
    rel(m_impl->rs_cull_front_ccw); rel(m_impl->rs_cull_front_cw);
    rel(m_impl->vb); rel(m_impl->cb); rel(m_impl->layout);
    rel(m_impl->ps); rel(m_impl->vs);
    rel(m_impl->dsv); rel(m_impl->rtv);
    rel(m_impl->swap_chain); rel(m_impl->ctx); rel(m_impl->device);

    delete m_impl;
    m_impl = nullptr;
    m_initialized.store(false, std::memory_order_release);
    m_has_gpu_draws.store(false, std::memory_order_release);
}

void D3D11Backend::set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;

    if (cb_base == 0 || width == 0 || height == 0) {
        m_impl->active_rt_base = 0;
        m_impl->active_rt_w = static_cast<uint32_t>(m_width);
        m_impl->active_rt_h = static_cast<uint32_t>(m_height);
        return;
    }
    if (width > MAX_D3D11_TEX_DIM || height > MAX_D3D11_TEX_DIM) {
        return;
    }

    auto tcit = m_impl->tex_cache.find(cb_base);
    if (tcit != m_impl->tex_cache.end()) {
        if (tcit->second.srv) tcit->second.srv->Release();
        m_impl->tex_cache.erase(tcit);
    }

    auto& rt = m_impl->offscreen_rts[cb_base];
    if (!rt.rtv || rt.w != width || rt.h != height) {
        if (rt.dsv) { rt.dsv->Release(); rt.dsv = nullptr; }
        if (rt.srv) { rt.srv->Release(); rt.srv = nullptr; }
        if (rt.rtv) { rt.rtv->Release(); rt.rtv = nullptr; }
        if (rt.tex) { rt.tex->Release(); rt.tex = nullptr; }
        rt.w = 0;
        rt.h = 0;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = width; td.Height = height; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(m_impl->device->CreateTexture2D(&td, nullptr, &rt.tex)) || !rt.tex ||
            FAILED(m_impl->device->CreateRenderTargetView(rt.tex, nullptr, &rt.rtv)) || !rt.rtv) {
            if (rt.rtv) { rt.rtv->Release(); rt.rtv = nullptr; }
            if (rt.tex) { rt.tex->Release(); rt.tex = nullptr; }
            m_impl->offscreen_rts.erase(cb_base);
            m_impl->active_rt_base = 0;
            m_impl->active_rt_w = static_cast<uint32_t>(m_width);
            m_impl->active_rt_h = static_cast<uint32_t>(m_height);
            return;
        }
        m_impl->device->CreateShaderResourceView(rt.tex, nullptr, &rt.srv);
        rt.w = width;
        rt.h = height;
        float zero_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        m_impl->ctx->ClearRenderTargetView(rt.rtv, zero_col);

        D3D11_TEXTURE2D_DESC dsd{};
        dsd.Width = width; dsd.Height = height; dsd.MipLevels = 1; dsd.ArraySize = 1;
        dsd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsd.SampleDesc.Count = 1;
        dsd.Usage = D3D11_USAGE_DEFAULT;
        dsd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
        ID3D11Texture2D* ds_tex = nullptr;
        if (SUCCEEDED(m_impl->device->CreateTexture2D(&dsd, nullptr, &ds_tex)) && ds_tex) {
            m_impl->device->CreateDepthStencilView(ds_tex, nullptr, &rt.dsv);
            ds_tex->Release();
            if (rt.dsv) {
                m_impl->ctx->ClearDepthStencilView(rt.dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
            }
        }
    }
    m_impl->active_rt_base = cb_base;
    m_impl->active_rt_w = width;
    m_impl->active_rt_h = height;
}

void D3D11Backend::clear(float r, float g, float b, float a, float clear_z) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    m_has_gpu_draws.store(true, std::memory_order_release);
    float col[4] = {r, g, b, a};
    ID3D11RenderTargetView* target_rtv = m_impl->rtv;
    ID3D11DepthStencilView* target_dsv = m_impl->dsv;
    if (m_impl->active_rt_base != 0) {
        auto it = m_impl->offscreen_rts.find(m_impl->active_rt_base);
        if (it != m_impl->offscreen_rts.end() && it->second.rtv) {
            target_rtv = it->second.rtv;
            target_dsv = it->second.dsv;
        }
    }
    if (target_rtv) m_impl->ctx->ClearRenderTargetView(target_rtv, col);
    if (target_dsv) m_impl->ctx->ClearDepthStencilView(target_dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, clear_z, 0);
}

void D3D11Backend::clear_depth(float clear_z) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    ID3D11DepthStencilView* target_dsv = m_impl->dsv;
    if (m_impl->active_rt_base != 0) {
        auto it = m_impl->offscreen_rts.find(m_impl->active_rt_base);
        if (it != m_impl->offscreen_rts.end() && it->second.dsv) {
            target_dsv = it->second.dsv;
        }
    }
    if (target_dsv) m_impl->ctx->ClearDepthStencilView(target_dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, clear_z, 0);
}
static D3D11_BLEND map_si_blend(uint32_t v, bool is_alpha) {
    D3D11_BLEND b = D3D11_BLEND_ONE;
    switch (v) {
        case 0:  b = D3D11_BLEND_ZERO; break;
        case 1:  b = D3D11_BLEND_ONE; break;
        case 2:  b = D3D11_BLEND_SRC_COLOR; break;
        case 3:  b = D3D11_BLEND_INV_SRC_COLOR; break;
        case 4:  b = D3D11_BLEND_SRC_ALPHA; break;
        case 5:  b = D3D11_BLEND_INV_SRC_ALPHA; break;
        case 6:  b = D3D11_BLEND_DEST_ALPHA; break;
        case 7:  b = D3D11_BLEND_INV_DEST_ALPHA; break;
        case 8:  b = D3D11_BLEND_DEST_COLOR; break;
        case 9:  b = D3D11_BLEND_INV_DEST_COLOR; break;
        case 10: b = D3D11_BLEND_SRC_ALPHA_SAT; break;
        case 13: b = D3D11_BLEND_BLEND_FACTOR; break;
        case 14: b = D3D11_BLEND_INV_BLEND_FACTOR; break;
        case 15: b = D3D11_BLEND_SRC1_COLOR; break;
        case 16: b = D3D11_BLEND_INV_SRC1_COLOR; break;
        case 17: b = D3D11_BLEND_SRC1_ALPHA; break;
        case 18: b = D3D11_BLEND_INV_SRC1_ALPHA; break;
        case 19: b = D3D11_BLEND_BLEND_FACTOR; break;
        case 20: b = D3D11_BLEND_INV_BLEND_FACTOR; break;
        default: b = D3D11_BLEND_ONE; break;
    }
    if (is_alpha) {
        if (b == D3D11_BLEND_SRC_COLOR) return D3D11_BLEND_SRC_ALPHA;
        if (b == D3D11_BLEND_INV_SRC_COLOR) return D3D11_BLEND_INV_SRC_ALPHA;
        if (b == D3D11_BLEND_DEST_COLOR) return D3D11_BLEND_DEST_ALPHA;
        if (b == D3D11_BLEND_INV_DEST_COLOR) return D3D11_BLEND_INV_DEST_ALPHA;
        if (b == D3D11_BLEND_SRC1_COLOR) return D3D11_BLEND_SRC1_ALPHA;
        if (b == D3D11_BLEND_INV_SRC1_COLOR) return D3D11_BLEND_INV_SRC1_ALPHA;
    }
    return b;
}

static D3D11_BLEND_OP map_si_blend_op(uint32_t v) {
    switch (v) {
        case 0: return D3D11_BLEND_OP_ADD;
        case 1: return D3D11_BLEND_OP_SUBTRACT;
        case 2: return D3D11_BLEND_OP_MIN;
        case 3: return D3D11_BLEND_OP_MAX;
        case 4: return D3D11_BLEND_OP_REV_SUBTRACT;
        default: return D3D11_BLEND_OP_ADD;
    }
}

void D3D11Backend::draw_triangles(const D3D11Vertex* verts,
                                  uint32_t vert_count,
                                  const uint32_t* tsharp,
                                  bool blend_en,
                                  bool z_test_en,
                                  bool z_write_en,
                                  uint32_t z_func,
                                  const uint32_t* tsharp_uv,
                                  uint32_t color_write_mask,
                                  const int* scissor_rect,
                                  uint32_t blend0_reg,
                                  uint32_t cull_mode) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || !verts || vert_count < 3) return;

    const bool c_front = (cull_mode & 1U) != 0;
    const bool c_back  = (cull_mode & 2U) != 0;
    const bool cw_face = (cull_mode & 4U) != 0;
    if (c_front && c_back) return;

    m_has_gpu_draws.store(true, std::memory_order_release);
    auto* ctx = m_impl->ctx;

    ID3D11RenderTargetView* target_rtv = m_impl->rtv;
    ID3D11DepthStencilView* target_dsv = m_impl->dsv;
    uint32_t vp_w = static_cast<uint32_t>(m_width);
    uint32_t vp_h = static_cast<uint32_t>(m_height);
    if (m_impl->active_rt_base != 0) {
        auto rtit = m_impl->offscreen_rts.find(m_impl->active_rt_base);
        if (rtit != m_impl->offscreen_rts.end() && rtit->second.rtv) {
            target_rtv = rtit->second.rtv;
            target_dsv = rtit->second.dsv;
            vp_w = rtit->second.w;
            vp_h = rtit->second.h;
        }
    }

    D3D11_RECT sc{ 0, 0, static_cast<LONG>(vp_w), static_cast<LONG>(vp_h) };
    if (scissor_rect) {
        sc.left   = std::clamp<LONG>(scissor_rect[0], 0, static_cast<LONG>(vp_w));
        sc.top    = std::clamp<LONG>(scissor_rect[1], 0, static_cast<LONG>(vp_h));
        sc.right  = std::clamp<LONG>(scissor_rect[2], sc.left, static_cast<LONG>(vp_w));
        sc.bottom = std::clamp<LONG>(scissor_rect[3], sc.top, static_cast<LONG>(vp_h));
        if (sc.right <= sc.left || sc.bottom <= sc.top) return;
    }

    if (!m_impl->ensure_vb(vert_count)) return;
    D3D11_MAPPED_SUBRESOURCE ms{};
    if (FAILED(ctx->Map(m_impl->vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return;
    std::memcpy(ms.pData, verts, static_cast<size_t>(vert_count) * sizeof(D3D11Vertex));
    ctx->Unmap(m_impl->vb, 0);

    bool srv_is_rt = false;
    bool srv_is_bc4 = false;

    auto resolve_srv = [&](const uint32_t* ts, bool* out_is_rt = nullptr, bool* out_is_bc4 = nullptr) -> ID3D11ShaderResourceView* {
        if (!ts) return nullptr;
        const uint64_t key = (static_cast<uint64_t>(ts[0]) << 8) |
                             (static_cast<uint64_t>(ts[1] & 0x3FU) << 40);
        if (key == 0) return nullptr;

        auto rtit = m_impl->offscreen_rts.find(key);
        if (rtit != m_impl->offscreen_rts.end()) {
            if (key == m_impl->active_rt_base) return nullptr;
            if (rtit->second.srv) {
                if (out_is_rt) *out_is_rt = true;
                return rtit->second.srv;
            }
        }

        const uint32_t dfmt_t  = (ts[1] >> 20) & 0x3FU;
        const uint32_t tile_t  = (ts[3] >> 20) & 0x1FU;
        const uint32_t w_t     = (ts[2] & 0x3FFFU) + 1U;
        const uint32_t h_t     = ((ts[2] >> 14) & 0x3FFFU) + 1U;
        uint32_t       pitch_t = ((ts[4] >> 13) & 0x3FFFU) + 1U;
        if (pitch_t < w_t) pitch_t = w_t;
        const bool is_dyn_yuv = (tsharp_uv != nullptr && (dfmt_t == 1 || dfmt_t == 3) && (tile_t == 8 || tile_t == 31));
        const bool is_dyn_tex = is_dyn_yuv || (dfmt_t == 16 && (tile_t == 8 || tile_t == 31));

        if (!is_dyn_tex) {
            auto it = m_impl->tex_cache.find(key);
            if (it != m_impl->tex_cache.end()) {
                const auto& c = it->second;
                if (c.w == w_t && c.h == h_t && c.dfmt == dfmt_t && c.tile == tile_t) {
                    if (out_is_bc4) *out_is_bc4 = c.is_bc4_native;
                    return c.srv;
                }
                if (c.srv) c.srv->Release();
                m_impl->tex_cache.erase(it);
            }
        }

        ID3D11ShaderResourceView* out_srv = nullptr;
        const size_t yuv_bpp = (dfmt_t == 1) ? 1U : 2U;
        const size_t yuv_bytes = static_cast<size_t>(pitch_t) * yuv_bpp * static_cast<size_t>(h_t);

        if (is_dyn_yuv &&
            w_t <= MAX_D3D11_TEX_DIM && h_t <= MAX_D3D11_TEX_DIM &&
            gcn_is_valid_ptr(key, yuv_bytes)) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = w_t; td.Height = h_t; td.MipLevels = 1; td.ArraySize = 1;
            td.Format = (dfmt_t == 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = D3D11_USAGE_IMMUTABLE;
            td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{};
            init.pSysMem = reinterpret_cast<const void*>(key);
            init.SysMemPitch = static_cast<UINT>(static_cast<size_t>(pitch_t) * yuv_bpp);
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(m_impl->device->CreateTexture2D(&td, &init, &tex)) && tex) {
                m_impl->device->CreateShaderResourceView(tex, nullptr, &out_srv);
                tex->Release();
                if (out_srv) {
                    m_impl->push_frame_temp_srv(out_srv);
                    return out_srv;
                }
            }
        }

        uint32_t tw = 0, th = 0, dfmt = 0, nfmt = 0, row_pitch = 0;
        if (!is_dyn_yuv) {
            std::vector<uint8_t> bc_data;
            if (GcnVm::untile_bc_texture(ts, bc_data, tw, th, dfmt, nfmt, row_pitch)) {
                DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
                if (dfmt == 19 || dfmt == 35)      fmt = DXGI_FORMAT_BC1_UNORM;
                else if (dfmt == 20 || dfmt == 36) fmt = DXGI_FORMAT_BC2_UNORM;
                else if (dfmt == 21 || dfmt == 37) fmt = DXGI_FORMAT_BC3_UNORM;
                else if (dfmt == 38)               fmt = DXGI_FORMAT_BC4_UNORM;
                else if (dfmt == 39)               fmt = DXGI_FORMAT_BC5_UNORM;
                else if (dfmt == 41)               fmt = DXGI_FORMAT_BC7_UNORM;

                const uint32_t aligned_w = (tw + 3U) & ~3U;
                const uint32_t aligned_h = (th + 3U) & ~3U;
                const size_t min_bytes = static_cast<size_t>(row_pitch) * (aligned_h / 4U);

                if (fmt != DXGI_FORMAT_UNKNOWN &&
                    aligned_w > 0 && aligned_h > 0 &&
                    aligned_w <= MAX_D3D11_TEX_DIM && aligned_h <= MAX_D3D11_TEX_DIM &&
                    row_pitch > 0 && bc_data.size() >= min_bytes) {
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = aligned_w; td.Height = aligned_h; td.MipLevels = 1; td.ArraySize = 1;
                    td.Format = fmt;
                    td.SampleDesc.Count = 1;
                    td.Usage = D3D11_USAGE_IMMUTABLE;
                    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    D3D11_SUBRESOURCE_DATA init{};
                    init.pSysMem = bc_data.data();
                    init.SysMemPitch = row_pitch;
                    ID3D11Texture2D* tex = nullptr;
                    if (SUCCEEDED(m_impl->device->CreateTexture2D(&td, &init, &tex)) && tex) {
                        m_impl->device->CreateShaderResourceView(tex, nullptr, &out_srv);
                        tex->Release();
                        if (out_srv) {
                            const bool is_bc4_native = (fmt == DXGI_FORMAT_BC4_UNORM);
                            m_impl->tex_cache[key] = { out_srv, w_t, h_t, dfmt_t, tile_t, is_bc4_native };
                            if (out_is_bc4) *out_is_bc4 = is_bc4_native;
                            return out_srv;
                        }
                    }
                }
            }
        } else {
            GcnVm::invalidate_texture_range(key, 4);
        }

        const uint32_t* px = GcnVm::get_decoded_texture(ts, tw, th);
        if (px && tw > 0 && th > 0 && tw <= MAX_D3D11_TEX_DIM && th <= MAX_D3D11_TEX_DIM) {
            D3D11_TEXTURE2D_DESC td{};
            td.Width = tw; td.Height = th;
            td.MipLevels = is_dyn_tex ? 1 : 0;
            td.ArraySize = 1;
            td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            td.SampleDesc.Count = 1;
            td.Usage = is_dyn_tex ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT;
            td.BindFlags = is_dyn_tex ? D3D11_BIND_SHADER_RESOURCE
                                      : (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
            td.MiscFlags = is_dyn_tex ? 0 : D3D11_RESOURCE_MISC_GENERATE_MIPS;
            ID3D11Texture2D* tex = nullptr;
            if (is_dyn_tex) {
                D3D11_SUBRESOURCE_DATA init{};
                init.pSysMem = px;
                init.SysMemPitch = tw * 4U;
                if (SUCCEEDED(m_impl->device->CreateTexture2D(&td, &init, &tex)) && tex) {
                    m_impl->device->CreateShaderResourceView(tex, nullptr, &out_srv);
                    tex->Release();
                    if (out_srv) {
                        m_impl->push_frame_temp_srv(out_srv);
                    }
                }
            } else if (SUCCEEDED(m_impl->device->CreateTexture2D(&td, nullptr, &tex)) && tex) {
                ctx->UpdateSubresource(tex, 0, nullptr, px, tw * 4U, 0);
                m_impl->device->CreateShaderResourceView(tex, nullptr, &out_srv);
                if (out_srv) {
                    ctx->GenerateMips(out_srv);
                    m_impl->tex_cache[key] = { out_srv, w_t, h_t, dfmt_t, tile_t, false };
                }
                tex->Release();
            }
        }
        return out_srv;
    };

    ID3D11ShaderResourceView* srv  = resolve_srv(tsharp, &srv_is_rt, &srv_is_bc4);
    ID3D11ShaderResourceView* srv2 = resolve_srv(tsharp_uv);

    uint32_t has_tex_mode = 0;
    if (srv && srv2 && srv != srv2) has_tex_mode = 2U;
    else if (srv) has_tex_mode = srv_is_bc4 ? 3U : 1U;
    uint32_t dst_sel = tsharp ? (tsharp[3] & 0xFFFU) : 0U;

    if (srv && !srv2 && tsharp_uv && tsharp && ((tsharp[1] >> 20) & 0x3FU) == 1U) {
        has_tex_mode = 3U;
        dst_sel = 0U;
    }

    uint32_t yuv_matrix = 0U;
    if (has_tex_mode == 2U && tsharp) {
        const uint32_t y_rows = ((tsharp[2] >> 14) & 0x3FFFU) + 1U;
        yuv_matrix = (y_rows >= 720U) ? 1U : 0U;
    }

    bool rt_zero_col = false;
    if (srv_is_rt && vert_count > 0) {
        static const bool s_enable = []() {
            const char* e = std::getenv("ORBIS_RT_ZERO_COL_FIX");
            return e && *e == '1';
        }();
        if (s_enable) {
            const auto& v0 = verts[0];
            if (v0.r == 0.0f && v0.g == 0.0f && v0.b == 0.0f && v0.a == 0.0f) {
                rt_zero_col = true;
            }
        }
    }

    const bool effective_blend = blend_en && !rt_zero_col;
    const uint32_t c_src = blend0_reg & 0x1FU;
    const uint32_t c_op  = (blend0_reg >> 5) & 0x7U;
    const uint32_t c_dst = (blend0_reg >> 8) & 0x1FU;
    const bool is_pure_add = (effective_blend && blend0_reg != 0 && c_op == 0 && c_src == 1 && c_dst == 1);

    uint32_t cb_flags = 0u;
    if (rt_zero_col) {
        cb_flags |= CB_FLAG_FORCE_WHITE | CB_FLAG_FORCE_OPAQUE;
    } else if (effective_blend) {
        // FIX #3 : alpha blend standard (SRC_ALPHA / INV_SRC_ALPHA, ADD) => pas de discard
        const bool is_std_alpha = (c_src == 4 && c_dst == 5 && c_op == 0);
        if (!is_pure_add && !is_std_alpha) {
            cb_flags |= CB_FLAG_ALPHA_DISCARD;
        }
    } else {
        cb_flags |= CB_FLAG_FORCE_OPAQUE;
    }

    // FIX #1 : flag HLE lighting opt-in via ORBIS_HLE_LIGHTING=1
    static const bool s_hle_lighting = []() {
        const char* e = std::getenv("ORBIS_HLE_LIGHTING");
        return e && *e == '1';
    }();
    if (s_hle_lighting) cb_flags |= CB_FLAG_HLE_LIGHTING;

    if (FAILED(ctx->Map(m_impl->cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) return;
    const uint32_t cb_data[4] = { has_tex_mode, cb_flags, dst_sel, yuv_matrix };
    std::memcpy(ms.pData, cb_data, sizeof(cb_data));
    ctx->Unmap(m_impl->cb, 0);

    D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(vp_w), static_cast<float>(vp_h), 0.0f, 1.0f };
    ctx->RSSetViewports(1, &vp);
    ctx->RSSetScissorRects(1, &sc);

    ID3D11RasterizerState* rs = m_impl->rs_nocull;
    if (c_back && !c_front)      rs = cw_face ? m_impl->rs_cull_back_cw  : m_impl->rs_cull_back_ccw;
    else if (c_front && !c_back) rs = cw_face ? m_impl->rs_cull_front_cw : m_impl->rs_cull_front_ccw;
    ctx->RSSetState(rs);

    ID3D11ShaderResourceView* null_srvs[2] = { nullptr, nullptr };
    ctx->PSSetShaderResources(0, 2, null_srvs);
    ctx->OMSetRenderTargets(1, &target_rtv, target_dsv);

    ID3D11DepthStencilState* dss = m_impl->dss_off;
    if (!z_test_en && z_write_en) {
        dss = m_impl->dss_table[7][1];
    } else if (z_test_en) {
        dss = m_impl->dss_table[z_func & 7U][z_write_en ? 1 : 0];
    }
    ctx->OMSetDepthStencilState(dss, 0);

    ID3D11BlendState* bs = m_impl->bs_opaque;
    float blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const uint32_t cw_mask = color_write_mask & 0xFU;
    if (cw_mask == 0) {
        bs = m_impl->bs_nowrite;
    } else if (effective_blend || cw_mask != 0xFU) {
        if (effective_blend && blend0_reg == 0 && cw_mask == 0xFU) {
            bs = m_impl->bs_alpha;
        } else {
            if (is_pure_add) {
                blend_factor[0] = blend_factor[1] = blend_factor[2] = blend_factor[3] = 0.15f;
            }
            const uint32_t norm_reg = effective_blend ? ((blend0_reg == 0) ? 0x00010504U : (blend0_reg & 0x3FFF1FFFU)) : 0U;
            const uint32_t cache_key = norm_reg | (cw_mask << 13) | (effective_blend ? 0x40000000U : 0U) | (is_pure_add ? 0x80000000U : 0U);
            auto bit = m_impl->blend_cache.find(cache_key);
            if (bit != m_impl->blend_cache.end()) {
                bs = bit->second;
            } else {
                D3D11_BLEND_DESC bd{};
                auto& rt = bd.RenderTarget[0];
                rt.BlendEnable = effective_blend ? TRUE : FALSE;
                rt.RenderTargetWriteMask = static_cast<UINT8>(cw_mask);
                if (effective_blend) {
                    const uint32_t eff_reg = (blend0_reg == 0) ? 0x00010504U : blend0_reg;
                    const bool sep_alpha = (eff_reg & (1U << 29)) != 0;
                    const uint32_t ec_src = eff_reg & 0x1FU;
                    const uint32_t ec_op  = (eff_reg >> 5) & 0x7U;
                    const uint32_t ec_dst = (eff_reg >> 8) & 0x1FU;
                    const uint32_t a_src = sep_alpha ? ((eff_reg >> 16) & 0x1FU) : ec_src;
                    const uint32_t a_op  = sep_alpha ? ((eff_reg >> 21) & 0x7U)  : ec_op;
                    const uint32_t a_dst = sep_alpha ? ((eff_reg >> 24) & 0x1FU) : ec_dst;
                    rt.SrcBlend       = is_pure_add ? D3D11_BLEND_BLEND_FACTOR : map_si_blend(ec_src, false);
                    rt.DestBlend      = map_si_blend(ec_dst, false);
                    rt.BlendOp        = map_si_blend_op(ec_op);
                    rt.SrcBlendAlpha  = map_si_blend(a_src, true);
                    rt.DestBlendAlpha = map_si_blend(a_dst, true);
                    rt.BlendOpAlpha   = map_si_blend_op(a_op);
                }
                ID3D11BlendState* created = nullptr;
                if (SUCCEEDED(m_impl->device->CreateBlendState(&bd, &created)) && created) {
                    m_impl->blend_cache[cache_key] = created;
                    bs = created;
                } else {
                    bs = effective_blend ? m_impl->bs_alpha : m_impl->bs_opaque;
                }
            }
        }
    }
    ctx->OMSetBlendState(bs, blend_factor, 0xFFFFFFFFU);

    UINT stride = sizeof(D3D11Vertex), offset = 0;
    ctx->IASetInputLayout(m_impl->layout);
    ctx->IASetVertexBuffers(0, 1, &m_impl->vb, &stride, &offset);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);

    ctx->VSSetShader(m_impl->vs, nullptr, 0);
    ctx->PSSetShader(m_impl->ps, nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, &m_impl->cb);
    // Si toutes les UV restent dans [0,1], le draw n'a pas besoin de repetition : en WRAP,
    // le filtrage bilineaire melangeait le bord oppose de la texture -> lignes parasites
    // aux jointures des sprites / tuiles 2D (ex: Flappy Bird).
    bool uv_in_unit = true;
    for (uint32_t vi = 0; vi < vert_count && uv_in_unit; ++vi) {
        const float u = verts[vi].u, v = verts[vi].v;
        if (!(u >= -0.001f && u <= 1.001f && v >= -0.001f && v <= 1.001f)) uv_in_unit = false;
    }
    ID3D11SamplerState* active_samp = (srv_is_rt || tsharp_uv != nullptr || uv_in_unit)
                                          ? m_impl->sampler_clamp : m_impl->sampler;
    ctx->PSSetSamplers(0, 1, &active_samp);
    ID3D11ShaderResourceView* srvs[2] = { srv, srv2 };
    ctx->PSSetShaderResources(0, 2, srvs);

    static uint64_t s_log_frame_d3d = []() -> uint64_t {
        const char* lf = std::getenv("ORBIS_LOG_FRAME");
        return lf ? std::strtoull(lf, nullptr, 10) : 0ULL;
    }();
    bool log_d3d = (s_log_frame_d3d > 0 && m_frame_count.load(std::memory_order_relaxed) + 1 == s_log_frame_d3d && vert_count >= 3);
    if (log_d3d) {
        float minx = 1e9f, maxx = -1e9f, miny = 1e9f, maxy = -1e9f, minz = 1e9f, maxz = -1e9f;
        uint32_t valid_w = 0;
        for (uint32_t vi = 0; vi < vert_count; ++vi) {
            float w = verts[vi].w;
            if (w > 1e-5f || w < -1e-5f) {
                ++valid_w;
                float nx = verts[vi].x / w, ny = verts[vi].y / w, nz = verts[vi].z / w;
                minx = std::min(minx, nx); maxx = std::max(maxx, nx);
                miny = std::min(miny, ny); maxy = std::max(maxy, ny);
                minz = std::min(minz, nz); maxz = std::max(maxz, nz);
            }
        }
        std::cout << "[D3D_DRAW] verts=" << vert_count << " rt=0x" << std::hex << m_impl->active_rt_base << std::dec
                  << " (" << vp_w << "x" << vp_h << ") cull=" << cull_mode << " texMode=" << has_tex_mode << " srv=" << (srv ? 1 : 0)
                  << " ndcX=[" << minx << "," << maxx << "] ndcY=[" << miny << "," << maxy << "] ndcZ=[" << minz << "," << maxz << "] validW=" << valid_w
                  << " uv0=(" << verts[0].u << "," << verts[0].v << ") uv1=(" << verts[1].u << "," << verts[1].v << ") uv2=(" << verts[2].u << "," << verts[2].v << ")"
                  << " c0=(" << verts[0].r << "," << verts[0].g << "," << verts[0].b << "," << verts[0].a << ")"
                  << " b0=0x" << std::hex << blend0_reg << std::dec << " effB=" << effective_blend
                  << " sc=(" << sc.left << "," << sc.top << "," << sc.right << "," << sc.bottom << ")"
                  << " z=" << z_test_en << "/" << z_write_en << "/" << z_func << " cw=0x" << std::hex << cw_mask << std::dec << "\n";
    }
    ctx->Draw(vert_count, 0);
}

static void render_fps_to_rgba(uint32_t* buf, int w, int h, uint32_t fps_x10) {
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

void D3D11Backend::present(uint32_t fps_x10) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;

    auto* ctx = m_impl->ctx;

    if (m_impl->fps_tex && m_impl->fps_srv && m_impl->rtv && m_width > 0 && m_height > 0) {
        if (fps_x10 != m_impl->last_fps_x10) {
            m_impl->last_fps_x10 = fps_x10;
            render_fps_to_rgba(m_impl->fps_buf.data(), 192, 36, fps_x10);
            ctx->UpdateSubresource(m_impl->fps_tex, 0, nullptr, m_impl->fps_buf.data(), 192 * 4, 0);
        }

        const float x0 = -1.0f + (16.0f * 2.0f) / static_cast<float>(m_width);
        const float x1 = -1.0f + ((16.0f + 192.0f) * 2.0f) / static_cast<float>(m_width);
        const float y0 =  1.0f - (16.0f * 2.0f) / static_cast<float>(m_height);
        const float y1 =  1.0f - ((16.0f + 36.0f) * 2.0f) / static_cast<float>(m_height);
        const D3D11Vertex q[6] = {
            {x0, y0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 0},
            {x1, y0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 0, 0},
            {x1, y1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
            {x0, y0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 0},
            {x1, y1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
            {x0, y1, 0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 0},
        };

        bool ready = m_impl->ensure_vb(6);
        D3D11_MAPPED_SUBRESOURCE ms{};
        if (ready && SUCCEEDED(ctx->Map(m_impl->vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            std::memcpy(ms.pData, q, sizeof(q));
            ctx->Unmap(m_impl->vb, 0);
        } else {
            ready = false;
        }
        if (ready && SUCCEEDED(ctx->Map(m_impl->cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms))) {
            const uint32_t cb_data[4] = { 1u, 0u, 0u, 0u };
            std::memcpy(ms.pData, cb_data, sizeof(cb_data));
            ctx->Unmap(m_impl->cb, 0);
        } else {
            ready = false;
        }

        if (ready) {
            D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f };
            ctx->RSSetViewports(1, &vp);
            D3D11_RECT sc{ 0, 0, m_width, m_height };
            ctx->RSSetScissorRects(1, &sc);
            ctx->RSSetState(m_impl->rs_nocull);

            ID3D11ShaderResourceView* null_srvs[2] = { nullptr, nullptr };
            ctx->PSSetShaderResources(0, 2, null_srvs);
            ctx->OMSetRenderTargets(1, &m_impl->rtv, nullptr);
            ctx->OMSetDepthStencilState(m_impl->dss_off, 0);
            ctx->OMSetBlendState(m_impl->bs_alpha, nullptr, 0xFFFFFFFFU);

            UINT stride = sizeof(D3D11Vertex), offset = 0;
            ctx->IASetInputLayout(m_impl->layout);
            ctx->IASetVertexBuffers(0, 1, &m_impl->vb, &stride, &offset);
            ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ctx->VSSetShader(m_impl->vs, nullptr, 0);
            ctx->PSSetShader(m_impl->ps, nullptr, 0);
            ctx->PSSetConstantBuffers(0, 1, &m_impl->cb);
            ctx->PSSetSamplers(0, 1, &m_impl->sampler_clamp);
            ID3D11ShaderResourceView* srvs[2] = { m_impl->fps_srv, nullptr };
            ctx->PSSetShaderResources(0, 2, srvs);
            ctx->Draw(6, 0);
        }
    }

    uint64_t s_present_idx = m_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;
    bool should_dump = false;
    std::string dump_file_path;
    if (const char* dump_env = std::getenv("ORBIS_DUMP_FRAME")) {
        uint64_t target_frame = std::strtoull(dump_env, nullptr, 10);
        if (target_frame > 0 && s_present_idx == target_frame) {
            should_dump = true;
            const char* out_path = std::getenv("ORBIS_DUMP_PATH");
            dump_file_path = (out_path && *out_path) ? out_path : "frame_dump.bmp";
        }
    }
    if (!should_dump) {
        if (const char* list_env = std::getenv("ORBIS_DUMP_FRAMES")) {
            const char* p = list_env;
            while (*p) {
                char* endp = nullptr;
                uint64_t val = std::strtoull(p, &endp, 10);
                if (val == s_present_idx) {
                    should_dump = true;
                    const char* dir_env = std::getenv("ORBIS_DUMP_DIR");
                    std::string dir = (dir_env && *dir_env) ? dir_env : ".";
                    dump_file_path = dir + "/frame_" + std::to_string(s_present_idx) + ".bmp";
                    break;
                }
                if (endp == p) break;
                p = (*endp == ',') ? (endp + 1) : endp;
            }
        }
    }
    if (should_dump && m_impl->swap_chain) {
        ID3D11Texture2D* backbuf = nullptr;
        if (SUCCEEDED(m_impl->swap_chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&backbuf))) && backbuf) {
            D3D11_TEXTURE2D_DESC desc{};
            backbuf->GetDesc(&desc);
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            desc.MiscFlags = 0;
            ID3D11Texture2D* staging = nullptr;
            if (SUCCEEDED(m_impl->device->CreateTexture2D(&desc, nullptr, &staging)) && staging) {
                ctx->CopyResource(staging, backbuf);
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped))) {
                    if (FILE* fp = std::fopen(dump_file_path.c_str(), "wb")) {
                        const uint32_t w = desc.Width, h = desc.Height;
                        const uint32_t row_stride = (w * 3 + 3) & ~3u;
                        const uint32_t img_size = row_stride * h;
                        uint8_t hdr[54]{};
                        hdr[0] = 'B'; hdr[1] = 'M';
                        uint32_t fsize = 54 + img_size;
                        std::memcpy(hdr + 2, &fsize, 4);
                        uint32_t off = 54; std::memcpy(hdr + 10, &off, 4);
                        uint32_t ihdr = 40; std::memcpy(hdr + 14, &ihdr, 4);
                        std::memcpy(hdr + 18, &w, 4);
                        std::memcpy(hdr + 22, &h, 4);
                        uint16_t planes = 1, bpp = 24;
                        std::memcpy(hdr + 26, &planes, 2);
                        std::memcpy(hdr + 28, &bpp, 2);
                        std::memcpy(hdr + 34, &img_size, 4);
                        std::fwrite(hdr, 1, 54, fp);
                        std::vector<uint8_t> row(row_stride, 0);
                        for (int y = static_cast<int>(h) - 1; y >= 0; --y) {
                            const uint8_t* src = static_cast<const uint8_t*>(mapped.pData) + y * mapped.RowPitch;
                            if (desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) {
                                for (uint32_t x = 0; x < w; ++x) {
                                    row[x * 3 + 0] = src[x * 4 + 0];
                                    row[x * 3 + 1] = src[x * 4 + 1];
                                    row[x * 3 + 2] = src[x * 4 + 2];
                                }
                            } else if (desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) {
                                for (uint32_t x = 0; x < w; ++x) {
                                    row[x * 3 + 0] = src[x * 4 + 2];
                                    row[x * 3 + 1] = src[x * 4 + 1];
                                    row[x * 3 + 2] = src[x * 4 + 0];
                                }
                            } else {
                                for (uint32_t x = 0; x < w; ++x) {
                                    row[x * 3 + 0] = 0xFF;
                                    row[x * 3 + 1] = 0x00;
                                    row[x * 3 + 2] = 0xFF;
                                }
                            }
                            std::fwrite(row.data(), 1, row_stride, fp);
                        }
                        std::fclose(fp);
                        std::cout << "[D3D11] Frame #" << s_present_idx << " sauvegardee dans " << dump_file_path << "\n";
                    }
                    ctx->Unmap(staging, 0);
                }
                staging->Release();
            }
            backbuf->Release();
        }
    }

    HRESULT hrp = m_impl->swap_chain->Present(1, 0);
    if (hrp == DXGI_ERROR_DEVICE_REMOVED || hrp == DXGI_ERROR_DEVICE_RESET) {
        std::cerr << "[D3D11] Device removed/reset (hr=0x" << std::hex << hrp << std::dec << ") => shutdown\n";
        for (auto* s : m_impl->frame_temp_srvs) if (s) s->Release();
        m_impl->frame_temp_srvs.clear();
        shutdown_locked();
        return;
    }

    ID3D11ShaderResourceView* null_srvs[2] = { nullptr, nullptr };
    ctx->PSSetShaderResources(0, 2, null_srvs);
    for (auto* s : m_impl->frame_temp_srvs) if (s) s->Release();
    m_impl->frame_temp_srvs.clear();
}

void D3D11Backend::invalidate_texture_range(uint64_t addr, size_t size) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || addr == 0 || size == 0) return;
    for (auto it = m_impl->tex_cache.begin(); it != m_impl->tex_cache.end(); ) {
        if (it->first >= addr && (it->first - addr) < static_cast<uint64_t>(size)) {
            if (it->second.srv) it->second.srv->Release();
            it = m_impl->tex_cache.erase(it);
        } else {
            ++it;
        }
    }
}

} // namespace Kernel

#else  // !_WIN32

namespace Kernel {
D3D11Backend& D3D11Backend::instance() { static D3D11Backend s; return s; }
D3D11Backend::~D3D11Backend() {}
bool D3D11Backend::initialize(void*, int, int) { return false; }
void D3D11Backend::shutdown() {}
void D3D11Backend::shutdown_locked() {}
void D3D11Backend::set_render_target(uint64_t, uint32_t, uint32_t) {}
void D3D11Backend::clear(float, float, float, float, float) {}
void D3D11Backend::clear_depth(float) {}
void D3D11Backend::draw_triangles(const D3D11Vertex*, uint32_t, const uint32_t*, bool, bool, bool, uint32_t, const uint32_t*, uint32_t, const int*, uint32_t, uint32_t) {}
void D3D11Backend::present(uint32_t) {}
void D3D11Backend::invalidate_texture_range(uint64_t, size_t) {}
} // namespace Kernel

#endif
