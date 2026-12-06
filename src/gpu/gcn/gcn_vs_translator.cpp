#include "gpu/gcn/gcn_vs_translator.h"
#include "gpu/gcn/gcn_isa_hlsl.h"
#include "gpu/gcn/gcn_vm.h"
#include "common/log.h"

#include <cstring>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

namespace Kernel {

namespace {

// -------------------------------------------------------------------------
// Etat partage traduction / evaluation (miroir de gcn_ps_translator)
// -------------------------------------------------------------------------
struct VsWalker {
    bool emit = false;
    std::vector<uint32_t>* vals = nullptr;

    int cur[128];
    uint32_t nslots = 0;
    uint32_t scc = 0;

    std::ostringstream body;
    std::set<uint32_t> used_vgpr;
    std::set<uint32_t> used_mask;
    std::set<uint32_t> vector_mask_sgpr;
    std::set<uint32_t> svec_sgpr;
    std::set<uint32_t> used_svec;
    std::map<uint32_t, std::map<uint32_t, int>> wl_slot;
    std::set<uint32_t> used_params;
    std::vector<GcnVsBufBinding> bufs;
    std::vector<GcnVsTexBinding> tex;
    bool has_pos0 = false;
    std::string fail;
    GcnVsConfig cfg;

    std::string exec_expr;
    std::map<uint32_t, std::string> saved_exec;
    int evar = 0;
    std::vector<uint8_t>* dec_out = nullptr;
    const std::vector<uint8_t>* dec_in = nullptr;
    size_t dec_pos = 0;

    // Pile de retour pour S_SWAPPC_B64 / S_SETPC_B64 (Fetch Shader)
    struct CallFrame { uint64_t ret_pc; };
    std::vector<CallFrame> call_stack;
    // Valeurs 64-bit connues pour les paires SGPR (pour resoudre S_SWAPPC_B64 / S_SETPC_B64 en mode emit)
    std::map<uint32_t, uint64_t> sgpr64_addr;

    struct LoopCtx { uint64_t header, back, exit; std::string var; int id; };
    std::vector<LoopCtx> loops;
    struct VccIfCtx { uint64_t end_pc; std::string saved_exec; };
    std::vector<VccIfCtx> vcc_ifs;
    std::map<uint64_t, uint64_t> loop_back;
    int loop_count = 0;

    VsWalker() {
        for (int i = 0; i < 128; ++i) cur[i] = -1;
        for (int i = 0; i < 16; ++i) cur[i] = i;
        nslots = 16;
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
        if (nslots >= GCN_VS_MAX_SLOTS) { fail = "trop de slots scalaires (> 4096)"; return -1; }
        const int idx = static_cast<int>(nslots++);
        if (vals) (*vals)[idx] = v;
        return idx;
    }
    uint32_t eval_s(uint32_t s, uint32_t lit) const {
        if (s < 104) return (cur[s] >= 0 && vals) ? (*vals)[cur[s]] : 0u;
        if (s == 124) return 0u;
        if (s == 125) return 0u;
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
        if (d < 104) sgpr64_addr[d] = v;
        return write_s(d, static_cast<uint32_t>(v)) && write_s(d + 1, static_cast<uint32_t>(v >> 32));
    }

    std::string V(uint32_t idx) { used_vgpr.insert(idx); return "v" + std::to_string(idx); }
    std::string SV(uint32_t idx) { used_svec.insert(idx); return "sv" + std::to_string(idx); }
    std::string ssrc(uint32_t s, uint32_t lit) {
        if (s < 104) {
            if (svec_sgpr.count(s)) return SV(s);
            return (cur[s] >= 0) ? slot_expr(cur[s]) : std::string("0u");
        }
        if ((s == 106 || s == 107) && !vector_mask_sgpr.count(s) && cur[s] >= 0) return slot_expr(cur[s]);
        if (s == 106) return "0u";
        if (s == 124) return "0u";
        if (s == 125) return "0u";
        if (s == 126) return exec_expr.empty() ? "1u" : "(" + exec_expr + " ? 1u : 0u)";
        if (s == 128) return "0u";
        if (s >= 129 && s <= 192) return std::to_string(s - 128u) + "u";
        if (s >= 193 && s <= 208) return std::to_string(static_cast<uint32_t>(-(static_cast<int>(s) - 192))) + "u";
        if (s == 240) return "0x3F000000u";
        if (s == 241) return "0xBF000000u";
        if (s == 242) return "0x3F800000u";
        if (s == 243) return "0xBF800000u";
        if (s == 244) return "0x40000000u";
        if (s == 245) return "0xC0000000u";
        if (s == 246) return "0x40800000u";
        if (s == 247) return "0xC0800000u";
        if (s == 248) return "0x3E22F983u";
        if (s == 255) return std::to_string(lit) + "u";
        if (s >= 256 && s < 512) return V(s - 256u);
        fail = "src=" + std::to_string(s);
        return "0u";
    }
    std::string mask_src(uint32_t s, uint32_t lit) {
        const std::string m = mexpr(s);
        if (!m.empty()) return m;
        return "(" + ssrc(s, lit) + " != 0u)";
    }

    int register_buf(uint32_t srsrc) {
        int slots[4] = {
            (srsrc < 104) ? cur[srsrc] : -1,
            (srsrc + 1 < 104) ? cur[srsrc + 1] : -1,
            (srsrc + 2 < 104) ? cur[srsrc + 2] : -1,
            (srsrc + 3 < 104) ? cur[srsrc + 3] : -1
        };
        for (size_t i = 0; i < bufs.size(); ++i) {
            if (std::memcmp(bufs[i].vs_slot, slots, sizeof(slots)) == 0) return static_cast<int>(i);
        }
        if (bufs.size() >= GCN_VS_MAX_BUFS) { fail = "trop de buffers V# (> 8)"; return -1; }
        GcnVsBufBinding b{};
        std::memcpy(b.vs_slot, slots, sizeof(slots));
        bufs.push_back(b);
        return static_cast<int>(bufs.size() - 1);
    }

