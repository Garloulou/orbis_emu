#include <cstdio>
#include "gpu/gcn/gcn_cs_translator.h"
#include "gpu/gcn/gcn_vm.h"
#include "common/log.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

namespace Kernel {

namespace {

struct CsWalker {
    bool emit = false;
    uint64_t start_pc = 0;
    std::vector<uint32_t>* vals = nullptr;

    int cur[128]{};
    uint32_t nslots = 0;
    uint32_t scc = 0;

    std::ostringstream body;
    std::set<uint32_t> used_vgpr;
    std::set<uint32_t> used_mask;
    std::set<uint32_t> vector_mask_sgpr;
    std::set<uint32_t> svec_sgpr;
    std::set<uint32_t> used_svec;
    std::vector<GcnCsBufBinding> bufs;
    bool uses_lds = false;
    bool has_store = false;
    std::string fail;
    GcnCsConfig cfg;

    std::string exec_expr;
    std::map<uint32_t, std::string> saved_exec;
    int evar = 0;
    std::vector<uint8_t>* dec_out = nullptr;
    const std::vector<uint8_t>* dec_in = nullptr;
    size_t dec_pos = 0;

    struct LoopCtx { uint64_t header, back, exit; std::string var; int id; };
    std::vector<LoopCtx> loops;
    struct VccIfCtx { uint64_t end_pc; std::string saved_exec; };
    std::vector<VccIfCtx> vcc_ifs;
    std::map<uint64_t, uint64_t> loop_back;
    int loop_count = 0;

    explicit CsWalker(const GcnCsConfig& c) : cfg(c) {
        for (int i = 0; i < 128; ++i) cur[i] = -1;
        for (uint32_t i = 0; i < 16 && i < c.user_sgpr; ++i) cur[i] = static_cast<int>(i);
        nslots = 16;

        // Marquer TGID_X/Y/Z comme registres scalaires dynamiques (gid.x/y/z)
        const bool tgid_bits_any = ((c.rsrc2 >> 7) & 0x7U) != 0;
        const bool ex = !tgid_bits_any || ((c.rsrc2 >> 7) & 1U) != 0;
        const bool ey = !tgid_bits_any || ((c.rsrc2 >> 8) & 1U) != 0;
        const bool ez = !tgid_bits_any || ((c.rsrc2 >> 9) & 1U) != 0;
        uint32_t sg = c.user_sgpr;
        if (ex && sg < 104) { svec_sgpr.insert(sg); used_svec.insert(sg); ++sg; }
        if (ey && sg < 104) { svec_sgpr.insert(sg); used_svec.insert(sg); ++sg; }
        if (ez && sg < 104) { svec_sgpr.insert(sg); used_svec.insert(sg); ++sg; }
    }

    bool is_mask(uint32_t s) const {
        return s == 126 || s == 106 || saved_exec.count(s) || vector_mask_sgpr.count(s);
    }
    std::string slot_expr(int slot) const {
        return "S[" + std::to_string(slot >> 2) + "][" + std::to_string(slot & 3) + "]";
    }
    std::string mexpr(uint32_t s) {
        if (s == 126) return exec_expr.empty() ? "true" : exec_expr;
        auto it = saved_exec.find(s);
        if (it != saved_exec.end()) return it->second.empty() ? "true" : it->second;
        if (s == 106 || vector_mask_sgpr.count(s)) { used_mask.insert(s); return "m" + std::to_string(s); }
        if (s < 104 && svec_sgpr.count(s)) return "(" + SV(s) + " != 0u)";
        if (s < 104) return "(" + ((cur[s] >= 0) ? slot_expr(cur[s]) : std::string("0u")) + " != 0u)";
        if (s == 128) return "false";
        if (s == 193) return "true";
        return "";
    }
    void set_exec(const std::string& e) {
        if ((e.empty() || e == "true") && loops.empty()) { exec_expr.clear(); return; }
        const std::string n = "e" + std::to_string(evar++);
        line(n + " = " + (e.empty() ? std::string("true") : e) + ";");
        exec_expr = n;
    }
    std::string ex_and(const std::string& c) const {
        return exec_expr.empty() ? c : "(" + exec_expr + " && (" + c + "))";
    }
    void line(const std::string& s) { if (emit) body << "    " << s << "\n"; }
    void assign_v(uint32_t v, const std::string& e) {
        const std::string r = V(v);
        if (exec_expr.empty()) line(r + " = " + e + ";");
        else line(r + " = " + exec_expr + " ? " + e + " : " + r + ";");
    }

    int alloc_slot(uint32_t v) {
        if (nslots >= GCN_CS_MAX_SLOTS) { fail = "trop de slots scalaires CS"; return -1; }
        const int idx = static_cast<int>(nslots++);
        if (vals) (*vals)[idx] = v;
        return idx;
    }
    uint32_t eval_s(uint32_t s, uint32_t lit) const {
        if (s < 104) return (cur[s] >= 0 && vals) ? (*vals)[cur[s]] : 0u;
        if (s == 124 || s == 125) return 0u;
        if (s == 251) return scc;
        if (s == 128) return 0u;
        if (s >= 129 && s <= 192) return s - 128u;
        if (s >= 193 && s <= 208) return static_cast<uint32_t>(-(static_cast<int>(s) - 192));
        if (s == 240) return 0x3F000000u;
        if (s == 241) return 0xBF000000u;
        if (s == 242) return 0x3F800000u;
        if (s == 243) return 0xBF800000u;
        if (s == 244) return 0x40000000u;
        if (s == 245) return 0xC0000000u;
        if (s == 246) return 0x40800000u;
        if (s == 247) return 0xC0800000u;
        if (s == 248) return 0x3E22F983u;
        if (s == 255) return lit;
        return 0u;
    }
    uint64_t eval_s64(uint32_t s) const {
        return static_cast<uint64_t>(eval_s(s, 0)) | (static_cast<uint64_t>(eval_s(s + 1, 0)) << 32);
    }
    bool write_s(uint32_t d, uint32_t v) {
        if (d >= 104) return true;
        svec_sgpr.erase(d);
        vector_mask_sgpr.erase(d);
        const int sl = alloc_slot(v);
        if (sl < 0) return false;
        cur[d] = sl;
        return true;
    }
    bool write_s64(uint32_t d, uint64_t v) {
        return write_s(d, static_cast<uint32_t>(v)) && write_s(d + 1, static_cast<uint32_t>(v >> 32));
    }

    std::string V(uint32_t v) { used_vgpr.insert(v); return "v" + std::to_string(v); }
    std::string SV(uint32_t s) { used_svec.insert(s); return "sv" + std::to_string(s); }

    std::string ssrc(uint32_t s, uint32_t lit) {
        if (s < 104 && svec_sgpr.count(s)) return SV(s);
        if (s < 104 && cur[s] >= 0) return slot_expr(cur[s]);
        if (s == 106 || vector_mask_sgpr.count(s)) { used_mask.insert(s); return "(m" + std::to_string(s) + " ? 1u : 0u)"; }
        if (s == 255) return std::to_string(lit) + "u";
        return std::to_string(eval_s(s, lit)) + "u";
    }
    std::string vsrc(uint32_t s, uint32_t lit) {
        if (s >= 256) return V(s - 256);
        return ssrc(s, lit);
    }
    std::string mask_src(uint32_t s, uint32_t lit) {
        if (is_mask(s)) return mexpr(s);
        if (s == 128) return "false";
        if (s == 193 || s == 209) return "true";
        return "(" + ssrc(s, lit) + " != 0u)";
    }

    bool ensure_readable(uint32_t s) {
        if (s < 104 && cur[s] < 0 && !vector_mask_sgpr.count(s) && !svec_sgpr.count(s)) {
            fail = "sgpr CS non initialise s" + std::to_string(s);
            return false;
        }
        return true;
    }
    bool has_svec(uint32_t s) const {
        return s < 104 && svec_sgpr.count(s) != 0;
    }

