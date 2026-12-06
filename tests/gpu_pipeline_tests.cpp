#include "gpu/gcn/gcn_isa_hlsl.h"
#include "gpu/gcn/gcn_vs_translator.h"
#include "gpu/gcn/gcn_ps_translator.h"
#include "gpu/gcn/gcn_vm.h"
#include "gpu/render_backend.h"
#include "gpu/gnm.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <d3dcompiler.h>

static int g_failures = 0;

#define CHECK(cond) do { \
    if (!(cond)) { \
        std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #cond); \
        ++g_failures; \
    } \
} while (0)

static void test_sop2_scalar() {
    using namespace Kernel::GcnIsa;
    uint32_t scc = 0, out32 = 0;
    uint64_t out64 = 0;
    bool is64 = false;

    // S_SUB_U32 (op=1): 10 - 15 -> 0xFFFFFFFB, scc=1 (borrow)
    scc = 0;
    CHECK(decode_sop2_scalar(1, 10u, 15u, 10ULL, 15ULL, scc, out32, out64, is64));
    CHECK(!is64 && out32 == 0xFFFFFFFBu && scc == 1u);

    // S_MUL_I32 (op=38): -3 * 7 -> -21
    CHECK(decode_sop2_scalar(38, static_cast<uint32_t>(-3), 7u, 0, 0, scc, out32, out64, is64));
    CHECK(!is64 && static_cast<int32_t>(out32) == -21);

    // S_BFE_U32 (op=39): extract 4 bits at offset 8 from 0x12345678 -> 0x6
    CHECK(decode_sop2_scalar(39, 0x12345678u, (4u << 16) | 8u, 0, 0, scc, out32, out64, is64));
    CHECK(!is64 && out32 == 0x6u && scc == 1u);

    // S_BFE_I32 (op=40): extract signed 4 bits at offset 4 from 0x80 -> -8
    CHECK(decode_sop2_scalar(40, 0x00000080u, (4u << 16) | 4u, 0, 0, scc, out32, out64, is64));
    CHECK(!is64 && static_cast<int32_t>(out32) == -8 && scc == 1u);

    // S_OR_B64 (op=17): upper 32 bits must be ORed, NOT ANDed
    CHECK(decode_sop2_scalar(17, 0x1u, 0x2u, 0x0000008000000001ULL, 0x0000004000000002ULL, scc, out32, out64, is64));
    CHECK(is64 && out64 == 0x000000C000000003ULL && scc == 1u);

    // S_XOR_B64 (op=19)
    CHECK(decode_sop2_scalar(19, 0, 0, 0xFF00000000000001ULL, 0x0F00000000000001ULL, scc, out32, out64, is64));
    CHECK(is64 && out64 == 0xF000000000000000ULL && scc == 1u);

    // S_ANDN2_B64 (op=21): a & ~b
    CHECK(decode_sop2_scalar(21, 0, 0, 0xFFFFFFFF0000000FULL, 0x0F0F0F0F00000005ULL, scc, out32, out64, is64));
    CHECK(is64 && out64 == 0xF0F0F0F00000000AULL && scc == 1u);
}

static void test_sopk_scalar() {
    using namespace Kernel::GcnIsa;
    uint32_t scc = 0, out32 = 0;
    bool write_dst = false;

    // S_CMOVK_I32 (op=2): writes simm only when scc != 0
    scc = 0;
    CHECK(decode_sopk_scalar(2, 42u, -5, scc, out32, write_dst));
    CHECK(!write_dst);
    scc = 1;
    CHECK(decode_sopk_scalar(2, 42u, -5, scc, out32, write_dst));
    CHECK(write_dst && static_cast<int32_t>(out32) == -5);

    // S_CMPK_EQ_I32 (op=3)
    scc = 0;
    CHECK(decode_sopk_scalar(3, static_cast<uint32_t>(-7), -7, scc, out32, write_dst));
    CHECK(!write_dst && scc == 1u);

    // S_CMPK_LE_U32 (op=14)
    CHECK(decode_sopk_scalar(14, 10u, 20, scc, out32, write_dst));
    CHECK(!write_dst && scc == 1u);

    // S_ADDK_I32 (op=15) & S_MULK_I32 (op=16)
    CHECK(decode_sopk_scalar(15, 100u, -25, scc, out32, write_dst));
    CHECK(write_dst && out32 == 75u);
    CHECK(decode_sopk_scalar(16, 12u, -3, scc, out32, write_dst));
    CHECK(write_dst && static_cast<int32_t>(out32) == -36);
}