    int register_tex(uint32_t srsrc, uint32_t ssamp, bool no_sampler, uint8_t dim) {
        if (srsrc + 8 > 104) { fail = "T# VS hors limites"; return -1; }
        GcnVsTexBinding b{};
        for (int d = 0; d < 8; ++d) b.ts_slot[d] = cur[srsrc + d];
        for (int d = 0; d < 4; ++d) b.ss_slot[d] = no_sampler ? -1 : ((ssamp + d < 104) ? cur[ssamp + d] : -1);
        b.is_load = no_sampler;
        b.dim = dim;
        for (size_t i = 0; i < tex.size(); ++i) {
            if (std::memcmp(tex[i].ts_slot, b.ts_slot, sizeof(b.ts_slot)) == 0 &&
                std::memcmp(tex[i].ss_slot, b.ss_slot, sizeof(b.ss_slot)) == 0 &&
                tex[i].is_load == no_sampler && tex[i].dim == dim) {
                return static_cast<int>(i);
            }
        }
        if (tex.size() >= GCN_VS_MAX_TEX) { fail = "trop de textures T# VS (> 8)"; return -1; }
        tex.push_back(b);
        return static_cast<int>(tex.size() - 1);
    }
};

static bool host_read32(uint64_t addr, uint32_t& out) {
    if (!gcn_is_valid_ptr(addr, 4)) return false;
    std::memcpy(&out, reinterpret_cast<const void*>(addr), 4);
    return true;
}

static std::string cmp_expr(uint32_t op, const std::string& a, const std::string& b, bool& is_x) {
    is_x = false;
    const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")";
    const std::string ia = "asint(" + a + ")",   ib = "asint(" + b + ")";
    auto fcmp = [&](uint32_t c) -> std::string {
        switch (c) {
            case 0: return "false";
            case 1: return "(" + fa + " < " + fb + ")";
            case 2: return "(" + fa + " == " + fb + ")";
            case 3: return "(" + fa + " <= " + fb + ")";
            case 4: return "(" + fa + " > " + fb + ")";
            case 5: return "(" + fa + " != " + fb + ")";
            case 6: return "(" + fa + " >= " + fb + ")";
            case 7: return "(!isnan(" + fa + ") && !isnan(" + fb + "))";
            case 8: return "(isnan(" + fa + ") || isnan(" + fb + "))";
            case 9: return "(!(" + fa + " >= " + fb + "))";
            case 10: return "(!(" + fa + " != " + fb + "))";
            case 11: return "(!(" + fa + " > " + fb + "))";
            case 12: return "(!(" + fa + " <= " + fb + "))";
            case 13: return "(!(" + fa + " == " + fb + "))";
            case 14: return "(!(" + fa + " < " + fb + "))";
            case 15: return "true";
            default: return "";
        }
    };
    auto icmp = [&](uint32_t c, bool sig) -> std::string {
        const std::string& x = sig ? ia : a;
        const std::string& y = sig ? ib : b;
        switch (c) {
            case 0: return "false";
            case 1: return "(" + x + " < " + y + ")";
            case 2: return "(" + x + " == " + y + ")";
            case 3: return "(" + x + " <= " + y + ")";
            case 4: return "(" + x + " > " + y + ")";
            case 5: return "(" + x + " != " + y + ")";
            case 6: return "(" + x + " >= " + y + ")";
            case 7: return "true";
            default: return "";
        }
    };
    if (op < 16u) return fcmp(op);
    if (op >= 16u && op < 32u) { is_x = true; return fcmp(op - 16u); }
    if (op >= 128u && op < 136u) return icmp(op - 128u, true);
    if (op >= 144u && op < 152u) { is_x = true; return icmp(op - 144u, true); }
    if (op >= 192u && op < 200u) return icmp(op - 192u, false);
    if (op >= 208u && op < 216u) { is_x = true; return icmp(op - 208u, false); }
    return "";
}

static std::string vop2_expr(uint32_t op, const std::string& a, const std::string& b, const std::string& dst,
                             const std::string& mask, const std::string& lit_k, std::string& out_vcc) {
    out_vcc.clear();
    const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")", fd = "asfloat(" + dst + ")";
    const std::string ia = "asint(" + a + ")",   ib = "asint(" + b + ")";
    auto U = [](const std::string& x) { return "asuint(" + x + ")"; };
    switch (op) {
        case 0x00: return mask.empty() ? b : "(" + mask + " ? " + b + " : " + a + ")";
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
            const std::string c = mask.empty() ? "0u" : "(" + mask + " ? 1u : 0u)";
            return "(" + a + " + " + b + " + " + c + ")";
        }
        case 0x2B: return U("ldexp(" + fa + ", asint(" + b + "))");
        case 0x2F: return "(f32tof16(" + fa + ") | (f32tof16(" + fb + ") << 16))";
        default: return "";
    }
}

static std::string vop1_expr(uint32_t op, const std::string& a) {
    const std::string fa = "asfloat(" + a + ")";
    auto U = [](const std::string& x) { return "asuint(" + x + ")"; };
    switch (op) {
        case 0x01: return a;
        case 0x05: return U("float(asint(" + a + "))");
        case 0x06: return U("float(" + a + ")");
        case 0x07: return "uint(max(" + fa + ", 0.0f))";
        case 0x08: return "asuint(int(" + fa + "))";
        case 0x0A: return "f32tof16(" + fa + ")";
        case 0x0B: return U("f16tof32(" + a + " & 0xFFFFu)");
        case 0x0C: return "(f32tof16(" + fa + ") & 0xFFFFu)";
        case 0x0D: return "asuint(int(floor(" + fa + ")))";
        case 0x0E: return U("float(asint(" + a + " << 28) >> 28) / 16.0f");
        case 0x11: return U("float(" + a + " & 0xFFu)");
        case 0x12: return U("float((" + a + " >> 8) & 0xFFu)");
        case 0x13: return U("float((" + a + " >> 16) & 0xFFu)");
        case 0x14: return U("float(" + a + " >> 24)");
        case 0x20: return U("frac(" + fa + ")");
        case 0x21: return U("trunc(" + fa + ")");
        case 0x22: return U("ceil(" + fa + ")");
        case 0x23: return U("round(" + fa + ")");
        case 0x24: return U("floor(" + fa + ")");
        case 0x25: return U("exp2(" + fa + ")");
        case 0x26: case 0x27: return U("log2(" + fa + ")");
        case 0x28: case 0x29: case 0x2A: case 0x2B: return U("(" + fa + " != 0.0f ? 1.0f / " + fa + " : 3.4e38f)");
        case 0x2C: case 0x2D: case 0x2E: return U("rsqrt(" + fa + ")");
        case 0x33: return U("sqrt(" + fa + ")");
        case 0x35: return U("sin(" + fa + " * 6.2831853f)");
        case 0x36: return U("cos(" + fa + " * 6.2831853f)");
        case 0x37: return "(~" + a + ")";
        case 0x38: return "reversebits(" + a + ")";
        case 0x39: return "(" + a + " == 0u ? 0xFFFFFFFFu : 31u - firstbithigh(" + a + "))";
        case 0x3A: return "firstbitlow(" + a + ")";
        default: return "";
    }
}

static uint32_t vs_inst_len(uint64_t pc) {
    if (!gcn_is_valid_ptr(pc, 4)) return 1;
    const uint32_t inst = *reinterpret_cast<const uint32_t*>(pc);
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

static bool vs_step(VsWalker& w, uint64_t& pc) {
    if (!gcn_is_valid_ptr(pc, 8)) { w.fail = "pc invalide"; return false; }
    const uint32_t* code = reinterpret_cast<const uint32_t*>(pc);
    const uint32_t inst = code[0], lit = code[1];

    // --- VOP2 / VOP1 / VOPC ---
    if ((inst & 0x80000000U) == 0) {
        const uint32_t top7 = (inst >> 25) & 0x7FU;
        if (top7 == 0x3FU) {
            const uint32_t s0 = inst & 0x1FFU, op = (inst >> 9) & 0xFFU, vd = (inst >> 17) & 0xFFU;
            if (op == 0x02 || op == 0x37) { // V_READFIRSTLANE_B32 (0x02) / V_MOV_FED / scalar dst
                if (w.emit && vd < 104) {
                    w.line(w.SV(vd) + " = " + w.ssrc(s0, lit) + ";");
                }
                if (vd < 104) { w.svec_sgpr.insert(vd); w.vector_mask_sgpr.erase(vd); w.cur[vd] = -1; }
                pc += (s0 == 255) ? 8 : 4;
                return true;
            }
            const std::string expr = vop1_expr(op, w.ssrc(s0, lit));
            if (expr.empty()) { w.fail = "VOP1 op=" + std::to_string(op); return false; }
            w.assign_v(vd, expr);
            pc += (s0 == 255) ? 8 : 4;
            return true;
        }
        if (top7 == 0x3EU) {
            const uint32_t s0 = inst & 0x1FFU, vs1 = (inst >> 9) & 0xFFU, op = (inst >> 17) & 0xFFU;
            bool is_x = false;
            const std::string ce = cmp_expr(op, w.ssrc(s0, lit), w.V(vs1), is_x);
            if (ce.empty()) { w.fail = "VOPC op=" + std::to_string(op); return false; }
            w.used_mask.insert(106); w.vector_mask_sgpr.insert(106); w.cur[106] = -1;
            w.line("m106 = " + w.ex_and(ce) + ";");
            if (is_x) w.set_exec("m106");
            pc += (s0 == 255) ? 8 : 4;
            return true;
        }
        const uint32_t s0 = inst & 0x1FFU, vs1 = (inst >> 9) & 0xFFU, vd = (inst >> 17) & 0xFFU;
        const uint32_t op = (inst >> 25) & 0x3FU;
        if (op == 0x02) { // V_WRITELANE_B32
            if (vs1 >= 128 && vs1 <= 192 && s0 < 104 && w.cur[s0] >= 0) {
                w.wl_slot[vd][vs1 - 128] = w.cur[s0];
            } else if (w.emit) {
                w.assign_v(vd, w.ssrc(s0, lit));
            }
            pc += (s0 == 255) ? 8 : 4;
            return true;
        }
        if (op == 0x01) { // V_READLANE_B32
            const uint32_t vi = (s0 >= 256 && s0 < 512) ? (s0 - 256) : 0xFFFFFFFFu;
            if (vd < 104 && vi != 0xFFFFFFFFu && vs1 >= 128 && vs1 <= 192 &&
                w.wl_slot.count(vi) && w.wl_slot[vi].count(vs1 - 128)) {
                w.cur[vd] = w.wl_slot[vi][vs1 - 128];
                w.svec_sgpr.erase(vd); w.vector_mask_sgpr.erase(vd); w.saved_exec.erase(vd);
            } else if (vd < 104) {
                if (w.emit) w.line(w.SV(vd) + " = " + w.ssrc(s0, lit) + ";");
                w.svec_sgpr.insert(vd); w.vector_mask_sgpr.erase(vd); w.cur[vd] = -1;
            }
            pc += (s0 == 255) ? 8 : 4;
            return true;
        }
        std::string vcc;
        const std::string mask = (op == 0x00 || op == 0x28) ? w.mask_src(106, lit) : "";
        const std::string expr = vop2_expr(op, w.ssrc(s0, lit), w.V(vs1), w.V(vd), mask, std::to_string(lit) + "u", vcc);
        if (expr.empty()) { w.fail = "VOP2 op=" + std::to_string(op); return false; }
        w.assign_v(vd, expr);
        if (!vcc.empty()) {
            w.used_mask.insert(106); w.vector_mask_sgpr.insert(106); w.cur[106] = -1;
            w.line("m106 = " + vcc + ";");
        }
        pc += (s0 == 255 || op == 0x20 || op == 0x21) ? 8 : 4;
        return true;
    }

    // --- SOPP ---
    const uint32_t top9 = (inst >> 23) & 0x1FFU;
    if (top9 == 0x17FU) {
        const uint32_t op = (inst >> 16) & 0x7FU;
        const int16_t simm = static_cast<int16_t>(inst & 0xFFFFU);
        if (op == 1) {
            while (!w.vcc_ifs.empty()) {
                w.line("}");
                w.exec_expr = w.vcc_ifs.back().saved_exec;
                w.vcc_ifs.pop_back();
            }
            pc = 0; return true;
        }
        if (op == 0 || op == 12 || op == 14 || op == 15) { pc += 4; return true; }
        if (op == 2 || op == 4 || op == 5 || op == 6 || op == 7 || op == 8 || op == 9) {
            const uint64_t target = pc + 4 + static_cast<int64_t>(simm) * 4;
            if (!w.loops.empty() && target == w.loops.back().header && pc == w.loops.back().back && (op == 2 || op == 9)) {
                const auto L = w.loops.back();
                const std::string cur = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                if (cur != L.var) w.line(L.var + " = " + cur + ";");
                w.line("if (!" + L.var + ") break;");
                w.line("}");
                w.exec_expr = L.var;
                w.loops.pop_back();
                pc = L.exit;
                return true;
            }
            if (op == 8 && !w.loops.empty() && target >= w.loops.back().exit) {
                const auto& L = w.loops.back();
                const std::string cur = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                if (cur != L.var) w.line(L.var + " = " + cur + ";");
                w.line("if (!" + L.var + ") break;");
                w.exec_expr = L.var;
                pc += 4;
                return true;
            }
            if (op == 2) {
                if (!w.vcc_ifs.empty() && pc + 4 == w.vcc_ifs.back().end_pc && target > pc + 4 &&
                    (w.loops.empty() || target <= w.loops.back().exit)) {
                    w.line("} else {");
                    w.vcc_ifs.back().end_pc = target;
                    w.exec_expr = w.vcc_ifs.back().saved_exec;
                    pc += 4;
                    return true;
                }
                if (target <= pc) { w.fail = "boucle VS non reconnue"; return false; }
                pc = target; return true;
            }
            if (simm >= 0 && op == 9 && w.exec_expr.empty()) {
                if (w.emit) w.line("if (false) {}");
                pc += 4;
                return true;
            }
            if ((op == 6 || op == 7) && (w.vector_mask_sgpr.count(106) || w.saved_exec.count(106))) {
                if (!w.loops.empty() && target >= w.loops.back().exit) {
                    w.used_mask.insert(106);
                    w.line(std::string("if (") + (op == 6 ? "!" : "") + "m106) break;");
                    pc += 4; return true;
                }
                if (target > pc && w.vcc_ifs.size() < 4 && (w.loops.empty() || target <= w.loops.back().exit)) {
                    w.used_mask.insert(106);
                    w.line(std::string("if (") + (op == 6 ? "" : "!") + "m106) {");
                    w.vcc_ifs.push_back({target, w.exec_expr});
                    pc += 4; return true;
                }
            }
            if (simm >= 0 && op == 8) {
                pc += 4;
                return true;
            }
            uint32_t taken = 0;
            if (w.dec_in) {
                if (w.dec_pos >= w.dec_in->size()) { w.fail = "desync branche"; return false; }
                taken = (*w.dec_in)[w.dec_pos++];
            } else {
                if (op == 4) taken = (w.scc == 0) ? 1u : 0u;
                else if (op == 5) taken = (w.scc != 0) ? 1u : 0u;
                else if (op == 6) taken = ((w.eval_s(106, 0) | w.eval_s(107, 0)) == 0) ? 1u : 0u;
                else if (op == 7) taken = ((w.eval_s(106, 0) | w.eval_s(107, 0)) != 0) ? 1u : 0u;
                if (w.dec_out) w.dec_out->push_back(static_cast<uint8_t>(taken));
            }
            pc = taken ? target : (pc + 4);
            return true;
        }
        w.fail = "SOPP op=" + std::to_string(op);
        return false;
    }

    // --- SOP1 ---
    if (top9 == 0x17DU) {
        const uint32_t s0 = inst & 0xFFU, op = (inst >> 8) & 0xFFU, sd = (inst >> 16) & 0x7FU;
        const bool ul = (s0 == 255);
        const uint64_t npc = pc + (ul ? 8 : 4);
        if (op == 33) { // S_SWAPPC_B64 -> appel Fetch Shader
            const uint64_t target = w.eval_s64(s0);
            if (!gcn_is_valid_ptr(target, 4)) { w.fail = "S_SWAPPC_B64 cible invalide"; return false; }
            w.call_stack.push_back({npc});
            if (!w.write_s64(sd, npc)) return false;
            pc = target;
            return true;
        }
        if (op == 32) { // S_SETPC_B64 -> retour Fetch Shader
            if (!w.call_stack.empty()) {
                const uint64_t ret = w.call_stack.back().ret_pc;
                w.call_stack.pop_back();
                pc = ret;
                return true;
            }
            const uint64_t target = w.eval_s64(s0);
            if (!gcn_is_valid_ptr(target, 4)) { w.fail = "S_SETPC_B64 cible invalide"; return false; }
            pc = target;
            return true;
        }
        if (op == 31) { // S_GETPC_B64
            if (!w.write_s64(sd, npc)) return false;
            pc = npc;
            return true;
        }
        if (op >= 36 && op <= 43) { // S_*_SAVEEXEC_B64
            const std::string cur_ex = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
            w.saved_exec[sd] = w.exec_expr;
            const std::string src_m = w.mask_src(s0, lit);
            std::string nex;
            switch (op) {
                case 36: nex = "(" + src_m + " && " + cur_ex + ")"; break;
                case 37: nex = "(" + src_m + " || " + cur_ex + ")"; break;
                case 38: nex = "(" + src_m + " != " + cur_ex + ")"; break;
                case 39: nex = "(" + src_m + " && !" + cur_ex + ")"; break;
                case 40: nex = "(" + src_m + " || !" + cur_ex + ")"; break;
                case 41: nex = "!(" + src_m + " && " + cur_ex + ")"; break;
                case 42: nex = "!(" + src_m + " || " + cur_ex + ")"; break;
                default: nex = "(" + src_m + " == " + cur_ex + ")"; break;
            }
            w.set_exec(nex);
            pc = npc;
            return true;
        }
        if ((op == 3 || op == 4) && sd == 126) {
            w.set_exec(w.mask_src(s0, lit));
            pc = npc;
            return true;
        }
        if (s0 < 104 && w.svec_sgpr.count(s0) && sd < 104 && op == 3) {
            if (w.emit) w.line(w.SV(sd) + " = " + w.SV(s0) + ";");
            w.svec_sgpr.insert(sd); w.cur[sd] = -1;
            pc = npc;
            return true;
        }
        const uint32_t v = w.eval_s(s0, lit);
        uint32_t r = v;
        if (op == 3 || op == 9 || op == 10) {
            if (op == 10) {
                const uint64_t v64 = static_cast<uint64_t>(v) | (static_cast<uint64_t>(s0 < 104 ? w.eval_s(s0 + 1, 0) : 0u) << 32);
                if (!w.write_s64(sd, v64)) return false;
                pc = npc; return true;
            }
            r = v;
        } else if (op == 4) {
            const uint64_t v64 = static_cast<uint64_t>(v) | (static_cast<uint64_t>(s0 < 104 ? w.eval_s(s0 + 1, 0) : 0u) << 32);
            if (!w.write_s64(sd, v64)) return false;
            pc = npc; return true;
        } else if (op == 5) { r = ~v; w.scc = (r != 0); }
        else if (op == 7) { r = ~v + 1u; w.scc = (r != 0); }
        else if (op == 13) { r = static_cast<uint32_t>(static_cast<int32_t>(v)); }
        else { w.fail = "SOP1 op=" + std::to_string(op); return false; }
        if (!w.write_s(sd, r)) return false;
        pc = npc;
        return true;
    }

    // --- SOPC ---
    if (top9 == 0x17EU) {
        const uint32_t s0 = inst & 0xFFU, s1 = (inst >> 8) & 0xFFU, op = (inst >> 16) & 0x7FU;
        const uint32_t a = w.eval_s(s0, lit), b = w.eval_s(s1, lit);
        const int32_t sa = static_cast<int32_t>(a), sb = static_cast<int32_t>(b);
        switch (op) {
            case 0: w.scc = (sa == sb); break; case 1: w.scc = (sa != sb); break;
            case 2: w.scc = (sa > sb); break;  case 3: w.scc = (sa >= sb); break;
            case 4: w.scc = (sa < sb); break;  case 5: w.scc = (sa <= sb); break;
            case 6: w.scc = (a == b); break;   case 7: w.scc = (a != b); break;
            case 8: w.scc = (a > b); break;    case 9: w.scc = (a >= b); break;
            case 10: w.scc = (a < b); break;   case 11: w.scc = (a <= b); break;
            default: w.fail = "SOPC op=" + std::to_string(op); return false;
        }
        pc += (s0 == 255 || s1 == 255) ? 8 : 4;
        return true;
    }

    // --- SOPK ---
    if (((inst >> 28) & 0xFU) == 0xBU) {
        const uint32_t op = (inst >> 23) & 0x1FU, sd = (inst >> 16) & 0x7FU;
        const int16_t simm = static_cast<int16_t>(inst & 0xFFFFU);
        uint32_t out32 = 0; bool write_dst = false;
        if (!GcnIsa::decode_sopk_scalar(op, w.eval_s(sd, 0), simm, w.scc, out32, write_dst)) {
            w.fail = "SOPK op=" + std::to_string(op);
            return false;
        }
        if (write_dst && !w.write_s(sd, out32)) return false;
        pc += 4;
        return true;
    }

    // --- SOP2 ---
    if (((inst >> 30) & 0x3U) == 2U) {
        const uint32_t s0 = inst & 0xFFU, s1 = (inst >> 8) & 0xFFU, sd = (inst >> 16) & 0x7FU, op = (inst >> 23) & 0x7FU;
        const bool ul = (s0 == 255 || s1 == 255);
        const bool logic64 = (op >= 15 && op <= 29 && (op & 1U));
        if (logic64 && (sd == 126 || sd == 127 || sd == 106 || sd < 104) &&
            (sd == 126 || w.is_mask(s0) || w.is_mask(s1))) {
            if (sd == 127) { pc += ul ? 8 : 4; return true; }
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
            if (sd == 126) w.set_exec(r);
            else {
                w.saved_exec.erase(sd);
                w.svec_sgpr.erase(sd);
                if (sd < 104) { w.vector_mask_sgpr.insert(sd); w.vector_mask_sgpr.insert(sd + 1); w.cur[sd] = -1; }
                else w.vector_mask_sgpr.insert(sd);
                w.used_mask.insert(sd);
                w.line("m" + std::to_string(sd) + " = " + r + ";");
            }
            w.scc = 1;
            pc += ul ? 8 : 4;
            return true;
        }
        if ((s0 < 104 && w.svec_sgpr.count(s0)) || (s1 < 104 && w.svec_sgpr.count(s1))) {
            if (sd < 104 && (op == 0 || op == 1 || op == 2 || op == 3 || op == 14 || op == 16 || op == 18 || op == 30 || op == 32 || op == 38)) {
                const std::string ea = w.ssrc(s0, lit), eb = w.ssrc(s1, lit);
                std::string expr;
                if (op == 0 || op == 2) expr = "(" + ea + " + " + eb + ")";
                else if (op == 1 || op == 3) expr = "(" + ea + " - " + eb + ")";
                else if (op == 14) expr = "(" + ea + " & " + eb + ")";
                else if (op == 16) expr = "(" + ea + " | " + eb + ")";
                else if (op == 18) expr = "(" + ea + " ^ " + eb + ")";
                else if (op == 30) expr = "(" + ea + " << (" + eb + " & 31u))";
                else if (op == 32) expr = "(" + ea + " >> (" + eb + " & 31u))";
                else if (op == 38) expr = "(" + ea + " * " + eb + ")";
                if (w.emit) w.line(w.SV(sd) + " = " + expr + ";");
                w.svec_sgpr.insert(sd); w.cur[sd] = -1;
                pc += ul ? 8 : 4;
                return true;
            }
        }
        const uint32_t a = w.eval_s(s0, lit), b = w.eval_s(s1, lit);
        const uint64_t a64 = static_cast<uint64_t>(a) | (static_cast<uint64_t>(s0 < 104 ? w.eval_s(s0 + 1, 0) : 0u) << 32);
        const uint64_t b64 = static_cast<uint64_t>(b) | (static_cast<uint64_t>(s1 < 104 ? w.eval_s(s1 + 1, 0) : 0u) << 32);
        uint32_t r32 = 0; uint64_t r64 = 0; bool is64 = false;
        if (!GcnIsa::decode_sop2_scalar(op, a, b, a64, b64, w.scc, r32, r64, is64)) {
            w.fail = "SOP2 op=" + std::to_string(op);
            return false;
        }
        if (is64 ? !w.write_s64(sd, r64) : !w.write_s(sd, r32)) return false;
        pc += ul ? 8 : 4;
        return true;
    }

    // --- SMRD ---
    if (((inst >> 27) & 0x1FU) == 0x18U) {
        const uint32_t op = (inst >> 22) & 0x1FU, sd = (inst >> 15) & 0x7FU, sbase = ((inst >> 9) & 0x3FU) << 1;
        const bool imm = ((inst >> 8) & 1U) != 0;
        const uint32_t off_raw = inst & 0xFFU;
        if (op == 0x1E || op == 0x1F) {
            if (op == 0x1E) { if (!w.write_s64(sd, 0ULL)) return false; }
            pc += 4;
            return true;
        }
        const uint32_t cnt = (op == 0 || op == 8) ? 1u : (op == 1 || op == 9) ? 2u : (op == 2 || op == 10) ? 4u : (op == 3 || op == 11) ? 8u : 16u;
        const bool is_buf = (op >= 8 && op <= 12);

        if (is_buf && !imm && off_raw < 104 && w.svec_sgpr.count(off_raw)) {
            const uint32_t srsrc = sbase;
            const int bidx = w.register_buf(srsrc);
            if (bidx < 0) return false;
            const std::string addr_e = w.SV(off_raw);
            if (w.emit) {
                for (uint32_t i = 0; i < cnt; ++i) {
                    const std::string sn = w.SV(sd + i);
                    w.line(sn + " = VB" + std::to_string(bidx) + ".Load(" + addr_e + " + " + std::to_string(i * 4u) + "u);");
                }
            }
            for (uint32_t i = 0; i < cnt; ++i) {
                if (sd + i < 104) { w.svec_sgpr.insert(sd + i); w.cur[sd + i] = -1; }
            }
            pc += 4;
            return true;
        }

        const uint32_t off = imm ? (off_raw * 4u) : w.eval_s(off_raw, 0);
        uint64_t addr = 0;
        if (is_buf) {
            const uint64_t base = static_cast<uint64_t>(w.eval_s(sbase, 0)) | (static_cast<uint64_t>(w.eval_s(sbase + 1, 0) & 0xFFFU) << 32);
            addr = base + off;
        } else {
            const uint64_t base = static_cast<uint64_t>(w.eval_s(sbase, 0)) | (static_cast<uint64_t>(w.eval_s(sbase + 1, 0)) << 32);
            addr = (base & ~3ULL) + off;
        }
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t val = 0;
            if (!host_read32(addr + static_cast<uint64_t>(i) * 4ULL, val)) {
                w.fail = "SMRD addr invalide";
                return false;
            }
            if (!w.write_s(sd + i, val)) return false;
        }
        pc += 4;
        return true;
    }

    // --- VOP3 ---
    const uint32_t enc6 = (inst >> 26) & 0x3FU;
    if (enc6 == 0x34U) {
        const uint32_t vd = inst & 0xFFU;
        const uint32_t abs_m = (inst >> 8) & 0x7U;
        const bool clamp = ((inst >> 11) & 1U) != 0;
        const uint32_t op = (inst >> 17) & 0x1FFU;
        const uint32_t inst1 = code[1];
        const uint32_t src0 = inst1 & 0x1FFU, src1 = (inst1 >> 9) & 0x1FFU, src2 = (inst1 >> 18) & 0x1FFU;
        const uint32_t omod = (inst1 >> 27) & 0x3U, neg_m = (inst1 >> 29) & 0x7U;
        auto mod = [&](std::string e, uint32_t i) -> std::string {
            const bool a = (abs_m >> i) & 1u, n = (neg_m >> i) & 1u;
            if (!a && !n) return e;
            std::string f = "asfloat(" + e + ")";
            if (a) f = "abs(" + f + ")";
            if (n) f = "(-" + f + ")";
            return "asuint(" + f + ")";
        };
        auto fin = [&](std::string e, bool is_float) -> std::string {
            if (is_float && (omod || clamp)) {
                std::string f = "asfloat(" + e + ")";
                if (omod == 1) f = "(" + f + " * 2.0f)";
                else if (omod == 2) f = "(" + f + " * 4.0f)";
                else if (omod == 3) f = "(" + f + " * 0.5f)";
                if (clamp) f = "saturate(" + f + ")";
                return "asuint(" + f + ")";
            }
            return e;
        };
        if (op < 0x100U) {
            bool is_x = false;
            const bool is_int_cmp = (op >= 0x80 && op != 0x88 && op != 0x98);
            const std::string ce = cmp_expr(op, is_int_cmp ? w.ssrc(src0, 0) : mod(w.ssrc(src0, 0), 0),
                                            is_int_cmp ? w.ssrc(src1, 0) : mod(w.ssrc(src1, 0), 1), is_x);
            if (ce.empty()) { w.fail = "VOP3 cmp=" + std::to_string(op); return false; }
            w.used_mask.insert(vd); w.vector_mask_sgpr.insert(vd);
            if (vd < 104) w.cur[vd] = -1;
            w.line("m" + std::to_string(vd) + " = " + w.ex_and(ce) + ";");
            if (is_x) w.set_exec("m" + std::to_string(vd));
            pc += 8; return true;
        }
        if (op >= 0x100U && op < 0x140U) {
            const uint32_t v2op = op - 0x100U;
            if (v2op == 0x01 || v2op == 0x02) {
                if (v2op == 0x02) {
                    if (src1 >= 128 && src1 <= 192 && src0 < 104 && w.cur[src0] >= 0) w.wl_slot[vd][src1 - 128] = w.cur[src0];
                    else if (w.emit) w.assign_v(vd, w.ssrc(src0, 0));
                } else if (vd < 104) {
                    if (w.emit) w.line(w.SV(vd) + " = " + w.ssrc(src0, 0) + ";");
                    w.svec_sgpr.insert(vd); w.cur[vd] = -1;
                }
                pc += 8; return true;
            }
            std::string vcc;
            const std::string mask = (v2op == 0x00 || v2op == 0x28) ? w.mask_src(src2, 0) : "";
            const bool int_op = (v2op == 0 || (v2op >= 0x09 && v2op <= 0x0C) || (v2op >= 0x11 && v2op <= 0x1E) ||
                                 (v2op >= 0x22 && v2op <= 0x2A) || v2op >= 0x2D);
            const std::string e = vop2_expr(v2op, int_op ? w.ssrc(src0, 0) : mod(w.ssrc(src0, 0), 0),
                                            int_op ? w.ssrc(src1, 0) : mod(w.ssrc(src1, 0), 1), w.V(vd), mask, "0u", vcc);
            if (e.empty()) { w.fail = "VOP3 vop2=" + std::to_string(v2op); return false; }
            w.assign_v(vd, fin(e, !int_op));
            pc += 8; return true;
        }
        if (op >= 0x180U && op < 0x200U) {
            const uint32_t v1op = op - 0x180U;
            if (v1op == 0x02 || v1op == 0x37) {
                if (w.emit && vd < 104) w.line(w.SV(vd) + " = " + w.ssrc(src0, 0) + ";");
                if (vd < 104) { w.svec_sgpr.insert(vd); w.cur[vd] = -1; }
                pc += 8; return true;
            }
            const bool is_float = (v1op >= 0x20 && v1op <= 0x36) || v1op == 5 || v1op == 6 || v1op == 0x0B || (v1op >= 0x11 && v1op <= 0x14);
            const std::string e = vop1_expr(v1op, (v1op >= 0x20 && v1op <= 0x36) ? mod(w.ssrc(src0, 0), 0) : w.ssrc(src0, 0));
            if (e.empty()) { w.fail = "VOP3 vop1=" + std::to_string(v1op); return false; }
            w.assign_v(vd, fin(e, is_float));
            pc += 8; return true;
        }
        if (op == 0x170) {
            if (w.emit) {
                const uint32_t lane = w.eval_s(src1, 0) & 63u;
                const int sl = w.alloc_slot(0);
                if (sl < 0) return false;
                w.wl_slot[vd][lane] = sl;
                w.line("// writelane");
            }
            pc += 8; return true;
        }
        if (op == 0x171) {
            if (w.emit) {
                const uint32_t lane = w.eval_s(src1, 0) & 63u;
                auto it_v = w.wl_slot.find(src0 >= 256 ? src0 - 256 : src0);
                std::string expr = w.ssrc(src0, 0);
                if (it_v != w.wl_slot.end()) {
                    auto it_l = it_v->second.find(lane);
                    if (it_l != it_v->second.end()) expr = w.slot_expr(it_l->second);
                }
                w.line(w.SV(vd) + " = " + expr + ";");
            }
            if (vd < 104) { w.svec_sgpr.insert(vd); w.cur[vd] = -1; }
            pc += 8; return true;
        }
        bool is_float = true;
        std::string e = GcnIsa::vop3_3src_hlsl(op, mod(w.ssrc(src0, 0), 0), mod(w.ssrc(src1, 0), 1), mod(w.ssrc(src2, 0), 2), is_float);
        if (e.empty()) { w.fail = "VOP3 op=" + std::to_string(op); return false; }
        if (!is_float) {
            e = GcnIsa::vop3_3src_hlsl(op, w.ssrc(src0, 0), w.ssrc(src1, 0), w.ssrc(src2, 0), is_float);
        }
        w.assign_v(vd, fin(e, is_float));
        pc += 8;
        return true;
    }

    // --- MUBUF (0x38) / MTBUF (0x3A) ---
    if (enc6 == 0x38U || enc6 == 0x3AU) {
        const uint32_t inst1 = code[1];
        const uint32_t offset = inst & 0xFFFU;
        const bool offen = (inst >> 12) & 1U;
        const bool idxen = (inst >> 13) & 1U;
        const uint32_t vaddr = inst1 & 0xFFU;
        const uint32_t vdata = (inst1 >> 8) & 0xFFU;
        const uint32_t srsrc = ((inst1 >> 16) & 0x1FU) << 2;
        const uint32_t soff = (inst1 >> 24) & 0xFFU;

        const uint32_t op = (enc6 == 0x3AU) ? ((inst >> 16) & 0x7U) : ((inst >> 18) & 0x7FU);
        bool is_store = false;
        uint32_t count = 4;
        bool raw_dword = false;
        uint32_t fixed_dfmt = 0, fixed_nfmt = 0;
        bool has_fixed_fmt = false;
        if (enc6 == 0x3AU) {
            if (op <= 3) count = op + 1;
            else if (op >= 4 && op <= 7) { count = op - 3; is_store = true; }
            else count = 4;
        } else {
            if (op <= 3) count = op + 1;
            else if (op >= 4 && op <= 7) { count = op - 3; is_store = true; }
            else if (op >= 8 && op <= 11) {
                count = 1; has_fixed_fmt = true;
                fixed_dfmt = (op <= 9) ? 1u : 2u;
                fixed_nfmt = (op == 8 || op == 10) ? 4u : 5u;
            } else if (op >= 12 && op <= 15) { count = op - 11; raw_dword = true; }
            else if (op >= 28 && op <= 31) { count = op - 27; is_store = true; }
            else { w.fail = "MUBUF op=" + std::to_string(op); return false; }
        }
        if (is_store) { w.fail = "MUBUF store"; return false; }

        const int bidx = w.register_buf(srsrc);
        if (bidx < 0) return false;

        if (w.emit) {
            const std::string vindex = idxen ? w.V(vaddr) : "0u";
            const std::string voff   = offen ? w.V((vaddr + (idxen ? 1u : 0u)) & 0xFFU) : "0u";
            const std::string s_off  = w.ssrc(soff, 0);
            const std::string stride_e = "((" + w.ssrc(srsrc + 1, 0) + " >> 16) & 0x3FFFu)";
            const std::string nrec_e   = w.ssrc(srsrc + 2, 0);
            const std::string addr_e   = "(" + vindex + " * " + stride_e + " + " + std::to_string(offset) + "u + " + voff + " + " + s_off + ")";
            std::string dfmt_e, nfmt_e;
            if (enc6 == 0x3AU) {
                dfmt_e = std::to_string((inst >> 19) & 0xFU) + "u";
                nfmt_e = std::to_string((inst >> 23) & 0x7U) + "u";
            } else if (has_fixed_fmt) {
                dfmt_e = std::to_string(fixed_dfmt) + "u";
                nfmt_e = std::to_string(fixed_nfmt) + "u";
            } else if (raw_dword) {
                dfmt_e = "14u"; nfmt_e = "7u";
            } else {
                const std::string r3 = w.ssrc(srsrc + 3, 0);
                dfmt_e = "((" + r3 + " >> 15) & 0xFu)";
                nfmt_e = "((" + r3 + " >> 12) & 0x7u)";
            }
            const std::string tmp = "tb" + std::to_string(pc & 0xFFFFFFULL) + "_" + std::to_string(w.evar++);
            w.line("uint4 " + tmp + " = gcn_tbuf_load(VB" + std::to_string(bidx) + ", " + vindex + ", " + nrec_e + ", " + addr_e + ", " + dfmt_e + ", " + nfmt_e + ", " + std::to_string(count) + "u);");
            static const char* comps[4] = {".x", ".y", ".z", ".w"};
            for (uint32_t c = 0; c < count && c < 4; ++c) {
                w.assign_v((vdata + c) & 0xFFU, tmp + comps[c]);
            }
        }
        pc += 8;
        return true;
    }

    // --- MIMG (0x3C) en Vertex Shader (IMAGE_LOAD / IMAGE_GET_RESINFO / IMAGE_SAMPLE_L) ---
    if (enc6 == 0x3CU) {
        const uint32_t inst1 = code[1];
        const uint32_t dmask = (inst >> 8) & 0xFU, op = (inst >> 18) & 0x7FU, da = (inst >> 14) & 1U;
        const uint32_t vaddr = inst1 & 0xFFU, vdata = (inst1 >> 8) & 0xFFU;
        const uint32_t srsrc = ((inst1 >> 16) & 0x1FU) << 2, ssamp = ((inst1 >> 21) & 0x1FU) << 2;
        const bool is_load = (op == 0x00 || op == 0x01);
        const bool is_resinfo = (op == 0x0E);
        const bool is_sample = (op >= 0x20 && op <= 0x3F);
        if (!(is_load || is_resinfo || is_sample)) { w.fail = "MIMG VS op=" + std::to_string(op); return false; }
        const uint32_t t3 = (srsrc + 3 < 104) ? w.eval_s(srsrc + 3, 0) : 0u;
        const uint32_t ttype = (t3 >> 28) & 0xFU;
        uint8_t dim = da ? 1u : 0u;
        if (ttype == 10u) dim = 3u;
        else if (ttype == 11u || ttype == 12u || ttype == 13u || ttype == 14u) dim = 1u;
        else if (ttype == 9u || ttype == 8u) dim = da ? 1u : 0u;
        const int ti = w.register_tex(srsrc, ssamp, is_load || is_resinfo, dim);
        if (ti < 0) return false;
        if (w.emit) {
            const std::string T = "VT" + std::to_string(ti), SS = "VS_S" + std::to_string(ti);
            const std::string tv = "vt" + std::to_string(w.evar++);
            auto fr = [&](uint32_t i) { return "asfloat(" + w.V((vaddr + i) & 0xFFU) + ")"; };
            static const char* ch = "xyzw";
            if (is_resinfo) {
                if (dim == 1 || dim == 3) {
                    w.line("uint " + tv + "w, " + tv + "h, " + tv + "e, " + tv + "m; " + T + ".GetDimensions(asuint(" + w.V(vaddr) + "), " + tv + "w, " + tv + "h, " + tv + "e, " + tv + "m);");
                } else {
                    w.line("uint " + tv + "w, " + tv + "h, " + tv + "m; " + T + ".GetDimensions(asuint(" + w.V(vaddr) + "), " + tv + "w, " + tv + "h, " + tv + "m);");
                }
                const std::string vals[4] = {tv + "w", tv + "h", (dim == 1 || dim == 3) ? (tv + "e") : std::string("1u"), tv + "m"};
                uint32_t o = 0;
                for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { w.assign_v((vdata + o) & 0xFFU, vals[c]); ++o; }
            } else if (is_load) {
                const std::string sample = (dim == 1 || dim == 3)
                    ? (T + ".Load(int4(asint(" + w.V(vaddr) + "), asint(" + w.V((vaddr + 1) & 0xFFU) + "), asint(" + w.V((vaddr + 2) & 0xFFU) + "), " +
                       (op == 0x01 ? "asint(" + w.V((vaddr + 3) & 0xFFU) + ")" : std::string("0")) + "))")
                    : (T + ".Load(int3(asint(" + w.V(vaddr) + "), asint(" + w.V((vaddr + 1) & 0xFFU) + "), " +
                       (op == 0x01 ? "asint(" + w.V((vaddr + 2) & 0xFFU) + ")" : std::string("0")) + "))");
                w.line("float4 " + tv + " = " + sample + ";");
                uint32_t o = 0;
                for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { w.assign_v((vdata + o) & 0xFFU, "asuint(" + tv + "." + ch[c] + ")"); ++o; }
            } else {
                const uint32_t grp = op & 0x1F;
                const bool has_o = (grp & 0x10) != 0, has_c = (grp & 0x08) != 0;
                const uint32_t kind = grp & 0x7;
                uint32_t a = 0;
                if (has_o) ++a;
                if (kind == 5 || kind == 6) ++a;
                if (has_c) ++a;
                if (kind == 2 || kind == 3) a += 4;
                std::string coord;
                if (dim == 2 || dim == 3) {
                    coord = "float3(" + fr(a) + ", " + fr(a + 1) + ", " + fr(a + 2) + ")";
                    a += 3;
                } else if (dim == 1) {
                    coord = "float3(" + fr(a) + ", " + fr(a + 1) + ", round(" + fr(a + 2) + "))";
                    a += 3;
                } else {
                    coord = "float2(" + fr(a) + ", " + fr(a + 1) + ")";
                    a += 2;
                }
                const std::string lod_e = (kind == 4) ? fr(a) : std::string("0.0f");
                w.line("float4 " + tv + " = " + T + ".SampleLevel(" + SS + ", " + coord + ", " + lod_e + ");");
                uint32_t o = 0;
                for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { w.assign_v((vdata + o) & 0xFFU, "asuint(" + tv + "." + ch[c] + ")"); ++o; }
            }
        }
        pc += 8;
        return true;
    }

    // --- EXP ---
    if (enc6 == 0x3EU) {
        const uint32_t inst1 = code[1];
        const uint32_t en = inst & 0xFU, target = (inst >> 4) & 0x3FU;
        const bool compr = ((inst >> 10) & 1U) != 0;
        const uint32_t vs0 = inst1 & 0xFFU, vs1 = (inst1 >> 8) & 0xFFU, vs2 = (inst1 >> 16) & 0xFFU, vs3 = (inst1 >> 24) & 0xFFU;
        if (target == 12) {
            w.has_pos0 = true;
            if (w.emit) {
                auto ch = [&](uint32_t v, uint32_t bit, float def) -> std::string {
                    return (en & bit) ? ("asfloat(" + w.V(v) + ")") : std::to_string(def) + "f";
                };
                w.line("out_pos = float4(" + ch(vs0, 1, 0.0f) + ", " + ch(vs1, 2, 0.0f) + ", " + ch(vs2, 4, 0.0f) + ", " + ch(vs3, 8, 1.0f) + ");");
            }
        } else if (target >= 32 && target < 48) {
            const uint32_t p = target - 32;
            w.used_params.insert(p);
            if (w.emit) {
                std::string e0 = "0.0f", e1 = "0.0f", e2 = "0.0f", e3 = "1.0f";
                if (compr) {
                    if (en & 1) { e0 = "f16tof32(" + w.V(vs0) + " & 0xFFFFu)"; e1 = "f16tof32(" + w.V(vs0) + " >> 16)"; }
                    if (en & 4) { e2 = "f16tof32(" + w.V(vs1) + " & 0xFFFFu)"; e3 = "f16tof32(" + w.V(vs1) + " >> 16)"; }
                } else {
                    if (en & 1) e0 = "asfloat(" + w.V(vs0) + ")";
                    if (en & 2) e1 = "asfloat(" + w.V(vs1) + ")";
                    if (en & 4) e2 = "asfloat(" + w.V(vs2) + ")";
                    if (en & 8) e3 = "asfloat(" + w.V(vs3) + ")";
                }
                w.line("p" + std::to_string(p) + " = float4(" + e0 + ", " + e1 + ", " + e2 + ", " + e3 + ");");
            }
        }
        pc += 8;
        return true;
    }

    w.fail = "enc=" + std::to_string(enc6);
    return false;
}

static bool vs_walk(VsWalker& w, uint64_t entry) {
    {
        uint64_t p = entry;
        for (int i = 0; i < 4096 && gcn_is_valid_ptr(p, 8); ++i) {
            const uint32_t inst = *reinterpret_cast<const uint32_t*>(p);
            if (((inst >> 23) & 0x1FFU) == 0x17FU) {
                const uint32_t op = (inst >> 16) & 0x7FU;
                if (op == 1) break;
                const int16_t simm = static_cast<int16_t>(inst & 0xFFFFU);
                if ((op == 2 || op == 9) && simm < 0) {
                    const uint64_t t = p + 4 + static_cast<int64_t>(simm) * 4;
                    auto it = w.loop_back.find(t);
                    if (it == w.loop_back.end() || it->second < p) w.loop_back[t] = p;
                }
            }
            p += static_cast<uint64_t>(vs_inst_len(p)) * 4ULL;
        }
    }
    uint64_t pc = entry;
    for (int step = 0; step < 4096 && pc != 0; ++step) {
        while (!w.vcc_ifs.empty() && pc >= w.vcc_ifs.back().end_pc) {
            w.line("}");
            w.exec_expr = w.vcc_ifs.back().saved_exec;
            w.vcc_ifs.pop_back();
        }
        if (!w.loop_back.empty()) {
            auto lb = w.loop_back.find(pc);
            if (lb != w.loop_back.end() && (w.loops.empty() || w.loops.back().header != pc)) {
                if (w.loops.size() >= 4) { w.fail = "boucles VS trop imbriquees"; return false; }
                const int id = w.loop_count++;
                const std::string cur = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                const std::string var = "e" + std::to_string(w.evar++);
                w.line(var + " = " + cur + ";");
                w.exec_expr = var;
                w.line("[loop] for (uint li" + std::to_string(id) + " = 0u; li" + std::to_string(id) + " < 128u; ++li" + std::to_string(id) + ") {");
                w.loops.push_back({pc, lb->second, lb->second + 4, var, id});
            }
        }
        if (!vs_step(w, pc)) return false;
    }
    if (pc != 0) { w.fail = "limite de 4096 pas depassee"; return false; }
    if (!w.loops.empty()) { w.fail = "boucle VS non fermee"; return false; }
    return true;
}

static uint64_t hash_vs_key(uint64_t pc, const GcnVsConfig& cfg) {
    uint64_t h = 14695981039346656037ULL;
    auto mix = [&](uint64_t x) { h ^= x; h *= 1099511628211ULL; };
    mix(pc);
    mix(cfg.num_ps_attrs);
    mix(cfg.gl_clip_z ? 1ULL : 0ULL);
    mix(cfg.vgpr_comp_cnt);
    for (uint32_t i = 0; i < cfg.num_ps_attrs && i < GCN_VS_MAX_ATTRS; ++i) mix(cfg.ps_attr_cntl[i]);
    return h;
}

static GcnVsProgram translate_vs(uint64_t pc, const GcnVsConfig& cfg, const uint32_t user_data[16]) {
    GcnVsProgram prog;
    prog.key = hash_vs_key(pc, cfg);
    if (!gcn_is_valid_ptr(pc, 8)) { prog.fail_reason = "pc invalide"; return prog; }

    std::vector<uint32_t> eval_vals(GCN_VS_MAX_SLOTS, 0);
    for (int i = 0; i < 16; ++i) eval_vals[i] = user_data[i];
    VsWalker w_eval;
    w_eval.cfg = cfg;
    w_eval.vals = &eval_vals;
    w_eval.dec_out = &prog.branch_dec;
    if (!vs_walk(w_eval, pc)) { prog.fail_reason = w_eval.fail; return prog; }

    VsWalker w;
    w.cfg = cfg;
    w.emit = true;
    w.vals = &eval_vals;
    w.dec_in = &prog.branch_dec;
    if (!vs_walk(w, pc)) { prog.fail_reason = w.fail; return prog; }
    if (!w.has_pos0) { prog.fail_reason = "aucun export pos0"; return prog; }

    std::ostringstream out;
    out << "cbuffer GcnVsCB : register(b0) { uint4 S[" << (GCN_VS_MAX_SLOTS / 4) << "]; };\n";
    for (size_t i = 0; i < w.bufs.size(); ++i) {
        out << "ByteAddressBuffer VB" << i << " : register(t" << i << ");\n";
    }
    for (size_t i = 0; i < w.tex.size(); ++i) {
        const char* ttype = (w.tex[i].dim == 3) ? "Texture3D"
                          : (w.tex[i].dim == 1 || w.tex[i].dim == 2) ? "Texture2DArray"
                          : "Texture2D";
        out << ttype << " VT" << i << " : register(t" << (8 + i) << ");\n";
        out << "SamplerState VS_S" << i << " : register(s" << (8 + i) << ");\n";
    }
    out << "struct VSOut {\n    float4 pos : SV_Position;\n";
    for (uint32_t i = 0; i < GCN_VS_MAX_ATTRS; ++i) {
        const char* interp = (i < cfg.num_ps_attrs && ((cfg.ps_attr_cntl[i] >> 10) & 1u)) ? "nointerpolation " : "";
        out << "    " << interp << "float4 a" << i << " : ATTR" << i << ";\n";
    }
    out << "};\n";
    out << GcnIsa::cube_hlsl_helpers();
    out << GcnIsa::tbuf_load_hlsl_helper();
    out << "VSOut VSMain(uint vid : SV_VertexID, uint iid : SV_InstanceID) {\n"
           "    VSOut OUT = (VSOut)0;\n";
    w.used_vgpr.insert(0); w.used_vgpr.insert(1); w.used_vgpr.insert(2);
    if (cfg.vgpr_comp_cnt >= 3u) w.used_vgpr.insert(3);
    for (uint32_t v : w.used_vgpr) {
        if (v == 0) out << "    uint v0 = vid;\n";
        else if (v == 1) out << "    uint v1 = " << ((cfg.vgpr_comp_cnt >= 1u) ? "iid" : "iid") << ";\n";
        else if (v == 2) out << "    uint v2 = iid;\n";
        else if (v == 3) out << "    uint v3 = " << ((cfg.vgpr_comp_cnt >= 3u) ? "iid" : "0u") << ";\n";
        else out << "    uint v" << v << " = 0u;\n";
    }
    for (uint32_t m : w.used_mask) out << "    bool m" << m << " = false;\n";
    for (uint32_t sv : w.used_svec) out << "    uint sv" << sv << " = 0u;\n";
    for (int e = 0; e < w.evar; ++e) out << "    bool e" << e << " = true;\n";
    for (uint32_t p : w.used_params) out << "    float4 p" << p << " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    out << "    float4 out_pos = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
    out << w.body.str();
    if (cfg.gl_clip_z) out << "    out_pos.z = (out_pos.z + out_pos.w) * 0.5f;\n";
    out << "    OUT.pos = out_pos;\n";
    for (uint32_t n = 0; n < GCN_VS_MAX_ATTRS; ++n) {
        if (n >= cfg.num_ps_attrs) {
            out << "    OUT.a" << n << " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
            continue;
        }
        const uint32_t cntl = cfg.ps_attr_cntl[n];
        const uint32_t off = cntl & 0x3Fu;
        if (off & 0x20u) {
            const uint32_t dv = (cntl >> 8) & 3u;
            const char* c = (dv >= 2) ? "1.0f" : "0.0f";
            const char* wcomp = (dv == 1 || dv == 3) ? "1.0f" : "0.0f";
            out << "    OUT.a" << n << " = float4(" << c << ", " << c << ", " << c << ", " << wcomp << ");\n";
        } else {
            const uint32_t p = off & 15u;
            if (w.used_params.count(p)) out << "    OUT.a" << n << " = p" << p << ";\n";
            else out << "    OUT.a" << n << " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
        }
    }
    out << "    return OUT;\n}\n";

    prog.ok = true;
    prog.hlsl = out.str();
    prog.num_slots = w.nslots;
    prog.bufs = std::move(w.bufs);
    prog.tex = std::move(w.tex);
    return prog;
}

static std::mutex s_vs_cache_mtx;
static std::unordered_map<uint64_t, GcnVsProgram> s_vs_cache;

} // namespace

const GcnVsProgram* gcn_get_vs_program(uint64_t pc, const GcnVsConfig& cfg, const uint32_t user_data[16]) {
    const uint64_t key = hash_vs_key(pc, cfg);
    {
        std::lock_guard<std::mutex> lk(s_vs_cache_mtx);
        auto it = s_vs_cache.find(key);
        if (it != s_vs_cache.end()) return &it->second;
    }
    GcnVsProgram prog = translate_vs(pc, cfg, user_data);
    std::lock_guard<std::mutex> lk(s_vs_cache_mtx);
    auto [it, _] = s_vs_cache.emplace(key, std::move(prog));
    return &it->second;
}

bool gcn_vs_eval_scalars(const GcnVsProgram& prog, uint64_t pc, const uint32_t user_data[16],
                         std::vector<uint32_t>& slots) {
    if (!prog.ok) return false;
    slots.assign(prog.num_slots, 0u);
    for (int i = 0; i < 16 && i < static_cast<int>(prog.num_slots); ++i) slots[i] = user_data[i];
    VsWalker w;
    w.vals = &slots;
    w.dec_in = &prog.branch_dec;
    return vs_walk(w, pc);
}

} // namespace Kernel