    int register_buf(uint32_t srsrc, bool is_write) {
        if (srsrc + 3 >= 104) { fail = "V# CS hors limites"; return -1; }
        for (int i = 0; i < 4; ++i) {
            if (cur[srsrc + i] < 0) { fail = "V# CS non initialise s" + std::to_string(srsrc + i); return -1; }
        }
        int cs_s[4] = {cur[srsrc], cur[srsrc + 1], cur[srsrc + 2], cur[srsrc + 3]};
        for (size_t i = 0; i < bufs.size(); ++i) {
            if (std::memcmp(bufs[i].cs_slot, cs_s, sizeof(cs_s)) == 0) {
                if (is_write) bufs[i].is_write = true;
                return static_cast<int>(i);
            }
        }
        if (bufs.size() >= GCN_CS_MAX_BUFS) { fail = "trop de buffers V# CS"; return -1; }
        GcnCsBufBinding b;
        std::memcpy(b.cs_slot, cs_s, sizeof(cs_s));
        b.is_write = is_write;
        bufs.push_back(b);
        return static_cast<int>(bufs.size() - 1);
    }
};

static bool read_u32(uint64_t addr, uint32_t& out) {
    if (!gcn_is_valid_ptr(addr, 4)) return false;
    out = *reinterpret_cast<const uint32_t*>(addr);
    return true;
}

static std::string cmp_expr(uint32_t op, const std::string& a, const std::string& b, bool& is_x) {
    is_x = false;
    const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")";
    const std::string ia = "asint(" + a + ")",   ib = "asint(" + b + ")";
    auto fcmp = [&](uint32_t c) -> std::string {
        switch (c) {
            case 0: return "false"; case 1: return "(" + fa + " < " + fb + ")";
            case 2: return "(" + fa + " == " + fb + ")"; case 3: return "(" + fa + " <= " + fb + ")";
            case 4: return "(" + fa + " > " + fb + ")"; case 5: return "(" + fa + " != " + fb + ")";
            case 6: return "(" + fa + " >= " + fb + ")"; case 7: return "(!isnan(" + fa + ") && !isnan(" + fb + "))";
            case 8: return "(isnan(" + fa + ") || isnan(" + fb + "))";
            case 9: return "(!(" + fa + " >= " + fb + "))"; case 10: return "(!(" + fa + " > " + fb + "))";
            case 11: return "(!(" + fa + " > " + fb + ") || isnan(" + fa + ") || isnan(" + fb + "))";
            case 12: return "(!(" + fa + " <= " + fb + "))"; case 13: return "(!(" + fa + " == " + fb + "))";
            case 14: return "(!(" + fa + " < " + fb + "))"; case 15: return "true";
            default: return "";
        }
    };
    auto icmp = [&](uint32_t c, bool is_signed) -> std::string {
        const std::string& x = is_signed ? ia : a;
        const std::string& y = is_signed ? ib : b;
        switch (c) {
            case 0: return "false"; case 1: return "(" + x + " < " + y + ")";
            case 2: return "(" + x + " == " + y + ")"; case 3: return "(" + x + " <= " + y + ")";
            case 4: return "(" + x + " > " + y + ")"; case 5: return "(" + x + " != " + y + ")";
            case 6: return "(" + x + " >= " + y + ")"; case 7: return "true";
            default: return "";
        }
    };
    if (op <= 0x1F) { is_x = op >= 0x10; return fcmp(op & 0xF); }
    if (op >= 0x40 && op <= 0x5F) { is_x = op >= 0x50; return fcmp(op & 0xF); }
    if (op >= 0x80 && op <= 0x87) return icmp(op & 0x7, true);
    if (op >= 0x90 && op <= 0x97) { is_x = true; return icmp(op & 0x7, true); }
    if (op >= 0xC0 && op <= 0xC7) return icmp(op & 0x7, false);
    if (op >= 0xD0 && op <= 0xD7) { is_x = true; return icmp(op & 0x7, false); }
    return "";
}

static std::string vop2_expr(uint32_t op, const std::string& a, const std::string& b, const std::string& dst,
                             const std::string& mask, const std::string& lit_k, std::string& out_vcc) {
    out_vcc.clear();
    const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")", fd = "asfloat(" + dst + ")";
    const std::string ia = "asint(" + a + ")",   ib = "asint(" + b + ")";
    auto U = [](const std::string& e) { return "asuint(" + e + ")"; };
    switch (op) {
        case 0x00: return "(" + mask + " ? " + b + " : " + a + ")";
        case 0x03: return U(fa + " + " + fb);
        case 0x04: return U(fa + " - " + fb);
        case 0x05: return U(fb + " - " + fa);
        case 0x06: return U("((" + fa + " == 0.0f || " + fb + " == 0.0f) ? " + fd + " : (" + fa + " * " + fb + " + " + fd + "))");
        case 0x07: return U("((" + fa + " == 0.0f || " + fb + " == 0.0f) ? 0.0f : (" + fa + " * " + fb + "))");
        case 0x08: return U("(" + fa + " * " + fb + ")");
        case 0x09: return "asuint(((asint(" + a + ") << 8) >> 8) * ((asint(" + b + ") << 8) >> 8))";
        case 0x0B: return "((" + a + " & 0xFFFFFFu) * (" + b + " & 0xFFFFFFu))";
        case 0x0D: case 0x0F: return U("min(" + fa + ", " + fb + ")");
        case 0x0E: case 0x10: return U("max(" + fa + ", " + fb + ")");
        case 0x11: return "asuint(min(" + ia + ", " + ib + "))";
        case 0x12: return "asuint(max(" + ia + ", " + ib + "))";
        case 0x13: return "min(" + a + ", " + b + ")";
        case 0x14: return "max(" + a + ", " + b + ")";
        case 0x15: return "(((" + b + ") & 31u) == 0u ? " + a + " : (" + a + " >> ((" + b + ") & 31u)))";
        case 0x16: return "(((" + a + ") & 31u) == 0u ? " + b + " : (" + b + " >> ((" + a + ") & 31u)))";
        case 0x17: return "asuint(" + ia + " >> ((" + b + ") & 31u))";
        case 0x18: return "(((" + a + ") & 31u) == 0u ? " + b + " : asuint(" + ib + " >> ((" + a + ") & 31u)))";
        case 0x19: return "((" + a + ") << ((" + b + ") & 31u))";
        case 0x1A: return "((" + b + ") << ((" + a + ") & 31u))";
        case 0x1B: return "(" + a + " & " + b + ")";
        case 0x1C: return "(" + a + " | " + b + ")";
        case 0x1D: return "(" + a + " ^ " + b + ")";
        case 0x1E: return "(((1u << (" + a + " & 31u)) - 1u) << (" + b + " & 31u))";
        case 0x1F: return U(fa + " * " + fb + " + " + fd);
        case 0x20: return U(fa + " * asfloat(" + lit_k + ") + " + fb);
        case 0x21: return U(fa + " * " + fb + " + asfloat(" + lit_k + ")");
        case 0x25: out_vcc = "((" + a + " + " + b + ") < " + a + ")"; return "(" + a + " + " + b + ")";
        case 0x26: out_vcc = "(" + a + " < " + b + ")"; return "(" + a + " - " + b + ")";
        case 0x27: out_vcc = "(" + b + " < " + a + ")"; return "(" + b + " - " + a + ")";
        case 0x28: {
            const std::string c = "(" + mask + " ? 1u : 0u)";
            out_vcc = "((" + a + " + " + b + " + " + c + ") < " + a + ")";
            return "(" + a + " + " + b + " + " + c + ")";
        }
        case 0x2B: return U("ldexp(" + fa + ", asint(" + b + "))");
        case 0x2F: return "(f32tof16(" + fa + ") | (f32tof16(" + fb + ") << 16))";
        default: return "";
    }
}

static std::string vop1_expr(uint32_t op, const std::string& a) {
    const std::string fa = "asfloat(" + a + ")";
    auto U = [](const std::string& e) { return "asuint(" + e + ")"; };
    switch (op) {
        case 0x00: return a;
        case 0x01: return a;
        case 0x05: return U("float(asint(" + a + "))");
        case 0x06: return U("float(" + a + ")");
        case 0x07: return "uint(clamp(int(" + fa + "), 0, 0x7FFFFFFF))";
        case 0x08: return "asuint(int(" + fa + "))";
        case 0x0A: return "f32tof16(" + fa + ")";
        case 0x0B: return U("f16tof32(" + a + ")");
        case 0x0C: return "asuint(int(round(" + fa + ")))";
        case 0x0D: return "asuint(int(floor(" + fa + ")))";
        case 0x0E: return U("float(asint(" + a + " << 28) >> 28) / 16.0f");
        case 0x11: return U("float(" + a + " & 0xFFu)");
        case 0x12: return U("float((" + a + " >> 8) & 0xFFu)");
        case 0x13: return U("float((" + a + " >> 16) & 0xFFu)");
        case 0x14: return U("float((" + a + " >> 24) & 0xFFu)");
        case 0x20: return U("frac(" + fa + ")");
        case 0x21: return U("trunc(" + fa + ")");
        case 0x22: return U("ceil(" + fa + ")");
        case 0x23: return U("round(" + fa + ")");
        case 0x24: return U("floor(" + fa + ")");
        case 0x25: return U("exp2(" + fa + ")");
        case 0x26: case 0x27: return U("log2(" + fa + ")");
        case 0x28: case 0x29: case 0x2A: case 0x2B: return U("((" + fa + " == 0.0f) ? 0.0f : (1.0f / " + fa + "))");
        case 0x2C: case 0x2D: case 0x2E: return U("((" + fa + " <= 0.0f) ? 0.0f : rsqrt(" + fa + "))");
        case 0x33: return U("((" + fa + " <= 0.0f) ? 0.0f : sqrt(" + fa + "))");
        case 0x35: return U("sin(" + fa + " * 6.2831853f)");
        case 0x36: return U("cos(" + fa + " * 6.2831853f)");
        case 0x37: return "(~" + a + ")";
        case 0x38: return "reversebits(" + a + ")";
        case 0x39: return "(" + a + " == 0u ? 0xFFFFFFFFu : (31u - firstbithigh(" + a + ")))";
        case 0x3A: return "firstbitlow(" + a + ")";
        default: return "";
    }
}

static uint32_t cs_inst_len(const uint32_t* p) {
    const uint32_t inst = p[0];
    if ((inst & 0x80000000U) == 0) {
        const uint32_t top7 = (inst >> 25) & 0x7FU;
        const uint32_t s0 = inst & 0x1FFU;
        if (top7 == 0x3FU || top7 == 0x3EU) return (s0 == 255) ? 2 : 1;
        const uint32_t op = (inst >> 25) & 0x3FU;
        return (s0 == 255 || op == 0x20 || op == 0x21) ? 2 : 1;
    }
    const uint32_t top9 = (inst >> 23) & 0x1FFU;
    if (top9 == 0x17FU) return 1;
    if (top9 == 0x17DU) return ((inst & 0xFFU) == 255) ? 2 : 1;
    if (top9 == 0x17EU) return ((inst & 0xFFU) == 255 || ((inst >> 8) & 0xFFU) == 255) ? 2 : 1;
    if (((inst >> 28) & 0xFU) == 0xBU) return 1;
    if (((inst >> 30) & 0x3U) == 2U) return ((inst & 0xFFU) == 255 || ((inst >> 8) & 0xFFU) == 255) ? 2 : 1;
    if (((inst >> 27) & 0x1FU) == 0x18U) return 1;
    return 2;
}

static bool cs_step(CsWalker& w, uint64_t& pc, bool& done) {
    done = false;
    uint32_t code[2]{};
    if (!read_u32(pc, code[0])) { w.fail = "fin inattendue CS"; return false; }
    const uint32_t inst = code[0];
    const uint32_t ilen = cs_inst_len(&inst);
    uint32_t lit = 0;
    if (ilen == 2) {
        if (!read_u32(pc + 4, lit)) { w.fail = "lit manquant CS"; return false; }
        code[1] = lit;
    }

    // --- Encodage 32-bit VOP1 / VOPC / VOP2 ---
    if ((inst & 0x80000000U) == 0) {
        const uint32_t top7 = (inst >> 25) & 0x7FU;
        if (top7 == 0x3FU) { // VOP1
            const uint32_t s0 = inst & 0x1FFU, op = (inst >> 9) & 0xFFU, vd = (inst >> 17) & 0xFFU;
            if (op == 0) { pc += ilen * 4ULL; return true; }
            const std::string expr = vop1_expr(op, w.vsrc(s0, lit));
            if (expr.empty()) { w.fail = "VOP1 op=" + std::to_string(op); return false; }
            w.assign_v(vd, expr);
            pc += ilen * 4ULL;
            return true;
        }
        if (top7 == 0x3EU) { // VOPC
            const uint32_t s0 = inst & 0x1FFU, v1 = (inst >> 9) & 0xFFU, op = (inst >> 17) & 0xFFU;
            bool is_x = false;
            const std::string ce = cmp_expr(op, w.vsrc(s0, lit), w.V(v1), is_x);
            if (ce.empty()) { w.fail = "VOPC op=" + std::to_string(op); return false; }
            if (is_x) {
                w.set_exec(w.ex_and(ce));
            } else {
                w.used_mask.insert(106); w.vector_mask_sgpr.insert(106); w.cur[106] = -1;
                w.line("m106 = " + w.ex_and(ce) + ";");
            }
            pc += ilen * 4ULL;
            return true;
        }
        // VOP2
        const uint32_t s0 = inst & 0x1FFU, v1 = (inst >> 9) & 0xFFU, vd = (inst >> 17) & 0xFFU;
        const uint32_t op = (inst >> 25) & 0x3FU;
        if (op == 0x01) { // V_READFIRSTLANE_B32
            const std::string vs = w.vsrc(s0, lit);
            if (vd < 104) {
                if (w.emit) w.line(w.SV(vd) + " = " + vs + ";");
                w.svec_sgpr.insert(vd); w.cur[vd] = -1;
            }
            pc += ilen * 4ULL;
            return true;
        }
        std::string vcc_expr;
        const std::string m106 = w.mexpr(106);
        const std::string expr = vop2_expr(op, w.vsrc(s0, lit), w.V(v1), w.V(vd),
                                           m106.empty() ? "false" : m106, std::to_string(lit) + "u", vcc_expr);
        if (expr.empty()) { w.fail = "VOP2 op=" + std::to_string(op); return false; }
        w.assign_v(vd, expr);
        if (!vcc_expr.empty()) {
            w.used_mask.insert(106); w.vector_mask_sgpr.insert(106); w.cur[106] = -1;
            w.line("m106 = " + w.ex_and(vcc_expr) + ";");
        }
        pc += ilen * 4ULL;
        return true;
    }

    const uint32_t top9 = (inst >> 23) & 0x1FFU;
    const uint32_t enc6 = (inst >> 26) & 0x3FU;

    // --- SOPP ---
    if (top9 == 0x17FU) {
        const uint32_t op = (inst >> 16) & 0x7FU;
        const int16_t simm = static_cast<int16_t>(inst & 0xFFFFU);
        if (op == 1) { // S_ENDPGM
            while (!w.vcc_ifs.empty()) { w.vcc_ifs.pop_back(); }
            done = true;
            return true;
        }
        if (op == 0 || op == 12 || op == 11) { pc += 4; return true; } // S_NOP / S_WAITCNT / S_SETHALT
        if (op == 10) { // S_BARRIER
            w.line("GroupMemoryBarrierWithGroupSync();");
            pc += 4;
            return true;
        }
        if (op == 2 || op == 4 || op == 5 || op == 6 || op == 7 || op == 8 || op == 9) {
            if (!w.vcc_ifs.empty() && pc == w.vcc_ifs.back().end_pc) {
                w.exec_expr = w.vcc_ifs.back().saved_exec;
                w.vcc_ifs.pop_back();
            }
            if (w.emit && !w.loops.empty() && w.loops.back().back == pc && (op == 2 || op == 9)) {
                const auto ctx = w.loops.back();
                w.line("if (!(" + (w.exec_expr.empty() ? std::string("true") : w.exec_expr) + ")) break;");
                w.body << "    }\n";
                w.exec_expr = ctx.var;
                w.loops.pop_back();
                pc = ctx.exit;
                return true;
            }
            if (w.emit && !w.loops.empty() && pc < w.loops.back().back && (op == 8 || op == 7 || op == 6 || op == 4 || op == 5)) {
                const auto& ctx = w.loops.back();
                const int64_t tgt = static_cast<int64_t>(pc) + 4 + static_cast<int64_t>(simm) * 4;
                if (tgt >= static_cast<int64_t>(ctx.exit)) {
                    if (op == 8) w.line("if (!(" + (w.exec_expr.empty() ? std::string("true") : w.exec_expr) + ")) break;");
                    else if (op == 7) w.line("if (!(m106)) break;");
                    else if (op == 6) w.line("if (m106) break;");
                    pc += 4;
                    return true;
                }
            }
            // Retour arriere : boucle vectorielle ou uniforme
            if (simm < 0 && w.emit) {
                auto it_l = w.loop_back.find(pc);
                if (it_l != w.loop_back.end()) {
                    // Fermee via loop_back
                } else if (w.loops.size() < 4 && (op == 4 || op == 5 || op == 6 || op == 7 || op == 8 || op == 9)) {
                    w.fail = "boucle arriere CS op=" + std::to_string(op);
                    return false;
                }
            }
            if (simm >= 0 && op == 9 && w.exec_expr.empty()) { pc += 4; return true; }
            if (simm >= 0 && (op == 6 || op == 7 || op == 8 || op == 9)) {
                const uint64_t target = pc + 4 + static_cast<int64_t>(simm) * 4;
                if (op == 8) { pc += 4; return true; } // S_CBRANCH_EXECZ en flux plat
                if (op == 9) {
                    if (w.emit && target > pc && target - pc <= 4096 && w.vcc_ifs.size() < 6) {
                        const std::string ce = w.exec_expr.empty() ? std::string("false") : ("!(" + w.exec_expr + ")");
                        w.vcc_ifs.push_back({target, w.exec_expr});
                        w.set_exec(w.exec_expr.empty() ? "false" : "(" + w.exec_expr + " && " + ce + ")");
                    }
                    pc += 4;
                    return true;
                }
                if (w.vector_mask_sgpr.count(106)) {
                    if (w.emit && target > pc && target - pc <= 4096 && w.vcc_ifs.size() < 6) {
                        const std::string cond = (op == 6) ? "m106" : "!m106";
                        w.used_mask.insert(106);
                        w.vcc_ifs.push_back({target, w.exec_expr});
                        w.set_exec(w.exec_expr.empty() ? cond : "(" + w.exec_expr + " && (" + cond + "))");
                    }
                    pc += 4;
                    return true;
                }
            }
            if (op == 2) { pc += 4 + static_cast<int64_t>(simm) * 4; return true; }
            uint32_t taken = 0;
            if (w.dec_in) {
                if (w.dec_pos >= w.dec_in->size()) { w.fail = "desync branche CS"; return false; }
                taken = (*w.dec_in)[w.dec_pos++];
            } else {
                taken = (op == 4) ? (w.scc == 0) : (op == 5) ? (w.scc != 0) :
                        (op == 6) ? ((w.eval_s(106, 0) | w.eval_s(107, 0)) == 0) :
                        (op == 7) ? ((w.eval_s(106, 0) | w.eval_s(107, 0)) != 0) : 0u;
                if (w.dec_out) w.dec_out->push_back(static_cast<uint8_t>(taken));
            }
            pc = taken ? (pc + 4 + static_cast<int64_t>(simm) * 4) : (pc + 4);
            return true;
        }
        w.fail = "SOPP CS op=" + std::to_string(op);
        return false;
    }

    // --- SOP1 ---
    if (top9 == 0x17DU) {
        const uint32_t s0 = inst & 0xFFU, op = (inst >> 8) & 0xFFU, sd = (inst >> 16) & 0x7FU;
        const uint64_t npc = pc + ilen * 4ULL;
        if (op == 36 || op == 37 || op == 38 || op == 39 || op == 40) {
            const std::string cur_ex = w.exec_expr;
            w.saved_exec[sd] = cur_ex;
            const std::string src_m = w.mask_src(s0, lit);
            std::string nex;
            if (op == 36) nex = cur_ex.empty() ? src_m : "(" + cur_ex + " && " + src_m + ")";
            else if (op == 37) nex = cur_ex.empty() ? src_m : "(" + cur_ex + " || " + src_m + ")";
            else if (op == 38) nex = cur_ex.empty() ? ("(" + src_m + " != true)") : "(" + cur_ex + " != " + src_m + ")";
            else nex = cur_ex.empty() ? ("(!" + src_m + ")") : "(" + cur_ex + " && !" + src_m + ")";
            w.set_exec(nex);
            pc = npc;
            return true;
        }
        if ((op == 3 || op == 4) && sd == 126) {
            w.set_exec(w.mask_src(s0, lit));
            pc = npc;
            return true;
        }
        if (w.has_svec(s0) && sd < 104 && op == 3) {
            if (w.emit) w.line(w.SV(sd) + " = " + w.SV(s0) + ";");
            w.svec_sgpr.insert(sd); w.cur[sd] = -1;
            pc = npc;
            return true;
        }
        if (op == 31) { if (!w.write_s64(sd, pc + 4)) return false; pc = npc; return true; } // S_GETPC_B64
        const uint32_t v = w.eval_s(s0, lit);
        uint32_t r = v;
        if (op == 3) { r = v; }
        else if (op == 4) {
            if (!w.write_s64(sd, static_cast<uint64_t>(v) | (static_cast<uint64_t>(w.eval_s(s0 + 1, 0)) << 32))) return false;
            pc = npc;
            return true;
        } else if (op == 5) { r = ~v; w.scc = (r != 0); }
        else if (op == 7) { r = ~v + 1u; w.scc = (r != 0); }
        else if (op == 9 || op == 10) {
            if (!w.write_s(sd, v)) return false;
            if (op == 10 && !w.write_s(sd + 1, s0 < 104 ? w.eval_s(s0 + 1, 0) : 0u)) return false;
            pc = npc;
            return true;
        } else { w.fail = "SOP1 CS op=" + std::to_string(op); return false; }
        if (!w.write_s(sd, r)) return false;
        pc = npc;
        return true;
    }

    // --- SOPC ---
    if (top9 == 0x17EU) {
        const uint32_t s0 = inst & 0xFFU, s1 = (inst >> 8) & 0xFFU, op = (inst >> 16) & 0x7FU;
        if (w.has_svec(s0) || w.has_svec(s1)) { w.fail = "SOPC sur gid vectoriel"; return false; }
        const uint32_t a = w.eval_s(s0, lit), b = w.eval_s(s1, lit);
        const int32_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
        switch (op) {
            case 0: w.scc = (sa == sb); break; case 1: w.scc = (sa != sb); break;
            case 2: w.scc = (sa > sb); break;  case 3: w.scc = (sa >= sb); break;
            case 4: w.scc = (sa < sb); break;  case 5: w.scc = (sa <= sb); break;
            case 6: w.scc = (a == b); break;   case 7: w.scc = (a != b); break;
            case 8: w.scc = (a > b); break;    case 9: w.scc = (a >= b); break;
            case 10: w.scc = (a < b); break;   case 11: w.scc = (a <= b); break;
            case 12: w.scc = ((a & (1u << (b & 31))) != 0); break;
            default: w.fail = "SOPC CS op=" + std::to_string(op); return false;
        }
        pc += ilen * 4ULL;
        return true;
    }

    // --- SOPK ---
    if (((inst >> 28) & 0xFU) == 0xBU) {
        const uint32_t op = (inst >> 23) & 0x1FU, sd = (inst >> 16) & 0x7FU;
        const int16_t simm = static_cast<int16_t>(inst & 0xFFFFU);
        const uint32_t uimm = inst & 0xFFFFU;
        if (op == 0 || op == 1) { if (!w.write_s(sd, static_cast<uint32_t>(static_cast<int32_t>(simm)))) return false; pc += 4; return true; }
        if (op == 16) {
            if (w.has_svec(sd)) {
                if (w.emit) w.line(w.SV(sd) + " = asuint(asint(" + w.SV(sd) + ") * " + std::to_string(static_cast<int>(simm)) + ");");
            } else {
                const uint32_t r = static_cast<uint32_t>(static_cast<int32_t>(w.eval_s(sd, 0)) * static_cast<int32_t>(simm));
                if (!w.write_s(sd, r)) return false;
            }
            pc += 4;
            return true;
        }
        if (op == 17) {
            if (w.has_svec(sd)) {
                if (w.emit) w.line(w.SV(sd) + " = asuint(asint(" + w.SV(sd) + ") + " + std::to_string(static_cast<int>(simm)) + ");");
            } else {
                const uint64_t r = static_cast<uint64_t>(w.eval_s(sd, 0)) + static_cast<uint32_t>(static_cast<int32_t>(simm));
                w.scc = (r >> 32) != 0;
                if (!w.write_s(sd, static_cast<uint32_t>(r))) return false;
            }
            pc += 4;
            return true;
        }
        if (op >= 2 && op <= 15) {
            if (w.has_svec(sd)) { w.fail = "SOPK cmp sur gid"; return false; }
            const int32_t sa = static_cast<int32_t>(w.eval_s(sd, 0));
            const uint32_t a = static_cast<uint32_t>(sa);
            switch (op) {
                case 2: w.scc = (sa == simm); break; case 3: w.scc = (sa != simm); break;
                case 4: w.scc = (sa > simm); break;  case 5: w.scc = (sa >= simm); break;
                case 6: w.scc = (sa < simm); break;  case 7: w.scc = (sa <= simm); break;
                case 8: w.scc = (a == uimm); break;  case 9: w.scc = (a != uimm); break;
                case 10: w.scc = (a > uimm); break;  case 11: w.scc = (a >= uimm); break;
                case 12: w.scc = (a < uimm); break;  case 13: w.scc = (a <= uimm); break;
                default: w.scc = 0; break;
            }
            pc += 4;
            return true;
        }
        w.fail = "SOPK CS op=" + std::to_string(op);
        return false;
    }

    // --- SOP2 ---
    if (((inst >> 30) & 0x3U) == 2U) {
        const uint32_t s0 = inst & 0xFFU, s1 = (inst >> 8) & 0xFFU, sd = (inst >> 16) & 0x7FU, op = (inst >> 23) & 0x7FU;
        // Operations logiques 64 bits sur des masques par thread (EXEC / VCC / sauvegardes) :
        // S_AND/OR/XOR/ANDN2/ORN2/NAND/NOR/XNOR_B64 (structures if/else, boucles)
        const bool logic64 = (op >= 15 && op <= 29 && (op & 1U));
        if (logic64 && (sd == 126 || sd == 127 || sd == 106 || sd < 104) &&
            (sd == 126 || w.is_mask(s0) || w.is_mask(s1))) {
            if (sd == 127) { pc += ilen * 4ULL; return true; }
            const std::string a = w.mask_src(s0, lit), b = w.mask_src(s1, lit);
            std::string r;
            switch (op) {
                case 15: r = "(" + a + " && " + b + ")"; break;
                case 17: r = "(" + a + " || " + b + ")"; break;
                case 19: r = "(" + a + " != " + b + ")"; break;
                case 21: r = "(" + a + " && !" + b + ")"; break;
                case 23: r = "(" + a + " || !" + b + ")"; break;
                case 25: r = "!(" + a + " && " + b + ")"; break;
                case 27: r = "!(" + a + " || " + b + ")"; break;
                default: r = "(" + a + " == " + b + ")"; break;
            }
            if (sd == 126) {
                w.set_exec(r);
            } else {
                w.saved_exec.erase(sd);
                w.svec_sgpr.erase(sd);
                if (sd < 104) { w.vector_mask_sgpr.insert(sd); w.vector_mask_sgpr.insert(sd + 1); w.cur[sd] = -1; }
                else w.vector_mask_sgpr.insert(sd);
                w.used_mask.insert(sd);
                w.line("m" + std::to_string(sd) + " = " + r + ";");
            }
            w.scc = 1;
            pc += ilen * 4ULL;
            return true;
        }
        if ((op == 11 || (op >= 15 && op <= 29 && (op & 1U)) || op == 31 || op == 33) &&
            !w.has_svec(s0) && !w.has_svec(s1) && sd < 104) {
            // Variante scalaire uniforme 64 bits
            const uint64_t a = (s0 < 104) ? w.eval_s64(s0) : static_cast<uint64_t>(w.eval_s(s0, lit));
            const uint64_t b = (s1 < 104) ? w.eval_s64(s1) : static_cast<uint64_t>(w.eval_s(s1, lit));
            uint64_t r = 0;
            switch (op) {
                case 11: r = w.scc ? a : b; break;
                case 15: r = a & b; w.scc = r != 0; break;
                case 17: r = a | b; w.scc = r != 0; break;
                case 19: r = a ^ b; w.scc = r != 0; break;
                case 21: r = a & ~b; w.scc = r != 0; break;
                case 23: r = a | ~b; w.scc = r != 0; break;
                case 25: r = ~(a & b); w.scc = r != 0; break;
                case 27: r = ~(a | b); w.scc = r != 0; break;
                case 29: r = ~(a ^ b); w.scc = r != 0; break;
                case 31: r = a << (b & 63U); w.scc = r != 0; break;
                case 33: r = a >> (b & 63U); w.scc = r != 0; break;
                default: break;
            }
            if (!w.write_s64(sd, r)) return false;
            pc += ilen * 4ULL;
            return true;
        }
        // Si au moins un operande vient de gid (svec), evaluer en HLSL dans sv<sd>
        if (w.has_svec(s0) || w.has_svec(s1)) {
            const std::string sa = w.ssrc(s0, lit), sb = w.ssrc(s1, lit);
            std::string e;
            switch (op) {
                case 0: case 2: e = "(" + sa + " + " + sb + ")"; break;
                case 1: case 3: e = "(" + sa + " - " + sb + ")"; break;
                case 6: e = "asuint(min(asint(" + sa + "), asint(" + sb + ")))"; break;
                case 7: e = "min(" + sa + ", " + sb + ")"; break;
                case 8: e = "asuint(max(asint(" + sa + "), asint(" + sb + ")))"; break;
                case 9: e = "max(" + sa + ", " + sb + ")"; break;
                case 14: e = "(" + sa + " & " + sb + ")"; break;
                case 16: e = "(" + sa + " | " + sb + ")"; break;
                case 18: e = "(" + sa + " ^ " + sb + ")"; break;
                case 20: e = "(" + sa + " & ~" + sb + ")"; break;
                case 22: e = "(" + sa + " | ~" + sb + ")"; break;
                case 24: e = "(~(" + sa + " & " + sb + "))"; break;
                case 26: e = "(~(" + sa + " | " + sb + "))"; break;
                case 28: e = "(~(" + sa + " ^ " + sb + "))"; break;
                case 30: e = "(" + sa + " << (" + sb + " & 31u))"; break;
                case 32: e = "(" + sa + " >> (" + sb + " & 31u))"; break;
                case 34: e = "asuint(asint(" + sa + ") >> (" + sb + " & 31u))"; break;
                case 38: e = "asuint(asint(" + sa + ") * asint(" + sb + "))"; break;
                default: w.fail = "SOP2 gid op=" + std::to_string(op); return false;
            }
            if (sd < 104) {
                if (w.emit) w.line(w.SV(sd) + " = " + e + ";");
                w.svec_sgpr.insert(sd); w.cur[sd] = -1;
            }
            pc += ilen * 4ULL;
            return true;
        }
        const uint32_t a = w.eval_s(s0, lit), b = w.eval_s(s1, lit);
        uint32_t r = 0;
        switch (op) {
            case 0: case 2: r = a + b; w.scc = (r < a); break;
            case 1: case 3: r = a - b; w.scc = (a < b); break;
            case 4: { uint64_t t = static_cast<uint64_t>(a) + b + w.scc; r = static_cast<uint32_t>(t); w.scc = (t >> 32) != 0; break; }
            case 5: { uint64_t t = static_cast<uint64_t>(b) + w.scc; r = a - static_cast<uint32_t>(t); w.scc = (static_cast<uint64_t>(a) < t); break; }
            case 6: { int32_t ia = static_cast<int32_t>(a), ib = static_cast<int32_t>(b); r = static_cast<uint32_t>(std::min(ia, ib)); w.scc = (ia < ib); break; }
            case 7: r = std::min(a, b); w.scc = (a < b); break;
            case 8: { int32_t ia = static_cast<int32_t>(a), ib = static_cast<int32_t>(b); r = static_cast<uint32_t>(std::max(ia, ib)); w.scc = (ia > ib); break; }
            case 9: r = std::max(a, b); w.scc = (a > b); break;
            case 10: r = w.scc ? a : b; break;
            case 14: r = a & b; w.scc = (r != 0); break;
            case 16: r = a | b; w.scc = (r != 0); break;
            case 18: r = a ^ b; w.scc = (r != 0); break;
            case 20: r = a & ~b; w.scc = (r != 0); break;
            case 22: r = a | ~b; w.scc = (r != 0); break;
            case 24: r = ~(a & b); w.scc = (r != 0); break;
            case 26: r = ~(a | b); w.scc = (r != 0); break;
            case 28: r = ~(a ^ b); w.scc = (r != 0); break;
            case 30: r = a << (b & 31u); w.scc = (r != 0); break;
            case 32: r = a >> (b & 31u); w.scc = (r != 0); break;
            case 34: r = static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31u)); w.scc = (r != 0); break;
            case 36: r = w.scc ? a : b; break;
            case 38: r = static_cast<uint32_t>(static_cast<int32_t>(a) * static_cast<int32_t>(b)); break;
            default: w.fail = "SOP2 CS op=" + std::to_string(op); return false;
        }
        if (!w.write_s(sd, r)) return false;
        pc += ilen * 4ULL;
        return true;
    }