static void test_vop3_3src_and_tbuf() {
    using namespace Kernel::GcnIsa;
    bool is_float = false;

    // 320=MAD_LEGACY_F32, 321=MAD_F32, 322=MAD_I32_I24, 323=MAD_U32_U24, 324=CUBEID, 328=BFE_U32, 331=FMA_F32
    std::string e320 = vop3_3src_hlsl(320, "a", "b", "c", is_float);
    CHECK(is_float && e320.find("asfloat") != std::string::npos);

    std::string e322 = vop3_3src_hlsl(322, "a", "b", "c", is_float);
    CHECK(!is_float && e322.find("asint") != std::string::npos);

    std::string e323 = vop3_3src_hlsl(323, "a", "b", "c", is_float);
    CHECK(!is_float && e323.find("0xFFFFFFu") != std::string::npos);

    std::string e324 = vop3_3src_hlsl(324, "a", "b", "c", is_float);
    CHECK(is_float && e324.find("gcn_cubeid") != std::string::npos);

    std::string e328 = vop3_3src_hlsl(328, "a", "b", "c", is_float);
    CHECK(!is_float && e328.find(">>") != std::string::npos);

    std::string e331 = vop3_3src_hlsl(331, "a", "b", "c", is_float);
    CHECK(is_float && e331.find("mad(") != std::string::npos);

    std::string e337 = vop3_3src_hlsl(337, "a", "b", "c", is_float);
    CHECK(is_float && e337.find("min(") != std::string::npos);

    std::string e340 = vop3_3src_hlsl(340, "a", "b", "c", is_float);
    CHECK(is_float && e340.find("max(") != std::string::npos);

    std::string e343 = vop3_3src_hlsl(343, "a", "b", "c", is_float);
    CHECK(is_float && e343.find("min(") != std::string::npos && e343.find("max(") != std::string::npos);

    std::string tbuf = tbuf_load_hlsl_helper();
    CHECK(tbuf.find("gcn_tbuf_load") != std::string::npos);
    // Compile-check helper with D3DCompile
    std::string src = "ByteAddressBuffer VB0 : register(t0);\n" + tbuf +
                      "float4 main(uint vid : SV_VertexID) : SV_Position { return asfloat(gcn_tbuf_load(VB0, vid, 0u, vid * 4u, 9u, 0u, 4u)); }\n";
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, "main", "vs_5_0", 0, 0, &blob, &err);
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3DCompile err: %s\n", err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown");
    }
    CHECK(SUCCEEDED(hr));
    if (blob) blob->Release();
    if (err) err->Release();
}

static void compile_hlsl_check(const std::string& hlsl, const char* entry, const char* target) {
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    HRESULT hr = D3DCompile(hlsl.data(), hlsl.size(), nullptr, nullptr, nullptr, entry, target, 0, 0, &blob, &err);
    if (FAILED(hr)) {
        std::fprintf(stderr, "D3DCompile (%s) err: %s\n", target, err ? static_cast<const char*>(err->GetBufferPointer()) : "unknown");
    }
    CHECK(SUCCEEDED(hr));
    if (blob) blob->Release();
    if (err) err->Release();
}

