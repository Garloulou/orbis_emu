// =========================================================================
// Backend Direct3D 12 (backend par defaut)
//
// Organisation :
//  - 1 file de commandes DIRECT, 1 command list, 2 allocateurs (1 par backbuffer) et
//    1 fence. Toutes les commandes d'une frame sont enregistrees dans la meme liste et
//    soumises a present(). Une soumission anticipee (flush_and_wait) a lieu si un anneau
//    (upload / descripteurs) deborde ou pour une relecture (dump BMP).
//  - Donnees CPU -> GPU (sommets, constantes, textures) via un anneau d'upload par frame.
//  - Descripteurs : tas CPU (SRV, RTV, DSV, samplers) + tas GPU visibles par les shaders :
//    anneau de tables SRV (8 entrees / draw) et tables de samplers mises en cache.
//  - Root signature unique : b0 (CBV racine), table t0..t7, table s0..s7 (pixel shader).
//  - PSO crees a la demande, en cache selon l'etat du pipeline (shaders, blend, profondeur,
//    culling, formats RTV/DSV).
//  - Liberation differee des ressources tant que le GPU peut encore les lire.
// =========================================================================
#include "gpu/backends/d3d12_backend.h"
#include "gpu/backends/d3d_shared.h"
#include "gpu/gcn/gcn_vm.h"
#include "gpu/gcn/gcn_ps_translator.h"
#include "gpu/gcn/gcn_vs_translator.h"
#include "gpu/gcn/gcn_cs_translator.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <d3dcompiler.h>

#ifndef D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING
#define D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING 0x1688
#endif

namespace Kernel {

namespace {
constexpr uint32_t CB_FLAG_ALPHA_DISCARD = 1u << 0;
constexpr uint32_t CB_FLAG_FORCE_WHITE   = 1u << 1;
constexpr uint32_t CB_FLAG_FORCE_OPAQUE  = 1u << 2;
constexpr uint32_t CB_FLAG_HLE_LIGHTING  = 1u << 31;
constexpr uint32_t MAX_TEX_DIM           = 16384u;
constexpr size_t   MAX_FRAME_TEMP_TEX    = 64;

constexpr UINT     kFrameCount       = 2;
constexpr UINT64   kUploadRingBytes  = 128ull << 20;  // par frame
constexpr UINT     kSrvRingPerFrame  = 32768;         // descripteurs SRV visibles par frame
constexpr UINT     kSamplerGpuHeap   = 2048;          // maximum D3D12 pour un tas de samplers visible
constexpr UINT     kCpuSrvHeap       = 65536;
constexpr UINT     kCpuSamplerHeap   = 1024;
constexpr UINT     kRtvHeap          = 4096;
constexpr UINT     kDsvHeap          = 4096;
constexpr UINT     kTableSize        = 16;            // t0..t15 / s0..s15 (GCN_PS_MAX_TEX)
constexpr uint32_t kMaxMrts          = 8;             // PS4 CB_COLOR0..CB_COLOR7
constexpr UINT     kInvalid          = 0xFFFFFFFFu;
static_assert(GCN_PS_MAX_TEX <= kTableSize, "table de descripteurs trop petite");

template <class T> void safe_release(T*& p) { if (p) { p->Release(); p = nullptr; } }

uint64_t fnv1a(const void* data, size_t n, uint64_t h = 14695981039346656037ULL) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < n; ++i) { h ^= p[i]; h *= 1099511628211ULL; }
    return h;
}

// Tas de descripteurs CPU (non visible par les shaders) avec liste libre
struct CpuDescHeap {
    ID3D12DescriptorHeap* heap = nullptr;
    UINT inc = 0, next = 0, cap = 0;
    D3D12_CPU_DESCRIPTOR_HANDLE base{};
    std::vector<UINT> free_list;

    bool init(ID3D12Device* dev, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT n) {
        D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.Type = type;
        d.NumDescriptors = n;
        d.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
        if (FAILED(dev->CreateDescriptorHeap(&d, IID_PPV_ARGS(&heap))) || !heap) return false;
        inc = dev->GetDescriptorHandleIncrementSize(type);
        cap = n;
        base = heap->GetCPUDescriptorHandleForHeapStart();
        return true;
    }
    UINT alloc() {
        if (!free_list.empty()) { const UINT i = free_list.back(); free_list.pop_back(); return i; }
        return (next < cap) ? next++ : kInvalid;
    }
    void release(UINT i) { if (i != kInvalid) free_list.push_back(i); }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(UINT i) const {
        D3D12_CPU_DESCRIPTOR_HANDLE h = base;
        h.ptr += static_cast<SIZE_T>(i) * inc;
        return h;
    }
    void destroy() { safe_release(heap); free_list.clear(); next = 0; cap = 0; }
};

// Texture 1D/2D/2DArray/3D (ou backbuffer) avec suivi d'etat pour les barrieres
struct Tex12 {
    ID3D12Resource*       res = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    UINT                  srv = kInvalid;
    UINT                  rtv = kInvalid;
    UINT                  uav = kInvalid;
    DXGI_FORMAT           fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t              w = 0, h = 0, depth = 1, mips = 1;
    Kernel::GcnTexDim     dim = Kernel::GcnTexDim::Tex2D;
    bool                  cpu_swizzled = false;
};

// Cle de cache des PSO (tous les champs a 0 par defaut, comparaison binaire)
struct PsoKey {
    uint64_t ps_key = 0;         // programme GCN (kind == 1 ou 2)
    uint64_t vs_key = 0;         // programme VS GCN (kind == 2)
    uint32_t kind = 0;           // 0 = pipeline simple, 1 = PS GCN, 2 = VS+PS GCN
    uint32_t rtv_fmt = 0, dsv_fmt = 0;
    uint32_t blend_en = 0, src = D3D12_BLEND_ONE, dst = D3D12_BLEND_ZERO, op = D3D12_BLEND_OP_ADD;
    uint32_t src_a = D3D12_BLEND_ONE, dst_a = D3D12_BLEND_ZERO, op_a = D3D12_BLEND_OP_ADD;
    uint32_t write_mask = 0xF;
    uint32_t depth_en = 0, depth_write = 0, depth_func = D3D12_COMPARISON_FUNC_ALWAYS;
    uint32_t cull = D3D12_CULL_MODE_NONE, front_ccw = 0;
    uint32_t stencil_ctl = 0, stencil_ops = 0;
    uint32_t num_rts = 1;
    uint32_t _pad = 0;
    uint8_t  rtv_fmts[kMaxMrts] = {};
};
static_assert(sizeof(PsoKey) == 104, "PsoKey ne doit pas contenir de padding implicite");
struct PsoKeyHash { size_t operator()(const PsoKey& k) const { return static_cast<size_t>(fnv1a(&k, sizeof(k))); } };
struct PsoKeyEq   { bool operator()(const PsoKey& a, const PsoKey& b) const { return std::memcmp(&a, &b, sizeof(a)) == 0; } };

D3D12_BLEND map_si_blend(uint32_t v, bool is_alpha) {
    D3D12_BLEND b = D3D12_BLEND_ONE;
    switch (v) {
        case 0:  b = D3D12_BLEND_ZERO; break;
        case 1:  b = D3D12_BLEND_ONE; break;
        case 2:  b = D3D12_BLEND_SRC_COLOR; break;
        case 3:  b = D3D12_BLEND_INV_SRC_COLOR; break;
        case 4:  b = D3D12_BLEND_SRC_ALPHA; break;
        case 5:  b = D3D12_BLEND_INV_SRC_ALPHA; break;
        case 6:  b = D3D12_BLEND_DEST_ALPHA; break;
        case 7:  b = D3D12_BLEND_INV_DEST_ALPHA; break;
        case 8:  b = D3D12_BLEND_DEST_COLOR; break;
        case 9:  b = D3D12_BLEND_INV_DEST_COLOR; break;
        case 10: b = D3D12_BLEND_SRC_ALPHA_SAT; break;
        case 13: b = D3D12_BLEND_BLEND_FACTOR; break;
        case 14: b = D3D12_BLEND_INV_BLEND_FACTOR; break;
        case 15: b = D3D12_BLEND_SRC1_COLOR; break;
        case 16: b = D3D12_BLEND_INV_SRC1_COLOR; break;
        case 17: b = D3D12_BLEND_SRC1_ALPHA; break;
        case 18: b = D3D12_BLEND_INV_SRC1_ALPHA; break;
        case 19: b = D3D12_BLEND_BLEND_FACTOR; break;
        case 20: b = D3D12_BLEND_INV_BLEND_FACTOR; break;
        default: b = D3D12_BLEND_ONE; break;
    }
    if (is_alpha) {
        if (b == D3D12_BLEND_SRC_COLOR) return D3D12_BLEND_SRC_ALPHA;
        if (b == D3D12_BLEND_INV_SRC_COLOR) return D3D12_BLEND_INV_SRC_ALPHA;
        if (b == D3D12_BLEND_DEST_COLOR) return D3D12_BLEND_DEST_ALPHA;
        if (b == D3D12_BLEND_INV_DEST_COLOR) return D3D12_BLEND_INV_DEST_ALPHA;
        if (b == D3D12_BLEND_SRC1_COLOR) return D3D12_BLEND_SRC1_ALPHA;
        if (b == D3D12_BLEND_INV_SRC1_COLOR) return D3D12_BLEND_INV_SRC1_ALPHA;
    }
    return b;
}

D3D12_BLEND_OP map_si_blend_op(uint32_t v) {
    switch (v) {
        case 0: return D3D12_BLEND_OP_ADD;
        case 1: return D3D12_BLEND_OP_SUBTRACT;
        case 2: return D3D12_BLEND_OP_MIN;
        case 3: return D3D12_BLEND_OP_MAX;
        case 4: return D3D12_BLEND_OP_REV_SUBTRACT;
        default: return D3D12_BLEND_OP_ADD;
    }
}

// S# -> mode d'adressage
D3D12_TEXTURE_ADDRESS_MODE gcn_clamp_to_d3d(uint32_t c) {
    switch (c & 7u) {
        case 0: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        case 1: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3: case 5: case 7: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE;
        case 6: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    }
}

// Remplit le blending de la cle a partir du registre CB_BLEND0_CONTROL
void set_blend_from_reg(PsoKey& k, uint32_t reg, bool pure_add) {
    const bool sep = (reg & (1u << 29)) != 0;
    const uint32_t cs = reg & 0x1Fu, co = (reg >> 5) & 7u, cd = (reg >> 8) & 0x1Fu;
    k.blend_en = 1;
    k.src   = pure_add ? D3D12_BLEND_BLEND_FACTOR : map_si_blend(cs, false);
    k.dst   = map_si_blend(cd, false);
    k.op    = map_si_blend_op(co);
    k.src_a = map_si_blend(sep ? ((reg >> 16) & 0x1Fu) : cs, true);
    k.dst_a = map_si_blend(sep ? ((reg >> 24) & 0x1Fu) : cd, true);
    k.op_a  = map_si_blend_op(sep ? ((reg >> 21) & 7u) : co);
}

void set_std_alpha_blend(PsoKey& k) {
    k.blend_en = 1;
    k.src = D3D12_BLEND_SRC_ALPHA;   k.dst = D3D12_BLEND_INV_SRC_ALPHA;   k.op = D3D12_BLEND_OP_ADD;
    k.src_a = D3D12_BLEND_ONE;       k.dst_a = D3D12_BLEND_INV_SRC_ALPHA; k.op_a = D3D12_BLEND_OP_ADD;
}

void set_depth(PsoKey& k, bool z_test_en, bool z_write_en, uint32_t z_func) {
    // GCN ZFUNC (0 = NEVER ... 7 = ALWAYS) -> D3D12_COMPARISON_FUNC (1 = NEVER ... 8 = ALWAYS)
    if (!z_test_en && z_write_en) {
        k.depth_en = 1; k.depth_write = 1; k.depth_func = D3D12_COMPARISON_FUNC_ALWAYS;
    } else if (z_test_en) {
        k.depth_en = 1; k.depth_write = z_write_en ? 1 : 0; k.depth_func = (z_func & 7u) + 1u;
    }
}

void set_cull(PsoKey& k, uint32_t cull_mode) {
    const bool c_front = (cull_mode & 1U) != 0, c_back = (cull_mode & 2U) != 0, cw_face = (cull_mode & 4U) != 0;
    if (c_back && !c_front)      { k.cull = D3D12_CULL_MODE_BACK;  k.front_ccw = cw_face ? 0 : 1; }
    else if (c_front && !c_back) { k.cull = D3D12_CULL_MODE_FRONT; k.front_ccw = cw_face ? 0 : 1; }
}

bool compile_hlsl(const char* src, size_t len, const char* entry, const char* target, UINT flags,
                  std::vector<uint8_t>& out, const char* tag, bool log_errors) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    const HRESULT hr = D3DCompile(src, len, nullptr, nullptr, nullptr, entry, target, flags, 0, &blob, &err);
    if (FAILED(hr) || !blob) {
        if (err && log_errors) std::cerr << tag << static_cast<const char*>(err->GetBufferPointer()) << "\n";
        safe_release(err);
        safe_release(blob);
        return false;
    }
    safe_release(err);
    const uint8_t* p = static_cast<const uint8_t*>(blob->GetBufferPointer());
    out.assign(p, p + blob->GetBufferSize());
    blob->Release();
    return true;
}

// Chaine de mips RGBA8 calculee sur CPU (D3D12 n'a pas d'equivalent a GenerateMips)
void build_mip_chain(const uint32_t* px, uint32_t w, uint32_t h, std::vector<std::vector<uint32_t>>& levels) {
    levels.clear();
    uint32_t cw = w, ch = h;
    const uint32_t* src = px;
    std::vector<uint32_t> prev;
    while (cw > 1 || ch > 1) {
        const uint32_t nw = std::max(1u, cw / 2), nh = std::max(1u, ch / 2);
        std::vector<uint32_t> lvl(static_cast<size_t>(nw) * nh);
        for (uint32_t y = 0; y < nh; ++y) {
            const uint32_t y0 = std::min(ch - 1, y * 2), y1 = std::min(ch - 1, y * 2 + 1);
            for (uint32_t x = 0; x < nw; ++x) {
                const uint32_t x0 = std::min(cw - 1, x * 2), x1 = std::min(cw - 1, x * 2 + 1);
                const uint32_t a = src[static_cast<size_t>(y0) * cw + x0], b = src[static_cast<size_t>(y0) * cw + x1];
                const uint32_t c = src[static_cast<size_t>(y1) * cw + x0], d = src[static_cast<size_t>(y1) * cw + x1];
                uint32_t r = 0;
                for (int s = 0; s < 32; s += 8) {
                    const uint32_t sum = ((a >> s) & 0xFF) + ((b >> s) & 0xFF) + ((c >> s) & 0xFF) + ((d >> s) & 0xFF);
                    r |= ((sum + 2) / 4) << s;
                }
                lvl[static_cast<size_t>(y) * nw + x] = r;
            }
        }
        levels.push_back(std::move(lvl));
        src = levels.back().data();
        cw = nw; ch = nh;
    }
}

const D3D12_INPUT_ELEMENT_DESC kLegacyLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(RenderVertex, x)),  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT,       0, static_cast<UINT>(offsetof(RenderVertex, u)),  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"COLOR",    0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, static_cast<UINT>(offsetof(RenderVertex, r)),  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"NORMAL",   0, DXGI_FORMAT_R32G32B32_FLOAT,    0, static_cast<UINT>(offsetof(RenderVertex, nx)), D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
};
const D3D12_INPUT_ELEMENT_DESC kGcnLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0,   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 32,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     2, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 48,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     3, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 64,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     4, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 80,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     5, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 96,  D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     6, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 112, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     7, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 128, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     8, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 144, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",     9, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 160, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",    10, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 176, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",    11, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 192, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",    12, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 208, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",    13, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 224, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",    14, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 240, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
    {"ATTR",    15, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 256, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0},
};
static_assert(sizeof(GcnVertex) == 272, "layout GcnVertex inattendu");

} // namespace

struct D3D12Backend::Impl {
    ID3D12Device*              device = nullptr;
    ID3D12CommandQueue*        queue = nullptr;
    IDXGISwapChain3*           swap = nullptr;
    ID3D12CommandAllocator*    allocs[kFrameCount] = {};
    ID3D12GraphicsCommandList* list = nullptr;
    ID3D12Fence*               fence = nullptr;
    HANDLE                     fence_event = nullptr;
    UINT64                     fence_value = 0;
    UINT64                     frame_fence[kFrameCount] = {};
    UINT                       frame_idx = 0;
    bool                       list_open = false;

    int width = 1280, height = 720;

    Tex12           backbuf[kFrameCount];
    ID3D12Resource* main_ds = nullptr;
    UINT            main_dsv = kInvalid;

    CpuDescHeap rtv_heap, dsv_heap, srv_cpu, samp_cpu;
    ID3D12DescriptorHeap* srv_gpu = nullptr;
    UINT                  srv_inc = 0;
    UINT                  srv_ring_pos = 0;
    ID3D12DescriptorHeap* samp_gpu = nullptr;
    UINT                  samp_inc = 0;
    UINT                  samp_gpu_next = 0;
    std::unordered_map<uint64_t, UINT> samp_tables;   // combinaison de 8 samplers -> index dans samp_gpu
    UINT null_srv = kInvalid;
    UINT null_uav = kInvalid;
    UINT samp_wrap = kInvalid, samp_clamp = kInvalid;
    std::unordered_map<uint32_t, UINT> gcn_samplers;  // cle S# -> index dans samp_cpu

    ID3D12Resource* upload[kFrameCount] = {};
    uint8_t*        upload_ptr[kFrameCount] = {};
    UINT64          upload_pos = 0;

    std::vector<std::pair<UINT64, IUnknown*>> deferred;

    ID3D12RootSignature* root_sig = nullptr;
    ID3D12RootSignature* cs_root_sig = nullptr;
    std::vector<uint8_t> legacy_vs, legacy_ps, gcn_vs;
    bool gcn_init_failed = false;
    std::unordered_map<uint64_t, std::vector<uint8_t>> gcn_ps_cache;   // vide = echec de compilation
    std::unordered_map<uint64_t, std::vector<uint8_t>> gcn_vs_cache;   // vide = echec de compilation
    std::unordered_map<uint64_t, std::vector<uint8_t>> gcn_cs_cache;   // vide = echec de compilation
    std::unordered_map<uint64_t, ID3D12PipelineState*> cs_pso_cache;
    std::unordered_map<PsoKey, ID3D12PipelineState*, PsoKeyHash, PsoKeyEq> pso_cache;

    struct CachedBuf {
        Tex12*   buf = nullptr;
        uint64_t bytes = 0;
        uint64_t content_hash = 0;
        uint64_t checked_frame = 0;
    };
    std::unordered_map<uint64_t, CachedBuf> vb_cache;
    std::unordered_map<uint64_t, CachedBuf> uav_cache;
    ID3D12Resource* cs_rb = nullptr;
    UINT64          cs_rb_bytes = 0;

    struct CachedTex {
        Tex12*   tex = nullptr;
        uint32_t w = 0, h = 0, depth = 1, mips = 1, dim = 0, dfmt = 0, tile = 0;
        uint64_t content_hash = 0;
        uint64_t checked_frame = 0;
        bool     is_bc4_native = false;
    };
    std::unordered_map<uint64_t, CachedTex> tex_cache;
    std::vector<Tex12*> frame_temps;
    uint64_t cur_frame = 1;

    struct OffscreenRT {
        Tex12*          color = nullptr;
        Tex12*          snap = nullptr;
        uint32_t        w = 0, h = 0;
        DXGI_FORMAT     fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
    };
    std::unordered_map<uint64_t, OffscreenRT> offscreen_rts;
    // Depth buffers partages par adresse DB_Z (une meme surface de profondeur PS4 peut etre
    // liee a plusieurs RT couleur et relue comme texture : un DS par RT la dedoublait).
    struct DepthBuf {
        ID3D12Resource* ds = nullptr;
        UINT            dsv = kInvalid;
        Tex12*          snap = nullptr;
        uint32_t        w = 0, h = 0;
    };
    std::unordered_map<uint64_t, DepthBuf> depth_bufs;
    uint64_t active_z_base = 0;
    uint64_t active_rt_base = 0;
    uint64_t active_rt_bases[kMaxMrts]{};
    uint32_t active_rt_count = 1;
    uint32_t active_rt_w = 0, active_rt_h = 0;