    // --- SMRD ---
    if (((inst >> 27) & 0x1FU) == 0x18U) {
        const uint32_t off = inst & 0xFFU, imm = (inst >> 8) & 1U;
        const uint32_t sbase = ((inst >> 9) & 0x3FU) << 1;
        const uint32_t sd = (inst >> 15) & 0x7FU, op = (inst >> 22) & 0x1FU;
        uint32_t count = 0;
        if (op <= 4) count = 1u << op;
        else if (op >= 8 && op <= 12) count = 1u << (op - 8);
        else { w.fail = "SMRD CS op=" + std::to_string(op); return false; }

        if (w.has_svec(sbase) || w.has_svec(sbase + 1) || (!imm && w.has_svec(off))) {
            w.fail = "SMRD sur gid non uniforme";
            return false;
        }
        // S_BUFFER_LOAD (op >= 8) : sbase est un V#, adresse haute sur 12 bits (bits 16+ = stride...)
        // S_LOAD (op <= 4) : pointeur 64 bits (48 bits utiles)
        const uint32_t hi_mask = (op >= 8) ? 0xFFFU : 0xFFFFU;
        const uint64_t base = static_cast<uint64_t>(w.eval_s(sbase, 0)) |
                              (static_cast<uint64_t>(w.eval_s(sbase + 1, 0) & hi_mask) << 32);
        const uint64_t byte_off = imm ? (static_cast<uint64_t>(off) * 4ULL)
                                      : static_cast<uint64_t>(w.eval_s(off, 0));
        if (!gcn_is_valid_ptr(base + byte_off, count * 4ULL)) {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "SMRD CS pointeur invalide (pc+0x%llx s%u base=0x%llx off=0x%llx cur=%d)",
                          static_cast<unsigned long long>(pc - w.start_pc), sbase, static_cast<unsigned long long>(base),
                          static_cast<unsigned long long>(byte_off), w.cur[sbase]);
            w.fail = buf;
            return false;
        }
        for (uint32_t k = 0; k < count; ++k) {
            uint32_t v = 0;
            read_u32(base + byte_off + k * 4ULL, v);
            if (!w.write_s(sd + k, v)) return false;
        }
        pc += 4;
        return true;
    }

    // --- VOP3 ---
    if (enc6 == 0x34U) {
        const uint32_t op = (inst >> 17) & 0x1FFU, vd = inst & 0xFFU;
        const uint32_t abs_bits = (inst >> 8) & 0x7U, clamp = (inst >> 11) & 1U;
        const uint32_t src0 = lit & 0x1FFU, src1 = (lit >> 9) & 0x1FFU, src2 = (lit >> 18) & 0x1FFU;
        const uint32_t neg_bits = (lit >> 29) & 0x7U;

        auto v3s = [&](uint32_t s, int slot) -> std::string {
            std::string raw = w.vsrc(s, 0);
            bool ab = (abs_bits >> slot) & 1U;
            bool ng = (neg_bits >> slot) & 1U;
            if (!ab && !ng) return raw;
            std::string f = "asfloat(" + raw + ")";
            if (ab) f = "abs(" + f + ")";
            if (ng) f = "(-(" + f + "))";
            return "asuint(" + f + ")";
        };
        auto fin = [&](const std::string& r) -> std::string {
            return clamp ? ("asuint(saturate(asfloat(" + r + ")))") : r;
        };

        if (op < 256) {
            bool is_x = false;
            const std::string ce = cmp_expr(op, v3s(src0, 0), v3s(src1, 1), is_x);
            if (ce.empty()) { w.fail = "VOP3 cmp op=" + std::to_string(op); return false; }
            w.used_mask.insert(vd); w.vector_mask_sgpr.insert(vd); w.cur[vd] = -1;
            w.line("m" + std::to_string(vd) + " = " + w.ex_and(ce) + ";");
            if (is_x) w.set_exec(w.ex_and(ce));
            pc += 8;
            return true;
        }
        if (op >= 256 && op < 320) {
            const uint32_t v2 = op - 256;
            const std::string msrc = (v2 == 0 || (v2 >= 40 && v2 <= 42)) ? w.mexpr(src2) : "false";
            std::string dummy_vcc;
            const std::string e = vop2_expr(v2, v3s(src0, 0), v3s(src1, 1), w.V(vd),
                                            msrc.empty() ? "false" : msrc, "0u", dummy_vcc);
            if (e.empty()) { w.fail = "VOP3/2 op=" + std::to_string(v2); return false; }
            w.assign_v(vd, fin(e));
            pc += 8;
            return true;
        }
        if (op >= 384 && op < 448) {
            const std::string e = vop1_expr(op - 384, v3s(src0, 0));
            if (e.empty()) { w.fail = "VOP3/1 op=" + std::to_string(op - 384); return false; }
            w.assign_v(vd, fin(e));
            pc += 8;
            return true;
        }
        const std::string a = v3s(src0, 0), b = v3s(src1, 1), c = v3s(src2, 2);
        const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")", fc = "asfloat(" + c + ")";
        const std::string ia = "asint(" + a + ")";
        std::string e;
        switch (op) {
            case 0x140: case 0x141: case 0x160: e = "asuint(" + fa + " * " + fb + " + " + fc + ")"; break;
            case 0x142: e = "asuint(((asint(" + a + ") << 8) >> 8) * ((asint(" + b + ") << 8) >> 8) + asint(" + c + "))"; break;
            case 0x143: e = "((" + a + " & 0xFFFFFFu) * (" + b + " & 0xFFFFFFu) + " + c + ")"; break;
            case 0x144: case 0x148: e = "(((" + b + ") == 0u) ? 0u : ((" + a + " >> (" + b + " & 31u)) & ((1u << (" + c + " & 31u)) - 1u)))"; break;
            case 0x14A: e = "(((" + a + ") & (" + b + ")) | ((~" + a + ") & (" + c + ")))"; break;
            case 0x14C: e = "(" + v3s(src0, 0) + " ^ " + v3s(src1, 1) + " ^ " + v3s(src2, 2) + ")"; break;
            case 0x151: e = "((" + a + " & " + b + ") | (" + c + " & ~" + b + "))"; break;
            case 0x156: e = "asuint(" + fa + " * " + fb + " + " + fc + ")"; break;
            case 0x157: e = "asuint(max(min(" + fa + ", " + fb + "), min(max(" + fa + ", " + fb + "), " + fc + ")))"; break;
            case 0x159: e = "((" + a + ") + (" + b + ") + (" + c + "))"; break;
            case 0x168: e = "(((" + a + ") * (" + b + ")) + (" + c + "))"; break;
            case 0x169: e = "(uint(asint(" + a + ") * asint(" + b + ") + asint(" + c + ")))"; break;
            case 0x16B: e = "((" + b + " == 0u) ? " + a + " : (" + a + " << (" + b + " & 31u)))"; break;
            case 0x16C: e = "((" + b + " == 0u) ? " + a + " : (" + a + " >> (" + b + " & 31u)))"; break;
            case 0x16D: e = "((" + b + " == 0u) ? " + a + " : asuint(" + ia + " >> (" + b + " & 31u)))"; break;
            default: w.fail = "VOP3 CS op=" + std::to_string(op); return false;
        }
        w.assign_v(vd, fin(e));
        pc += 8;
        return true;
    }

    // --- MUBUF (0x38) / MTBUF (0x3A) ---
    if (enc6 == 0x38U || enc6 == 0x3AU) {
        const uint32_t offset = inst & 0xFFFU;
        const bool offen = (inst >> 12) & 1U;
        const bool idxen = (inst >> 13) & 1U;
        const uint32_t vaddr = lit & 0xFFU;
        const uint32_t vdata = (lit >> 8) & 0xFFU;
        const uint32_t srsrc = ((lit >> 16) & 0x1FU) << 2;
        const uint32_t soff  = (lit >> 24) & 0xFFU;

        const uint32_t op = (enc6 == 0x3AU) ? ((inst >> 16) & 0x7U) : ((inst >> 18) & 0x7FU);
        bool is_store = false;
        uint32_t count = 4;
        bool raw_dword = false;
        if (enc6 == 0x3AU) {
            if (op <= 3) count = op + 1;
            else if (op >= 4 && op <= 7) { count = op - 3; is_store = true; }
            else count = 4;
        } else {
            if (op <= 3) count = op + 1;
            else if (op >= 4 && op <= 7) { count = op - 3; is_store = true; }
            else if (op >= 12 && op <= 15) { count = op - 11; raw_dword = true; }
            else if (op >= 28 && op <= 31) { count = op - 27; is_store = true; raw_dword = true; }
            else { w.fail = "MUBUF CS op=" + std::to_string(op); return false; }
        }
        if (is_store) w.has_store = true;

        const int bidx = w.register_buf(srsrc, is_store);
        if (bidx < 0) return false;

        if (w.emit) {
            const std::string vindex = idxen ? w.V(vaddr) : "0u";
            const std::string voff   = offen ? w.V((vaddr + (idxen ? 1u : 0u)) & 0xFFU) : "0u";
            const std::string s_off  = w.ssrc(soff, 0);
            const std::string stride_e = "((" + w.ssrc(srsrc + 1, 0) + " >> 16) & 0x3FFFu)";
            const std::string addr_e = "(" + vindex + " * " + stride_e + " + " + std::to_string(offset) + "u + " + voff + " + " + s_off + ")";
            const std::string bname = "B" + std::to_string(bidx);

            if (is_store) {
                if (raw_dword || true) {
                    const std::string cond = w.exec_expr.empty() ? std::string() : ("if (" + w.exec_expr + ") ");
                    const std::string a = addr_e;
                    if (count == 1) w.line(cond + bname + ".Store(" + a + ", " + w.V(vdata) + ");");
                    else if (count == 2) w.line(cond + bname + ".Store2(" + a + ", uint2(" + w.V(vdata) + ", " + w.V((vdata + 1) & 0xFFU) + "));");
                    else if (count == 3) w.line(cond + bname + ".Store3(" + a + ", uint3(" + w.V(vdata) + ", " + w.V((vdata + 1) & 0xFFU) + ", " + w.V((vdata + 2) & 0xFFU) + "));");
                    else w.line(cond + bname + ".Store4(" + a + ", uint4(" + w.V(vdata) + ", " + w.V((vdata + 1) & 0xFFU) + ", " + w.V((vdata + 2) & 0xFFU) + ", " + w.V((vdata + 3) & 0xFFU) + "));");
                }
            } else {
                const std::string tmp = "cl" + std::to_string(pc & 0xFFFFFFULL) + "_" + std::to_string(w.evar++);
                if (count == 1) w.line("uint " + tmp + " = " + bname + ".Load(" + addr_e + ");");
                else if (count == 2) w.line("uint2 " + tmp + " = " + bname + ".Load2(" + addr_e + ");");
                else if (count == 3) w.line("uint3 " + tmp + " = " + bname + ".Load3(" + addr_e + ");");
                else w.line("uint4 " + tmp + " = " + bname + ".Load4(" + addr_e + ");");
                static const char* comps[4] = {".x", ".y", ".z", ".w"};
                for (uint32_t c = 0; c < count && c < 4; ++c) {
                    w.assign_v((vdata + c) & 0xFFU, (count == 1) ? tmp : (tmp + comps[c]));
                }
            }
        }
        pc += 8;
        return true;
    }

    // --- DS (Local Data Share / groupshared) ---
    if (enc6 == 0x36U) {
        w.uses_lds = true;
        const uint32_t off0 = inst & 0xFFU;
        const uint32_t off1 = (inst >> 8) & 0xFFU;
        const uint32_t op   = (inst >> 18) & 0xFFU;
        const uint32_t addr_v = lit & 0xFFU;
        const uint32_t data0  = (lit >> 8) & 0xFFU;
        const uint32_t data1  = (lit >> 16) & 0xFFU;
        const uint32_t vdst   = (lit >> 24) & 0xFFU;

        const std::string a0 = "((" + w.V(addr_v) + " + " + std::to_string(off0) + "u) >> 2)";
        const std::string a1 = "((" + w.V(addr_v) + " + " + std::to_string(off1 * 4u) + "u) >> 2)";
        const std::string cond = w.exec_expr.empty() ? std::string() : ("if (" + w.exec_expr + ") ");
        switch (op) {
            case 13: // DS_WRITE_B32
                w.line(cond + "LDS[(" + a0 + ") & 16383u] = " + w.V(data0) + ";");
                break;
            case 14: // DS_WRITE2_B32
                w.line(cond + "{ LDS[(" + a0 + ") & 16383u] = " + w.V(data0) + "; LDS[(" + a1 + ") & 16383u] = " + w.V(data1) + "; }");
                break;
            case 77: // DS_WRITE_B64
                w.line(cond + "{ uint __la = (" + a0 + ") & 16383u; LDS[__la] = " + w.V(data0) + "; LDS[(__la + 1u) & 16383u] = " + w.V((data0 + 1) & 0xFFU) + "; }");
                break;
            case 54: // DS_READ_B32
                w.assign_v(vdst, "LDS[(" + a0 + ") & 16383u]");
                break;
            case 55: // DS_READ2_B32
                w.assign_v(vdst, "LDS[(" + a0 + ") & 16383u]");
                w.assign_v((vdst + 1) & 0xFFU, "LDS[(" + a1 + ") & 16383u]");
                break;
            case 118: // DS_READ_B64
                w.assign_v(vdst, "LDS[(" + a0 + ") & 16383u]");
                w.assign_v((vdst + 1) & 0xFFU, "LDS[((" + a0 + ") + 1u) & 16383u]");
                break;
            default:
                w.fail = "DS CS op=" + std::to_string(op);
                return false;
        }
        pc += 8;
        return true;
    }

    w.fail = "encodage CS non gere 0x" + std::to_string(enc6);
    return false;
}