static uint32_t enc_sop1(uint32_t op, uint32_t sd, uint32_t s0) {
    return 0xBE800000u | ((sd & 0x7Fu) << 16) | ((op & 0xFFu) << 8) | (s0 & 0xFFu);
}
static uint32_t enc_sop2(uint32_t op, uint32_t sd, uint32_t s1, uint32_t s0) {
    return 0x80000000u | ((op & 0x7Fu) << 23) | ((sd & 0x7Fu) << 16) | ((s1 & 0xFFu) << 8) | (s0 & 0xFFu);
}
static uint32_t enc_sopk(uint32_t op, uint32_t sd, int16_t simm) {
    return 0xB0000000u | ((op & 0x1Fu) << 23) | ((sd & 0x7Fu) << 16) | (static_cast<uint16_t>(simm));
}
static uint32_t enc_sopp(uint32_t op, int16_t simm) {
    return 0xBF800000u | ((op & 0x7Fu) << 16) | (static_cast<uint16_t>(simm));
}
static uint32_t enc_vop1(uint32_t op, uint32_t vd, uint32_t s0) {
    return (0x3Fu << 25) | ((vd & 0xFFu) << 17) | ((op & 0xFFu) << 9) | (s0 & 0x1FFu);
}
static uint32_t enc_vopc(uint32_t op, uint32_t vs1, uint32_t s0) {
    return (0x3Eu << 25) | ((op & 0xFFu) << 17) | ((vs1 & 0xFFu) << 9) | (s0 & 0x1FFu);
}
static void push_vop3(std::vector<uint32_t>& code, uint32_t op, uint32_t vd, uint32_t s0, uint32_t s1, uint32_t s2) {
    code.push_back((0x34u << 26) | ((op & 0x1FFu) << 17) | (vd & 0xFFu));
    code.push_back((s0 & 0x1FFu) | ((s1 & 0x1FFu) << 9) | ((s2 & 0x1FFu) << 18));
}
static void push_exp_pos0(std::vector<uint32_t>& code, uint32_t v0, uint32_t v1, uint32_t v2, uint32_t v3) {
    code.push_back((0x3Eu << 26) | (12u << 4) | 0xFu);
    code.push_back((v0 & 0xFFu) | ((v1 & 0xFFu) << 8) | ((v2 & 0xFFu) << 16) | ((v3 & 0xFFu) << 24));
}

static void test_vs_vop3_sop2_sopk() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    // s16 = 10 - 15 (S_SUB_U32 op=1) -> 0xFFFFFFFB
    code.push_back(enc_sop2(1, 16, 128 + 15, 128 + 10));
    // s17 = 6 * 7 (S_MUL_I32 op=38) -> 42
    code.push_back(enc_sop2(38, 17, 128 + 7, 128 + 6));
    // s18:19 = s0:1 | s2:3 (S_OR_B64 op=17) -> upper dword ORed
    code.push_back(enc_sop2(17, 18, 2, 0));
    // s20 = 100; s20 += -25 (S_ADDK_I32 op=15); s20 *= 3 (S_MULK_I32 op=16) -> 225
    code.push_back(enc_sopk(0, 20, 100));
    code.push_back(enc_sopk(15, 20, -25));
    code.push_back(enc_sopk(16, 20, 3));
    // V_MAD_F32 (321), V_FMA_F32 (331), V_BFE_U32 (328)
    push_vop3(code, 321, 4, 256, 242, 240); // v4 = v0 * 1.0 + 0.5
    push_vop3(code, 331, 5, 256 + 4, 242, 242);
    push_vop3(code, 328, 6, 256, 128, 128 + 4);
    push_exp_pos0(code, 4, 5, 6, 4);
    code.push_back(enc_sopp(1, 0)); // S_ENDPGM

    uint32_t ud[16]{};
    ud[0] = 0x1u; ud[1] = 0x80u;
    ud[2] = 0x2u; ud[3] = 0x40u;

    GcnVsConfig cfg{};
    const GcnVsProgram* prog = gcn_get_vs_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        std::vector<uint32_t> slots;
        CHECK(gcn_vs_eval_scalars(*prog, reinterpret_cast<uint64_t>(code.data()), ud, slots));
        bool found_sub = false, found_mul = false, found_or_hi = false, found_mulk = false;
        for (uint32_t v : slots) {
            if (v == 0xFFFFFFFBu) found_sub = true;
            if (v == 42u) found_mul = true;
            if (v == 0xC0u) found_or_hi = true;
            if (v == 225u) found_mulk = true;
        }
        CHECK(found_sub && found_mul && found_or_hi && found_mulk);
        CHECK(prog->hlsl.find("mad(") != std::string::npos);
        compile_hlsl_check(prog->hlsl, "VSMain", "vs_5_0");
    }
}

