#pragma once

#include <cstdint>
#include <string>

namespace Kernel {

struct CompiledHlslShader {
    uint64_t    pc = 0;
    uint64_t    code_hash = 0;
    uint32_t    inst_count = 0;
    bool        is_ps = false;
    bool        supported = false;
    std::string hlsl_source;
};

class GcnShaderCompiler {
public:
    // Traduit et met en cache un shader GCN (VS ou PS) en source HLSL (vs_4_0 / ps_4_0)
    static const CompiledHlslShader* compile_and_cache(uint64_t pc, bool is_ps);
    static void clear_cache();
};

} // namespace Kernel