static bool cs_walk(CsWalker& w, uint64_t pc) {
    bool done = false;
    for (int steps = 0; steps < 4096 && !done; ++steps) {
        if (!cs_step(w, pc, done)) return false;
    }
    if (!done) { w.fail = "CS depasse 4096 pas"; return false; }
    return true;
}

static uint64_t hash_cs_key(uint64_t pc, const GcnCsConfig& cfg) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t x) { h ^= x; h *= 1099511628211ULL; };
    mix(pc); mix(cfg.ntx); mix(cfg.nty); mix(cfg.ntz); mix(cfg.user_sgpr); mix(cfg.rsrc2);
    return h;
}

static GcnCsProgram translate_cs(uint64_t pc, const GcnCsConfig& cfg, const uint32_t user_data[16]) {
    GcnCsProgram prog;
    prog.key = hash_cs_key(pc, cfg);
    prog.ntx = std::clamp(cfg.ntx, 1u, 1024u);
    prog.nty = std::clamp(cfg.nty, 1u, 1024u);
    prog.ntz = std::clamp(cfg.ntz, 1u, 1024u);
    if (!gcn_is_valid_ptr(pc, 8)) { prog.fail_reason = "pc CS invalide"; return prog; }

    std::vector<uint32_t> eval_vals(GCN_CS_MAX_SLOTS, 0);
    for (int i = 0; i < 16; ++i) eval_vals[i] = user_data[i];

    CsWalker w_eval(cfg);
    w_eval.vals = &eval_vals;
    w_eval.dec_out = &prog.branch_dec;
    if (!cs_walk(w_eval, pc)) { prog.fail_reason = w_eval.fail; return prog; }

    CsWalker w(cfg);
    w.emit = true;
    w.vals = &eval_vals;
    w.dec_in = &prog.branch_dec;
    w.start_pc = pc;
    if (!cs_walk(w, pc)) { prog.fail_reason = w.fail; return prog; }
    if (!w.has_store || w.bufs.empty()) { prog.fail_reason = "aucune ecriture buffer CS"; return prog; }

    std::ostringstream out;
    out << "cbuffer GcnCsCB : register(b0) { uint4 S[" << (GCN_CS_MAX_SLOTS / 4) << "]; };\n";
    for (size_t i = 0; i < w.bufs.size(); ++i) {
        out << "RWByteAddressBuffer B" << i << " : register(u" << i << ");\n";
    }
    if (w.uses_lds) out << "groupshared uint LDS[16384];\n";
    out << "[numthreads(" << prog.ntx << ", " << prog.nty << ", " << prog.ntz << ")]\n"
        << "void CSMain(uint3 gid : SV_GroupID, uint3 gtid : SV_GroupThreadID) {\n";

    w.used_vgpr.insert(0); w.used_vgpr.insert(1); w.used_vgpr.insert(2);
    for (uint32_t v : w.used_vgpr) {
        if (v == 0) out << "    uint v0 = gtid.x;\n";
        else if (v == 1) out << "    uint v1 = gtid.y;\n";
        else if (v == 2) out << "    uint v2 = gtid.z;\n";
        else out << "    uint v" << v << " = 0u;\n";
    }
    for (uint32_t m : w.used_mask) out << "    bool m" << m << " = false;\n";
    for (uint32_t sv : w.used_svec) out << "    uint sv" << sv << " = 0u;\n";
    for (int e = 0; e < w.evar; ++e) out << "    bool e" << e << " = true;\n";

    // Initialiser TGID (SV_GroupID) dans user_sgpr+0..2 selon rsrc2
    const bool tgid_bits_any = ((cfg.rsrc2 >> 7) & 0x7U) != 0;
    const bool ex = !tgid_bits_any || ((cfg.rsrc2 >> 7) & 1U) != 0;
    const bool ey = !tgid_bits_any || ((cfg.rsrc2 >> 8) & 1U) != 0;
    const bool ez = !tgid_bits_any || ((cfg.rsrc2 >> 9) & 1U) != 0;
    uint32_t sg = cfg.user_sgpr;
    if (ex && sg < 104) { if (w.used_svec.count(sg)) out << "    sv" << sg << " = gid.x;\n"; ++sg; }
    if (ey && sg < 104) { if (w.used_svec.count(sg)) out << "    sv" << sg << " = gid.y;\n"; ++sg; }
    if (ez && sg < 104) { if (w.used_svec.count(sg)) out << "    sv" << sg << " = gid.z;\n"; ++sg; }

    out << w.body.str();
    out << "}\n";

    prog.ok = true;
    prog.hlsl = out.str();
    prog.num_slots = w.nslots;
    prog.bufs = std::move(w.bufs);
    return prog;
}