    Tex12*                fps_tex = nullptr;
    uint32_t              last_fps_x10 = 0xFFFFFFFFU;
    std::vector<uint32_t> fps_buf;

    struct Target {
        Tex12*                      color = nullptr;
        D3D12_CPU_DESCRIPTOR_HANDLE rtv{};
        Tex12*                      mrt_colors[kMaxMrts]{};
        D3D12_CPU_DESCRIPTOR_HANDLE mrt_rtvs[kMaxMrts]{};
        uint32_t                    mrt_count = 1;
        bool                        has_dsv = false;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv{};
        uint32_t                    w = 0, h = 0;
    };

    // ---------------------------------------------------------------- synchro
    UINT64 signal() {
        ++fence_value;
        queue->Signal(fence, fence_value);
        return fence_value;
    }
    void wait(UINT64 v) {
        if (!fence || v == 0) return;
        if (fence->GetCompletedValue() < v) {
            fence->SetEventOnCompletion(v, fence_event);
            WaitForSingleObject(fence_event, 5000);
        }
    }
    void wait_idle() { if (queue && fence) wait(signal()); }
    void process_deferred() {
        if (deferred.empty() || !fence) return;
        const UINT64 done = fence->GetCompletedValue();
        size_t keep = 0;
        for (size_t i = 0; i < deferred.size(); ++i) {
            if (deferred[i].first <= done) deferred[i].second->Release();
            else deferred[keep++] = deferred[i];
        }
        deferred.resize(keep);
    }
    // La ressource peut etre referencee par la liste en cours : liberee apres le prochain signal
    void defer_release(IUnknown* p) { if (p) deferred.emplace_back(fence_value + 1, p); }

    void destroy_tex(Tex12*& t) {
        if (!t) return;
        srv_cpu.release(t->srv);
        srv_cpu.release(t->uav);
        rtv_heap.release(t->rtv);
        defer_release(t->res);
        delete t;
        t = nullptr;
    }