static void test_vs_slots_over_512() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    for (int i = 0; i < 530; ++i) {
        code.push_back(enc_sopk(15, 16, 1)); // S_ADDK_I32 s16, 1
    }
    push_exp_pos0(code, 0, 0, 0, 0);
    code.push_back(enc_sopp(1, 0));
    uint32_t ud[16]{};
    GcnVsConfig cfg{};
    const GcnVsProgram* prog = gcn_get_vs_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        CHECK(prog->hlsl.find("uint4 S[1024]") != std::string::npos);
        compile_hlsl_check(prog->hlsl, "VSMain", "vs_5_0");
    }
}

static void test_vs_mimg_and_vgpr_comp_cnt() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    // MIMG IMAGE_SAMPLE_L (op=0x24): enc6=0x3C, vaddr=v4, vdata=v8, srsrc=s0 (0), ssamp=s8 (2)
    code.push_back((0x3Cu << 26) | (0x24u << 18) | (0xFu << 8));
    code.push_back(4u | (8u << 8) | (0u << 16) | (2u << 21));
    push_exp_pos0(code, 8, 9, 10, 11);
    code.push_back(enc_sopp(1, 0));

    uint32_t ud[16]{};
    ud[0] = 0x1000u; ud[1] = 0x100u; ud[2] = 0x3FFu;
    GcnVsConfig cfg{};
    cfg.vgpr_comp_cnt = 2;
    const GcnVsProgram* prog = gcn_get_vs_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        CHECK(prog->tex.size() == 1);
        compile_hlsl_check(prog->hlsl, "VSMain", "vs_5_0");
    }
}

static void test_vs_readfirstlane_and_loops() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    // S_GETPC_B64 (SOP1 op=31) -> s20:21
    code.push_back(enc_sop1(31, 20, 0));
    // V_READFIRSTLANE_B32 (VOP1 op=2) s22, v0
    code.push_back(enc_vop1(2, 22, 256 + 0));
    // MUBUF BUFFER_LOAD_UBYTE (enc6=0x38, op=8) v7, v0, s[0..3], 0 idxen
    code.push_back((0x38u << 26) | (8u << 18) | (1u << 13));
    code.push_back(0u | (7u << 8) | (0u << 16) | (128u << 24));
    // Simple structured loop: s_mov exec, ...; header: v_cmp_gt_i32 vcc, 4, v0; s_cbranch_execnz -2
    code.push_back(enc_vopc(0x84u, 0, 128 + 4)); // V_CMP_GT_I32 vcc, 4, v0
    code.push_back(enc_sopp(9, -2)); // S_CBRANCH_EXECNZ back 1 inst
    push_exp_pos0(code, 7, 7, 7, 7);
    code.push_back(enc_sopp(1, 0));

    uint32_t ud[16]{};
    ud[0] = 0x10000000u; ud[1] = 0x00040000u; ud[2] = 16u;
    GcnVsConfig cfg{};
    const GcnVsProgram* prog = gcn_get_vs_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        compile_hlsl_check(prog->hlsl, "VSMain", "vs_5_0");
    }
}

static void push_exp_mrt0(std::vector<uint32_t>& code, uint32_t v0, uint32_t v1, uint32_t v2, uint32_t v3) {
    code.push_back((0x3Eu << 26) | (0u << 4) | 0xFu);
    code.push_back((v0 & 0xFFu) | ((v1 & 0xFFu) << 8) | ((v2 & 0xFFu) << 16) | ((v3 & 0xFFu) << 24));
}

static void test_ps_slots_and_sopk_scc() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    code.push_back(enc_sopk(0, 16, 42));
    code.push_back(enc_sopk(3, 16, 42)); // S_CMPK_EQ_I32 -> scc=1
    code.push_back(enc_sopp(5, 1));      // S_CBRANCH_SCC1 +1 (skip next)
    code.push_back(enc_sopk(0, 17, 999));
    for (int i = 0; i < 530; ++i) {
        code.push_back(enc_sopk(15, 16, 1));
    }
    push_exp_mrt0(code, 0, 0, 0, 0);
    code.push_back(enc_sopp(1, 0));

    uint32_t ud[16]{};
    GcnPsConfig cfg{};
    const GcnPsProgram* prog = gcn_get_ps_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        CHECK(prog->hlsl.find("uint4 S[1024]") != std::string::npos);
        std::vector<uint32_t> slots;
        CHECK(gcn_ps_eval_scalars(*prog, reinterpret_cast<uint64_t>(code.data()), ud, slots));
        bool found_999 = false;
        for (uint32_t v : slots) if (v == 999u) found_999 = true;
        CHECK(!found_999);
        compile_hlsl_check(prog->hlsl, "PSMain", "ps_5_0");
    }
}