static std::mutex s_cs_cache_mtx;
static std::unordered_map<uint64_t, GcnCsProgram> s_cs_cache;

} // namespace

const GcnCsProgram* gcn_get_cs_program(uint64_t pc, const GcnCsConfig& cfg, const uint32_t user_data[16]) {
    if (pc == 0) return nullptr;
    const uint64_t key = hash_cs_key(pc, cfg);
    {
        std::lock_guard<std::mutex> lk(s_cs_cache_mtx);
        auto it = s_cs_cache.find(key);
        if (it != s_cs_cache.end()) return &it->second;
    }
    GcnCsProgram p = translate_cs(pc, cfg, user_data);
    LOG_INFO(SHADERS, "[SHADER_COMPILER] CS @0x%llX key=0x%llX ok=%s %s",
             static_cast<unsigned long long>(pc),
             static_cast<unsigned long long>(key),
             p.ok ? "oui" : "non",
             p.ok ? "" : p.fail_reason.c_str());
    std::lock_guard<std::mutex> lk(s_cs_cache_mtx);
    auto res = s_cs_cache.emplace(key, std::move(p));
    return &res.first->second;
}

bool gcn_cs_eval_scalars(const GcnCsProgram& prog, uint64_t pc, const GcnCsConfig& cfg,
                         const uint32_t user_data[16], std::vector<uint32_t>& slots) {
    if (!prog.ok) return false;
    slots.assign(GCN_CS_MAX_SLOTS, 0);
    for (int i = 0; i < 16; ++i) slots[i] = user_data[i];
    CsWalker w(cfg);
    w.vals = &slots;
    w.dec_in = &prog.branch_dec;
    if (!cs_walk(w, pc)) return false;
    slots.resize(prog.num_slots);
    return true;
}

} // namespace Kernel