    // ---------------------------------------------------------------- command list
    void open_list(bool transition_backbuffer) {
        allocs[frame_idx]->Reset();
        list->Reset(allocs[frame_idx], nullptr);
        ID3D12DescriptorHeap* heaps[2] = { srv_gpu, samp_gpu };
        list->SetDescriptorHeaps(2, heaps);
        list->SetGraphicsRootSignature(root_sig);
        upload_pos = 0;
        srv_ring_pos = 0;
        list_open = true;
        if (transition_backbuffer) transition(&backbuf[frame_idx], D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    void begin() {
        if (list_open) return;
        wait(frame_fence[frame_idx]);
        process_deferred();
        open_list(true);
    }
    void execute_list() {
        list->Close();
        ID3D12CommandList* lists[1] = { list };
        queue->ExecuteCommandLists(1, lists);
        list_open = false;
    }
    // Soumet le travail en cours, attend le GPU et rouvre la liste (anneaux remis a zero)
    void flush_and_wait() {
        if (!list_open) return;
        execute_list();
        const UINT64 v = signal();
        frame_fence[frame_idx] = v;
        wait(v);
        process_deferred();
        open_list(false);
    }

    void transition(Tex12* t, D3D12_RESOURCE_STATES s) {
        if (!t || !t->res || t->state == s) return;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
        b.Transition.pResource = t->res;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = t->state;
        b.Transition.StateAfter = s;
        list->ResourceBarrier(1, &b);
        t->state = s;
    }

    // ---------------------------------------------------------------- ressources
    ID3D12Resource* create_buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_STATES st) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = type;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = size;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ID3D12Resource* r = nullptr;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, st, nullptr, IID_PPV_ARGS(&r)))) return nullptr;
        return r;
    }

    // Reserve de la memoire d'upload (anneau de la frame, ou tampon dedie si trop gros)
    bool alloc_upload(UINT64 size, UINT64 align, ID3D12Resource** out_res, UINT64* out_off, uint8_t** out_cpu) {
        if (size + align > kUploadRingBytes) {
            ID3D12Resource* buf = create_buffer(D3D12_HEAP_TYPE_UPLOAD, size, D3D12_RESOURCE_STATE_GENERIC_READ);
            if (!buf) return false;
            void* p = nullptr;
            D3D12_RANGE none{0, 0};
            if (FAILED(buf->Map(0, &none, &p)) || !p) { buf->Release(); return false; }
            defer_release(buf);
            *out_res = buf; *out_off = 0; *out_cpu = static_cast<uint8_t*>(p);
            return true;
        }
        UINT64 pos = (upload_pos + align - 1) & ~(align - 1);
        if (pos + size > kUploadRingBytes) {
            flush_and_wait();
            pos = 0;
        }
        upload_pos = pos + size;
        *out_res = upload[frame_idx];
        *out_off = pos;
        *out_cpu = upload_ptr[frame_idx] + pos;
        return true;
    }

    // Garantit que le prochain draw tient dans les anneaux sans soumission intermediaire
    void reserve(UINT64 upload_bytes, UINT samplers_needed) {
        const UINT64 pos = (upload_pos + 511) & ~UINT64(511);
        const bool upload_full = upload_bytes <= kUploadRingBytes / 2 && pos + upload_bytes > kUploadRingBytes;
        const bool srv_full = srv_ring_pos + kTableSize > kSrvRingPerFrame;
        const bool samp_full = samp_gpu_next + samplers_needed > kSamplerGpuHeap;
        if (upload_full || srv_full || samp_full) {
            flush_and_wait();
            if (samp_full) { samp_tables.clear(); samp_gpu_next = 0; }
        }
    }

    Tex12* create_tex_ex(uint32_t w, uint32_t h, uint32_t depth_or_slices, uint32_t mips,
                         Kernel::GcnTexDim dim, DXGI_FORMAT fmt, bool render_target,
                         D3D12_RESOURCE_STATES initial) {
        const uint32_t d_slices = std::max(1u, depth_or_slices);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = (dim == Kernel::GcnTexDim::Tex1D) ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                    : (dim == Kernel::GcnTexDim::Tex3D) ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                                        : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w;
        d.Height = (dim == Kernel::GcnTexDim::Tex1D) ? 1u : h;
        d.DepthOrArraySize = static_cast<UINT16>((dim == Kernel::GcnTexDim::Tex1D || dim == Kernel::GcnTexDim::Tex2D) ? 1u : d_slices);
        d.MipLevels = static_cast<UINT16>(std::max(1u, mips));
        d.Format = fmt;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
        d.Flags = render_target ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;
        ID3D12Resource* res = nullptr;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, initial, nullptr, IID_PPV_ARGS(&res))) || !res)
            return nullptr;
        const UINT srv = srv_cpu.alloc();
        UINT rtv = kInvalid;
        if (render_target) rtv = rtv_heap.alloc();
        if (srv == kInvalid || (render_target && rtv == kInvalid)) {
            srv_cpu.release(srv);
            rtv_heap.release(rtv);
            res->Release();
            return nullptr;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = (fmt == DXGI_FORMAT_R24G8_TYPELESS) ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : fmt;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        const UINT eff_mips = std::max(1u, mips);
        if (dim == Kernel::GcnTexDim::Tex1D) {
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1D;
            sd.Texture1D.MipLevels = eff_mips;
        } else if (dim == Kernel::GcnTexDim::Tex3D) {
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
            sd.Texture3D.MipLevels = eff_mips;
        } else if (dim == Kernel::GcnTexDim::Tex2DArray) {
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
            sd.Texture2DArray.MipLevels = eff_mips;
            sd.Texture2DArray.ArraySize = d_slices;
        } else {
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = eff_mips;
        }
        device->CreateShaderResourceView(res, &sd, srv_cpu.cpu(srv));
        if (render_target) device->CreateRenderTargetView(res, nullptr, rtv_heap.cpu(rtv));
        Tex12* t = new (std::nothrow) Tex12();
        if (!t) {
            srv_cpu.release(srv);
            rtv_heap.release(rtv);
            res->Release();
            return nullptr;
        }
        t->res = res; t->state = initial; t->srv = srv; t->rtv = rtv; t->fmt = fmt;
        t->w = w; t->h = (dim == Kernel::GcnTexDim::Tex1D) ? 1u : h; t->depth = d_slices;
        t->mips = eff_mips; t->dim = dim;
        return t;
    }

    Tex12* create_tex(uint32_t w, uint32_t h, uint32_t mips, DXGI_FORMAT fmt, bool render_target,
                      D3D12_RESOURCE_STATES initial) {
        return create_tex_ex(w, h, 1u, mips, Kernel::GcnTexDim::Tex2D, fmt, render_target, initial);
    }

    // Copie un sous-ressource (2D ou 3D) depuis la memoire CPU via l'anneau d'upload
    bool upload_sub(Tex12* t, UINT sub, const uint8_t* src, size_t src_pitch) {
        if (!t || !t->res || !src) return false;
        const D3D12_RESOURCE_DESC d = t->res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 row_size = 0, total = 0;
        device->GetCopyableFootprints(&d, sub, 1, 0, &fp, &rows, &row_size, &total);
        if (total == 0 || rows == 0) return false;
        ID3D12Resource* buf = nullptr;
        UINT64 off = 0;
        uint8_t* cpu = nullptr;
        if (!alloc_upload(total, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, &buf, &off, &cpu)) return false;
        const UINT slices = std::max<UINT>(1u, fp.Footprint.Depth);
        const size_t copy = static_cast<size_t>(std::min<UINT64>(row_size, src_pitch));
        for (UINT z = 0; z < slices; ++z) {
            for (UINT r = 0; r < rows; ++r) {
                const size_t row_idx = static_cast<size_t>(z) * rows + r;
                uint8_t* dst = cpu + row_idx * fp.Footprint.RowPitch;
                std::memcpy(dst, src + row_idx * src_pitch, copy);
                if (copy < row_size) std::memset(dst + copy, 0, static_cast<size_t>(row_size) - copy);
            }
        }
        transition(t, D3D12_RESOURCE_STATE_COPY_DEST);
        D3D12_TEXTURE_COPY_LOCATION dl{};
        dl.pResource = t->res;
        dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dl.SubresourceIndex = sub;
        D3D12_TEXTURE_COPY_LOCATION sl{};
        sl.pResource = buf;
        sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        sl.PlacedFootprint = fp;
        sl.PlacedFootprint.Offset = off;
        list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        return true;
    }

    // Relit le mip 0 d'une texture (soumet et attend le GPU). Diagnostic uniquement.
    bool readback(Tex12* t, std::vector<uint8_t>& out, UINT& row_pitch) {
        if (!t || !t->res) return false;
        const D3D12_RESOURCE_DESC d = t->res->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{};
        UINT rows = 0;
        UINT64 row_size = 0, total = 0;
        device->GetCopyableFootprints(&d, 0, 1, 0, &fp, &rows, &row_size, &total);
        ID3D12Resource* rb = create_buffer(D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!rb) return false;
        const D3D12_RESOURCE_STATES prev = t->state;
        transition(t, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION dl{};
        dl.pResource = rb;
        dl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dl.PlacedFootprint = fp;
        D3D12_TEXTURE_COPY_LOCATION sl{};
        sl.pResource = t->res;
        sl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        sl.SubresourceIndex = 0;
        list->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
        transition(t, prev);
        flush_and_wait();
        void* p = nullptr;
        D3D12_RANGE rr{0, static_cast<SIZE_T>(total)};
        bool ok = false;
        if (SUCCEEDED(rb->Map(0, &rr, &p)) && p) {
            out.assign(static_cast<uint8_t*>(p), static_cast<uint8_t*>(p) + total);
            row_pitch = fp.Footprint.RowPitch;
            D3D12_RANGE none{0, 0};
            rb->Unmap(0, &none);
            ok = true;
        }
        rb->Release();
        return ok;
    }

    void push_frame_temp(Tex12* t) {
        if (!t) return;
        if (frame_temps.size() >= MAX_FRAME_TEMP_TEX) {
            destroy_tex(frame_temps.front());
            frame_temps.erase(frame_temps.begin());
        }
        frame_temps.push_back(t);
    }
    void clear_frame_temps() {
        for (auto*& t : frame_temps) destroy_tex(t);
        frame_temps.clear();
    }

    // Cree une surface D24S8 effacee a 1.0 (list doit etre ouverte)
    bool create_depth(uint32_t w, uint32_t h, ID3D12Resource*& ds, UINT& dsv) {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = DXGI_FORMAT_R24G8_TYPELESS;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        cv.DepthStencil.Depth = 1.0f;
        ds = nullptr;
        dsv = kInvalid;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                   &cv, IID_PPV_ARGS(&ds))) || !ds) {
            ds = nullptr;
            return false;
        }
        dsv = dsv_heap.alloc();
        if (dsv == kInvalid) { safe_release(ds); return false; }
        D3D12_DEPTH_STENCIL_VIEW_DESC dsvd{};
        dsvd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dsvd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(ds, &dsvd, dsv_heap.cpu(dsv));
        list->ClearDepthStencilView(dsv_heap.cpu(dsv), D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1.0f, 0, 0, nullptr);
        return true;
    }

    void destroy_depth(DepthBuf& db) {
        destroy_tex(db.snap);
        dsv_heap.release(db.dsv);
        db.dsv = kInvalid;
        defer_release(db.ds);
        db.ds = nullptr;
        db.w = db.h = 0;
    }

    // Copie instantanee d'une surface de profondeur pour lecture en texture (R24_UNORM_X8)
    Tex12* snapshot_depth(ID3D12Resource* ds, Tex12*& snap, uint32_t w, uint32_t h) {
        if (!ds || w == 0 || h == 0) return nullptr;
        if (!snap) snap = create_tex(w, h, 1, DXGI_FORMAT_R24G8_TYPELESS, false, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!snap) return nullptr;
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition.pResource = ds;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
        transition(snap, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyResource(snap->res, ds);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_DEPTH_WRITE;
        list->ResourceBarrier(1, &b);
        transition(snap, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return snap;
    }

    void destroy_offscreen(OffscreenRT& rt) {
        destroy_tex(rt.color);
        destroy_tex(rt.snap);
        rt.w = rt.h = 0;
    }

    UINT sampler_index(const D3D12_SAMPLER_DESC& sd) {
        const UINT i = samp_cpu.alloc();
        if (i != kInvalid) device->CreateSampler(&sd, samp_cpu.cpu(i));
        return i;
    }

    // ---------------------------------------------------------------- PSO
    ID3D12PipelineState* get_pso(const PsoKey& k, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps) {
        auto it = pso_cache.find(k);
        if (it != pso_cache.end()) return it->second;

        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root_sig;
        d.VS = { vs.data(), vs.size() };
        d.PS = { ps.data(), ps.size() };
        d.BlendState.AlphaToCoverageEnable = FALSE;
        d.BlendState.IndependentBlendEnable = FALSE;
        for (auto& rt : d.BlendState.RenderTarget) {
            rt.BlendEnable = FALSE;
            rt.LogicOpEnable = FALSE;
            rt.SrcBlend = D3D12_BLEND_ONE; rt.DestBlend = D3D12_BLEND_ZERO; rt.BlendOp = D3D12_BLEND_OP_ADD;
            rt.SrcBlendAlpha = D3D12_BLEND_ONE; rt.DestBlendAlpha = D3D12_BLEND_ZERO; rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
            rt.LogicOp = D3D12_LOGIC_OP_NOOP;
            rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        }
        auto& rt0 = d.BlendState.RenderTarget[0];
        rt0.BlendEnable = k.blend_en ? TRUE : FALSE;
        rt0.SrcBlend = static_cast<D3D12_BLEND>(k.src);
        rt0.DestBlend = static_cast<D3D12_BLEND>(k.dst);
        rt0.BlendOp = static_cast<D3D12_BLEND_OP>(k.op);
        rt0.SrcBlendAlpha = static_cast<D3D12_BLEND>(k.src_a);
        rt0.DestBlendAlpha = static_cast<D3D12_BLEND>(k.dst_a);
        rt0.BlendOpAlpha = static_cast<D3D12_BLEND_OP>(k.op_a);
        rt0.RenderTargetWriteMask = static_cast<UINT8>(k.write_mask & 0xF);
        d.SampleMask = UINT_MAX;

        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = static_cast<D3D12_CULL_MODE>(k.cull);
        d.RasterizerState.FrontCounterClockwise = k.front_ccw ? TRUE : FALSE;
        d.RasterizerState.DepthBias = 0;
        d.RasterizerState.DepthBiasClamp = 0.0f;
        d.RasterizerState.SlopeScaledDepthBias = 0.0f;
        d.RasterizerState.DepthClipEnable = TRUE;
        d.RasterizerState.MultisampleEnable = FALSE;
        d.RasterizerState.AntialiasedLineEnable = FALSE;
        d.RasterizerState.ForcedSampleCount = 0;
        d.RasterizerState.ConservativeRaster = D3D12_CONSERVATIVE_RASTERIZATION_MODE_OFF;

        d.DepthStencilState.DepthEnable = k.depth_en ? TRUE : FALSE;
        d.DepthStencilState.DepthWriteMask = k.depth_write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
        d.DepthStencilState.DepthFunc = static_cast<D3D12_COMPARISON_FUNC>(k.depth_func);
        auto map_sop = [](uint32_t op) -> D3D12_STENCIL_OP {
            switch (op & 0xFu) {
                case 1: return D3D12_STENCIL_OP_ZERO;
                case 3: case 4: return D3D12_STENCIL_OP_REPLACE;
                case 5: return D3D12_STENCIL_OP_INCR_SAT;
                case 6: return D3D12_STENCIL_OP_DECR_SAT;
                case 7: return D3D12_STENCIL_OP_INVERT;
                case 8: return D3D12_STENCIL_OP_INCR;
                case 9: return D3D12_STENCIL_OP_DECR;
                default: return D3D12_STENCIL_OP_KEEP;
            }
        };
        if (k.stencil_ctl & 1u) {
            d.DepthStencilState.StencilEnable = TRUE;
            d.DepthStencilState.StencilReadMask  = static_cast<UINT8>((k.stencil_ctl >> 8) & 0xFFu);
            d.DepthStencilState.StencilWriteMask = static_cast<UINT8>((k.stencil_ctl >> 16) & 0xFFu);
            const D3D12_COMPARISON_FUNC ff = static_cast<D3D12_COMPARISON_FUNC>(((k.stencil_ctl >> 2) & 7u) + 1u);
            d.DepthStencilState.FrontFace.StencilFailOp      = map_sop(k.stencil_ops >> 0);
            d.DepthStencilState.FrontFace.StencilPassOp      = map_sop(k.stencil_ops >> 4);
            d.DepthStencilState.FrontFace.StencilDepthFailOp = map_sop(k.stencil_ops >> 8);
            d.DepthStencilState.FrontFace.StencilFunc        = ff;
            if (k.stencil_ctl & 2u) {
                const D3D12_COMPARISON_FUNC bf = static_cast<D3D12_COMPARISON_FUNC>(((k.stencil_ctl >> 5) & 7u) + 1u);
                d.DepthStencilState.BackFace.StencilFailOp      = map_sop(k.stencil_ops >> 12);
                d.DepthStencilState.BackFace.StencilPassOp      = map_sop(k.stencil_ops >> 16);
                d.DepthStencilState.BackFace.StencilDepthFailOp = map_sop(k.stencil_ops >> 20);
                d.DepthStencilState.BackFace.StencilFunc        = bf;
            } else {
                d.DepthStencilState.BackFace = d.DepthStencilState.FrontFace;
            }
        } else {
            d.DepthStencilState.StencilEnable = FALSE;
            d.DepthStencilState.StencilReadMask = 0xFF;
            d.DepthStencilState.StencilWriteMask = 0xFF;
            const D3D12_DEPTH_STENCILOP_DESC sop = { D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_COMPARISON_FUNC_ALWAYS };
            d.DepthStencilState.FrontFace = sop;
            d.DepthStencilState.BackFace = sop;
        }

        if (k.kind == 2)      d.InputLayout = { nullptr, 0 };
        else if (k.kind == 1) d.InputLayout = { kGcnLayout, static_cast<UINT>(sizeof(kGcnLayout) / sizeof(kGcnLayout[0])) };
        else                  d.InputLayout = { kLegacyLayout, static_cast<UINT>(sizeof(kLegacyLayout) / sizeof(kLegacyLayout[0])) };
        d.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = (k.num_rts > 0 && k.num_rts <= kMaxMrts) ? k.num_rts : 1;
        d.RTVFormats[0] = static_cast<DXGI_FORMAT>(k.rtv_fmt);
        for (UINT r = 1; r < d.NumRenderTargets; ++r) {
            d.RTVFormats[r] = k.rtv_fmts[r] ? static_cast<DXGI_FORMAT>(k.rtv_fmts[r]) : d.RTVFormats[0];
        }
        d.DSVFormat = static_cast<DXGI_FORMAT>(k.dsv_fmt);
        d.SampleDesc.Count = 1;
        d.SampleDesc.Quality = 0;

        ID3D12PipelineState* pso = nullptr;
        const HRESULT hr = device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
        if (FAILED(hr)) {
            static int s_logs = 0;
            if (s_logs++ < 8) {
                std::cerr << "[D3D12] Echec creation PSO (hr=0x" << std::hex << hr << std::dec << ", kind=" << k.kind << ")\n";
                ID3D12InfoQueue* iq = nullptr;
                if (SUCCEEDED(device->QueryInterface(IID_PPV_ARGS(&iq))) && iq) {
                    const UINT64 n = iq->GetNumStoredMessages();
                    for (UINT64 i = (n > 5 ? n - 5 : 0); i < n; ++i) {
                        SIZE_T len = 0;
                        iq->GetMessage(i, nullptr, &len);
                        if (len > 0) {
                            std::vector<uint8_t> buf(len);
                            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                            if (SUCCEEDED(iq->GetMessage(i, msg, &len)) && msg->pDescription)
                                std::cerr << "  [D3D12_MSG] " << msg->pDescription << "\n";
                        }
                    }
                    iq->ClearStoredMessages();
                    iq->Release();
                }
            }
            pso = nullptr;
        }
        pso_cache.emplace(k, pso);
        return pso;
    }

    // ---------------------------------------------------------------- cibles
    Target backbuffer_target(bool with_depth) {
        Target t;
        t.color = &backbuf[frame_idx];
        t.rtv = rtv_heap.cpu(t.color->rtv);
        t.mrt_colors[0] = t.color;
        t.mrt_rtvs[0] = t.rtv;
        t.mrt_count = 1;
        t.has_dsv = with_depth && main_dsv != kInvalid;
        if (t.has_dsv) t.dsv = dsv_heap.cpu(main_dsv);
        t.w = static_cast<uint32_t>(width);
        t.h = static_cast<uint32_t>(height);
        return t;
    }
    Target current_target() {
        if (active_rt_base != 0) {
            auto it = offscreen_rts.find(active_rt_base);
            if (it != offscreen_rts.end() && it->second.color) {
                Target t;
                t.color = it->second.color;
                t.rtv = rtv_heap.cpu(t.color->rtv);
                t.mrt_colors[0] = t.color;
                t.mrt_rtvs[0] = t.rtv;
                uint32_t cnt = 1;
                for (uint32_t r = 1; r < active_rt_count && r < kMaxMrts; ++r) {
                    if (active_rt_bases[r] == 0) break;
                    auto mit = offscreen_rts.find(active_rt_bases[r]);
                    if (mit == offscreen_rts.end() || !mit->second.color) break;
                    t.mrt_colors[cnt] = mit->second.color;
                    t.mrt_rtvs[cnt] = rtv_heap.cpu(mit->second.color->rtv);
                    ++cnt;
                }
                t.mrt_count = cnt;
                t.has_dsv = false;
                if (active_z_base != 0) {
                    auto dit = depth_bufs.find(active_z_base);
                    if (dit != depth_bufs.end() && dit->second.dsv != kInvalid) {
                        t.has_dsv = true;
                        t.dsv = dsv_heap.cpu(dit->second.dsv);
                    }
                }
                t.w = it->second.w;
                t.h = it->second.h;
                return t;
            }
        }
        return backbuffer_target(true);
    }

    // ---------------------------------------------------------------- draw generique
    bool record_draw(const Target& tg, PsoKey key, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps,
                     const void* vdata, UINT stride, UINT vcount, const void* cbdata, UINT cbbytes,
                     Tex12* const srvs[kTableSize], const UINT samps[kTableSize],
                     const D3D12_VIEWPORT& vp, const D3D12_RECT& sc, const float blend_factor[4],
                     uint8_t stencil_ref = 0, const uint32_t* indices = nullptr, UINT icount = 0) {
        key.rtv_fmt = static_cast<uint32_t>(tg.color->fmt);
        key.num_rts = tg.mrt_count;
        for (uint32_t r = 0; r < tg.mrt_count && r < kMaxMrts; ++r) {
            key.rtv_fmts[r] = static_cast<uint8_t>(tg.mrt_colors[r]->fmt);
        }
        if (tg.has_dsv) {
            key.dsv_fmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
        } else {
            key.dsv_fmt = DXGI_FORMAT_UNKNOWN;
            key.depth_en = 0; key.depth_write = 0; key.depth_func = D3D12_COMPARISON_FUNC_ALWAYS;
            key.stencil_ctl = 0; key.stencil_ops = 0;
        }
        ID3D12PipelineState* pso = get_pso(key, vs, ps);
        if (!pso) return false;

        // Tables de samplers : reutilise une combinaison deja copiee dans le tas visible
        const uint64_t samp_key = fnv1a(samps, sizeof(UINT) * kTableSize);
        const bool samp_cached = samp_tables.count(samp_key) != 0;
        const UINT64 vbytes = static_cast<UINT64>(vcount) * stride;
        const UINT64 ibytes = (indices && icount > 0) ? (static_cast<UINT64>(icount) * sizeof(uint32_t)) : 0ULL;
        reserve(vbytes + ibytes + cbbytes + 1024, samp_cached ? 0 : kTableSize);

        auto is_bound_rt = [&](const Tex12* t) -> bool {
            if (!t) return false;
            for (uint32_t r = 0; r < tg.mrt_count; ++r) if (tg.mrt_colors[r] == t) return true;
            return false;
        };
        Tex12* safe_srvs[kTableSize]{};
        for (UINT i = 0; i < kTableSize; ++i) {
            if (srvs[i] && !is_bound_rt(srvs[i])) {
                safe_srvs[i] = srvs[i];
                transition(safe_srvs[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
        }
        for (uint32_t r = 0; r < tg.mrt_count; ++r) {
            transition(tg.mrt_colors[r], D3D12_RESOURCE_STATE_RENDER_TARGET);
        }

        ID3D12Resource* vb_res = nullptr; UINT64 vb_off = 0; uint8_t* vb_cpu = nullptr;
        if (!alloc_upload(vbytes, 16, &vb_res, &vb_off, &vb_cpu)) return false;
        std::memcpy(vb_cpu, vdata, static_cast<size_t>(vbytes));
        ID3D12Resource* ib_res = nullptr; UINT64 ib_off = 0; uint8_t* ib_cpu = nullptr;
        if (ibytes > 0) {
            if (!alloc_upload(ibytes, 16, &ib_res, &ib_off, &ib_cpu)) return false;
            std::memcpy(ib_cpu, indices, static_cast<size_t>(ibytes));
        }
        ID3D12Resource* cb_res = nullptr; UINT64 cb_off = 0; uint8_t* cb_cpu = nullptr;
        const UINT cb_alloc = (cbbytes + 255u) & ~255u;
        if (!alloc_upload(cb_alloc, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, &cb_res, &cb_off, &cb_cpu)) return false;
        std::memset(cb_cpu, 0, cb_alloc);
        std::memcpy(cb_cpu, cbdata, cbbytes);

        // Table SRV (anneau de la frame)
        const UINT srv_base = frame_idx * kSrvRingPerFrame + srv_ring_pos;
        srv_ring_pos += kTableSize;
        D3D12_CPU_DESCRIPTOR_HANDLE srv_dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
        srv_dst.ptr += static_cast<SIZE_T>(srv_base) * srv_inc;
        for (UINT i = 0; i < kTableSize; ++i) {
            D3D12_CPU_DESCRIPTOR_HANDLE d = srv_dst;
            d.ptr += static_cast<SIZE_T>(i) * srv_inc;
            const UINT src_idx = (safe_srvs[i] && safe_srvs[i]->srv != kInvalid) ? safe_srvs[i]->srv : null_srv;
            device->CopyDescriptorsSimple(1, d, srv_cpu.cpu(src_idx), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }
        D3D12_GPU_DESCRIPTOR_HANDLE srv_table = srv_gpu->GetGPUDescriptorHandleForHeapStart();
        srv_table.ptr += static_cast<UINT64>(srv_base) * srv_inc;

        UINT samp_base = 0;
        auto sit = samp_tables.find(samp_key);
        if (sit != samp_tables.end()) {
            samp_base = sit->second;
        } else {
            samp_base = samp_gpu_next;
            samp_gpu_next += kTableSize;
            D3D12_CPU_DESCRIPTOR_HANDLE sd = samp_gpu->GetCPUDescriptorHandleForHeapStart();
            sd.ptr += static_cast<SIZE_T>(samp_base) * samp_inc;
            for (UINT i = 0; i < kTableSize; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE d = sd;
                d.ptr += static_cast<SIZE_T>(i) * samp_inc;
                device->CopyDescriptorsSimple(1, d, samp_cpu.cpu(samps[i] != kInvalid ? samps[i] : samp_clamp),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            }
            samp_tables.emplace(samp_key, samp_base);
        }
        D3D12_GPU_DESCRIPTOR_HANDLE samp_table = samp_gpu->GetGPUDescriptorHandleForHeapStart();
        samp_table.ptr += static_cast<UINT64>(samp_base) * samp_inc;

        list->SetPipelineState(pso);
        list->SetGraphicsRootSignature(root_sig);
        list->SetGraphicsRootConstantBufferView(0, cb_res->GetGPUVirtualAddress() + cb_off);
        list->SetGraphicsRootDescriptorTable(1, srv_table);
        list->SetGraphicsRootDescriptorTable(2, samp_table);
        list->OMSetRenderTargets(tg.mrt_count, tg.mrt_rtvs, FALSE, tg.has_dsv ? &tg.dsv : nullptr);
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->OMSetBlendFactor(blend_factor);
        list->OMSetStencilRef(stencil_ref);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        D3D12_VERTEX_BUFFER_VIEW vbv{};
        vbv.BufferLocation = vb_res->GetGPUVirtualAddress() + vb_off;
        vbv.SizeInBytes = static_cast<UINT>(vbytes);
        vbv.StrideInBytes = stride;
        list->IASetVertexBuffers(0, 1, &vbv);
        if (ib_res && icount > 0) {
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = ib_res->GetGPUVirtualAddress() + ib_off;
            ibv.SizeInBytes = static_cast<UINT>(ibytes);
            ibv.Format = DXGI_FORMAT_R32_UINT;
            list->IASetIndexBuffer(&ibv);
            list->DrawIndexedInstanced(icount, 1, 0, 0, 0);
        } else {
            list->DrawInstanced(vcount, 1, 0, 0);
        }
        return true;
    }

    // ---------------------------------------------------------------- buffers V# (ByteAddressBuffer / RWByteAddressBuffer)
    Tex12* create_raw_buf(UINT64 bytes, bool allow_uav = false) {
        bytes = (bytes + 15ULL) & ~15ULL;
        if (bytes == 0) bytes = 16ULL;
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        d.Width = bytes;
        d.Height = 1;
        d.DepthOrArraySize = 1;
        d.MipLevels = 1;
        d.Format = DXGI_FORMAT_UNKNOWN;
        d.SampleDesc.Count = 1;
        d.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (allow_uav) d.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        ID3D12Resource* res = nullptr;
        if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST,
                                                   nullptr, IID_PPV_ARGS(&res))) || !res)
            return nullptr;
        const UINT srv = srv_cpu.alloc();
        if (srv == kInvalid) { res->Release(); return nullptr; }
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R32_TYPELESS;
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.FirstElement = 0;
        sd.Buffer.NumElements = static_cast<UINT>(bytes / 4ULL);
        sd.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        device->CreateShaderResourceView(res, &sd, srv_cpu.cpu(srv));
        UINT uav = kInvalid;
        if (allow_uav) {
            uav = srv_cpu.alloc();
            if (uav == kInvalid) { srv_cpu.release(srv); res->Release(); return nullptr; }
            D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
            ud.Format = DXGI_FORMAT_R32_TYPELESS;
            ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            ud.Buffer.FirstElement = 0;
            ud.Buffer.NumElements = static_cast<UINT>(bytes / 4ULL);
            ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
            device->CreateUnorderedAccessView(res, nullptr, &ud, srv_cpu.cpu(uav));
        }
        Tex12* t = new (std::nothrow) Tex12();
        if (!t) { srv_cpu.release(srv); srv_cpu.release(uav); res->Release(); return nullptr; }
        t->res = res; t->state = D3D12_RESOURCE_STATE_COPY_DEST; t->srv = srv; t->uav = uav; t->w = static_cast<uint32_t>(bytes);
        return t;
    }

    Tex12* resolve_vsharp_buf(const uint32_t vsharp[4]) {
        const uint64_t base = static_cast<uint64_t>(vsharp[0]) | (static_cast<uint64_t>(vsharp[1] & 0xFFFU) << 32);
        const uint32_t stride = (vsharp[1] >> 16) & 0x3FFFU;
        const uint32_t nrec = vsharp[2];
        if (base == 0) return nullptr;
        uint64_t bytes = (stride > 0 && nrec > 0) ? (static_cast<uint64_t>(nrec) * stride + 16ULL)
                                                : (nrec > 0 ? static_cast<uint64_t>(nrec) : 4096ULL);
        bytes = std::min<uint64_t>((bytes + 15ULL) & ~15ULL, 32ULL << 20);
        if (!gcn_is_valid_ptr(base, static_cast<size_t>(bytes))) return nullptr;

        auto it = vb_cache.find(base);
        if (it != vb_cache.end() && it->second.bytes >= bytes && it->second.checked_frame == cur_frame) {
            return it->second.buf;
        }
        const uint64_t hlen = std::min<uint64_t>(bytes, 4096ULL);
        uint64_t h = fnv1a(reinterpret_cast<const void*>(base), static_cast<size_t>(hlen));
        if (bytes > 4096ULL) {
            h ^= fnv1a(reinterpret_cast<const void*>(base + bytes - 4096ULL), 4096);
        }
        if (it != vb_cache.end() && it->second.bytes >= bytes && it->second.content_hash == h) {
            it->second.checked_frame = cur_frame;
            return it->second.buf;
        }
        Tex12* buf = (it != vb_cache.end() && it->second.bytes >= bytes) ? it->second.buf : nullptr;
        if (!buf) {
            if (it != vb_cache.end()) { destroy_tex(it->second.buf); vb_cache.erase(it); }
            buf = create_raw_buf(bytes);
            if (!buf) return nullptr;
        }
        reserve(bytes + 512ULL, 0);
        ID3D12Resource* up = nullptr; UINT64 off = 0; uint8_t* cpu = nullptr;
        if (!alloc_upload(bytes, 16, &up, &off, &cpu)) {
            if (vb_cache.find(base) == vb_cache.end()) destroy_tex(buf);
            return nullptr;
        }
        std::memcpy(cpu, reinterpret_cast<const void*>(base), static_cast<size_t>(bytes));
        transition(buf, D3D12_RESOURCE_STATE_COPY_DEST);
        list->CopyBufferRegion(buf->res, 0, up, off, bytes);
        transition(buf, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        vb_cache[base] = { buf, bytes, h, cur_frame };
        return buf;
    }

    bool record_draw_gpu_vs(const Target& tg, PsoKey key, const std::vector<uint8_t>& vs, const std::vector<uint8_t>& ps,
                            const uint32_t* indices, UINT icount, UINT inst_count,
                            const void* vs_cb, UINT vs_cb_bytes, Tex12* const vs_srvs[kTableSize],
                            const void* ps_cb, UINT ps_cb_bytes, Tex12* const ps_srvs[kTableSize],
                            const UINT samps[kTableSize], const D3D12_VIEWPORT& vp, const D3D12_RECT& sc,
                            const float blend_factor[4], uint8_t stencil_ref) {
        key.rtv_fmt = static_cast<uint32_t>(tg.color->fmt);
        key.num_rts = tg.mrt_count;
        for (uint32_t r = 0; r < tg.mrt_count && r < kMaxMrts; ++r) {
            key.rtv_fmts[r] = static_cast<uint8_t>(tg.mrt_colors[r]->fmt);
        }
        if (tg.has_dsv) {
            key.dsv_fmt = DXGI_FORMAT_D24_UNORM_S8_UINT;
        } else {
            key.dsv_fmt = DXGI_FORMAT_UNKNOWN;
            key.depth_en = 0; key.depth_write = 0; key.depth_func = D3D12_COMPARISON_FUNC_ALWAYS;
            key.stencil_ctl = 0; key.stencil_ops = 0;
        }
        ID3D12PipelineState* pso = get_pso(key, vs, ps);
        if (!pso) return false;

        const uint64_t samp_key = fnv1a(samps, sizeof(UINT) * kTableSize);
        const bool samp_cached = samp_tables.count(samp_key) != 0;
        const UINT64 ibytes = (indices && icount > 0) ? (static_cast<UINT64>(icount) * sizeof(uint32_t)) : 0ULL;
        reserve(ibytes + vs_cb_bytes + ps_cb_bytes + 1024, samp_cached ? 0 : kTableSize);
        if (srv_ring_pos + kTableSize * 2 > kSrvRingPerFrame) {
            flush_and_wait();
        }

        auto is_bound_rt = [&](const Tex12* t) -> bool {
            if (!t) return false;
            for (uint32_t r = 0; r < tg.mrt_count; ++r) if (tg.mrt_colors[r] == t) return true;
            return false;
        };
        Tex12* safe_ps_srvs[kTableSize]{};
        for (UINT i = 0; i < kTableSize; ++i) {
            if (ps_srvs[i] && !is_bound_rt(ps_srvs[i])) {
                safe_ps_srvs[i] = ps_srvs[i];
                transition(safe_ps_srvs[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            }
            if (vs_srvs[i]) transition(vs_srvs[i], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }
        for (uint32_t r = 0; r < tg.mrt_count; ++r) {
            transition(tg.mrt_colors[r], D3D12_RESOURCE_STATE_RENDER_TARGET);
        }

        ID3D12Resource* ib_res = nullptr; UINT64 ib_off = 0; uint8_t* ib_cpu = nullptr;
        if (ibytes > 0) {
            if (!alloc_upload(ibytes, 16, &ib_res, &ib_off, &ib_cpu)) return false;
            std::memcpy(ib_cpu, indices, static_cast<size_t>(ibytes));
        }
        auto upload_cb = [&](const void* data, UINT bytes, ID3D12Resource*& out_r, UINT64& out_o) -> bool {
            const UINT alloc = (bytes + 255u) & ~255u;
            uint8_t* cpu = nullptr;
            if (!alloc_upload(alloc, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, &out_r, &out_o, &cpu)) return false;
            std::memset(cpu, 0, alloc);
            std::memcpy(cpu, data, bytes);
            return true;
        };
        ID3D12Resource* ps_cb_res = nullptr; UINT64 ps_cb_off = 0;
        ID3D12Resource* vs_cb_res = nullptr; UINT64 vs_cb_off = 0;
        if (!upload_cb(ps_cb, ps_cb_bytes, ps_cb_res, ps_cb_off)) return false;
        if (!upload_cb(vs_cb, vs_cb_bytes, vs_cb_res, vs_cb_off)) return false;

        auto make_srv_table = [&](Tex12* const tbl[kTableSize]) -> D3D12_GPU_DESCRIPTOR_HANDLE {
            const UINT base_idx = frame_idx * kSrvRingPerFrame + srv_ring_pos;
            srv_ring_pos += kTableSize;
            D3D12_CPU_DESCRIPTOR_HANDLE dst = srv_gpu->GetCPUDescriptorHandleForHeapStart();
            dst.ptr += static_cast<SIZE_T>(base_idx) * srv_inc;
            for (UINT i = 0; i < kTableSize; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE d = dst;
                d.ptr += static_cast<SIZE_T>(i) * srv_inc;
                const UINT src_idx = (tbl[i] && tbl[i]->srv != kInvalid) ? tbl[i]->srv : null_srv;
                device->CopyDescriptorsSimple(1, d, srv_cpu.cpu(src_idx), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
            }
            D3D12_GPU_DESCRIPTOR_HANDLE g = srv_gpu->GetGPUDescriptorHandleForHeapStart();
            g.ptr += static_cast<UINT64>(base_idx) * srv_inc;
            return g;
        };
        const D3D12_GPU_DESCRIPTOR_HANDLE ps_srv_tbl = make_srv_table(safe_ps_srvs);
        const D3D12_GPU_DESCRIPTOR_HANDLE vs_srv_tbl = make_srv_table(vs_srvs);

        UINT samp_base = 0;
        auto sit = samp_tables.find(samp_key);
        if (sit != samp_tables.end()) {
            samp_base = sit->second;
        } else {
            samp_base = samp_gpu_next;
            samp_gpu_next += kTableSize;
            D3D12_CPU_DESCRIPTOR_HANDLE sd = samp_gpu->GetCPUDescriptorHandleForHeapStart();
            sd.ptr += static_cast<SIZE_T>(samp_base) * samp_inc;
            for (UINT i = 0; i < kTableSize; ++i) {
                D3D12_CPU_DESCRIPTOR_HANDLE d = sd;
                d.ptr += static_cast<SIZE_T>(i) * samp_inc;
                device->CopyDescriptorsSimple(1, d, samp_cpu.cpu(samps[i] != kInvalid ? samps[i] : samp_clamp),
                                              D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
            }
            samp_tables.emplace(samp_key, samp_base);
        }
        D3D12_GPU_DESCRIPTOR_HANDLE samp_table = samp_gpu->GetGPUDescriptorHandleForHeapStart();
        samp_table.ptr += static_cast<UINT64>(samp_base) * samp_inc;

        list->SetPipelineState(pso);
        list->SetGraphicsRootSignature(root_sig);
        list->SetGraphicsRootConstantBufferView(0, ps_cb_res->GetGPUVirtualAddress() + ps_cb_off);
        list->SetGraphicsRootDescriptorTable(1, ps_srv_tbl);
        list->SetGraphicsRootDescriptorTable(2, samp_table);
        list->SetGraphicsRootConstantBufferView(3, vs_cb_res->GetGPUVirtualAddress() + vs_cb_off);
        list->SetGraphicsRootDescriptorTable(4, vs_srv_tbl);
        list->OMSetRenderTargets(tg.mrt_count, tg.mrt_rtvs, FALSE, tg.has_dsv ? &tg.dsv : nullptr);
        list->RSSetViewports(1, &vp);
        list->RSSetScissorRects(1, &sc);
        list->OMSetBlendFactor(blend_factor);
        list->OMSetStencilRef(stencil_ref);
        list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        if (ib_res && icount > 0) {
            D3D12_INDEX_BUFFER_VIEW ibv{};
            ibv.BufferLocation = ib_res->GetGPUVirtualAddress() + ib_off;
            ibv.SizeInBytes = static_cast<UINT>(ibytes);
            ibv.Format = DXGI_FORMAT_R32_UINT;
            list->IASetIndexBuffer(&ibv);
            list->DrawIndexedInstanced(icount, inst_count, 0, 0, 0);
        } else {
            list->DrawInstanced(icount, inst_count, 0, 0);
        }
        return true;
    }

    // ---------------------------------------------------------------- textures (T#)
    Tex12* resolve_tsharp(const uint32_t* ts, const uint32_t* tsharp_uv, bool* out_is_rt, bool* out_is_bc4, bool gcn_raw);
};

static DXGI_FORMAT gcn_tsharp_to_dxgi(uint32_t dfmt, uint32_t nfmt, bool raw_rgba) {
    const bool srgb = (nfmt == 9U);
    const bool snorm = (nfmt == 1U);
    const bool uint_f = (nfmt == 4U);
    const bool sint_f = (nfmt == 5U);
    const bool unorm = (nfmt == 0U);
    switch (dfmt) {
        case 19: case 35: return srgb ? DXGI_FORMAT_BC1_UNORM_SRGB : DXGI_FORMAT_BC1_UNORM;
        case 20: case 36: return srgb ? DXGI_FORMAT_BC2_UNORM_SRGB : DXGI_FORMAT_BC2_UNORM;
        case 21: case 37: return srgb ? DXGI_FORMAT_BC3_UNORM_SRGB : DXGI_FORMAT_BC3_UNORM;
        case 38: return snorm ? DXGI_FORMAT_BC4_SNORM : DXGI_FORMAT_BC4_UNORM;
        case 39: return snorm ? DXGI_FORMAT_BC5_SNORM : DXGI_FORMAT_BC5_UNORM;
        case 40: return (sint_f || snorm) ? DXGI_FORMAT_BC6H_SF16 : DXGI_FORMAT_BC6H_UF16;
        case 41: return srgb ? DXGI_FORMAT_BC7_UNORM_SRGB : DXGI_FORMAT_BC7_UNORM;
        case 14: return uint_f ? DXGI_FORMAT_R32G32B32A32_UINT : (sint_f ? DXGI_FORMAT_R32G32B32A32_SINT : DXGI_FORMAT_R32G32B32A32_FLOAT);
        case 12: return unorm ? DXGI_FORMAT_R16G16B16A16_UNORM : (snorm ? DXGI_FORMAT_R16G16B16A16_SNORM : (uint_f ? DXGI_FORMAT_R16G16B16A16_UINT : (sint_f ? DXGI_FORMAT_R16G16B16A16_SINT : DXGI_FORMAT_R16G16B16A16_FLOAT)));
        case 11: return uint_f ? DXGI_FORMAT_R32G32_UINT : (sint_f ? DXGI_FORMAT_R32G32_SINT : DXGI_FORMAT_R32G32_FLOAT);
        case 7:  return DXGI_FORMAT_R11G11B10_FLOAT;
        case 9:  return uint_f ? DXGI_FORMAT_R10G10B10A2_UINT : DXGI_FORMAT_R10G10B10A2_UNORM;
        case 5:  return unorm ? DXGI_FORMAT_R16G16_UNORM : (snorm ? DXGI_FORMAT_R16G16_SNORM : (uint_f ? DXGI_FORMAT_R16G16_UINT : (sint_f ? DXGI_FORMAT_R16G16_SINT : DXGI_FORMAT_R16G16_FLOAT)));
        case 4:  return uint_f ? DXGI_FORMAT_R32_UINT : (sint_f ? DXGI_FORMAT_R32_SINT : DXGI_FORMAT_R32_FLOAT);
        case 2:  return unorm ? DXGI_FORMAT_R16_UNORM : (snorm ? DXGI_FORMAT_R16_SNORM : (uint_f ? DXGI_FORMAT_R16_UINT : (sint_f ? DXGI_FORMAT_R16_SINT : DXGI_FORMAT_R16_FLOAT)));
        case 10:
            if (!raw_rgba) return DXGI_FORMAT_UNKNOWN;
            return srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : (snorm ? DXGI_FORMAT_R8G8B8A8_SNORM : (uint_f ? DXGI_FORMAT_R8G8B8A8_UINT : (sint_f ? DXGI_FORMAT_R8G8B8A8_SINT : DXGI_FORMAT_R8G8B8A8_UNORM)));
        case 3:
            if (!raw_rgba) return DXGI_FORMAT_UNKNOWN;
            return snorm ? DXGI_FORMAT_R8G8_SNORM : (uint_f ? DXGI_FORMAT_R8G8_UINT : (sint_f ? DXGI_FORMAT_R8G8_SINT : DXGI_FORMAT_R8G8_UNORM));
        case 1:
            if (!raw_rgba) return DXGI_FORMAT_UNKNOWN;
            return snorm ? DXGI_FORMAT_R8_SNORM : (uint_f ? DXGI_FORMAT_R8_UINT : (sint_f ? DXGI_FORMAT_R8_SINT : DXGI_FORMAT_R8_UNORM));
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

// Resout le T# en texture D3D12 (RT hors ecran, DepthBuf, Cube/Array/3D/1D/HDR/BCn multi-mip...).
Tex12* D3D12Backend::Impl::resolve_tsharp(const uint32_t* ts, const uint32_t* tsharp_uv,
                                          bool* out_is_rt, bool* out_is_bc4, bool gcn_raw) {
    if (!ts) return nullptr;
    const uint64_t key = (static_cast<uint64_t>(ts[0]) << 8) |
                         (static_cast<uint64_t>(ts[1] & 0x3FU) << 40);
    if (key == 0) return nullptr;

    auto rtit = offscreen_rts.find(key);
    if (rtit != offscreen_rts.end()) {
        auto& rt = rtit->second;
        bool is_active_rt = false;
        for (uint32_t r = 0; r < active_rt_count && r < kMaxMrts; ++r) {
            if (key == active_rt_bases[r]) { is_active_rt = true; break; }
        }
        if (is_active_rt) {
            if (!rt.color) return nullptr;
            if (!rt.snap && rt.w > 0 && rt.h > 0) {
                rt.snap = create_tex(rt.w, rt.h, 1, rt.fmt, false, D3D12_RESOURCE_STATE_COPY_DEST);
            }
            if (!rt.snap) return nullptr;
            transition(rt.color, D3D12_RESOURCE_STATE_COPY_SOURCE);
            transition(rt.snap, D3D12_RESOURCE_STATE_COPY_DEST);
            list->CopyResource(rt.snap->res, rt.color->res);
            transition(rt.snap, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (out_is_rt) *out_is_rt = true;
            return rt.snap;
        }
        if (rt.color) {
            if (out_is_rt) *out_is_rt = true;
            return rt.color;
        }
    }

    const uint32_t dfmt_t  = (ts[1] >> 20) & 0x3FU;
    const uint32_t nfmt_t  = (ts[1] >> 26) & 0xFU;
    const uint32_t tile_t  = (ts[3] >> 20) & 0x1FU;
    const uint32_t w_t     = (ts[2] & 0x3FFFU) + 1U;
    const uint32_t h_t     = ((ts[2] >> 14) & 0x3FFFU) + 1U;
    uint32_t       pitch_t = ((ts[4] >> 13) & 0x3FFFU) + 1U;
    if (pitch_t < w_t) pitch_t = w_t;
    const uint32_t base_lvl = (ts[3] >> 12) & 0xFU;
    const uint32_t last_lvl = (ts[3] >> 16) & 0xFU;
    const uint32_t ttype    = (ts[3] >> 28) & 0xFU;
    const uint32_t depth_t4 = (ts[4] & 0x1FFFU) + 1U;
    const uint32_t base_arr = ts[5] & 0x1FFFU;
    const uint32_t last_arr = (ts[5] >> 13) & 0x1FFFU;

    Kernel::GcnTexDim dim_t = Kernel::GcnTexDim::Tex2D;
    uint32_t depth_t = 1U;
    if (ttype == 8U) {
        dim_t = Kernel::GcnTexDim::Tex1D;
    } else if (ttype == 10U) {
        dim_t = Kernel::GcnTexDim::Tex3D;
        depth_t = std::min<uint32_t>(depth_t4, 2048U);
    } else if (ttype == 11U || ttype == 12U || ttype == 13U || ttype == 14U) {
        dim_t = Kernel::GcnTexDim::Tex2DArray;
        const uint32_t slices = (last_arr >= base_arr && last_arr > 0)
                                    ? (last_arr - base_arr + 1U)
                                    : (ttype == 11U ? std::max(6U, depth_t4) : depth_t4);
        depth_t = std::min<uint32_t>(slices, 2048U);
    }
    const uint32_t view_w = std::max(1U, w_t >> base_lvl);
    const uint32_t view_h = (dim_t == Kernel::GcnTexDim::Tex1D) ? 1U : std::max(1U, h_t >> base_lvl);
    const uint32_t view_d = (dim_t == Kernel::GcnTexDim::Tex3D) ? std::max(1U, depth_t >> base_lvl) : depth_t;
    uint32_t max_mips = 1U;
    {
        uint32_t mw = view_w, mh = view_h, md = (dim_t == Kernel::GcnTexDim::Tex3D) ? view_d : 1U;
        while (mw > 1U || mh > 1U || md > 1U) { mw >>= 1; mh >>= 1; md >>= 1; ++max_mips; }
    }
    const uint32_t mip_req = (last_lvl >= base_lvl) ? std::min<uint32_t>(last_lvl - base_lvl + 1U, max_mips) : 1U;

    const bool is_dyn_yuv = ((tsharp_uv != nullptr || gcn_raw) && (dfmt_t == 1 || dfmt_t == 3) && (tile_t == 8 || tile_t == 31));
    const bool is_dyn_tex = is_dyn_yuv;

    auto dbit = depth_bufs.find(key);
    if (dbit != depth_bufs.end() && dbit->second.ds) {
        auto& db = dbit->second;
        if (Tex12* s = snapshot_depth(db.ds, db.snap, db.w, db.h)) {
            if (out_is_rt) *out_is_rt = true;
            return s;
        }
    }

    if (!is_dyn_tex) {
        auto it = tex_cache.find(key);
        if (it != tex_cache.end()) {
            auto& c = it->second;
            if (c.w == w_t && c.h == h_t && c.depth == depth_t && c.mips == mip_req &&
                c.dim == static_cast<uint32_t>(dim_t) && c.dfmt == dfmt_t && c.tile == tile_t &&
                c.checked_frame == cur_frame) {
                if (out_is_bc4) *out_is_bc4 = c.is_bc4_native;
                return c.tex;
            }
        }
    }

    const bool check_hash = !is_dyn_tex;
    uint64_t cur_hash = 0;
    if (check_hash) {
        uint32_t bpp_x2 = 8;
        switch (dfmt_t) {
            case 1: bpp_x2 = 2; break;
            case 3: case 16: case 17: case 18: case 19: bpp_x2 = 4; break;
            case 35: case 38: bpp_x2 = 1; break;
            case 36: case 37: case 39: case 40: case 41: bpp_x2 = 2; break;
            case 11: case 12: bpp_x2 = 16; break;
            case 13: bpp_x2 = 24; break;
            case 14: bpp_x2 = 32; break;
            default: bpp_x2 = 8; break;
        }
        const size_t approx = static_cast<size_t>(pitch_t) * h_t * bpp_x2 / 2;
        if (approx >= 8 && approx <= (256ULL * 1024ULL * 1024ULL) && gcn_is_valid_ptr(key, approx)) {
            const uint8_t* p = reinterpret_cast<const uint8_t*>(key);
            uint64_t h = 14695981039346656037ULL;
            size_t step = std::max<size_t>(8U, (approx / 512U) & ~size_t(7));
            if ((dfmt_t == 1 || (dfmt_t == 10 && tile_t == 8)) && approx <= (16ULL * 1024ULL * 1024ULL)) {
                step = 64U;
            }
            for (size_t off = 0; off + 8 <= approx; off += step) {
                uint64_t v = 0;
                std::memcpy(&v, p + off, 8);
                h ^= v;
                h *= 1099511628211ULL;
            }
            cur_hash = h ? h : 1ULL;
        }
    }

    if (!is_dyn_tex) {
        auto it = tex_cache.find(key);
        if (it != tex_cache.end()) {
            auto& c = it->second;
            if (c.w == w_t && c.h == h_t && c.depth == depth_t && c.mips == mip_req &&
                c.dim == static_cast<uint32_t>(dim_t) && c.dfmt == dfmt_t && c.tile == tile_t &&
                (!check_hash || cur_hash == 0 || c.content_hash == cur_hash)) {
                c.checked_frame = cur_frame;
                if (out_is_bc4) *out_is_bc4 = c.is_bc4_native;
                return c.tex;
            }
            static const bool s_log_redec = std::getenv("ORBIS_LOG_TEX") != nullptr;
            if (s_log_redec) std::cout << "[TEX] redecode key=0x" << std::hex << key << std::dec << " " << w_t << "x" << h_t << " dfmt=" << dfmt_t << " tile=" << tile_t << "\n";
            destroy_tex(it->second.tex);
            tex_cache.erase(it);
        }
    }

    // Plans video lineaires R8 / R8G8
    const size_t yuv_bpp = (dfmt_t == 1) ? 1U : 2U;
    const uint32_t yuv_pitch = ((ts[4] >> 13) & 0x3FFFU) + 1U;
    const size_t yuv_bytes = static_cast<size_t>(yuv_pitch) * yuv_bpp * static_cast<size_t>(h_t - 1U) +
                             static_cast<size_t>(w_t) * yuv_bpp;
    if (is_dyn_yuv && w_t <= MAX_TEX_DIM && h_t <= MAX_TEX_DIM && gcn_is_valid_ptr(key, yuv_bytes)) {
        Tex12* t = create_tex(w_t, h_t, 1, (dfmt_t == 1) ? DXGI_FORMAT_R8_UNORM : DXGI_FORMAT_R8G8_UNORM,
                              false, D3D12_RESOURCE_STATE_COPY_DEST);
        if (t) {
            if (upload_sub(t, 0, reinterpret_cast<const uint8_t*>(key), static_cast<size_t>(yuv_pitch) * yuv_bpp)) {
                transition(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                push_frame_temp(t);
                return t;
            }
            destroy_tex(t);
        }
    }

    uint32_t tw = 0, th = 0;
    if (!is_dyn_yuv) {
        const bool is_bc_fmt = (dfmt_t == 19 || dfmt_t == 20 || dfmt_t == 21 ||
                                (dfmt_t >= 35 && dfmt_t <= 41));
        const DXGI_FORMAT native_fmt = gcn_tsharp_to_dxgi(dfmt_t, nfmt_t, gcn_raw);
        if (native_fmt != DXGI_FORMAT_UNKNOWN) {
            const uint32_t up_w = is_bc_fmt ? ((view_w + 3U) & ~3U) : view_w;
            const uint32_t up_h = (dim_t == Kernel::GcnTexDim::Tex1D) ? 1U : (is_bc_fmt ? ((view_h + 3U) & ~3U) : view_h);
            const uint32_t array_slices = (dim_t == Kernel::GcnTexDim::Tex2DArray) ? view_d : 1U;
            if (up_w > 0 && up_h > 0 && up_w <= MAX_TEX_DIM && up_h <= MAX_TEX_DIM) {
                struct SubUpload { UINT sub; uint32_t row_pitch; std::vector<uint8_t> data; };
                std::vector<SubUpload> subs;
                uint32_t actual_mips = 0;
                bool sub_ok = true;
                for (uint32_t m = 0; m < mip_req && sub_ok; ++m) {
                    if (dim_t == Kernel::GcnTexDim::Tex3D) {
                        const uint32_t dm = std::max(1U, view_d >> m);
                        uint32_t sw = 0, sh = 0, spitch = 0, od = 0, on = 0;
                        std::vector<uint8_t> vol;
                        for (uint32_t z = 0; z < dm; ++z) {
                            std::vector<uint8_t> sdata;
                            if (!GcnVm::untile_subresource(ts, base_lvl + m, z, sdata, sw, sh, spitch, od, on) || sdata.empty()) {
                                sub_ok = false; break;
                            }
                            vol.insert(vol.end(), sdata.begin(), sdata.end());
                        }
                        if (sub_ok && !vol.empty()) {
                            subs.push_back({m, spitch, std::move(vol)});
                            ++actual_mips;
                        }
                    } else {
                        std::vector<SubUpload> mip_subs;
                        for (uint32_t s = 0; s < array_slices; ++s) {
                            uint32_t sw = 0, sh = 0, spitch = 0, od = 0, on = 0;
                            std::vector<uint8_t> sdata;
                            if (!GcnVm::untile_subresource(ts, base_lvl + m, s, sdata, sw, sh, spitch, od, on) || sdata.empty()) {
                                sub_ok = false; break;
                            }
                            mip_subs.push_back({m, spitch, std::move(sdata)});
                        }
                        if (sub_ok) {
                            for (auto& ms : mip_subs) subs.push_back(std::move(ms));
                            ++actual_mips;
                        }
                    }
                    if (!sub_ok && actual_mips > 0) {
                        // Mip > 0 non present en memoire : on s'arrete aux mips valides
                        break;
                    }
                }
                if (actual_mips > 0 && !subs.empty()) {
                    // Remapper SubresourceIndex pour 2D/Array selon actual_mips (m + s * actual_mips)
                    if (dim_t != Kernel::GcnTexDim::Tex3D) {
                        for (uint32_t m = 0; m < actual_mips; ++m) {
                            for (uint32_t s = 0; s < array_slices; ++s) {
                                subs[static_cast<size_t>(m) * array_slices + s].sub = m + s * actual_mips;
                            }
                        }
                    }
                    Tex12* t = create_tex_ex(up_w, up_h, view_d, actual_mips, dim_t, native_fmt, false, D3D12_RESOURCE_STATE_COPY_DEST);
                    if (t) {
                        bool ok = true;
                        for (const auto& su : subs) {
                            if (!upload_sub(t, su.sub, su.data.data(), su.row_pitch)) { ok = false; break; }
                        }
                        if (ok) {
                            transition(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                            t->cpu_swizzled = false;
                            const bool is_bc4_native = (native_fmt == DXGI_FORMAT_BC4_UNORM || native_fmt == DXGI_FORMAT_BC4_SNORM);
                            tex_cache[key] = { t, w_t, h_t, depth_t, mip_req, static_cast<uint32_t>(dim_t), dfmt_t, tile_t, cur_hash, cur_frame, is_bc4_native };
                            if (out_is_bc4) *out_is_bc4 = is_bc4_native;
                            return t;
                        }
                        destroy_tex(t);
                    }
                }
            }
        }
    } else {
        GcnVm::invalidate_texture_range(key, 4);
    }

    if (dfmt_t == 4) {
        Tex12* t = create_tex(1, 1, 1, DXGI_FORMAT_R32_FLOAT, false, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!t) return nullptr;
        const float one = 1.0f;
        if (!upload_sub(t, 0, reinterpret_cast<const uint8_t*>(&one), 4)) { destroy_tex(t); return nullptr; }
        transition(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        tex_cache[key] = { t, w_t, h_t, depth_t, mip_req, static_cast<uint32_t>(dim_t), dfmt_t, tile_t, 1ULL, cur_frame, false };
        return t;
    }

    static const bool s_log_dec = std::getenv("ORBIS_LOG_TEX") != nullptr;
    if (s_log_dec) std::cout << "[TEX] decode key=0x" << std::hex << key << std::dec << " " << w_t << "x" << h_t << " dfmt=" << dfmt_t << " tile=" << tile_t << " dyn=" << is_dyn_tex << "\n";
    const uint32_t* px = GcnVm::get_decoded_texture(ts, tw, th);
    if (!px || tw == 0 || th == 0 || tw > MAX_TEX_DIM || th > MAX_TEX_DIM) return nullptr;

    if (is_dyn_tex) {
        Tex12* t = create_tex(tw, th, 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!t) return nullptr;
        if (!upload_sub(t, 0, reinterpret_cast<const uint8_t*>(px), static_cast<size_t>(tw) * 4U)) { destroy_tex(t); return nullptr; }
        transition(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        t->cpu_swizzled = true;
        push_frame_temp(t);
        return t;
    }

    // Texture en cache : chaine de mips complete (fallback CPU RGBA8)
    std::vector<std::vector<uint32_t>> mips;
    if (tile_t != 8 && tile_t != 31) build_mip_chain(px, tw, th, mips);
    const uint32_t mip_count = 1u + static_cast<uint32_t>(mips.size());
    Tex12* t = create_tex(tw, th, mip_count, DXGI_FORMAT_R8G8B8A8_UNORM, false, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!t) return nullptr;
    bool ok = upload_sub(t, 0, reinterpret_cast<const uint8_t*>(px), static_cast<size_t>(tw) * 4U);
    uint32_t mw = tw, mh = th;
    for (uint32_t m = 0; ok && m < mips.size(); ++m) {
        mw = std::max(1u, mw / 2); mh = std::max(1u, mh / 2);
        ok = upload_sub(t, m + 1, reinterpret_cast<const uint8_t*>(mips[m].data()), static_cast<size_t>(mw) * 4U);
    }
    if (!ok) { destroy_tex(t); return nullptr; }
    transition(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    t->cpu_swizzled = true;
    tex_cache[key] = { t, w_t, h_t, 1U, mip_req, static_cast<uint32_t>(Kernel::GcnTexDim::Tex2D), dfmt_t, tile_t, cur_hash, cur_frame, false };
    return t;
}

// =========================================================================

D3D12Backend& D3D12Backend::instance() {
    static D3D12Backend s_inst;
    return s_inst;
}

D3D12Backend::~D3D12Backend() {
    shutdown();
}

bool D3D12Backend::initialize(void* hwnd, int width, int height) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (m_initialized.load(std::memory_order_relaxed)) return true;
    if (!hwnd || width <= 0 || height <= 0 ||
        static_cast<uint32_t>(width) > MAX_TEX_DIM || static_cast<uint32_t>(height) > MAX_TEX_DIM) {
        return false;
    }

    m_width = width;
    m_height = height;
    m_impl = new (std::nothrow) Impl();
    if (!m_impl) return false;
    Impl& I = *m_impl;
    I.width = width;
    I.height = height;
    I.active_rt_w = static_cast<uint32_t>(width);
    I.active_rt_h = static_cast<uint32_t>(height);

    auto fail = [&](const char* what, HRESULT hr) {
        std::cerr << "[D3D12] " << what << " (hr=0x" << std::hex << static_cast<uint32_t>(hr) << std::dec << ")\n";
        shutdown_locked();
        return false;
    };

    if (const char* dbg = std::getenv("ORBIS_D3D12_DEBUG"); dbg && *dbg && *dbg != '0') {
        ID3D12Debug* debug = nullptr;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug))) && debug) {
            debug->EnableDebugLayer();
            debug->Release();
            std::cout << "[D3D12] Couche de debug activee.\n";
        }
    }

    IDXGIFactory4* factory = nullptr;
    HRESULT hr = CreateDXGIFactory2(0, IID_PPV_ARGS(&factory));
    if (FAILED(hr) || !factory) return fail("Echec CreateDXGIFactory2", hr);

    hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&I.device));
    if (FAILED(hr) || !I.device) { factory->Release(); return fail("Echec D3D12CreateDevice", hr); }

    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Flags = D3D12_COMMAND_QUEUE_FLAG_NONE;
    hr = I.device->CreateCommandQueue(&qd, IID_PPV_ARGS(&I.queue));
    if (FAILED(hr) || !I.queue) { factory->Release(); return fail("Echec CreateCommandQueue", hr); }

    DXGI_SWAP_CHAIN_DESC1 scd{};
    scd.Width = static_cast<UINT>(width);
    scd.Height = static_cast<UINT>(height);
    scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = kFrameCount;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_UNSPECIFIED;
    IDXGISwapChain1* sc1 = nullptr;
    hr = factory->CreateSwapChainForHwnd(I.queue, static_cast<HWND>(hwnd), &scd, nullptr, nullptr, &sc1);
    if (FAILED(hr) || !sc1) { factory->Release(); return fail("Echec CreateSwapChainForHwnd", hr); }
    factory->MakeWindowAssociation(static_cast<HWND>(hwnd), DXGI_MWA_NO_ALT_ENTER);
    factory->Release();
    hr = sc1->QueryInterface(IID_PPV_ARGS(&I.swap));
    sc1->Release();
    if (FAILED(hr) || !I.swap) return fail("IDXGISwapChain3 indisponible", hr);

    // Tas de descripteurs
    if (!I.rtv_heap.init(I.device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvHeap) ||
        !I.dsv_heap.init(I.device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvHeap) ||
        !I.srv_cpu.init(I.device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kCpuSrvHeap) ||
        !I.samp_cpu.init(I.device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kCpuSamplerHeap)) {
        return fail("Echec creation des tas de descripteurs CPU", E_FAIL);
    }
    {
        D3D12_DESCRIPTOR_HEAP_DESC d{};
        d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
        d.NumDescriptors = kSrvRingPerFrame * kFrameCount;
        d.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        hr = I.device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&I.srv_gpu));
        if (FAILED(hr) || !I.srv_gpu) return fail("Echec creation du tas SRV visible", hr);
        I.srv_inc = I.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        d.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
        d.NumDescriptors = kSamplerGpuHeap;
        hr = I.device->CreateDescriptorHeap(&d, IID_PPV_ARGS(&I.samp_gpu));
        if (FAILED(hr) || !I.samp_gpu) return fail("Echec creation du tas de samplers visible", hr);
        I.samp_inc = I.device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    }

    // Backbuffers
    for (UINT i = 0; i < kFrameCount; ++i) {
        Tex12& bb = I.backbuf[i];
        hr = I.swap->GetBuffer(i, IID_PPV_ARGS(&bb.res));
        if (FAILED(hr) || !bb.res) return fail("Echec GetBuffer (swapchain)", hr);
        bb.rtv = I.rtv_heap.alloc();
        I.device->CreateRenderTargetView(bb.res, nullptr, I.rtv_heap.cpu(bb.rtv));
        bb.state = D3D12_RESOURCE_STATE_PRESENT;
        bb.fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        bb.w = static_cast<uint32_t>(width);
        bb.h = static_cast<uint32_t>(height);
    }

    // Profondeur principale
    auto create_depth = [&](uint32_t w, uint32_t h, ID3D12Resource** out_res, UINT* out_dsv) -> bool {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = w; d.Height = h; d.DepthOrArraySize = 1; d.MipLevels = 1;
        d.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        d.SampleDesc.Count = 1;
        d.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
        D3D12_CLEAR_VALUE cv{};
        cv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        cv.DepthStencil.Depth = 1.0f;
        if (FAILED(I.device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                                     &cv, IID_PPV_ARGS(out_res))) || !*out_res) return false;
        *out_dsv = I.dsv_heap.alloc();
        if (*out_dsv == kInvalid) { (*out_res)->Release(); *out_res = nullptr; return false; }
        I.device->CreateDepthStencilView(*out_res, nullptr, I.dsv_heap.cpu(*out_dsv));
        return true;
    };
    if (!create_depth(static_cast<uint32_t>(width), static_cast<uint32_t>(height), &I.main_ds, &I.main_dsv))
        return fail("Echec creation du depth buffer principal", E_FAIL);

    // Commandes et synchronisation
    for (UINT i = 0; i < kFrameCount; ++i) {
        hr = I.device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&I.allocs[i]));
        if (FAILED(hr) || !I.allocs[i]) return fail("Echec CreateCommandAllocator", hr);
    }
    hr = I.device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, I.allocs[0], nullptr, IID_PPV_ARGS(&I.list));
    if (FAILED(hr) || !I.list) return fail("Echec CreateCommandList", hr);
    I.list->Close();
    hr = I.device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&I.fence));
    if (FAILED(hr) || !I.fence) return fail("Echec CreateFence", hr);
    I.fence_event = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!I.fence_event) return fail("Echec CreateEvent", E_FAIL);

    // Anneaux d'upload (persistants, mappes en permanence)
    for (UINT i = 0; i < kFrameCount; ++i) {
        I.upload[i] = I.create_buffer(D3D12_HEAP_TYPE_UPLOAD, kUploadRingBytes, D3D12_RESOURCE_STATE_GENERIC_READ);
        void* p = nullptr;
        D3D12_RANGE none{0, 0};
        if (!I.upload[i] || FAILED(I.upload[i]->Map(0, &none, &p)) || !p) return fail("Echec creation de l'anneau d'upload", E_FAIL);
        I.upload_ptr[i] = static_cast<uint8_t*>(p);
    }

    // Root signature : b0 (CBV racine), t0..t7, s0..s7
    {
        D3D12_DESCRIPTOR_RANGE ranges[2]{};
        ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        ranges[0].NumDescriptors = kTableSize;
        ranges[0].BaseShaderRegister = 0;
        ranges[0].RegisterSpace = 0;
        ranges[0].OffsetInDescriptorsFromTableStart = 0;
        ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        ranges[1].NumDescriptors = kTableSize;
        ranges[1].BaseShaderRegister = 0;
        ranges[1].RegisterSpace = 0;
        ranges[1].OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER params[5]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[0].Descriptor.ShaderRegister = 0;
        params[0].Descriptor.RegisterSpace = 0;
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable.NumDescriptorRanges = 1;
        params[1].DescriptorTable.pDescriptorRanges = &ranges[0];
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable.NumDescriptorRanges = 1;
        params[2].DescriptorTable.pDescriptorRanges = &ranges[1];
        params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        params[3].Descriptor.ShaderRegister = 0;
        params[3].Descriptor.RegisterSpace = 0;
        params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[4].DescriptorTable.NumDescriptorRanges = 1;
        params[4].DescriptorTable.pDescriptorRanges = &ranges[0];
        params[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
        D3D12_ROOT_SIGNATURE_DESC rsd{};
        rsd.NumParameters = 5;
        rsd.pParameters = params;
        rsd.NumStaticSamplers = 0;
        rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ID3DBlob* sig = nullptr;
        ID3DBlob* err = nullptr;
        hr = D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (FAILED(hr) || !sig) {
            if (err) { std::cerr << "[D3D12] Root signature : " << static_cast<const char*>(err->GetBufferPointer()) << "\n"; err->Release(); }
            return fail("Echec D3D12SerializeRootSignature", hr);
        }
        safe_release(err);
        hr = I.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&I.root_sig));
        sig->Release();
        if (FAILED(hr) || !I.root_sig) return fail("Echec CreateRootSignature", hr);
    }

    // Root signature Compute : b0 (CBV), table u0..u7 (RWByteAddressBuffer)
    {
        D3D12_DESCRIPTOR_RANGE uav_range{};
        uav_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        uav_range.NumDescriptors = kTableSize;
        uav_range.BaseShaderRegister = 0;
        uav_range.RegisterSpace = 0;
        uav_range.OffsetInDescriptorsFromTableStart = 0;
        D3D12_ROOT_PARAMETER cp[2]{};
        cp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
        cp[0].Descriptor.ShaderRegister = 0;
        cp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        cp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cp[1].DescriptorTable.NumDescriptorRanges = 1;
        cp[1].DescriptorTable.pDescriptorRanges = &uav_range;
        cp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC crsd{};
        crsd.NumParameters = 2;
        crsd.pParameters = cp;
        ID3DBlob* sig = nullptr;
        ID3DBlob* err = nullptr;
        hr = D3D12SerializeRootSignature(&crsd, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (FAILED(hr) || !sig) { safe_release(err); return fail("Echec CreateRootSignature CS", hr); }
        safe_release(err);
        hr = I.device->CreateRootSignature(0, sig->GetBufferPointer(), sig->GetBufferSize(), IID_PPV_ARGS(&I.cs_root_sig));
        sig->Release();
        if (FAILED(hr) || !I.cs_root_sig) return fail("Echec CreateRootSignature CS", hr);
    }

    // Shaders du pipeline simple (FXC, SM 5.0 : bytecode DXBC accepte par D3D12)
    const char* src = d3d_shared::kLegacyHlsl;
    if (!compile_hlsl(src, std::strlen(src), "VSMain", "vs_5_0", 0, I.legacy_vs, "[D3D12] VS Compile: ", true) ||
        !compile_hlsl(src, std::strlen(src), "PSMain", "ps_5_0", 0, I.legacy_ps, "[D3D12] PS Compile: ", true)) {
        return fail("Echec compilation des shaders", E_FAIL);
    }

    // SRV/UAV nul (emplacements de table inutilises) et samplers de base
    I.null_srv = I.srv_cpu.alloc();
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        I.device->CreateShaderResourceView(nullptr, &sd, I.srv_cpu.cpu(I.null_srv));
    }
    I.null_uav = I.srv_cpu.alloc();
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
        ud.Format = DXGI_FORMAT_R32_TYPELESS;
        ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        I.device->CreateUnorderedAccessView(nullptr, nullptr, &ud, I.srv_cpu.cpu(I.null_uav));
    }
    {
        D3D12_SAMPLER_DESC sd{};
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = 8;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = FLT_MAX;
        I.samp_wrap = I.sampler_index(sd);
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        I.samp_clamp = I.sampler_index(sd);
    }

    // Texture de l'overlay FPS
    I.fps_tex = I.create_tex(192, 36, 1, DXGI_FORMAT_R8G8B8A8_UNORM, false, D3D12_RESOURCE_STATE_COPY_DEST);
    I.fps_buf.resize(192 * 36, 0xCC101010U);

    I.frame_idx = I.swap->GetCurrentBackBufferIndex();

    m_initialized.store(true, std::memory_order_release);
    std::cout << "[D3D12] Backend GPU Direct3D 12 initialise (" << width << "x" << height << ").\n";
    return true;
}