static void test_ps_mubuf_buffer_load() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    // MUBUF BUFFER_LOAD_DWORDX4 (op=15): vdata=v4, vaddr=v0, srsrc=s0 (0), soff=0 (128)
    code.push_back((0x38u << 26) | (15u << 18) | (1u << 13));
    code.push_back(0u | (4u << 8) | (0u << 16) | (128u << 24));
    push_exp_mrt0(code, 4, 5, 6, 7);
    code.push_back(enc_sopp(1, 0));

    uint32_t ud[16]{};
    ud[0] = 0x10000000u; ud[1] = 0x00100000u; ud[2] = 64u; ud[3] = 0u;
    GcnPsConfig cfg{};
    const GcnPsProgram* prog = gcn_get_ps_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        CHECK(prog->bufs.size() == 1);
        CHECK(prog->hlsl.find("ByteAddressBuffer PB0") != std::string::npos);
        compile_hlsl_check(prog->hlsl, "PSMain", "ps_5_0");
    }
}

static void test_ps_tex_dims_and_16_tex() {
    using namespace Kernel;
    // Place 10 distinct T# descriptors in guest-accessible memory and load them via SMRD from s0:1
    alignas(16) uint32_t tsharps[10][8]{};
    for (int i = 0; i < 10; ++i) {
        tsharps[i][0] = 0x1000u + static_cast<uint32_t>(i) * 0x100u;
        tsharps[i][1] = (10u << 20);
        tsharps[i][2] = 63u | (63u << 14);
        // i=0 -> TYPE=10 (3D), i=1 -> TYPE=13 (Cube -> 2DArray 6 slices), others -> TYPE=9 (2D)
        uint32_t ttype = (i == 0) ? 10u : ((i == 1) ? 13u : 9u);
        tsharps[i][3] = (ttype << 28) | 0xFACu;
    }
    std::vector<uint32_t> code;
    for (int i = 0; i < 10; ++i) {
        // S_LOAD_DWORDX8 s[16..23], s[0:1], offset=(i*8)
        code.push_back((0x18u << 27) | (3u << 22) | (16u << 15) | (0u << 9) | (1u << 8) | static_cast<uint32_t>(i * 8));
        // MIMG SAMPLE (op=0x20), da=1 for i<=1, srsrc=s16 (4), ssamp=s4 (1)
        const uint32_t da = (i <= 1) ? 1u : 0u;
        code.push_back((0x3Cu << 26) | (0x20u << 18) | (da << 14) | (0xFu << 8));
        code.push_back(0u | (static_cast<uint32_t>(4 + i) << 8) | (4u << 16) | (1u << 21));
    }
    push_exp_mrt0(code, 4, 5, 6, 7);
    code.push_back(enc_sopp(1, 0));

    uint32_t ud[16]{};
    uint64_t p = reinterpret_cast<uint64_t>(tsharps);
    ud[0] = static_cast<uint32_t>(p);
    ud[1] = static_cast<uint32_t>(p >> 32);
    ud[4] = 0u; ud[5] = 0u; ud[6] = 0u; ud[7] = 0u;
    GcnPsConfig cfg{};
    const GcnPsProgram* prog = gcn_get_ps_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        CHECK(prog->tex.size() == 10);
        CHECK(prog->tex[0].dim == GcnTexDim::Tex3D);
        CHECK(prog->tex[1].dim == GcnTexDim::Tex2DArray);
        CHECK(prog->hlsl.find("Texture3D T0") != std::string::npos);
        CHECK(prog->hlsl.find("Texture2DArray T1") != std::string::npos);
        CHECK(prog->hlsl.find("Texture2D T9") != std::string::npos);
        compile_hlsl_check(prog->hlsl, "PSMain", "ps_5_0");
    }
}

