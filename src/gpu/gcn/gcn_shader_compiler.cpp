#include "gpu/gcn/gcn_shader_compiler.h"
#include "gpu/gcn/gcn_vm.h"
#include <iostream>
#include <mutex>
#include <sstream>
#include <unordered_map>

namespace Kernel {

static std::mutex g_shader_comp_mtx;
static std::unordered_map<uint64_t, CompiledHlslShader> g_shader_comp_cache;

static uint64_t hash_gcn_code(const uint32_t* words, uint32_t count) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < count; ++i) {
        h ^= words[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static std::string hlsl_vreg(uint32_t src) {
    if (src >= 256) {
        return "v[" + std::to_string(src - 256) + "]";
    }
    if (src <= 103) {
        return "asfloat(s[" + std::to_string(src) + "])";
    }
    if (src == 128) return "0.0";
    if (src >= 129 && src <= 192) return std::to_string(static_cast<int>(src - 128)) + ".0";
    if (src >= 193 && src <= 208) return std::to_string(-static_cast<int>(src - 192)) + ".0";
    if (src == 240) return "0.5";
    if (src == 241) return "-0.5";
    if (src == 242) return "1.0";
    if (src == 243) return "-1.0";
    if (src == 244) return "2.0";
    if (src == 245) return "-2.0";
    if (src == 246) return "4.0";
    if (src == 247) return "-4.0";
    return "0.0";
}

const CompiledHlslShader* GcnShaderCompiler::compile_and_cache(uint64_t pc, bool is_ps) {
    if (pc == 0 || !gcn_is_valid_ptr(pc, 8)) return nullptr;

    std::lock_guard<std::mutex> lock(g_shader_comp_mtx);
    uint64_t cache_key = pc ^ (is_ps ? 0x1ULL : 0x0ULL);
    auto it = g_shader_comp_cache.find(cache_key);
    if (it != g_shader_comp_cache.end()) {
        return &it->second;
    }

    const uint32_t* words = reinterpret_cast<const uint32_t*>(pc);
    constexpr uint32_t MAX_SCAN_DW = 512;
    uint32_t dw_count = 0;
    while (dw_count < MAX_SCAN_DW && gcn_is_valid_ptr(pc + dw_count * 4ULL, 4)) {
        uint32_t w = words[dw_count++];
        if (w == 0xBF810000U) break; // S_ENDPGM
    }

    CompiledHlslShader out;
    out.pc = pc;
    out.is_ps = is_ps;
    out.code_hash = hash_gcn_code(words, dw_count);

    std::ostringstream ss;
    ss << "// Auto-recompiled GCN " << (is_ps ? "PS" : "VS")
       << " @0x" << std::hex << pc << " (hash=0x" << out.code_hash << std::dec << ")\n";
    ss << "cbuffer GcnSgprs : register(b0) { uint4 s_vec[26]; };\n";
    if (is_ps) {
        ss << "Texture2D g_tex0 : register(t0); SamplerState g_samp0 : register(s0);\n";
        ss << "struct PSIn { float4 pos : SV_POSITION; float4 p0 : TEXCOORD0; float4 p1 : TEXCOORD1; };\n";
        ss << "float4 PSMain(PSIn input) : SV_TARGET {\n";
        ss << "    float v[32]; for (int i = 0; i < 32; ++i) v[i] = 0.0;\n";
        ss << "    float4 mrt0 = float4(1.0, 1.0, 1.0, 1.0);\n";
    } else {
        ss << "struct VSIn { float4 pos : POSITION; float2 uv : TEXCOORD0; float4 col : COLOR0; };\n";
        ss << "struct VSOut { float4 pos : SV_POSITION; float4 p0 : TEXCOORD0; float4 p1 : TEXCOORD1; };\n";
        ss << "VSOut VSMain(VSIn input, uint vid : SV_VertexID) {\n";
        ss << "    VSOut o; o.pos = input.pos; o.p0 = float4(input.uv, 0.0, 1.0); o.p1 = input.col;\n";
        ss << "    float v[32]; for (int i = 0; i < 32; ++i) v[i] = 0.0;\n";
        ss << "    v[0] = asfloat(vid);\n";
    }

    uint32_t idx = 0;
    uint32_t translated = 0;
    bool has_export = false;
    while (idx < dw_count) {
        uint32_t inst = words[idx];
        if (inst == 0xBF810000U) { // S_ENDPGM
            ++idx;
            break;
        }
        if ((inst & 0x80000000U) == 0) {
            uint32_t top7 = (inst >> 25) & 0x7FU;
            if (top7 == 0x3FU) { // VOP1
                uint32_t vdst = (inst >> 17) & 0xFFU;
                uint32_t op   = (inst >> 9) & 0xFFU;
                uint32_t src0 = inst & 0x1FFU;
                bool lit = (src0 == 0xFFU);
                if (vdst < 32 && !lit) {
                    if (op == 1)      { ss << "    v[" << vdst << "] = " << hlsl_vreg(src0) << ";\n"; ++translated; }
                    else if (op == 42){ ss << "    v[" << vdst << "] = rcp(" << hlsl_vreg(src0) << ");\n"; ++translated; }
                    else if (op == 46){ ss << "    v[" << vdst << "] = rsqrt(" << hlsl_vreg(src0) << ");\n"; ++translated; }
                    else if (op == 36){ ss << "    v[" << vdst << "] = floor(" << hlsl_vreg(src0) << ");\n"; ++translated; }
                }
                idx += lit ? 2 : 1;
                ++out.inst_count;
                continue;
            }
            if (top7 != 0x3EU) { // VOP2
                uint32_t op    = (inst >> 25) & 0x3FU;
                uint32_t vdst  = (inst >> 17) & 0xFFU;
                uint32_t vsrc1 = (inst >> 9) & 0xFFU;
                uint32_t src0  = inst & 0x1FFU;
                bool lit = (src0 == 0xFFU || op == 0x20 || op == 0x21);
                if (vdst < 32 && vsrc1 < 32 && !lit) {
                    if (op == 0x03)      { ss << "    v[" << vdst << "] = " << hlsl_vreg(src0) << " + v[" << vsrc1 << "];\n"; ++translated; }
                    else if (op == 0x04) { ss << "    v[" << vdst << "] = " << hlsl_vreg(src0) << " - v[" << vsrc1 << "];\n"; ++translated; }
                    else if (op == 0x08) { ss << "    v[" << vdst << "] = " << hlsl_vreg(src0) << " * v[" << vsrc1 << "];\n"; ++translated; }
                    else if (op == 0x1F) { ss << "    v[" << vdst << "] += " << hlsl_vreg(src0) << " * v[" << vsrc1 << "];\n"; ++translated; }
                    else if (op == 0x0D) { ss << "    v[" << vdst << "] = min(" << hlsl_vreg(src0) << ", v[" << vsrc1 << "]);\n"; ++translated; }
                    else if (op == 0x0E) { ss << "    v[" << vdst << "] = max(" << hlsl_vreg(src0) << ", v[" << vsrc1 << "]);\n"; ++translated; }
                }
                idx += lit ? 2 : 1;
                ++out.inst_count;
                continue;
            }
            idx += ((inst & 0x1FFU) == 0xFFU) ? 2 : 1;
            ++out.inst_count;
            continue;
        }

        uint32_t enc6 = (inst >> 26) & 0x3FU;
        if (enc6 == 0x34U || enc6 == 0x38U || enc6 == 0x3AU || enc6 == 0x3CU || enc6 == 0x3EU) {
            uint32_t inst1 = (idx + 1 < dw_count) ? words[idx + 1] : 0U;
            if (enc6 == 0x3EU) { // EXP
                uint32_t target = (inst >> 4) & 0x3FU;
                uint32_t vs0 = inst1 & 0xFFU, vs1 = (inst1 >> 8) & 0xFFU;
                uint32_t vs2 = (inst1 >> 16) & 0xFFU, vs3 = (inst1 >> 24) & 0xFFU;
                if (vs0 < 32 && vs1 < 32 && vs2 < 32 && vs3 < 32) {
                    if (!is_ps && target == 12) {
                        ss << "    o.pos = float4(v[" << vs0 << "], v[" << vs1 << "], v[" << vs2 << "], v[" << vs3 << "]);\n";
                        has_export = true;
                    } else if (!is_ps && target == 32) {
                        ss << "    o.p0 = float4(v[" << vs0 << "], v[" << vs1 << "], v[" << vs2 << "], v[" << vs3 << "]);\n";
                    } else if (is_ps && target == 0) {
                        ss << "    mrt0 = float4(v[" << vs0 << "], v[" << vs1 << "], v[" << vs2 << "], v[" << vs3 << "]);\n";
                        has_export = true;
                    }
                }
            }
            idx += 2;
            ++out.inst_count;
            continue;
        }
        ++idx;
        ++out.inst_count;
    }

    if (is_ps) ss << "    return mrt0;\n}\n";
    else       ss << "    return o;\n}\n";

    out.hlsl_source = ss.str();
    out.supported = (translated > 0 && has_export);

    if (g_shader_comp_cache.size() <= 32) {
        std::cout << "[SHADER_COMPILER] " << (is_ps ? "PS" : "VS")
                  << " @0x" << std::hex << pc << " hash=0x" << out.code_hash << std::dec
                  << " insts=" << out.inst_count << " hlsl_ops=" << translated
                  << " export=" << (has_export ? "oui" : "non") << "\n";
    }
    auto res = g_shader_comp_cache.emplace(cache_key, std::move(out));
    return &res.first->second;
}

void GcnShaderCompiler::clear_cache() {
    std::lock_guard<std::mutex> lock(g_shader_comp_mtx);
    g_shader_comp_cache.clear();
}

} // namespace Kernel