void D3D12Backend::shutdown() {
    std::lock_guard<std::mutex> lock(m_mtx);
    shutdown_locked();
}

void D3D12Backend::shutdown_locked() {
    if (!m_impl) {
        m_initialized.store(false, std::memory_order_release);
        return;
    }
    Impl& I = *m_impl;
    if (I.list && I.list_open) {
        I.list->Close();
        I.list_open = false;
    }
    I.wait_idle();

    for (auto& kv : I.tex_cache) I.destroy_tex(kv.second.tex);
    I.tex_cache.clear();
    for (auto& kv : I.vb_cache) I.destroy_tex(kv.second.buf);
    I.vb_cache.clear();
    for (auto& kv : I.uav_cache) I.destroy_tex(kv.second.buf);
    I.uav_cache.clear();
    I.clear_frame_temps();
    for (auto& kv : I.offscreen_rts) I.destroy_offscreen(kv.second);
    I.offscreen_rts.clear();
    for (auto& kv : I.depth_bufs) I.destroy_depth(kv.second);
    I.depth_bufs.clear();
    I.active_z_base = 0;
    I.destroy_tex(I.fps_tex);
    for (auto& kv : I.pso_cache) if (kv.second) kv.second->Release();
    I.pso_cache.clear();
    for (auto& kv : I.cs_pso_cache) if (kv.second) kv.second->Release();
    I.cs_pso_cache.clear();
    for (auto& d : I.deferred) d.second->Release();
    I.deferred.clear();

    for (auto& bb : I.backbuf) safe_release(bb.res);
    safe_release(I.main_ds);
    safe_release(I.root_sig);
    safe_release(I.cs_root_sig);
    safe_release(I.cs_rb);
    I.cs_rb_bytes = 0;
    for (UINT i = 0; i < kFrameCount; ++i) {
        safe_release(I.upload[i]);
        I.upload_ptr[i] = nullptr;
        safe_release(I.allocs[i]);
    }
    safe_release(I.list);
    safe_release(I.srv_gpu);
    safe_release(I.samp_gpu);
    I.rtv_heap.destroy();
    I.dsv_heap.destroy();
    I.srv_cpu.destroy();
    I.samp_cpu.destroy();
    safe_release(I.fence);
    if (I.fence_event) { CloseHandle(I.fence_event); I.fence_event = nullptr; }
    safe_release(I.swap);
    safe_release(I.queue);
    safe_release(I.device);

    delete m_impl;
    m_impl = nullptr;
    m_initialized.store(false, std::memory_order_release);
    m_has_gpu_draws.store(false, std::memory_order_release);
}