static void test_ps_front_face_and_vpos() {
    using namespace Kernel;
    std::vector<uint32_t> code;
    // input_ena: POS_X_FLOAT (bit 8 -> r0), FRONT_FACE (bit 12 -> r1)
    push_exp_mrt0(code, 0, 1, 0, 1);
    code.push_back(enc_sopp(1, 0));

    uint32_t ud[16]{};
    GcnPsConfig cfg{};
    cfg.input_addr = (1u << 8) | (1u << 12);
    cfg.input_ena = cfg.input_addr;
    const GcnPsProgram* prog = gcn_get_ps_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok);
    if (prog && prog->ok) {
        CHECK(prog->hlsl.find("SV_IsFrontFace") != std::string::npos);
        compile_hlsl_check(prog->hlsl, "PSMain", "ps_5_0");
    }
}

static void test_untile_bcn_multimip_and_bc6h() {
    using namespace Kernel;
    // 32x32 BC1 (dfmt=19), 3 mips (0: 32x32=8x8 blks, 1: 16x16=4x4 blks, 2: 8x8=2x2 blks), tile_mode=8 (linear)
    alignas(256) uint8_t mem[4096]{};
    // Mip 0: 8x8 blocks * 8B = 512B; aligned to 256 -> offset 0
    mem[0] = 0xA1;
    // Mip 1: 4x4 blocks * 8B = 128B -> starts at offset 512
    mem[512] = 0xB2;
    // Mip 2: 2x2 blocks * 8B = 32B -> aligned mip1 to 256 => 512 + 256 = 768
    mem[768] = 0xC3;

    uint32_t ts[8]{};
    const uint64_t addr = reinterpret_cast<uint64_t>(mem);
    ts[0] = static_cast<uint32_t>(addr >> 8);
    ts[1] = static_cast<uint32_t>((addr >> 40) & 0x3Fu) | (19u << 20);
    ts[2] = 31u | (31u << 14);
    ts[3] = (0u << 12) | (2u << 16) | (8u << 20) | (9u << 28);
    ts[4] = (31u << 13);

    std::vector<uint8_t> out;
    uint32_t w = 0, h = 0, pitch = 0, dfmt = 0, nfmt = 0;
    CHECK(GcnVm::untile_subresource(ts, 0, 0, out, w, h, pitch, dfmt, nfmt));
    CHECK(w == 32 && h == 32 && pitch == 64 && !out.empty() && out[0] == 0xA1);
    CHECK(GcnVm::untile_subresource(ts, 1, 0, out, w, h, pitch, dfmt, nfmt));
    CHECK(w == 16 && h == 16 && pitch == 32 && !out.empty() && out[0] == 0xB2);
    CHECK(GcnVm::untile_subresource(ts, 2, 0, out, w, h, pitch, dfmt, nfmt));
    CHECK(w == 8 && h == 8 && pitch == 16 && !out.empty() && out[0] == 0xC3);

    // BC6H (dfmt=40, 16x16, linear)
    ts[1] = static_cast<uint32_t>((addr >> 40) & 0x3Fu) | (40u << 20);
    ts[2] = 15u | (15u << 14);
    ts[3] = (8u << 20) | (9u << 28);
    ts[4] = (15u << 13);
    CHECK(GcnVm::untile_subresource(ts, 0, 0, out, w, h, pitch, dfmt, nfmt));
    CHECK(dfmt == 40u && w == 16 && h == 16 && pitch == 64u);
}

