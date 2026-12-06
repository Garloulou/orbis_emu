#include "gpu/gcn/gcn_isa_hlsl.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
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

int main() {
    test_sop2_scalar();
    test_sopk_scalar();
    test_vop3_3src_and_tbuf();
    if (g_failures == 0) {
        std::printf("ALL GPU PIPELINE TESTS PASSED\n");
        return 0;
    }
    std::fprintf(stderr, "%d TEST(S) FAILED\n", g_failures);
    return 1;
}