void D3D12Backend::set_render_target(uint64_t cb_base, uint32_t width, uint32_t height) {
    const uint32_t info = m_pending_cb_info.load(std::memory_order_relaxed);
    set_render_targets(&cb_base, &info, (cb_base && width && height) ? 1u : 0u, width, height);
}

void D3D12Backend::set_render_targets(const uint64_t* cb_bases, const uint32_t* cb_infos, uint32_t count,
                                      uint32_t width, uint32_t height) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    Impl& I = *m_impl;
    I.active_z_base = 0;   // re-lie par set_depth_target() pour ce draw

    if (count == 0 || !cb_bases || cb_bases[0] == 0 || width == 0 || height == 0) {
        I.active_rt_base = 0;
        std::memset(I.active_rt_bases, 0, sizeof(I.active_rt_bases));
        I.active_rt_count = 1;
        I.active_rt_w = static_cast<uint32_t>(m_width);
        I.active_rt_h = static_cast<uint32_t>(m_height);
        return;
    }
    if (width > MAX_TEX_DIM || height > MAX_TEX_DIM) return;

    I.begin();

    auto map_cb_fmt = [&](uint32_t info) -> DXGI_FORMAT {
        DXGI_FORMAT want_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
        const uint32_t cfmt = (info >> 2) & 0x1FU, ntype = (info >> 8) & 0x7U;
        const bool is_float = (ntype == 7);
        switch (cfmt) {
            case 0x01: want_fmt = DXGI_FORMAT_R8_UNORM; break;
            case 0x02: if (is_float) want_fmt = DXGI_FORMAT_R16_FLOAT; break;
            case 0x03: want_fmt = DXGI_FORMAT_R8G8_UNORM; break;
            case 0x0C: want_fmt = is_float ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R16G16B16A16_UNORM; break;
            case 0x06: case 0x07: if (is_float) want_fmt = DXGI_FORMAT_R11G11B10_FLOAT; break;
            case 0x0E: if (is_float) want_fmt = DXGI_FORMAT_R32G32B32A32_FLOAT; break;
            case 0x0B: if (is_float) want_fmt = DXGI_FORMAT_R32G32_FLOAT; break;
            case 0x05: if (is_float) want_fmt = DXGI_FORMAT_R16G16_FLOAT; break;
            case 0x04: if (is_float) want_fmt = DXGI_FORMAT_R32_FLOAT; break;
            case 0x09: want_fmt = DXGI_FORMAT_R10G10B10A2_UNORM; break;
            default: break;
        }
        if (want_fmt != DXGI_FORMAT_R8G8B8A8_UNORM) {
            D3D12_FEATURE_DATA_FORMAT_SUPPORT fs{};
            fs.Format = want_fmt;
            if (FAILED(I.device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs))) ||
                !(fs.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) || !(fs.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE)) {
                want_fmt = DXGI_FORMAT_R8G8B8A8_UNORM;
            }
        }
        return want_fmt;
    };

    const uint32_t n = std::min<uint32_t>(count, kMaxMrts);
    std::memset(I.active_rt_bases, 0, sizeof(I.active_rt_bases));
    uint32_t bound = 0;
    for (uint32_t slot = 0; slot < n; ++slot) {
        const uint64_t base = cb_bases[slot];
        if (base == 0) break;
        auto tcit = I.tex_cache.find(base);
        if (tcit != I.tex_cache.end()) {
            I.destroy_tex(tcit->second.tex);
            I.tex_cache.erase(tcit);
        }
        const DXGI_FORMAT want_fmt = map_cb_fmt(cb_infos ? cb_infos[slot] : 0u);
        auto& rt = I.offscreen_rts[base];
        if (!rt.color || rt.w != width || rt.h != height || rt.fmt != want_fmt) {
            I.destroy_offscreen(rt);
            rt.fmt = want_fmt;
            rt.color = I.create_tex(width, height, 1, want_fmt, true, D3D12_RESOURCE_STATE_RENDER_TARGET);
            if (!rt.color) {
                I.offscreen_rts.erase(base);
                if (slot == 0) {
                    I.active_rt_base = 0;
                    I.active_rt_count = 1;
                    I.active_rt_w = static_cast<uint32_t>(m_width);
                    I.active_rt_h = static_cast<uint32_t>(m_height);
                    return;
                }
                break;
            }
            rt.w = width;
            rt.h = height;
            const float zero_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            I.list->ClearRenderTargetView(I.rtv_heap.cpu(rt.color->rtv), zero_col, 0, nullptr);
        }
        I.active_rt_bases[bound++] = base;
    }

    I.active_rt_base = I.active_rt_bases[0];
    I.active_rt_count = bound > 0 ? bound : 1;
    I.active_rt_w = width;
    I.active_rt_h = height;
}