static void test_untile_cubemap_and_hdr_cube_type() {
    using namespace Kernel;
    // Cubemap TYPE=11, 8x8 RGBA16F (dfmt=12, 8 bytes/px, linear), 6 slices (6 * 8 * 8 * 8 = 3072 bytes)
    alignas(256) uint8_t mem[4096]{};
    const size_t slice_bytes = 512; // 8*8*8 = 512 (already 256-aligned)
    for (uint32_t s = 0; s < 6; ++s) {
        mem[s * slice_bytes] = static_cast<uint8_t>(0x10u + s);
    }
    uint32_t ts[8]{};
    const uint64_t addr = reinterpret_cast<uint64_t>(mem);
    ts[0] = static_cast<uint32_t>(addr >> 8);
    ts[1] = static_cast<uint32_t>((addr >> 40) & 0x3Fu) | (12u << 20) | (7u << 26);
    ts[2] = 7u | (7u << 14);
    ts[3] = (8u << 20) | (11u << 28) | 0xFACu;
    ts[4] = (5u) | (7u << 13);
    ts[5] = 0u | (5u << 13);

    for (uint32_t s = 0; s < 6; ++s) {
        std::vector<uint8_t> out;
        uint32_t w = 0, h = 0, pitch = 0, dfmt = 0, nfmt = 0;
        CHECK(GcnVm::untile_subresource(ts, 0, s, out, w, h, pitch, dfmt, nfmt));
        CHECK(w == 8 && h == 8 && pitch == 64 && dfmt == 12u && nfmt == 7u);
        CHECK(!out.empty() && out[0] == static_cast<uint8_t>(0x10u + s));
    }

    // Verify PS translator classifies TYPE=11 as Tex2DArray
    alignas(16) uint32_t tsharp_buf[8];
    std::memcpy(tsharp_buf, ts, 32);
    std::vector<uint32_t> code;
    code.push_back((0x18u << 27) | (3u << 22) | (16u << 15) | (0u << 9) | (1u << 8) | 0u);
    code.push_back((0x3Cu << 26) | (0x20u << 18) | (1u << 14) | (0xFu << 8));
    code.push_back(0u | (4u << 8) | (4u << 16) | (1u << 21));
    push_exp_mrt0(code, 4, 5, 6, 7);
    code.push_back(enc_sopp(1, 0));
    uint32_t ud[16]{};
    const uint64_t tp = reinterpret_cast<uint64_t>(tsharp_buf);
    ud[0] = static_cast<uint32_t>(tp); ud[1] = static_cast<uint32_t>(tp >> 32);
    GcnPsConfig cfg{};
    const GcnPsProgram* prog = gcn_get_ps_program(reinterpret_cast<uint64_t>(code.data()), cfg, ud);
    CHECK(prog && prog->ok && prog->tex.size() == 1);
    if (prog && prog->ok && !prog->tex.empty()) {
        CHECK(prog->tex[0].dim == GcnTexDim::Tex2DArray);
        CHECK(prog->hlsl.find("Texture2DArray T0") != std::string::npos);
        compile_hlsl_check(prog->hlsl, "PSMain", "ps_5_0");
    }
}

static void test_gcn_draw_params_and_regs() {
    using namespace Kernel;
    GcnDrawParams gp{};
    gp.tsharp[15][0] = 0x1234u;
    gp.ps_bufs[7][0] = 0x5678u;
    gp.vs_tsharp[7][0] = 0x9ABCu;
    gp.mrt_blend_regs[7] = (1u << 30);
    gp.cb_target_mask = 0x0000FFFFu;
    gp.blend_factor[0] = 0.25f;
    gp.vp_min_z = 1.0f;
    gp.vp_max_z = 0.0f;
    gp.depth_clip_en = false;
    gp.depth_bias = -2;
    gp.slope_depth_bias = 1.5f;
    CHECK(gp.tsharp[15][0] == 0x1234u && gp.ps_bufs[7][0] == 0x5678u && gp.vs_tsharp[7][0] == 0x9ABCu);
    CHECK(gp.mrt_blend_regs[7] == (1u << 30) && gp.cb_target_mask == 0xFFFFu);
    CHECK(CTX_PA_SC_VPORT_ZMIN_0 == 0x0B4);
    CHECK(CTX_CB_BLEND_RED == 0x105);
    CHECK(CTX_PA_CL_CLIP_CNTL == 0x204);
    CHECK(CTX_PA_SU_POLY_OFFSET_DB_FMT_CNTL == 0x2DE);
}

int main() {
    test_sop2_scalar();
    test_sopk_scalar();
    test_vop3_3src_and_tbuf();
    test_vs_vop3_sop2_sopk();
    test_vs_slots_over_512();
    test_vs_mimg_and_vgpr_comp_cnt();
    test_vs_readfirstlane_and_loops();
    test_ps_slots_and_sopk_scc();
    test_ps_mubuf_buffer_load();
    test_ps_tex_dims_and_16_tex();
    test_ps_front_face_and_vpos();
    test_untile_bcn_multimip_and_bc6h();
    test_untile_cubemap_and_hdr_cube_type();
    test_gcn_draw_params_and_regs();
    if (g_failures == 0) {
        std::printf("ALL GPU PIPELINE TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d TEST(S) FAILED\n", g_failures);
    return 1;
}
