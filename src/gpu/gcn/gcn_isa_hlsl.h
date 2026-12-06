#pragma once
// =========================================================================
// Helpers partages ISA AMD GCN Sea Islands -> evaluation scalaire CPU & HLSL
// Utilises par gcn_vs_translator, gcn_ps_translator et gcn_cs_translator.
// =========================================================================

#include <algorithm>
#include <cstdint>
#include <string>

namespace Kernel {
namespace GcnIsa {

// Decode et evalue une instruction SOP2 scalaire uniforme.
// Retourne false si l'opcode n'est pas gere.
inline bool decode_sop2_scalar(uint32_t op,
                               uint32_t a,
                               uint32_t b,
                               uint64_t a64,
                               uint64_t b64,
                               uint32_t& scc,
                               uint32_t& out32,
                               uint64_t& out64,
                               bool& is64) {
    is64 = false;
    out32 = 0;
    out64 = 0;
    const int32_t ia = static_cast<int32_t>(a);
    const int32_t ib = static_cast<int32_t>(b);
    switch (op) {
        case 0: { // S_ADD_U32
            const uint64_t s = static_cast<uint64_t>(a) + static_cast<uint64_t>(b);
            out32 = static_cast<uint32_t>(s);
            scc = (s >> 32) ? 1u : 0u;
            return true;
        }
        case 1: { // S_SUB_U32
            out32 = a - b;
            scc = (a < b) ? 1u : 0u;
            return true;
        }
        case 2: { // S_ADD_I32
            const int64_t s = static_cast<int64_t>(ia) + static_cast<int64_t>(ib);
            out32 = static_cast<uint32_t>(static_cast<int32_t>(s));
            scc = (s != static_cast<int64_t>(static_cast<int32_t>(s))) ? 1u : 0u;
            return true;
        }
        case 3: { // S_SUB_I32
            const int64_t s = static_cast<int64_t>(ia) - static_cast<int64_t>(ib);
            out32 = static_cast<uint32_t>(static_cast<int32_t>(s));
            scc = (s != static_cast<int64_t>(static_cast<int32_t>(s))) ? 1u : 0u;
            return true;
        }
        case 4: { // S_ADDC_U32
            const uint64_t s = static_cast<uint64_t>(a) + static_cast<uint64_t>(b) + (scc ? 1ULL : 0ULL);
            out32 = static_cast<uint32_t>(s);
            scc = (s >> 32) ? 1u : 0u;
            return true;
        }
        case 5: { // S_SUBB_U32
            const uint32_t borrow = scc ? 1u : 0u;
            const uint64_t sub = static_cast<uint64_t>(b) + borrow;
            out32 = static_cast<uint32_t>(static_cast<uint64_t>(a) - sub);
            scc = (static_cast<uint64_t>(a) < sub) ? 1u : 0u;
            return true;
        }
        case 6:  out32 = static_cast<uint32_t>(std::min(ia, ib)); scc = (ia < ib) ? 1u : 0u; return true; // S_MIN_I32
        case 7:  out32 = std::min(a, b);                          scc = (a < b) ? 1u : 0u;  return true; // S_MIN_U32
        case 8:  out32 = static_cast<uint32_t>(std::max(ia, ib)); scc = (ia > ib) ? 1u : 0u; return true; // S_MAX_I32
        case 9:  out32 = std::max(a, b);                          scc = (a > b) ? 1u : 0u;  return true; // S_MAX_U32
        case 10: out32 = scc ? a : b; return true;                                                        // S_CSELECT_B32
        case 11: is64 = true; out64 = scc ? a64 : b64; return true;                                       // S_CSELECT_B64
        case 14: out32 = a & b;       scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_AND_B32
        case 15: is64 = true; out64 = a64 & b64;        scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_AND_B64
        case 16: out32 = a | b;       scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_OR_B32
        case 17: is64 = true; out64 = a64 | b64;        scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_OR_B64
        case 18: out32 = a ^ b;       scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_XOR_B32
        case 19: is64 = true; out64 = a64 ^ b64;        scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_XOR_B64
        case 20: out32 = a & ~b;      scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_ANDN2_B32
        case 21: is64 = true; out64 = a64 & ~b64;       scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_ANDN2_B64
        case 22: out32 = a | ~b;      scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_ORN2_B32
        case 23: is64 = true; out64 = a64 | ~b64;       scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_ORN2_B64
        case 24: out32 = ~(a & b);    scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_NAND_B32
        case 25: is64 = true; out64 = ~(a64 & b64);     scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_NAND_B64
        case 26: out32 = ~(a | b);    scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_NOR_B32
        case 27: is64 = true; out64 = ~(a64 | b64);     scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_NOR_B64
        case 28: out32 = ~(a ^ b);    scc = (out32 != 0u) ? 1u : 0u; return true;                         // S_XNOR_B32
        case 29: is64 = true; out64 = ~(a64 ^ b64);     scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_XNOR_B64
        case 30: out32 = a << (b & 31u); scc = (out32 != 0u) ? 1u : 0u; return true;                      // S_LSHL_B32
        case 31: is64 = true; out64 = a64 << (b & 63u); scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_LSHL_B64
        case 32: out32 = a >> (b & 31u); scc = (out32 != 0u) ? 1u : 0u; return true;                      // S_LSHR_B32
        case 33: is64 = true; out64 = a64 >> (b & 63u); scc = (out64 != 0ULL) ? 1u : 0u; return true;     // S_LSHR_B64
        case 34: out32 = static_cast<uint32_t>(ia >> (b & 31u)); scc = (out32 != 0u) ? 1u : 0u; return true; // S_ASHR_I32
        case 35: {                                                                                        // S_ASHR_I64
            is64 = true;
            out64 = static_cast<uint64_t>(static_cast<int64_t>(a64) >> (b & 63u));
            scc = (out64 != 0ULL) ? 1u : 0u;
            return true;
        }
        case 36: {                                                                                        // S_BFM_B32
            const uint32_t cnt = a & 31u;
            const uint32_t off = b & 31u;
            out32 = (cnt == 0u) ? 0u : (((1u << cnt) - 1u) << off);
            return true;
        }
        case 37: {                                                                                        // S_BFM_B64
            is64 = true;
            const uint32_t cnt = a & 63u;
            const uint32_t off = b & 63u;
            out64 = (cnt == 0u) ? 0ULL : ((cnt >= 64u ? ~0ULL : ((1ULL << cnt) - 1ULL)) << off);
            return true;
        }
        case 38: out32 = static_cast<uint32_t>(ia * ib); return true;                                     // S_MUL_I32
        case 39: {                                                                                        // S_BFE_U32
            const uint32_t off = b & 31u;
            const uint32_t wid = (b >> 16) & 0x7Fu;
            out32 = (wid == 0u) ? 0u : ((wid >= 32u) ? (a >> off) : ((a >> off) & ((1u << wid) - 1u)));
            scc = (out32 != 0u) ? 1u : 0u;
            return true;
        }
        case 40: {                                                                                        // S_BFE_I32
            const uint32_t off = b & 31u;
            const uint32_t wid = (b >> 16) & 0x7Fu;
            if (wid == 0u) {
                out32 = 0u;
            } else if (wid >= 32u) {
                out32 = static_cast<uint32_t>(ia >> off);
            } else {
                const uint32_t shifted = a >> off;
                const uint32_t mask = (1u << wid) - 1u;
                const uint32_t raw = shifted & mask;
                const uint32_t sign_bit = 1u << (wid - 1u);
                out32 = (raw & sign_bit) ? (raw | ~mask) : raw;
            }
            scc = (out32 != 0u) ? 1u : 0u;
            return true;
        }
        case 42: {                                                                                        // S_ABSDIFF_I32
            const int64_t diff = static_cast<int64_t>(ia) - static_cast<int64_t>(ib);
            out32 = static_cast<uint32_t>(diff < 0 ? -diff : diff);
            scc = (out32 != 0u) ? 1u : 0u;
            return true;
        }
        default:
            return false;
    }
}

// Decode et evalue une instruction SOPK scalaire uniforme.
inline bool decode_sopk_scalar(uint32_t op,
                               uint32_t cur_sd,
                               int16_t simm,
                               uint32_t& scc,
                               uint32_t& out32,
                               bool& write_dst) {
    write_dst = false;
    out32 = cur_sd;
    const int32_t simm32 = static_cast<int32_t>(simm);
    const uint32_t uimm32 = static_cast<uint16_t>(simm);
    const int32_t sa = static_cast<int32_t>(cur_sd);
    switch (op) {
        case 0:  out32 = static_cast<uint32_t>(simm32); write_dst = true; return true;               // S_MOVK_I32
        case 2:  if (scc != 0u) { out32 = static_cast<uint32_t>(simm32); write_dst = true; } return true; // S_CMOVK_I32
        case 3:  scc = (sa == simm32) ? 1u : 0u; return true; // S_CMPK_EQ_I32
        case 4:  scc = (sa != simm32) ? 1u : 0u; return true; // S_CMPK_LG_I32
        case 5:  scc = (sa >  simm32) ? 1u : 0u; return true; // S_CMPK_GT_I32
        case 6:  scc = (sa >= simm32) ? 1u : 0u; return true; // S_CMPK_GE_I32
        case 7:  scc = (sa <  simm32) ? 1u : 0u; return true; // S_CMPK_LT_I32
        case 8:  scc = (sa <= simm32) ? 1u : 0u; return true; // S_CMPK_LE_I32
        case 9:  scc = (cur_sd == uimm32) ? 1u : 0u; return true; // S_CMPK_EQ_U32
        case 10: scc = (cur_sd != uimm32) ? 1u : 0u; return true; // S_CMPK_LG_U32
        case 11: scc = (cur_sd >  uimm32) ? 1u : 0u; return true; // S_CMPK_GT_U32
        case 12: scc = (cur_sd >= uimm32) ? 1u : 0u; return true; // S_CMPK_GE_U32
        case 13: scc = (cur_sd <  uimm32) ? 1u : 0u; return true; // S_CMPK_LT_U32
        case 14: scc = (cur_sd <= uimm32) ? 1u : 0u; return true; // S_CMPK_LE_U32
        case 15: out32 = static_cast<uint32_t>(sa + simm32); write_dst = true; return true; // S_ADDK_I32
        case 16: out32 = static_cast<uint32_t>(sa * simm32); write_dst = true; return true; // S_MULK_I32
        default: return false;
    }
}

// Genere l'expression HLSL (uint) pour les opcodes VOP3 3-sources / entiers / cube (320..370).
// Retourne "" si l'opcode n'est pas gere.
inline std::string vop3_3src_hlsl(uint32_t op,
                                   const std::string& a,
                                   const std::string& b,
                                   const std::string& c,
                                   bool& is_float) {
    auto F = [](const std::string& x) { return "asfloat(" + x + ")"; };
    const std::string fa = F(a), fb = F(b), fc = F(c);
    is_float = true;
    switch (op) {
        case 320: // V_MAD_LEGACY_F32
            return "asuint((" + fa + " == 0.0f || " + fb + " == 0.0f) ? " + fc + " : (" + fa + " * " + fb + " + " + fc + "))";
        case 321: // V_MAD_F32
            return "asuint(" + fa + " * " + fb + " + " + fc + ")";
        case 322: // V_MAD_I32_I24
            is_float = false;
            return "asuint(((asint(" + a + ") << 8) >> 8) * ((asint(" + b + ") << 8) >> 8) + asint(" + c + "))";
        case 323: // V_MAD_U32_U24
            is_float = false;
            return "((" + a + " & 0xFFFFFFu) * (" + b + " & 0xFFFFFFu) + " + c + ")";
        case 324: // V_CUBEID_F32
            return "asuint(gcn_cubeid(" + fa + ", " + fb + ", " + fc + "))";
        case 325: // V_CUBESC_F32
            return "asuint(gcn_cubesc(" + fa + ", " + fb + ", " + fc + "))";
        case 326: // V_CUBETC_F32
            return "asuint(gcn_cubetc(" + fa + ", " + fb + ", " + fc + "))";
        case 327: // V_CUBEMA_F32
            return "asuint(2.0f * max(abs(" + fa + "), max(abs(" + fb + "), abs(" + fc + "))))";
        case 328: // V_BFE_U32
            is_float = false;
            return "((" + c + " & 31u) == 0u ? 0u : ((" + a + " >> (" + b + " & 31u)) & (((" + c + " & 31u) == 31u) ? 0x7FFFFFFFu : ((1u << (" + c + " & 31u)) - 1u))))";
        case 329: // V_BFE_I32
            is_float = false;
            return "((" + c + " & 31u) == 0u ? 0u : asuint((asint(" + a + ") << (32u - (" + b + " & 31u) - min((" + c + " & 31u), 32u - (" + b + " & 31u)))) >> (32u - min((" + c + " & 31u), 32u - (" + b + " & 31u)))))";
        case 330: // V_BFI_B32
            is_float = false;
            return "((" + a + " & " + b + ") | (~" + a + " & " + c + "))";
        case 331: // V_FMA_F32
            return "asuint(mad(" + fa + ", " + fb + ", " + fc + "))";
        case 334: // V_ALIGNBIT_B32
            is_float = false;
            return "((" + c + " & 31u) == 0u ? " + b + " : ((" + b + " >> (" + c + " & 31u)) | (" + a + " << (32u - (" + c + " & 31u)))))";
        case 335: { // V_ALIGNBYTE_B32
            is_float = false;
            const std::string sh = "((" + c + " & 3u) * 8u)";
            return "((" + sh + " == 0u) ? " + b + " : ((" + b + " >> " + sh + ") | (" + a + " << (32u - " + sh + "))))";
        }
        case 337: // V_MIN3_F32
            return "asuint(min(min(" + fa + ", " + fb + "), " + fc + "))";
        case 338: // V_MIN3_I32
            is_float = false;
            return "asuint(min(min(asint(" + a + "), asint(" + b + ")), asint(" + c + ")))";
        case 339: // V_MIN3_U32
            is_float = false;
            return "min(min(" + a + ", " + b + "), " + c + ")";
        case 340: // V_MAX3_F32
            return "asuint(max(max(" + fa + ", " + fb + "), " + fc + "))";
        case 341: // V_MAX3_I32
            is_float = false;
            return "asuint(max(max(asint(" + a + "), asint(" + b + ")), asint(" + c + ")))";
        case 342: // V_MAX3_U32
            is_float = false;
            return "max(max(" + a + ", " + b + "), " + c + ")";
        case 343: // V_MED3_F32
            return "asuint(max(min(" + fa + ", " + fb + "), min(max(" + fa + ", " + fb + "), " + fc + ")))";
        case 344: // V_MED3_I32
            is_float = false;
            return "asuint(max(min(asint(" + a + "), asint(" + b + ")), min(max(asint(" + a + "), asint(" + b + ")), asint(" + c + "))))";
        case 345: // V_MED3_U32
            is_float = false;
            return "max(min(" + a + ", " + b + "), min(max(" + a + ", " + b + "), " + c + "))";
        case 349: // V_SAD_U32
            is_float = false;
            return "((max(" + a + ", " + b + ") - min(" + a + ", " + b + ")) + " + c + ")";
        case 351: // V_DIV_FIXUP_F32 (approx)
            return a;
        case 360: // V_MUL_I32_I24 (VOP3)
            is_float = false;
            return "asuint(((asint(" + a + ") << 8) >> 8) * ((asint(" + b + ") << 8) >> 8))";
        case 361: // V_MUL_LO_U32
            is_float = false;
            return "(" + a + " * " + b + ")";
        case 362: // V_MUL_HI_U32
            is_float = false;
            return "mulhi(" + a + ", " + b + ")";
        case 363: // V_MUL_LO_I32
            is_float = false;
            return "asuint(asint(" + a + ") * asint(" + b + "))";
        case 364: // V_MUL_HI_I32
            is_float = false;
            return "asuint(mulhi(asint(" + a + "), asint(" + b + ")))";
        case 365: // V_DIV_SCALE_F32
            return a;
        case 367: // V_DIV_FMAS_F32
            return "asuint(mad(" + fa + ", " + fb + ", " + fc + "))";
        default:
            return "";
    }
}

// Helper HLSL pour les fonctions cubemap GCN (CUBEID / CUBESC / CUBETC)
inline std::string cube_hlsl_helpers() {
    return
        "float gcn_cubeid(float x, float y, float z) {\n"
        "    float ax = abs(x), ay = abs(y), az = abs(z);\n"
        "    if (az >= ax && az >= ay) return z < 0.0f ? 5.0f : 4.0f;\n"
        "    if (ay >= ax) return y < 0.0f ? 3.0f : 2.0f;\n"
        "    return x < 0.0f ? 1.0f : 0.0f;\n"
        "}\n"
        "float gcn_cubesc(float x, float y, float z) {\n"
        "    float ax = abs(x), ay = abs(y), az = abs(z);\n"
        "    if (az >= ax && az >= ay) return z < 0.0f ? -x : x;\n"
        "    if (ay >= ax) return x;\n"
        "    return x < 0.0f ? z : -z;\n"
        "}\n"
        "float gcn_cubetc(float x, float y, float z) {\n"
        "    float ax = abs(x), ay = abs(y), az = abs(z);\n"
        "    if (az >= ax && az >= ay) return -y;\n"
        "    if (ay >= ax) return y < 0.0f ? -z : z;\n"
        "    return -y;\n"
        "}\n";
}

// Helper HLSL pour MTBUF / MUBUF typed load (gcn_tbuf_load), couvrant dfmt 1..14
inline std::string tbuf_load_hlsl_helper() {
    return
        "uint4 gcn_tbuf_load(ByteAddressBuffer buf, uint vidx, uint nrec, uint addr, uint dfmt, uint nfmt, uint cnt) {\n"
        "    if (nrec > 0u && vidx >= nrec) return uint4(0u, 0u, 0u, 0u);\n"
        "    uint4 r = uint4(0u, 0u, 0u, (nfmt == 4u || nfmt == 5u) ? 1u : asuint(1.0f));\n"
        "    if (dfmt == 10u || dfmt == 3u || dfmt == 1u) {\n"
        "        uint ncomp = (dfmt == 10u) ? 4u : ((dfmt == 3u) ? 2u : 1u);\n"
        "        uint raw = buf.Load(addr & ~3u);\n"
        "        uint byte_sh = (addr & 3u) * 8u;\n"
        "        [unroll] for (uint c = 0u; c < 4u; ++c) {\n"
        "            if (c >= cnt || c >= ncomp) break;\n"
        "            uint sh = byte_sh + c * 8u;\n"
        "            uint b = (sh < 32u) ? ((raw >> sh) & 0xFFu) : ((buf.Load((addr & ~3u) + 4u) >> (sh - 32u)) & 0xFFu);\n"
        "            int sb = (b & 0x80u) ? int(b | 0xFFFFFF00u) : int(b);\n"
        "            if (nfmt == 4u) r[c] = b;\n"
        "            else if (nfmt == 5u) r[c] = asuint(sb);\n"
        "            else if (nfmt == 1u) r[c] = asuint(max(-1.0f, float(sb) / 127.0f));\n"
        "            else if (nfmt == 2u) r[c] = asuint(float(b));\n"
        "            else if (nfmt == 3u) r[c] = asuint(float(sb));\n"
        "            else r[c] = asuint(float(b) / 255.0f);\n"
        "        }\n"
        "        return r;\n"
        "    }\n"
        "    if (dfmt == 12u || dfmt == 5u || dfmt == 2u) {\n"
        "        uint ncomp = (dfmt == 12u) ? 4u : ((dfmt == 5u) ? 2u : 1u);\n"
        "        uint a0 = addr & ~3u;\n"
        "        uint2 raw = (ncomp > 2u || (addr & 2u) != 0u) ? buf.Load2(a0) : uint2(buf.Load(a0), 0u);\n"
        "        uint hsh = ((addr & 2u) != 0u) ? 16u : 0u;\n"
        "        [unroll] for (uint c = 0u; c < 4u; ++c) {\n"
        "            if (c >= cnt || c >= ncomp) break;\n"
        "            uint idx = c + (hsh >> 4);\n"
        "            uint h = (idx < 2u) ? ((raw.x >> (idx * 16u)) & 0xFFFFu) : ((raw.y >> ((idx - 2u) * 16u)) & 0xFFFFu);\n"
        "            int sh = (h & 0x8000u) ? int(h | 0xFFFF0000u) : int(h);\n"
        "            if (nfmt == 4u) r[c] = h;\n"
        "            else if (nfmt == 5u) r[c] = asuint(sh);\n"
        "            else if (nfmt == 0u) r[c] = asuint(float(h) / 65535.0f);\n"
        "            else if (nfmt == 1u) r[c] = asuint(max(-1.0f, float(sh) / 32767.0f));\n"
        "            else if (nfmt == 2u) r[c] = asuint(float(h));\n"
        "            else if (nfmt == 3u) r[c] = asuint(float(sh));\n"
        "            else r[c] = asuint(f16tof32(h));\n"
        "        }\n"
        "        return r;\n"
        "    }\n"
        "    if (dfmt == 9u || dfmt == 8u) {\n"
        "        uint v = buf.Load(addr & ~3u);\n"
        "        uint ux = (dfmt == 9u) ? (v & 0x3FFu) : ((v >> 2) & 0x3FFu);\n"
        "        uint uy = (dfmt == 9u) ? ((v >> 10) & 0x3FFu) : ((v >> 12) & 0x3FFu);\n"
        "        uint uz = (dfmt == 9u) ? ((v >> 20) & 0x3FFu) : ((v >> 22) & 0x3FFu);\n"
        "        uint uw = (dfmt == 9u) ? ((v >> 30) & 0x3u) : (v & 0x3u);\n"
        "        if (nfmt == 4u) return uint4(ux, uy, uz, uw);\n"
        "        if (nfmt == 1u) {\n"
        "            int sx = (ux & 0x200u) ? int(ux | 0xFFFFFC00u) : int(ux);\n"
        "            int sy = (uy & 0x200u) ? int(uy | 0xFFFFFC00u) : int(uy);\n"
        "            int sz = (uz & 0x200u) ? int(uz | 0xFFFFFC00u) : int(uz);\n"
        "            int sw = (uw & 0x2u)   ? int(uw | 0xFFFFFFFCu) : int(uw);\n"
        "            return asuint(float4(max(-1.0f, float(sx) / 511.0f), max(-1.0f, float(sy) / 511.0f), max(-1.0f, float(sz) / 511.0f), max(-1.0f, float(sw))));\n"
        "        }\n"
        "        return asuint(float4(float(ux) / 1023.0f, float(uy) / 1023.0f, float(uz) / 1023.0f, float(uw) / 3.0f));\n"
        "    }\n"
        "    if (dfmt == 7u) {\n"
        "        uint v = buf.Load(addr & ~3u);\n"
        "        float fx = f16tof32((v & 0x7FFu) << 4);\n"
        "        float fy = f16tof32(((v >> 11) & 0x7FFu) << 4);\n"
        "        float fz = f16tof32(((v >> 22) & 0x3FFu) << 5);\n"
        "        return asuint(float4(fx, fy, fz, 1.0f));\n"
        "    }\n"
        "    uint ncomp = (dfmt == 13u) ? 3u : ((dfmt == 11u) ? 2u : ((dfmt == 4u) ? 1u : 4u));\n"
        "    uint nread = min(cnt, ncomp);\n"
        "    if (nread >= 4u) r = buf.Load4(addr);\n"
        "    else if (nread == 3u) r.xyz = buf.Load3(addr);\n"
        "    else if (nread == 2u) r.xy = buf.Load2(addr);\n"
        "    else if (nread == 1u) r.x = buf.Load(addr);\n"
        "    return r;\n"
        "}\n";
}

} // namespace GcnIsa
} // namespace Kernel