void D3D12Backend::set_depth_target(uint64_t db_z_base) {
    if (db_z_base == 0) return;
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    Impl& I = *m_impl;
    if (I.active_rt_base == 0) return;
    const uint32_t w = I.active_rt_w, h = I.active_rt_h;
    if (w == 0 || h == 0) return;
    auto& db = I.depth_bufs[db_z_base];
    // Recree si agrandie ou reduite de >64 px (les surfaces 1080/1088 continuent de partager).
    if (!db.ds || w > db.w + 64U || h > db.h + 64U || w + 64U < db.w || h + 64U < db.h) {
        I.begin();
        const uint32_t nw = w, nh = h;
        I.destroy_depth(db);
        if (!I.create_depth(nw, nh, db.ds, db.dsv)) {
            I.depth_bufs.erase(db_z_base);
            return;
        }
        db.w = nw;
        db.h = nh;
    }
    I.active_z_base = db_z_base;
}

void D3D12Backend::clear(float r, float g, float b, float a, float clear_z) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    m_has_gpu_draws.store(true, std::memory_order_release);
    Impl& I = *m_impl;
    I.begin();
    const Impl::Target tg = I.current_target();
    const float col[4] = {r, g, b, a};
    for (uint32_t r_idx = 0; r_idx < tg.mrt_count; ++r_idx) {
        I.transition(tg.mrt_colors[r_idx], D3D12_RESOURCE_STATE_RENDER_TARGET);
        I.list->ClearRenderTargetView(tg.mrt_rtvs[r_idx], col, 0, nullptr);
    }
    if (tg.has_dsv) {
        I.list->ClearDepthStencilView(tg.dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, clear_z, 0, 0, nullptr);
    }
}

void D3D12Backend::clear_depth(float clear_z) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    Impl& I = *m_impl;
    I.begin();
    const Impl::Target tg = I.current_target();
    if (tg.has_dsv) {
        I.list->ClearDepthStencilView(tg.dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, clear_z, 0, 0, nullptr);
    }
}

void D3D12Backend::draw_triangles(const RenderVertex* verts,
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
                                  uint32_t cull_mode,
                                  const float* viewport_rect) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || !verts || vert_count < 3) return;

    const bool c_front = (cull_mode & 1U) != 0;
    const bool c_back  = (cull_mode & 2U) != 0;
    if (c_front && c_back) return;

    m_has_gpu_draws.store(true, std::memory_order_release);
    Impl& I = *m_impl;
    I.begin();

    const Impl::Target tg = I.current_target();
    const uint32_t vp_w = tg.w, vp_h = tg.h;

    D3D12_RECT sc{ 0, 0, static_cast<LONG>(vp_w), static_cast<LONG>(vp_h) };
    if (scissor_rect) {
        sc.left   = std::clamp<LONG>(scissor_rect[0], 0, static_cast<LONG>(vp_w));
        sc.top    = std::clamp<LONG>(scissor_rect[1], 0, static_cast<LONG>(vp_h));
        sc.right  = std::clamp<LONG>(scissor_rect[2], sc.left, static_cast<LONG>(vp_w));
        sc.bottom = std::clamp<LONG>(scissor_rect[3], sc.top, static_cast<LONG>(vp_h));
        if (sc.right <= sc.left || sc.bottom <= sc.top) return;
    }

    bool srv_is_rt = false;
    bool srv_is_bc4 = false;
    Tex12* srv  = I.resolve_tsharp(tsharp, tsharp_uv, &srv_is_rt, &srv_is_bc4, false);
    Tex12* srv2 = I.resolve_tsharp(tsharp_uv, tsharp_uv, nullptr, nullptr, false);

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
    if (srv_is_rt) {
        static const bool s_enable = []() {
            const char* e = std::getenv("ORBIS_RT_ZERO_COL_FIX");
            return !e || *e != '0';
        }();
        if (s_enable) {
            const auto& v0 = verts[0];
            if (v0.r == 0.0f && v0.g == 0.0f && v0.b == 0.0f && v0.a == 0.0f) rt_zero_col = true;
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
        const bool is_std_alpha = (c_src == 4 && c_dst == 5 && c_op == 0);
        if (!is_pure_add && !is_std_alpha && !srv_is_rt) cb_flags |= CB_FLAG_ALPHA_DISCARD;
    } else {
        cb_flags |= CB_FLAG_FORCE_OPAQUE;
    }
    static const bool s_hle_lighting = []() {
        const char* e = std::getenv("ORBIS_HLE_LIGHTING");
        return e && *e != '0';
    }();
    if (s_hle_lighting) cb_flags |= CB_FLAG_HLE_LIGHTING;
    const uint32_t cb_data[4] = { has_tex_mode, cb_flags, dst_sel, yuv_matrix };

    D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(vp_w), static_cast<float>(vp_h), 0.0f, 1.0f };
    // Viewport du jeu uniquement pour les vraies sous-zones (< 90 % du RT), comme en D3D11
    if (viewport_rect && viewport_rect[2] >= 1.0f && viewport_rect[3] >= 1.0f &&
        std::isfinite(viewport_rect[0]) && std::isfinite(viewport_rect[1]) &&
        (viewport_rect[2] < 0.9f * static_cast<float>(vp_w) || viewport_rect[3] < 0.9f * static_cast<float>(vp_h))) {
        vp.TopLeftX = viewport_rect[0];
        vp.TopLeftY = viewport_rect[1];
        vp.Width    = viewport_rect[2];
        vp.Height   = viewport_rect[3];
    }

    PsoKey key{};
    key.kind = 0;
    set_cull(key, cull_mode);
    set_depth(key, z_test_en, z_write_en, z_func);
    float blend_factor[4] = {1.0f, 1.0f, 1.0f, 1.0f};
    const uint32_t cw_mask = color_write_mask & 0xFU;
    key.write_mask = 0xF;
    if (cw_mask == 0) {
        key.write_mask = 0;
    } else if (effective_blend || cw_mask != 0xFU) {
        if (effective_blend && blend0_reg == 0 && cw_mask == 0xFU) {
            set_std_alpha_blend(key);
        } else {
            if (is_pure_add) blend_factor[0] = blend_factor[1] = blend_factor[2] = blend_factor[3] = 0.15f;
            key.write_mask = cw_mask;
            if (effective_blend) set_blend_from_reg(key, (blend0_reg == 0) ? 0x00010504U : blend0_reg, is_pure_add);
        }
    }

    // Sans repetition necessaire (UV dans [0,1]) : sampler en CLAMP (evite les lignes aux jointures)
    bool uv_in_unit = true;
    for (uint32_t vi = 0; vi < vert_count && uv_in_unit; ++vi) {
        const float u = verts[vi].u, v = verts[vi].v;
        if (!(u >= -0.001f && u <= 1.001f && v >= -0.001f && v <= 1.001f)) uv_in_unit = false;
    }
    UINT samps[kTableSize];
    for (UINT i = 0; i < kTableSize; ++i) samps[i] = I.samp_clamp;
    samps[0] = (srv_is_rt || tsharp_uv != nullptr || uv_in_unit) ? I.samp_clamp : I.samp_wrap;
    Tex12* srvs[kTableSize] = { srv, srv2 };

    static const uint64_t s_log_frame = []() -> uint64_t {
        const char* lf = std::getenv("ORBIS_LOG_FRAME");
        return lf ? std::strtoull(lf, nullptr, 10) : 0ULL;
    }();
    if (s_log_frame > 0 && m_frame_count.load(std::memory_order_relaxed) + 1 == s_log_frame) {
        std::cout << "[D3D12_DRAW] verts=" << vert_count << " rt=0x" << std::hex << I.active_rt_base << std::dec
                  << " (" << vp_w << "x" << vp_h << ") cull=" << cull_mode << " texMode=" << has_tex_mode << " srv=" << (srv ? 1 : 0)
                  << " b0=0x" << std::hex << blend0_reg << std::dec << " effB=" << effective_blend
                  << " sc=(" << sc.left << "," << sc.top << "," << sc.right << "," << sc.bottom << ")"
                  << " z=" << z_test_en << "/" << z_write_en << "/" << z_func << " cw=0x" << std::hex << cw_mask << std::dec << "\n";
    }

    I.record_draw(tg, key, I.legacy_vs, I.legacy_ps, verts, sizeof(RenderVertex), vert_count,
                  cb_data, sizeof(cb_data), srvs, samps, vp, sc, blend_factor);
}

bool D3D12Backend::draw_gcn(const GcnVertex* verts, uint32_t vert_count, const GcnDrawParams& p) {
    return draw_gcn_indexed(verts, vert_count, nullptr, 0, p);
}

bool D3D12Backend::draw_gcn_indexed(const GcnVertex* verts, uint32_t vert_count,
                                    const uint32_t* indices, uint32_t index_count, const GcnDrawParams& p) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || !verts || vert_count < 3 ||
        !p.prog || !p.prog->ok || !p.prog->bufs.empty() || p.num_tex > 8) return false;
    Impl& I = *m_impl;

    // VS passe-plat GCN (initialisation paresseuse)
    if (I.gcn_vs.empty()) {
        if (I.gcn_init_failed) return false;
        const char* src = d3d_shared::kGcnVsHlsl;
        if (!compile_hlsl(src, std::strlen(src), "VSMain", "vs_5_0", 0, I.gcn_vs, "[GCN_PS] VS: ", true)) {
            I.gcn_init_failed = true;
            return false;
        }
    }

    // Pixel shader traduit (compile une fois par programme)
    auto pit = I.gcn_ps_cache.find(p.prog->key);
    if (pit == I.gcn_ps_cache.end()) {
        std::vector<uint8_t> blob;
        static int s_err_logs = 0;
        const bool log_err = s_err_logs < 8;
        if (!compile_hlsl(p.prog->hlsl.data(), p.prog->hlsl.size(), "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1,
                          blob, "[GCN_PS] Compilation HLSL echouee : ", log_err)) {
            if (log_err) {
                ++s_err_logs;
                if (std::getenv("ORBIS_GCN_DEBUG")) { std::ofstream hf("gcn_ps_fail.hlsl", std::ios::app); hf << p.prog->hlsl << "\n"; }
            }
            blob.clear();
        }
        pit = I.gcn_ps_cache.emplace(p.prog->key, std::move(blob)).first;
    }
    if (pit->second.empty()) return false;
    const std::vector<uint8_t>& ps = pit->second;

    static const bool s_gdbg = std::getenv("ORBIS_GCN_DEBUG") != nullptr;
    if (s_gdbg) {
        static std::unordered_set<uint64_t> s_dumped;
        if (s_dumped.insert(p.prog->key).second) {
            std::ofstream hf("gcn_ps_debug.hlsl", std::ios::app);
            hf << "// ===== key=0x" << std::hex << p.prog->key << std::dec << " ntex=" << p.num_tex << "\n" << p.prog->hlsl << "\n";
        }
    }

    const bool c_front = (p.cull_mode & 1U) != 0, c_back = (p.cull_mode & 2U) != 0;
    if (c_front && c_back) return true;

    I.begin();
    const Impl::Target tg = I.current_target();
    const uint32_t vp_w = tg.w, vp_h = tg.h;

    D3D12_RECT sc{0, 0, static_cast<LONG>(vp_w), static_cast<LONG>(vp_h)};
    if (p.scissor_rect) {
        sc.left = std::clamp<LONG>(p.scissor_rect[0], 0, static_cast<LONG>(vp_w));
        sc.top = std::clamp<LONG>(p.scissor_rect[1], 0, static_cast<LONG>(vp_h));
        sc.right = std::clamp<LONG>(p.scissor_rect[2], sc.left, static_cast<LONG>(vp_w));
        sc.bottom = std::clamp<LONG>(p.scissor_rect[3], sc.top, static_cast<LONG>(vp_h));
        if (sc.right <= sc.left || sc.bottom <= sc.top) return true;
    }

    // Textures et samplers
    Tex12* srvs[kTableSize] = {};
    UINT samps[kTableSize];
    for (UINT i = 0; i < kTableSize; ++i) samps[i] = I.samp_clamp;
    uint32_t swz[GCN_PS_MAX_TEX] = {};
    for (uint32_t t = 0; t < p.num_tex && t < 8u; ++t) {
        bool is_rt = false, is_bc4 = false;
        srvs[t] = I.resolve_tsharp(p.tsharp[t], nullptr, &is_rt, &is_bc4, true);
        static const bool s_swz_all = std::getenv("ORBIS_GCN_SWZ_ALL") != nullptr;
        const bool cpu_swizzled = !s_swz_all && srvs[t] && srvs[t]->cpu_swizzled;
        swz[t] = cpu_swizzled ? 0u : (p.tsharp[t][3] & 0xFFFu);
        if (swz[t] == ((4u) | (5u << 3) | (6u << 6) | (7u << 9))) swz[t] = 0u; // identite
        const uint32_t* s = p.ssharp[t];
        const uint32_t cx = s[0] & 7u, cy = (s[0] >> 3) & 7u;
        const uint32_t mag = (s[2] >> 20) & 3u, minf = (s[2] >> 22) & 3u, mip = (s[2] >> 26) & 3u;
        const uint32_t skey = cx | (cy << 3) | ((mag ? 1u : 0u) << 6) | ((minf ? 1u : 0u) << 7) | ((mip ? 1u : 0u) << 8);
        auto sit = I.gcn_samplers.find(skey);
        if (sit == I.gcn_samplers.end()) {
            D3D12_SAMPLER_DESC sd{};
            const bool lin = (mag != 0) || (minf != 0);
            sd.Filter = lin ? (mip ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT)
                            : (mip ? D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT);
            sd.AddressU = gcn_clamp_to_d3d(cx);
            sd.AddressV = gcn_clamp_to_d3d(cy);
            sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sd.MaxLOD = FLT_MAX;
            sd.MaxAnisotropy = 1;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sit = I.gcn_samplers.emplace(skey, I.sampler_index(sd)).first;
        }
        samps[t] = (sit->second != kInvalid) ? sit->second : I.samp_clamp;
    }

    // Constantes (slots scalaires + swizzles)
    constexpr UINT kCbBytes = (GCN_PS_MAX_SLOTS / 4 + 4) * 16;
    uint8_t cb[kCbBytes];
    std::memset(cb, 0, sizeof(cb));
    std::memcpy(cb, p.slots, std::min<uint32_t>(p.num_slots, GCN_PS_MAX_SLOTS) * 4u);
    std::memcpy(cb + GCN_PS_MAX_SLOTS * 4, swz, sizeof(swz));

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(vp_w), static_cast<float>(vp_h), 0.0f, 1.0f};
    if (p.viewport_rect && p.viewport_rect[2] >= 1.0f && p.viewport_rect[3] >= 1.0f) {
        vp.TopLeftX = std::clamp(p.viewport_rect[0], 0.0f, static_cast<float>(vp_w));
        vp.TopLeftY = std::clamp(p.viewport_rect[1], 0.0f, static_cast<float>(vp_h));
        vp.Width    = std::min(p.viewport_rect[2], static_cast<float>(vp_w) - vp.TopLeftX);
        vp.Height   = std::min(p.viewport_rect[3], static_cast<float>(vp_h) - vp.TopLeftY);
    }

    PsoKey key{};
    key.kind = 1;
    key.ps_key = p.prog->key;
    set_cull(key, p.cull_mode);
    set_depth(key, p.z_test_en, p.z_write_en, p.z_func);
    uint8_t stencil_ref = 0;
    if (p.db_depth_control & 1u) {
        const uint32_t bf_en = (p.db_depth_control >> 7) & 1u;
        const uint32_t fn_f  = (p.db_depth_control >> 8) & 7u;
        const uint32_t fn_b  = (p.db_depth_control >> 20) & 7u;
        const uint32_t rmask = (p.db_stencil_ref_mask >> 8) & 0xFFu;
        const uint32_t wmask = (p.db_stencil_ref_mask >> 16) & 0xFFu;
        stencil_ref = static_cast<uint8_t>(p.db_stencil_ref_mask & 0xFFu);
        key.stencil_ctl = 1u | (bf_en << 1) | (fn_f << 2) | (fn_b << 5) | (rmask << 8) | (wmask << 16);
        key.stencil_ops = p.db_stencil_control & 0x00FFFFFFu;
    }
    const uint32_t cw = p.color_write_mask & 0xFu;
    key.write_mask = cw;
    if (cw != 0 && p.blend_en) set_blend_from_reg(key, p.blend0_reg ? p.blend0_reg : 0x00010504u, false);
    const float bf[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    if (!I.record_draw(tg, key, I.gcn_vs, ps, verts, sizeof(GcnVertex), vert_count, cb, kCbBytes, srvs, samps, vp, sc, bf, stencil_ref, indices, index_count))
        return false;
    m_has_gpu_draws.store(true, std::memory_order_release);
    return true;
}

bool D3D12Backend::draw_gcn_gpu_vs(const uint32_t* indices, uint32_t index_count, uint32_t inst_count,
                                   const GcnVsProgram* vs_prog, const uint32_t* vs_slots, uint32_t vs_num_slots,
                                   const uint32_t vs_bufs[8][4], uint32_t num_vs_bufs, const GcnDrawParams& p) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || index_count < 3 ||
        !vs_prog || !vs_prog->ok || !vs_prog->tex.empty() || !p.prog || !p.prog->ok || !p.prog->bufs.empty() || p.num_tex > 8) return false;
    Impl& I = *m_impl;

    auto vit = I.gcn_vs_cache.find(vs_prog->key);
    if (vit == I.gcn_vs_cache.end()) {
        std::vector<uint8_t> blob;
        static int s_vs_err = 0;
        const bool log_err = s_vs_err < 8;
        if (!compile_hlsl(vs_prog->hlsl.data(), vs_prog->hlsl.size(), "VSMain", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1,
                          blob, "[GCN_VS] Compilation HLSL echouee : ", log_err)) {
            if (log_err) ++s_vs_err;
            blob.clear();
        }
        vit = I.gcn_vs_cache.emplace(vs_prog->key, std::move(blob)).first;
    }
    if (vit->second.empty()) return false;
    const std::vector<uint8_t>& vs = vit->second;

    auto pit = I.gcn_ps_cache.find(p.prog->key);
    if (pit == I.gcn_ps_cache.end()) {
        std::vector<uint8_t> blob;
        static int s_err_logs = 0;
        const bool log_err = s_err_logs < 8;
        if (!compile_hlsl(p.prog->hlsl.data(), p.prog->hlsl.size(), "PSMain", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1,
                          blob, "[GCN_PS] Compilation HLSL echouee : ", log_err)) {
            if (log_err) ++s_err_logs;
            blob.clear();
        }
        pit = I.gcn_ps_cache.emplace(p.prog->key, std::move(blob)).first;
    }
    if (pit->second.empty()) return false;
    const std::vector<uint8_t>& ps = pit->second;

    const bool c_front = (p.cull_mode & 1U) != 0, c_back = (p.cull_mode & 2U) != 0;
    if (c_front && c_back) return true;

    I.begin();
    const Impl::Target tg = I.current_target();
    const uint32_t vp_w = tg.w, vp_h = tg.h;

    D3D12_RECT sc{0, 0, static_cast<LONG>(vp_w), static_cast<LONG>(vp_h)};
    if (p.scissor_rect) {
        sc.left = std::clamp<LONG>(p.scissor_rect[0], 0, static_cast<LONG>(vp_w));
        sc.top = std::clamp<LONG>(p.scissor_rect[1], 0, static_cast<LONG>(vp_h));
        sc.right = std::clamp<LONG>(p.scissor_rect[2], sc.left, static_cast<LONG>(vp_w));
        sc.bottom = std::clamp<LONG>(p.scissor_rect[3], sc.top, static_cast<LONG>(vp_h));
        if (sc.right <= sc.left || sc.bottom <= sc.top) return true;
    }

    Tex12* vs_srvs[kTableSize] = {};
    for (uint32_t b = 0; b < num_vs_bufs && b < GCN_VS_MAX_BUFS; ++b) {
        vs_srvs[b] = I.resolve_vsharp_buf(vs_bufs[b]);
        if (!vs_srvs[b]) return false;
    }

    Tex12* srvs[kTableSize] = {};
    UINT samps[kTableSize];
    for (UINT i = 0; i < kTableSize; ++i) samps[i] = I.samp_clamp;
    uint32_t swz[GCN_PS_MAX_TEX] = {};
    for (uint32_t t = 0; t < p.num_tex && t < 8u; ++t) {
        bool is_rt = false, is_bc4 = false;
        srvs[t] = I.resolve_tsharp(p.tsharp[t], nullptr, &is_rt, &is_bc4, true);
        static const bool s_swz_all = std::getenv("ORBIS_GCN_SWZ_ALL") != nullptr;
        const bool cpu_swizzled = !s_swz_all && srvs[t] && srvs[t]->cpu_swizzled;
        swz[t] = cpu_swizzled ? 0u : (p.tsharp[t][3] & 0xFFFu);
        if (swz[t] == ((4u) | (5u << 3) | (6u << 6) | (7u << 9))) swz[t] = 0u;
        const uint32_t* s = p.ssharp[t];
        const uint32_t cx = s[0] & 7u, cy = (s[0] >> 3) & 7u;
        const uint32_t mag = (s[2] >> 20) & 3u, minf = (s[2] >> 22) & 3u, mip = (s[2] >> 26) & 3u;
        const uint32_t skey = cx | (cy << 3) | ((mag ? 1u : 0u) << 6) | ((minf ? 1u : 0u) << 7) | ((mip ? 1u : 0u) << 8);
        auto sit = I.gcn_samplers.find(skey);
        if (sit == I.gcn_samplers.end()) {
            D3D12_SAMPLER_DESC sd{};
            const bool lin = (mag != 0) || (minf != 0);
            sd.Filter = lin ? (mip ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT)
                            : (mip ? D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT);
            sd.AddressU = gcn_clamp_to_d3d(cx);
            sd.AddressV = gcn_clamp_to_d3d(cy);
            sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sd.MaxLOD = FLT_MAX;
            sd.MaxAnisotropy = 1;
            sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
            sit = I.gcn_samplers.emplace(skey, I.sampler_index(sd)).first;
        }
        samps[t] = (sit->second != kInvalid) ? sit->second : I.samp_clamp;
    }

    constexpr UINT kPsCbBytes = (GCN_PS_MAX_SLOTS / 4 + 4) * 16;
    uint8_t ps_cb[kPsCbBytes];
    std::memset(ps_cb, 0, sizeof(ps_cb));
    std::memcpy(ps_cb, p.slots, std::min<uint32_t>(p.num_slots, GCN_PS_MAX_SLOTS) * 4u);
    std::memcpy(ps_cb + GCN_PS_MAX_SLOTS * 4, swz, sizeof(swz));

    constexpr UINT kVsCbBytes = (GCN_VS_MAX_SLOTS / 4) * 16;
    uint8_t vs_cb[kVsCbBytes];
    std::memset(vs_cb, 0, sizeof(vs_cb));
    std::memcpy(vs_cb, vs_slots, std::min<uint32_t>(vs_num_slots, GCN_VS_MAX_SLOTS) * 4u);

    D3D12_VIEWPORT vp{0.0f, 0.0f, static_cast<float>(vp_w), static_cast<float>(vp_h), 0.0f, 1.0f};
    if (p.viewport_rect && p.viewport_rect[2] >= 1.0f && p.viewport_rect[3] >= 1.0f) {
        vp.TopLeftX = std::clamp(p.viewport_rect[0], 0.0f, static_cast<float>(vp_w));
        vp.TopLeftY = std::clamp(p.viewport_rect[1], 0.0f, static_cast<float>(vp_h));
        vp.Width    = std::min(p.viewport_rect[2], static_cast<float>(vp_w) - vp.TopLeftX);
        vp.Height   = std::min(p.viewport_rect[3], static_cast<float>(vp_h) - vp.TopLeftY);
    }

    PsoKey key{};
    key.kind = 2;
    key.ps_key = p.prog->key;
    key.vs_key = vs_prog->key;
    set_cull(key, p.cull_mode);
    set_depth(key, p.z_test_en, p.z_write_en, p.z_func);
    uint8_t stencil_ref = 0;
    if (p.db_depth_control & 1u) {
        const uint32_t bf_en = (p.db_depth_control >> 7) & 1u;
        const uint32_t fn_f  = (p.db_depth_control >> 8) & 7u;
        const uint32_t fn_b  = (p.db_depth_control >> 20) & 7u;
        const uint32_t rmask = (p.db_stencil_ref_mask >> 8) & 0xFFu;
        const uint32_t wmask = (p.db_stencil_ref_mask >> 16) & 0xFFu;
        stencil_ref = static_cast<uint8_t>(p.db_stencil_ref_mask & 0xFFu);
        key.stencil_ctl = 1u | (bf_en << 1) | (fn_f << 2) | (fn_b << 5) | (rmask << 8) | (wmask << 16);
        key.stencil_ops = p.db_stencil_control & 0x00FFFFFFu;
    }
    const uint32_t cw = p.color_write_mask & 0xFu;
    key.write_mask = cw;
    if (cw != 0 && p.blend_en) set_blend_from_reg(key, p.blend0_reg ? p.blend0_reg : 0x00010504u, false);
    const float bf[4] = {1.0f, 1.0f, 1.0f, 1.0f};

    if (!I.record_draw_gpu_vs(tg, key, vs, ps, indices, index_count, inst_count,
                               vs_cb, kVsCbBytes, vs_srvs, ps_cb, kPsCbBytes, srvs, samps, vp, sc, bf, stencil_ref))
        return false;
    m_has_gpu_draws.store(true, std::memory_order_release);
    return true;
}

bool D3D12Backend::dispatch_compute(uint32_t tg_x, uint32_t tg_y, uint32_t tg_z,
                                  const GcnCsProgram* cs_prog, const uint32_t* cs_slots, uint32_t cs_num_slots,
                                  const uint32_t cs_bufs[8][4], uint32_t num_cs_bufs) {
    if (!cs_prog || !cs_prog->ok || tg_x == 0 || tg_y == 0 || tg_z == 0 || num_cs_bufs > GCN_CS_MAX_BUFS) return false;
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return false;
    Impl& I = *m_impl;
    if (!I.cs_root_sig) return false;

    auto cit = I.gcn_cs_cache.find(cs_prog->key);
    if (cit == I.gcn_cs_cache.end()) {
        std::vector<uint8_t> blob;
        static int s_cs_err = 0;
        const bool log_err = s_cs_err < 8;
        if (!compile_hlsl(cs_prog->hlsl.data(), cs_prog->hlsl.size(), "CSMain", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL1,
                          blob, "[GCN_CS] Compilation HLSL echouee : ", log_err)) {
            if (log_err) ++s_cs_err;
            blob.clear();
        }
        cit = I.gcn_cs_cache.emplace(cs_prog->key, std::move(blob)).first;
    }
    if (cit->second.empty()) return false;

    auto pit = I.cs_pso_cache.find(cs_prog->key);
    ID3D12PipelineState* cpso = nullptr;
    if (pit != I.cs_pso_cache.end()) {
        cpso = pit->second;
    } else {
        D3D12_COMPUTE_PIPELINE_STATE_DESC cd{};
        cd.pRootSignature = I.cs_root_sig;
        cd.CS = { cit->second.data(), cit->second.size() };
        if (FAILED(I.device->CreateComputePipelineState(&cd, IID_PPV_ARGS(&cpso)))) cpso = nullptr;
        I.cs_pso_cache.emplace(cs_prog->key, cpso);
    }
    if (!cpso) return false;

    I.begin();

    struct BoundBuf { uint64_t base = 0; uint64_t bytes = 0; Tex12* tex = nullptr; bool is_write = false; };
    BoundBuf bound[GCN_CS_MAX_BUFS]{};
    uint64_t total_up = 2048ULL;
    for (uint32_t b = 0; b < num_cs_bufs; ++b) {
        const uint64_t base = static_cast<uint64_t>(cs_bufs[b][0]) |
                              (static_cast<uint64_t>(cs_bufs[b][1] & 0xFFFU) << 32);
        const uint32_t stride = (cs_bufs[b][1] >> 16) & 0x3FFFU;
        const uint32_t nrec = cs_bufs[b][2];
        if (base == 0) return false;
        uint64_t bytes = (stride > 0 && nrec > 0) ? (static_cast<uint64_t>(nrec) * stride)
                                                : (nrec > 0 ? static_cast<uint64_t>(nrec) : 4096ULL);
        bytes = std::min<uint64_t>((bytes + 15ULL) & ~15ULL, 32ULL << 20);
        if (!gcn_is_valid_ptr(base, static_cast<size_t>(bytes))) return false;
        bound[b].base = base;
        bound[b].bytes = bytes;
        bound[b].is_write = (b < cs_prog->bufs.size()) && cs_prog->bufs[b].is_write;
        total_up += bytes + 256ULL;
    }

    // Remplissage d'un RT par compute (motif <= 16 octets -> surface couleur) : c'est un clear.
    // Le RT vit sur le GPU (offscreen_rts) : un ClearRenderTargetView evite l'upload, le
    // dispatch et la relecture CPU synchrone de plusieurs Mo par dispatch.
    if (num_cs_bufs == 2 && !bound[0].is_write && bound[0].bytes <= 16 && bound[1].is_write) {
        auto rit = I.offscreen_rts.find(bound[1].base);
        const bool is_offscreen_rt = (rit != I.offscreen_rts.end());
        const bool is_depth_buf = (I.depth_bufs.find(bound[1].base) != I.depth_bufs.end());
        if (is_offscreen_rt && rit->second.color && rit->second.color->rtv != kInvalid &&
            bound[1].bytes * 2ULL >= static_cast<uint64_t>(rit->second.w) * rit->second.h * 4ULL) {
            uint8_t pat[16]{};
            std::memcpy(pat, reinterpret_cast<const void*>(bound[0].base), static_cast<size_t>(std::min<uint64_t>(bound[0].bytes, 16)));
            bool all_zero = true;
            for (uint8_t b : pat) all_zero = all_zero && b == 0;
            float col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            bool ok = all_zero;
            auto fp16_to_f32 = [](uint16_t hv) -> float {
                const uint32_t sgn = (hv >> 15) & 1u, ex = (hv >> 10) & 0x1Fu, man = hv & 0x3FFu;
                const float v = (ex == 0) ? std::ldexp(static_cast<float>(man), -24)
                              : (ex == 31) ? (man ? NAN : INFINITY)
                              : std::ldexp(static_cast<float>(man | 0x400u), static_cast<int>(ex) - 25);
                return sgn ? -v : v;
            };
            const DXGI_FORMAT f = rit->second.color->fmt;
            if (!ok) {
                switch (f) {
                    case DXGI_FORMAT_R8G8B8A8_UNORM:
                    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
                        for (int k = 0; k < 4; ++k) col[k] = static_cast<float>(pat[k]) / 255.0f;
                        ok = true;
                        break;
                    case DXGI_FORMAT_B8G8R8A8_UNORM:
                    case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
                        col[0] = static_cast<float>(pat[2]) / 255.0f;
                        col[1] = static_cast<float>(pat[1]) / 255.0f;
                        col[2] = static_cast<float>(pat[0]) / 255.0f;
                        col[3] = static_cast<float>(pat[3]) / 255.0f;
                        ok = true;
                        break;
                    case DXGI_FORMAT_R8_UNORM:
                        col[0] = static_cast<float>(pat[0]) / 255.0f;
                        ok = true;
                        break;
                    case DXGI_FORMAT_R8G8_UNORM:
                        col[0] = static_cast<float>(pat[0]) / 255.0f;
                        col[1] = static_cast<float>(pat[1]) / 255.0f;
                        ok = true;
                        break;
                    case DXGI_FORMAT_R16_FLOAT:
                        col[0] = fp16_to_f32(static_cast<uint16_t>(pat[0] | (pat[1] << 8)));
                        ok = true;
                        break;
                    case DXGI_FORMAT_R16G16_FLOAT:
                        for (int k = 0; k < 2; ++k) {
                            col[k] = fp16_to_f32(static_cast<uint16_t>(pat[k * 2] | (pat[k * 2 + 1] << 8)));
                        }
                        ok = true;
                        break;
                    case DXGI_FORMAT_R16G16B16A16_FLOAT:
                        for (int k = 0; k < 4; ++k) {
                            col[k] = fp16_to_f32(static_cast<uint16_t>(pat[k * 2] | (pat[k * 2 + 1] << 8)));
                        }
                        ok = true;
                        break;
                    case DXGI_FORMAT_R16G16B16A16_UNORM:
                        for (int k = 0; k < 4; ++k) {
                            const uint16_t uv = static_cast<uint16_t>(pat[k * 2] | (pat[k * 2 + 1] << 8));
                            col[k] = static_cast<float>(uv) / 65535.0f;
                        }
                        ok = true;
                        break;
                    case DXGI_FORMAT_R32_FLOAT:
                        std::memcpy(col, pat, 4);
                        ok = true;
                        break;
                    case DXGI_FORMAT_R32G32_FLOAT:
                        std::memcpy(col, pat, 8);
                        ok = true;
                        break;
                    case DXGI_FORMAT_R32G32B32A32_FLOAT:
                        std::memcpy(col, pat, 16);
                        ok = true;
                        break;
                    case DXGI_FORMAT_R10G10B10A2_UNORM: {
                        uint32_t packed = 0;
                        std::memcpy(&packed, pat, 4);
                        col[0] = static_cast<float>(packed & 0x3FFu) / 1023.0f;
                        col[1] = static_cast<float>((packed >> 10) & 0x3FFu) / 1023.0f;
                        col[2] = static_cast<float>((packed >> 20) & 0x3FFu) / 1023.0f;
                        col[3] = static_cast<float>((packed >> 30) & 0x3u) / 3.0f;
                        ok = true;
                        break;
                    }
                    default:
                        break;
                }
            }
            if (ok) {
                I.transition(rit->second.color, D3D12_RESOURCE_STATE_RENDER_TARGET);
                I.list->ClearRenderTargetView(I.rtv_heap.cpu(rit->second.color->rtv), col, 0, nullptr);
                return true;
            }
        }
        // Meme shader de remplissage (B1[i] = B0[i & S[4].y], i < S[4].x) vers une surface non-RT :
        // execution directe sur le CPU, sans aller-retour GPU synchrone.
        // Jamais utilise sur un OffscreenRT ou DepthBuf GPU pour eviter de desynchroniser la VRAM GPU.
        const std::string& h = cs_prog->hlsl;
        auto count_of = [&](const char* needle) {
            size_t n = 0;
            for (size_t pos = h.find(needle); pos != std::string::npos; pos = h.find(needle, pos + 1)) ++n;
            return n;
        };
        if (!is_offscreen_rt && !is_depth_buf &&
            cs_slots && cs_num_slots > 17 && cs_prog->nty == 1 && cs_prog->ntz == 1 && tg_y == 1 && tg_z == 1 &&
            h.find("(S[4][0] > v0)") != std::string::npos && h.find("(S[4][1] & v0)") != std::string::npos &&
            count_of(".Load") == 1 && count_of(".Store") == 1 && count_of("B0.Load(") == 1 && count_of("B1.Store(") == 1) {
            const uint32_t count = cs_slots[16], mask = cs_slots[17];
            const uint32_t st0 = (cs_bufs[0][1] >> 16) & 0x3FFFu, st1 = (cs_bufs[1][1] >> 16) & 0x3FFFu;
            const uint64_t threads = static_cast<uint64_t>(tg_x) * cs_prog->ntx;
            const uint64_t n = std::min<uint64_t>(count, threads);
            const uint64_t need0 = static_cast<uint64_t>(mask) * st0 + 4ULL;
            const uint64_t need1 = n ? (n - 1ULL) * st1 + 4ULL : 0ULL;
            if (st1 == 4 && need0 <= bound[0].bytes && need1 <= bound[1].bytes) {
                const uint8_t* src = reinterpret_cast<const uint8_t*>(bound[0].base);
                uint32_t* dst = reinterpret_cast<uint32_t*>(bound[1].base);
                if (mask == 0) {
                    uint32_t v;
                    std::memcpy(&v, src, 4);
                    std::fill_n(dst, static_cast<size_t>(n), v);
                } else {
                    for (uint64_t i = 0; i < n; ++i) std::memcpy(&dst[i], src + static_cast<uint64_t>(i & mask) * st0, 4);
                }
                const uint64_t lo = bound[1].base, hi = lo + n * 4ULL;
                for (auto it = I.vb_cache.begin(); it != I.vb_cache.end(); ) {
                    if (it->first < hi && (it->first + it->second.bytes) > lo) { I.destroy_tex(it->second.buf); it = I.vb_cache.erase(it); }
                    else ++it;
                }
                for (auto it = I.tex_cache.begin(); it != I.tex_cache.end(); ) {
                    if (it->first >= lo && it->first < hi) { I.destroy_tex(it->second.tex); it = I.tex_cache.erase(it); }
                    else ++it;
                }
                if (hi > lo) GcnVm::invalidate_texture_range(lo, static_cast<size_t>(hi - lo));
                return true;
            }
        }
    }

    I.reserve(total_up, 0);
    if (I.srv_ring_pos + kTableSize > kSrvRingPerFrame) I.flush_and_wait();

    for (uint32_t b = 0; b < num_cs_bufs; ++b) {
        auto it = I.uav_cache.find(bound[b].base);
        Tex12* buf = (it != I.uav_cache.end() && it->second.bytes >= bound[b].bytes) ? it->second.buf : nullptr;
        if (!buf) {
            if (it != I.uav_cache.end()) { I.destroy_tex(it->second.buf); I.uav_cache.erase(it); }
            buf = I.create_raw_buf(bound[b].bytes, true);
            if (!buf) return false;
            I.uav_cache[bound[b].base] = { buf, bound[b].bytes, 0ULL, I.cur_frame };
        }
        ID3D12Resource* up = nullptr; UINT64 off = 0; uint8_t* cpu = nullptr;
        if (!I.alloc_upload(bound[b].bytes, 16, &up, &off, &cpu)) return false;
        std::memcpy(cpu, reinterpret_cast<const void*>(bound[b].base), static_cast<size_t>(bound[b].bytes));
        I.transition(buf, D3D12_RESOURCE_STATE_COPY_DEST);
        I.list->CopyBufferRegion(buf->res, 0, up, off, bound[b].bytes);
        I.transition(buf, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        bound[b].tex = buf;
    }

    constexpr UINT kCsCbBytes = (GCN_CS_MAX_SLOTS / 4) * 16;
    uint8_t cs_cb[kCsCbBytes];
    std::memset(cs_cb, 0, sizeof(cs_cb));
    if (cs_slots && cs_num_slots > 0) {
        std::memcpy(cs_cb, cs_slots, std::min<uint32_t>(cs_num_slots, GCN_CS_MAX_SLOTS) * 4u);
    }
    ID3D12Resource* cb_res = nullptr; UINT64 cb_off = 0; uint8_t* cb_cpu = nullptr;
    if (!I.alloc_upload(kCsCbBytes, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, &cb_res, &cb_off, &cb_cpu)) return false;
    std::memcpy(cb_cpu, cs_cb, kCsCbBytes);

    const UINT uav_base = I.frame_idx * kSrvRingPerFrame + I.srv_ring_pos;
    I.srv_ring_pos += kTableSize;
    D3D12_CPU_DESCRIPTOR_HANDLE dst = I.srv_gpu->GetCPUDescriptorHandleForHeapStart();
    dst.ptr += static_cast<SIZE_T>(uav_base) * I.srv_inc;
    for (UINT i = 0; i < kTableSize; ++i) {
        D3D12_CPU_DESCRIPTOR_HANDLE d = dst;
        d.ptr += static_cast<SIZE_T>(i) * I.srv_inc;
        const UINT src_idx = (i < num_cs_bufs && bound[i].tex && bound[i].tex->uav != kInvalid) ? bound[i].tex->uav : I.null_uav;
        I.device->CopyDescriptorsSimple(1, d, I.srv_cpu.cpu(src_idx), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }
    D3D12_GPU_DESCRIPTOR_HANDLE uav_tbl = I.srv_gpu->GetGPUDescriptorHandleForHeapStart();
    uav_tbl.ptr += static_cast<UINT64>(uav_base) * I.srv_inc;

    I.list->SetComputeRootSignature(I.cs_root_sig);
    I.list->SetPipelineState(cpso);
    I.list->SetComputeRootConstantBufferView(0, cb_res->GetGPUVirtualAddress() + cb_off);
    I.list->SetComputeRootDescriptorTable(1, uav_tbl);
    I.list->Dispatch(tg_x, tg_y, tg_z);

    D3D12_RESOURCE_BARRIER uav_bar{};
    uav_bar.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
    I.list->ResourceBarrier(1, &uav_bar);

    struct RbItem { uint64_t dst_addr; UINT64 offset; UINT64 bytes; };
    std::vector<RbItem> rbs;
    UINT64 rb_total = 0;
    for (uint32_t b = 0; b < num_cs_bufs; ++b) {
        if (!bound[b].is_write || bound[b].bytes > (16ULL << 20)) continue;
        const UINT64 off = (rb_total + 15ULL) & ~15ULL;
        rb_total = off + bound[b].bytes;
        rbs.push_back({bound[b].base, off, bound[b].bytes});
    }
    if (!rbs.empty()) {
        if (rb_total > I.cs_rb_bytes) {
            safe_release(I.cs_rb);
            I.cs_rb = I.create_buffer(D3D12_HEAP_TYPE_READBACK, rb_total, D3D12_RESOURCE_STATE_COPY_DEST);
            I.cs_rb_bytes = I.cs_rb ? rb_total : 0;
        }
        if (I.cs_rb) {
            for (size_t idx = 0, rbi = 0; idx < num_cs_bufs; ++idx) {
                if (!bound[idx].is_write || bound[idx].bytes > (16ULL << 20)) continue;
                const auto& item = rbs[rbi++];
                I.transition(bound[idx].tex, D3D12_RESOURCE_STATE_COPY_SOURCE);
                I.list->CopyBufferRegion(I.cs_rb, item.offset, bound[idx].tex->res, 0, item.bytes);
            }
            I.flush_and_wait();
            void* p = nullptr;
            D3D12_RANGE rr{0, static_cast<SIZE_T>(rb_total)};
            if (SUCCEEDED(I.cs_rb->Map(0, &rr, &p)) && p) {
                for (const auto& item : rbs) {
                    std::memcpy(reinterpret_cast<void*>(item.dst_addr), static_cast<const uint8_t*>(p) + item.offset, static_cast<size_t>(item.bytes));
                }
                D3D12_RANGE wr{0, 0};
                I.cs_rb->Unmap(0, &wr);
            }
            for (const auto& item : rbs) {
                const uint64_t end = item.dst_addr + item.bytes;
                for (auto it = I.vb_cache.begin(); it != I.vb_cache.end(); ) {
                    if (it->first < end && (it->first + it->second.bytes) > item.dst_addr) {
                        I.destroy_tex(it->second.buf);
                        it = I.vb_cache.erase(it);
                    } else ++it;
                }
                for (auto it = I.tex_cache.begin(); it != I.tex_cache.end(); ) {
                    if (it->first >= item.dst_addr && it->first < end) {
                        I.destroy_tex(it->second.tex);
                        it = I.tex_cache.erase(it);
                    } else ++it;
                }
            }
        }
    }
    return true;
}

void D3D12Backend::present(uint32_t fps_x10) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl) return;
    Impl& I = *m_impl;
    const uint64_t fc = m_frame_count.fetch_add(1, std::memory_order_relaxed) + 1;
    I.cur_frame = fc + 1;
    if (fc == 1 || (fc % 300 == 0)) {
        std::cout << "[D3D12_LOG frame=" << fc << "] tex_cache=" << I.tex_cache.size()
                  << " offscreen_rts=" << I.offscreen_rts.size()
                  << " pso=" << I.pso_cache.size() << "\n";
    }

    I.begin();

    // Overlay FPS
    if (I.fps_tex && m_width > 0 && m_height > 0) {
        bool ready = true;
        if (fps_x10 != I.last_fps_x10) {
            I.last_fps_x10 = fps_x10;
            d3d_shared::render_fps_to_rgba(I.fps_buf.data(), 192, 36, fps_x10);
            ready = I.upload_sub(I.fps_tex, 0, reinterpret_cast<const uint8_t*>(I.fps_buf.data()), 192 * 4);
            if (ready) I.transition(I.fps_tex, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        }
        if (ready) {
            const float x0 = -1.0f + (16.0f * 2.0f) / static_cast<float>(m_width);
            const float x1 = -1.0f + ((16.0f + 192.0f) * 2.0f) / static_cast<float>(m_width);
            const float y0 =  1.0f - (16.0f * 2.0f) / static_cast<float>(m_height);
            const float y1 =  1.0f - ((16.0f + 36.0f) * 2.0f) / static_cast<float>(m_height);
            const RenderVertex q[6] = {
                {x0, y0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 0},
                {x1, y0, 0, 1, 1, 0, 1, 1, 1, 1, 0, 0, 0},
                {x1, y1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
                {x0, y0, 0, 1, 0, 0, 1, 1, 1, 1, 0, 0, 0},
                {x1, y1, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
                {x0, y1, 0, 1, 0, 1, 1, 1, 1, 1, 0, 0, 0},
            };
            const uint32_t cb_data[4] = { 1u, 0u, 0u, 0u };
            PsoKey key{};
            set_std_alpha_blend(key);
            UINT samps[kTableSize];
            for (UINT i = 0; i < kTableSize; ++i) samps[i] = I.samp_clamp;
            Tex12* srvs[kTableSize] = { I.fps_tex };
            const D3D12_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(m_width), static_cast<float>(m_height), 0.0f, 1.0f };
            const D3D12_RECT sc{ 0, 0, m_width, m_height };
            const float bf[4] = {1.0f, 1.0f, 1.0f, 1.0f};
            I.record_draw(I.backbuffer_target(false), key, I.legacy_vs, I.legacy_ps, q, sizeof(RenderVertex), 6,
                          cb_data, sizeof(cb_data), srvs, samps, vp, sc, bf);
        } else if (!ready) {
            I.last_fps_x10 = 0xFFFFFFFFU;
        }
    }

    // Dumps de diagnostic (ORBIS_DUMP_FRAME / ORBIS_DUMP_FRAMES / ORBIS_DUMP_RT)
    const uint64_t present_idx = fc;
    bool should_dump = false;
    std::string dump_file_path;
    if (const char* dump_env = std::getenv("ORBIS_DUMP_FRAME")) {
        const uint64_t target_frame = std::strtoull(dump_env, nullptr, 10);
        if (target_frame > 0 && present_idx == target_frame) {
            should_dump = true;
            const char* out_path = std::getenv("ORBIS_DUMP_PATH");
            dump_file_path = (out_path && *out_path) ? out_path : "frame_dump.bmp";
        }
    }
    if (!should_dump) {
        if (const char* list_env = std::getenv("ORBIS_DUMP_FRAMES")) {
            const char* s = list_env;
            while (*s) {
                char* endp = nullptr;
                const uint64_t val = std::strtoull(s, &endp, 10);
                if (val == present_idx) {
                    should_dump = true;
                    const char* dir_env = std::getenv("ORBIS_DUMP_DIR");
                    const std::string dir = (dir_env && *dir_env) ? dir_env : ".";
                    dump_file_path = dir + "/frame_" + std::to_string(present_idx) + ".bmp";
                    break;
                }
                if (endp == s) break;
                s = (*endp == ',') ? (endp + 1) : endp;
            }
        }
    }
    static const uint64_t s_dump_rt_frame = []() -> uint64_t {
        const char* e = std::getenv("ORBIS_DUMP_RT");
        return e ? std::strtoull(e, nullptr, 10) : 0ULL;
    }();
    if (s_dump_rt_frame && present_idx == s_dump_rt_frame) {
        const char* dir_env = std::getenv("ORBIS_DUMP_DIR");
        const std::string dir = (dir_env && *dir_env) ? dir_env : ".";
        for (auto& kv : I.offscreen_rts) {
            Tex12* t = kv.second.color;
            if (!t || t->fmt != DXGI_FORMAT_R8G8B8A8_UNORM) continue; // dump BMP : RGBA8 seulement
            std::vector<uint8_t> data;
            UINT pitch = 0;
            if (!I.readback(t, data, pitch)) continue;
            char name[64];
            std::snprintf(name, sizeof(name), "/rt_%llx.bmp", static_cast<unsigned long long>(kv.first));
            d3d_shared::write_bmp_rgba((dir + name).c_str(), t->w, t->h, data.data(), pitch, false);
        }
        std::cout << "[D3D12] " << I.offscreen_rts.size() << " render targets sauvegardes (frame " << present_idx << ")\n";
    }
    if (should_dump) {
        std::vector<uint8_t> data;
        UINT pitch = 0;
        Tex12* bb = &I.backbuf[I.frame_idx];
        if (I.readback(bb, data, pitch) &&
            d3d_shared::write_bmp_rgba(dump_file_path.c_str(), bb->w, bb->h, data.data(), pitch, false)) {
            std::cout << "[D3D12] Frame #" << present_idx << " sauvegardee dans " << dump_file_path << "\n";
        }
    }

    // Reinitialiser les RT hors ecran a (0,0,0,0) entre les frames pour eviter qu'un
    // tampon scratch/FXAA de la frame N ne pollue les passes de blend (T1.a) de la frame N+1.
    static const bool s_keep_prev_rt = std::getenv("ORBIS_KEEP_PREV_RT") != nullptr;
    if (!s_keep_prev_rt) {
        const float zero_col[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        for (auto& kv : I.offscreen_rts) {
            if (kv.second.color && kv.second.color->rtv != kInvalid) {
                I.transition(kv.second.color, D3D12_RESOURCE_STATE_RENDER_TARGET);
                I.list->ClearRenderTargetView(I.rtv_heap.cpu(kv.second.color->rtv), zero_col, 0, nullptr);
            }
        }
    }

    I.transition(&I.backbuf[I.frame_idx], D3D12_RESOURCE_STATE_PRESENT);
    I.clear_frame_temps();
    I.execute_list();
    if (std::getenv("ORBIS_D3D12_DEBUG")) {
        static int s_iq_logs = 0;
        ID3D12InfoQueue* iq = nullptr;
        if (s_iq_logs < 30 && SUCCEEDED(I.device->QueryInterface(IID_PPV_ARGS(&iq))) && iq) {
            const UINT64 n = iq->GetNumStoredMessages();
            for (UINT64 i = 0; i < n && s_iq_logs < 30; ++i) {
                SIZE_T len = 0;
                iq->GetMessage(i, nullptr, &len);
                if (len > 0) {
                    std::vector<uint8_t> buf(len);
                    auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
                    if (SUCCEEDED(iq->GetMessage(i, msg, &len)) && msg->pDescription &&
                        msg->Severity <= D3D12_MESSAGE_SEVERITY_WARNING) {
                        std::cerr << "[D3D12_IQ] " << msg->pDescription << "\n";
                        ++s_iq_logs;
                    }
                }
            }
            iq->ClearStoredMessages();
            iq->Release();
        }
    }
    const HRESULT hrp = I.swap->Present(1, 0);
    I.frame_fence[I.frame_idx] = I.signal();
    if (hrp == DXGI_ERROR_DEVICE_REMOVED || hrp == DXGI_ERROR_DEVICE_RESET) {
        std::cerr << "[D3D12] Device removed/reset (hr=0x" << std::hex << static_cast<uint32_t>(hrp) << std::dec
                  << ", raison=0x" << std::hex << static_cast<uint32_t>(I.device->GetDeviceRemovedReason()) << std::dec << ") => shutdown\n";
        shutdown_locked();
        return;
    }
    I.frame_idx = I.swap->GetCurrentBackBufferIndex();
}

void D3D12Backend::invalidate_texture_range(uint64_t addr, size_t size) {
    std::lock_guard<std::mutex> lock(m_mtx);
    if (!m_initialized.load(std::memory_order_relaxed) || !m_impl || addr == 0 || size == 0) return;
    Impl& I = *m_impl;
    for (auto it = I.tex_cache.begin(); it != I.tex_cache.end(); ) {
        if (it->first >= addr && (it->first - addr) < static_cast<uint64_t>(size)) {
            I.destroy_tex(it->second.tex);
            it = I.tex_cache.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = I.vb_cache.begin(); it != I.vb_cache.end(); ) {
        if (it->first < addr + size && it->first + it->second.bytes > addr) { // chevauchement
            I.destroy_tex(it->second.buf);
            it = I.vb_cache.erase(it);
        } else {
            ++it;
        }
    }
}

IRenderBackend& active_render_backend() {
    return D3D12Backend::instance();
}

} // namespace Kernel

#else  // !_WIN32

namespace Kernel {
D3D12Backend& D3D12Backend::instance() { static D3D12Backend s; return s; }
D3D12Backend::~D3D12Backend() {}
bool D3D12Backend::initialize(void*, int, int) { return false; }
void D3D12Backend::shutdown() {}
void D3D12Backend::shutdown_locked() {}
void D3D12Backend::set_render_target(uint64_t, uint32_t, uint32_t) {}
void D3D12Backend::set_render_targets(const uint64_t*, const uint32_t*, uint32_t, uint32_t, uint32_t) {}
void D3D12Backend::clear(float, float, float, float, float) {}
void D3D12Backend::clear_depth(float) {}
void D3D12Backend::draw_triangles(const RenderVertex*, uint32_t, const uint32_t*, bool, bool, bool, uint32_t, const uint32_t*, uint32_t, const int*, uint32_t, uint32_t, const float*) {}
bool D3D12Backend::draw_gcn(const GcnVertex*, uint32_t, const GcnDrawParams&) { return false; }
bool D3D12Backend::draw_gcn_indexed(const GcnVertex*, uint32_t, const uint32_t*, uint32_t, const GcnDrawParams&) { return false; }
bool D3D12Backend::draw_gcn_gpu_vs(const uint32_t*, uint32_t, uint32_t, const GcnVsProgram*, const uint32_t*, uint32_t, const uint32_t[8][4], uint32_t, const GcnDrawParams&) { return false; }
bool D3D12Backend::dispatch_compute(uint32_t, uint32_t, uint32_t, const GcnCsProgram*, const uint32_t*, uint32_t, const uint32_t[8][4], uint32_t) { return false; }
void D3D12Backend::set_depth_target(uint64_t) {}
void D3D12Backend::present(uint32_t) {}
void D3D12Backend::invalidate_texture_range(uint64_t, size_t) {}
IRenderBackend& active_render_backend() {
    return D3D12Backend::instance();
}

} // namespace Kernel

#endif
