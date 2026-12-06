#include "gpu/gcn/gcn_ps_translator.h"
#include "gpu/gcn/gcn_isa_hlsl.h"
#include "gpu/gcn/gcn_vm.h"
#include "common/log.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

namespace Kernel {

namespace {

// -------------------------------------------------------------------------
// Etat partage traduction / evaluation
// -------------------------------------------------------------------------
struct Walker {
    // Mode
    bool emit = false;                 // true : genere le HLSL
    std::vector<uint32_t>* vals = nullptr; // mode evaluation : valeurs des slots

    // Allocation des slots scalaires (identique dans les deux modes)
    int cur[128];
    uint32_t nslots = 0;
    uint32_t scc = 0;                  // evaluation uniquement

    // Traduction
    std::ostringstream body;
    std::set<uint32_t> used_vgpr;
    std::set<uint32_t> used_mask;      // masques par pixel (resultats VOPC) : vcc=106, sgpr pairs
    std::set<uint32_t> vector_mask_sgpr; // SGPR ecrits par une comparaison vectorielle
    std::set<uint32_t> svec_sgpr;      // SGPR ecrits par readlane/readfirstlane (uint sv<k>)
    std::set<uint32_t> used_svec;
    std::map<uint32_t, std::map<uint32_t, int>> wl_slot; // VGPR -> (lane -> slot S[]) pour writelane/readlane
    std::vector<GcnPsTexBinding> tex;
    std::vector<GcnTexDim> tex_dims_hint;
    std::vector<GcnPsBufBinding> bufs;
    uint32_t num_attrs = 0;
    bool has_mrt0 = false;
    uint32_t max_mrt = 0;
    bool has_mrtz = false;     // profondeur exportee par le shader (SV_Depth)
    bool has_any_exp = false;  // au moins un export (couleur, profondeur ou nul)
    std::string fail;
    GcnPsConfig cfg;

    // Predication par EXEC (if/else GCN) : expression booleenne HLSL, "" = tous actifs
    std::string exec_expr;
    std::map<uint32_t, std::string> saved_exec; // paire SGPR -> EXEC sauvegarde ("" = tous)
    int evar = 0;
    bool exp_masked = false;                    // un export a eu lieu sous masque
    // Branches scalaires : decisions enregistrees par l'evaluation, rejouees par l'emission
    std::vector<uint8_t>* dec_out = nullptr;
    const std::vector<uint8_t>* dec_in = nullptr;
    size_t dec_pos = 0;

    Walker() { for (int i = 0; i < 128; ++i) cur[i] = -1; for (int i = 0; i < 16; ++i) cur[i] = i; nslots = 16; }

    bool is_mask(uint32_t s) const {
        return s == 126 || s == 106 || saved_exec.count(s) || vector_mask_sgpr.count(s);
    }
    // Expression booleenne par pixel d'une source "masque 64 bits" ; "" si inconnue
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
    // Les variables eN sont declarees en tete de fonction (visibles avant/dans/apres les boucles)
    void set_exec(const std::string& e) {
        if ((e.empty() || e == "true") && loops.empty()) { exec_expr.clear(); return; }
        const std::string n = "e" + std::to_string(evar++);
        line(n + " = " + (e.empty() ? std::string("true") : e) + ";");
        exec_expr = n;
    }
    // Boucles structurees (branche arriere S_BRANCH / S_CBRANCH_EXECNZ vers un en-tete)
    struct LoopCtx { uint64_t header, back, exit; std::string var; int id; };
    std::vector<LoopCtx> loops;
    struct VccIfCtx { uint64_t end_pc; std::string saved_exec; };
    std::vector<VccIfCtx> vcc_ifs;
    std::map<uint64_t, uint64_t> loop_back;  // en-tete -> pc de la branche arriere
    int loop_count = 0;
    std::string ex_and(const std::string& c) const {
        return exec_expr.empty() ? c : "(" + exec_expr + " && (" + c + "))";
    }
    void vset(uint32_t vd, const std::string& e) {
        const std::string r = vreg(vd);
        if (exec_expr.empty()) line(r + " = " + e + ";");
        else line(r + " = " + exec_expr + " ? " + e + " : " + r + ";");
    }
    bool decide(bool eval_taken, bool& taken) {
        if (vals) { taken = eval_taken; if (dec_out) dec_out->push_back(taken ? 1 : 0); return true; }
        if (!dec_in || dec_pos >= dec_in->size()) { fail = "branche scalaire sans decision"; return false; }
        taken = (*dec_in)[dec_pos++] != 0;
        return true;
    }

    // ---------------- Scalaires ----------------
    uint32_t sval(uint32_t s) const {
        if (!vals) return 0;
        if (s < 128 && cur[s] >= 0 && static_cast<size_t>(cur[s]) < vals->size()) return (*vals)[cur[s]];
        return 0;
    }
    uint64_t sval64(uint32_t s) const { return static_cast<uint64_t>(sval(s)) | (static_cast<uint64_t>(sval(s + 1)) << 32); }
    bool swrite(uint32_t s, uint32_t v) {
        if (s == 124) return true;                 // M0 : ignore
        if (s >= 104 && s != 106 && s != 107) { fail = "ecriture scalaire speciale (exec)"; return false; }
        if (nslots >= GCN_PS_MAX_SLOTS) { fail = "trop de slots scalaires"; return false; }
        cur[s] = static_cast<int>(nslots++);
        if (vals) vals->push_back(v);
        vector_mask_sgpr.erase(s);
        svec_sgpr.erase(s);
        saved_exec.erase(s);
        return true;
    }
    bool swrite64(uint32_t s, uint64_t v) {
        return swrite(s, static_cast<uint32_t>(v)) && swrite(s + 1, static_cast<uint32_t>(v >> 32));
    }
    // Source scalaire (SSRC 8 bits) : valeur concrete en mode evaluation
    bool sread_ok(uint32_t s) {
        // EXEC : toujours "tous les pixels actifs" dans ce modele (1 pixel par invocation)
        if (s == 126 || s == 127) return true;
        // VCC lisible s'il a ete ecrit par une instruction scalaire (et pas par une comparaison)
        if ((s == 106 || s == 107) && cur[s] >= 0 && !vector_mask_sgpr.count(s)) return true;
        if (s == 106 || s == 107 || vector_mask_sgpr.count(s) || saved_exec.count(s)) {
            fail = "lecture scalaire d'un masque vectoriel (vcc/exec)";
            return false;
        }
        return true;
    }
    uint32_t ssrc(uint32_t s, uint32_t lit) const {
        if (s < 104 || s == 106 || s == 107) return sval(s);
        if (s == 126 || s == 127) return 0xFFFFFFFFu;
        if (s == 124) return 0;
        if (s == 128) return 0;
        if (s >= 129 && s <= 192) return s - 128;
        if (s >= 193 && s <= 208) return static_cast<uint32_t>(-static_cast<int32_t>(s - 192));
        auto f2u = [](float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; };
        switch (s) {
            case 240: return f2u(0.5f);  case 241: return f2u(-0.5f);
            case 242: return f2u(1.0f);  case 243: return f2u(-1.0f);
            case 244: return f2u(2.0f);  case 245: return f2u(-2.0f);
            case 246: return f2u(4.0f);  case 247: return f2u(-4.0f);
            case 255: return lit;
            case 253: return scc;
            default:  return 0;
        }
    }

    // ---------------- Vectoriels (HLSL, expressions uint) ----------------
    std::string slot_expr(int slot) const {
        return "S[" + std::to_string(slot >> 2) + "][" + std::to_string(slot & 3) + "]";
    }
    std::string vsrc(uint32_t s, uint32_t lit) {
        if (s < 104) {
            if (svec_sgpr.count(s)) { used_svec.insert(s); return "sv" + std::to_string(s); }
            if (vector_mask_sgpr.count(s)) { used_mask.insert(s); return "(m" + std::to_string(s) + " ? 1u : 0u)"; }
            return (cur[s] >= 0) ? slot_expr(cur[s]) : std::string("0u");
        }
        // VCC peut servir de SGPR ordinaire (s_mov_b32 vcc_lo, constante) : le compilateur de
        // shaders s'en sert pour des constantes (ex. coefficients YUV->RGB des videos CRI de
        // Soul Hackers 2). Ne le lire comme masque que s'il a ete ecrit par une comparaison.
        if ((s == 106 || s == 107) && !vector_mask_sgpr.count(s) && cur[s] >= 0) return slot_expr(cur[s]);
        if (s == 106) { used_mask.insert(106); return "(m106 ? 1u : 0u)"; }
        if (s == 107 || s == 124 || s == 127) return "0u";
        if (s == 126) return exec_expr.empty() ? "1u" : "(" + exec_expr + " ? 1u : 0u)";
        if (s == 128) return "0u";
        if (s >= 129 && s <= 192) return std::to_string(s - 128) + "u";
        if (s >= 193 && s <= 208) return "asuint(" + std::to_string(-static_cast<int>(s - 192)) + ")";
        switch (s) {
            case 240: return "asuint(0.5f)";  case 241: return "asuint(-0.5f)";
            case 242: return "asuint(1.0f)";  case 243: return "asuint(-1.0f)";
            case 244: return "asuint(2.0f)";  case 245: return "asuint(-2.0f)";
            case 246: return "asuint(4.0f)";  case 247: return "asuint(-4.0f)";
            case 248: return "asuint(0.15915494f)";
            case 255: return std::to_string(lit) + "u";
            default: break;
        }
        if (s >= 256 && s < 512) { used_vgpr.insert(s - 256); return "r" + std::to_string(s - 256); }
        return "0u";
    }
    std::string vreg(uint32_t v) { used_vgpr.insert(v & 0xFF); return "r" + std::to_string(v & 0xFF); }
    // Masque par pixel pour une source "masque" (src2 de v_cndmask en VOP3, vcc en VOP2)
    std::string mask_src(uint32_t s) {
        const std::string m = mexpr(s);
        return m.empty() ? std::string("false") : m;
    }
    void line(const std::string& l) { if (emit) body << "    " << l << "\n"; }
    int register_buf(uint32_t srsrc) {
        if (srsrc + 4 > 104) { fail = "V# PS hors limites"; return -1; }
        GcnPsBufBinding b{};
        for (int i = 0; i < 4; ++i) b.ts_slot[i] = cur[srsrc + i];
        for (size_t k = 0; k < bufs.size(); ++k) {
            if (std::memcmp(bufs[k].ts_slot, b.ts_slot, sizeof(b.ts_slot)) == 0) return static_cast<int>(k);
        }
        if (bufs.size() >= GCN_PS_MAX_BUFS) { fail = "plus de 8 buffers V# PS"; return -1; }
        bufs.push_back(b);
        return static_cast<int>(bufs.size() - 1);
    }
};

// Lecture memoire invitee (evaluation des SMRD)
static uint32_t guest_dword(uint64_t addr) {
    if (!gcn_is_valid_ptr(addr, 4)) return 0;
    uint32_t v; std::memcpy(&v, reinterpret_cast<const void*>(addr), 4); return v;
}

// HLSL d'une comparaison VOPC (op 0..255) sur deux operandes uint ; "" si non gere
static std::string cmp_expr(uint32_t op, const std::string& a, const std::string& b, bool& is_x) {
    is_x = false;
    const uint32_t lo = op & 0xF;
    auto fcmp = [&](uint32_t c) -> std::string {
        const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")";
        switch (c) {
            case 0: return "false";
            case 1: return fa + " < " + fb;
            case 2: return fa + " == " + fb;
            case 3: return fa + " <= " + fb;
            case 4: return fa + " > " + fb;
            case 5: return "(" + fa + " != " + fb + " && " + fa + " == " + fa + " && " + fb + " == " + fb + ")";
            case 6: return fa + " >= " + fb;
            case 7: return "(" + fa + " == " + fa + " && " + fb + " == " + fb + ")";
            case 8: return "(" + fa + " != " + fa + " || " + fb + " != " + fb + ")";
            case 9: return "!(" + fa + " >= " + fb + ")";
            case 10: return "!(" + fa + " != " + fb + ")";
            case 11: return "!(" + fa + " > " + fb + ")";
            case 12: return "!(" + fa + " <= " + fb + ")";
            case 13: return "!(" + fa + " == " + fb + ")";
            case 14: return "!(" + fa + " < " + fb + ")";
            default: return "true";
        }
    };
    auto icmp = [&](uint32_t c, bool sign) -> std::string {
        const std::string ia = sign ? "asint(" + a + ")" : a, ib = sign ? "asint(" + b + ")" : b;
        switch (c) {
            case 0: return "false";
            case 1: return ia + " < " + ib;
            case 2: return ia + " == " + ib;
            case 3: return ia + " <= " + ib;
            case 4: return ia + " > " + ib;
            case 5: return ia + " != " + ib;
            case 6: return ia + " >= " + ib;
            default: return "true";
        }
    };
    if (op <= 0x1F) { is_x = op >= 0x10; return fcmp(lo); }
    if (op >= 0x40 && op <= 0x5F) { is_x = op >= 0x50; return fcmp(lo); }      // CMPS (signalant)
    if (op >= 0x80 && op <= 0x87) return icmp(lo, true);
    if (op >= 0x90 && op <= 0x97) { is_x = true; return icmp(lo, true); }
    if (op >= 0xC0 && op <= 0xC7) return icmp(lo, false);
    if (op >= 0xD0 && op <= 0xD7) { is_x = true; return icmp(lo, false); }
    if (op == 0x88 || op == 0x98) { is_x = (op == 0x98); return "gcn_class(" + a + ", " + b + ")"; }
    return "";
}

// Expression HLSL (uint) d'une operation VOP2 / VOP1 / VOP3. "" si non geree.
static std::string vop2_expr(uint32_t op, const std::string& a, const std::string& b, const std::string& dst,
                             const std::string& lit_k, const std::string& mask) {
    const std::string fa = "asfloat(" + a + ")", fb = "asfloat(" + b + ")";
    auto U = [](const std::string& e) { return "asuint(" + e + ")"; };
    switch (op) {
        case 0x00: return "(" + mask + " ? " + b + " : " + a + ")";             // V_CNDMASK_B32
        case 0x03: return U(fa + " + " + fb);
        case 0x04: return U(fa + " - " + fb);
        case 0x05: return U(fb + " - " + fa);
        case 0x06: return U("asfloat(" + dst + ") + " + fa + " * " + fb);      // MAC_LEGACY
        case 0x07: case 0x08: return U(fa + " * " + fb);                      // MUL(_LEGACY)
        case 0x09: return "asuint(((asint(" + a + ") << 8) >> 8) * ((asint(" + b + ") << 8) >> 8))";
        case 0x0B: return "((" + a + " & 0xFFFFFFu) * (" + b + " & 0xFFFFFFu))";
        case 0x0D: case 0x0F: return U("min(" + fa + ", " + fb + ")");
        case 0x0E: case 0x10: return U("max(" + fa + ", " + fb + ")");
        case 0x11: return "asuint(min(asint(" + a + "), asint(" + b + ")))";
        case 0x12: return "asuint(max(asint(" + a + "), asint(" + b + ")))";
        case 0x13: return "min(" + a + ", " + b + ")";
        case 0x14: return "max(" + a + ", " + b + ")";
        case 0x15: return "(" + a + " >> (" + b + " & 31u))";
        case 0x16: return "(" + b + " >> (" + a + " & 31u))";
        case 0x17: return "asuint(asint(" + a + ") >> (" + b + " & 31u))";
        case 0x18: return "asuint(asint(" + b + ") >> (" + a + " & 31u))";
        case 0x19: return "(" + a + " << (" + b + " & 31u))";
        case 0x1A: return "(" + b + " << (" + a + " & 31u))";
        case 0x1B: return "(" + a + " & " + b + ")";
        case 0x1C: return "(" + a + " | " + b + ")";
        case 0x1D: return "(" + a + " ^ " + b + ")";
        case 0x1E: return "(((1u << (" + a + " & 31u)) - 1u) << (" + b + " & 31u))"; // BFM
        case 0x1F: return U("asfloat(" + dst + ") + " + fa + " * " + fb);        // MAC
        case 0x20: return U(fa + " * asfloat(" + lit_k + ") + " + fb);           // MADMK
        case 0x21: return U(fa + " * " + fb + " + asfloat(" + lit_k + ")");     // MADAK
        case 0x22: return "(countbits(" + a + ") + " + b + ")";
        case 0x23: case 0x24: return b;                                         // MBCNT (1 lane)
        case 0x25: return "(" + a + " + " + b + ")";
        case 0x26: return "(" + a + " - " + b + ")";
        case 0x27: return "(" + b + " - " + a + ")";
        case 0x28: return "(" + a + " + " + b + " + (" + mask + " ? 1u : 0u))";
        case 0x29: return "(" + a + " - " + b + " - (" + mask + " ? 1u : 0u))";
        case 0x2A: return "(" + b + " - " + a + " - (" + mask + " ? 1u : 0u))";
        case 0x2B: return U("ldexp(" + fa + ", asint(" + b + "))");
        case 0x2F: return "(f32tof16(" + fa + ") | (f32tof16(" + fb + ") << 16))"; // CVT_PKRTZ_F16_F32
        case 0x2E: return "((uint(saturate(" + fa + ") * 65535.0f + 0.5f)) | (uint(saturate(" + fb + ") * 65535.0f + 0.5f) << 16))";
        case 0x2D: return "((asuint(int(clamp(" + fa + ", -1.0f, 1.0f) * 32767.0f)) & 0xFFFFu) | (asuint(int(clamp(" + fb + ", -1.0f, 1.0f) * 32767.0f)) << 16))";
        case 0x30: return "((" + a + " & 0xFFFFu) | (" + b + " << 16))";
        case 0x31: return "((" + a + " & 0xFFFFu) | (" + b + " << 16))";
        default: return "";
    }
}

static std::string vop1_expr(uint32_t op, const std::string& a) {
    const std::string fa = "asfloat(" + a + ")";
    auto U = [](const std::string& e) { return "asuint(" + e + ")"; };
    switch (op) {
        case 0x01: return a;
        case 0x05: return U("float(asint(" + a + "))");
        case 0x06: return U("float(" + a + ")");
        case 0x07: return "uint(max(" + fa + ", 0.0f))";
        case 0x08: return "asuint(int(" + fa + "))";
        case 0x0A: return "f32tof16(" + fa + ")";
        case 0x0B: return U("f16tof32(" + a + ")");
        case 0x0C: return "asuint(int(floor(" + fa + " + 0.5f)))";
        case 0x0D: return "asuint(int(floor(" + fa + ")))";
        case 0x0E: return U("float(asint(" + a + " << 28) >> 28) / 16.0f");     // CVT_OFF_F32_I4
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

// -------------------------------------------------------------------------
// Parcours du code
// -------------------------------------------------------------------------
// Longueur (en dwords) de l'instruction GCN a pc
static uint32_t gcn_inst_len(uint64_t pc) {
    const uint32_t inst = *reinterpret_cast<const uint32_t*>(pc);
    if ((inst & 0x80000000U) == 0) {
        const uint32_t top7 = (inst >> 25) & 0x7FU;
        const uint32_t s0 = inst & 0x1FFU;
        if (top7 == 0x3FU || top7 == 0x3EU) return (s0 == 255) ? 2 : 1;          // VOP1 / VOPC
        const uint32_t op = (inst >> 25) & 0x3FU;
        return (s0 == 255 || op == 0x20 || op == 0x21) ? 2 : 1;                   // VOP2
    }
    const uint32_t top9 = (inst >> 23) & 0x1FFU;
    const uint32_t enc6 = (inst >> 26) & 0x3FU;
    if (top9 == 0x17FU) return 1;                                                 // SOPP
    if (top9 == 0x17DU) return ((inst & 0xFFU) == 255) ? 2 : 1;                   // SOP1
    if (top9 == 0x17EU) return ((inst & 0xFFU) == 255 || ((inst >> 8) & 0xFFU) == 255) ? 2 : 1; // SOPC
    if (((inst >> 28) & 0xFU) == 0xBU) return 1;                                  // SOPK
    if (((inst >> 30) & 0x3U) == 2U) return ((inst & 0xFFU) == 255 || ((inst >> 8) & 0xFFU) == 255) ? 2 : 1; // SOP2
    if (((inst >> 27) & 0x1FU) == 0x18U) return 1;                               // SMRD
    if (enc6 == 0x32U) return 1;                                                  // VINTRP
    return 2;                                                                     // VOP3 / MIMG / EXP / MUBUF / MTBUF / DS
}

static bool walk(uint64_t pc, Walker& w) {
    // Pre-analyse : branches arrieres = boucles
    {
        uint64_t p = pc;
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
            p += static_cast<uint64_t>(gcn_inst_len(p)) * 4ULL;
        }
    }
    for (int step = 0; step < 4096; ++step) {
        while (!w.vcc_ifs.empty() && pc >= w.vcc_ifs.back().end_pc) {
            w.line("}");
            w.exec_expr = w.vcc_ifs.back().saved_exec;
            w.vcc_ifs.pop_back();
        }
        // Entree dans une boucle
        if (!w.loop_back.empty()) {
            auto lb = w.loop_back.find(pc);
            if (lb != w.loop_back.end() && (w.loops.empty() || w.loops.back().header != pc)) {
                if (w.loops.size() >= 4) { w.fail = "boucles trop imbriquees"; return false; }
                const int id = w.loop_count++;
                // EXEC doit etre une variable modifiable : copie dans une nouvelle eN
                const std::string cur = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                const std::string var = "e" + std::to_string(w.evar++);
                w.line(var + " = " + cur + ";");
                w.exec_expr = var;
                w.line("[loop] for (uint li" + std::to_string(id) + " = 0u; li" + std::to_string(id) + " < 128u; ++li" + std::to_string(id) + ") {");
                w.loops.push_back({pc, lb->second, lb->second + 4, var, id});
            }
        }
        if (!gcn_is_valid_ptr(pc, 8)) { w.fail = "code illisible"; return false; }
        const uint32_t inst = *reinterpret_cast<const uint32_t*>(pc);
        const uint32_t inst1 = *reinterpret_cast<const uint32_t*>(pc + 4);
        uint32_t len = 1;

        if ((inst & 0x80000000U) == 0) {
            const uint32_t top7 = (inst >> 25) & 0x7FU;
            if (top7 == 0x3FU) {                                   // ---- VOP1
                const uint32_t vdst = (inst >> 17) & 0xFFU, op = (inst >> 9) & 0xFFU, s0 = inst & 0x1FFU;
                len = (s0 == 255) ? 2 : 1;
                if (w.emit && op != 0) {
                    if (op == 0x02) {                              // V_READFIRSTLANE_B32
                        if (vdst < 104) {
                            w.svec_sgpr.insert(vdst); w.used_svec.insert(vdst);
                            w.vector_mask_sgpr.erase(vdst); w.saved_exec.erase(vdst);
                            w.line("sv" + std::to_string(vdst) + " = " + w.vsrc(s0, inst1) + ";");
                        }
                    } else {
                        const std::string e = vop1_expr(op, w.vsrc(s0, inst1));
                        if (e.empty()) { w.fail = "VOP1 op " + std::to_string(op); return false; }
                        w.vset(vdst, e);
                    }
                }
            } else if (top7 == 0x3EU) {                            // ---- VOPC
                const uint32_t op = (inst >> 17) & 0xFFU, vs1 = (inst >> 9) & 0xFFU, s0 = inst & 0x1FFU;
                len = (s0 == 255) ? 2 : 1;
                bool is_x = false;
                const std::string c = cmp_expr(op, w.vsrc(s0, inst1), w.vreg(vs1), is_x);
                if (c.empty()) { w.fail = "VOPC op " + std::to_string(op); return false; }
                w.used_mask.insert(106);
                w.vector_mask_sgpr.insert(106);
                w.vector_mask_sgpr.insert(107);
                w.saved_exec.erase(106);
                w.line("m106 = " + w.ex_and(c) + ";");
                if (is_x) w.set_exec("m106");
            } else {                                               // ---- VOP2
                const uint32_t op = (inst >> 25) & 0x3FU, vdst = (inst >> 17) & 0xFFU;
                const uint32_t vs1 = (inst >> 9) & 0xFFU, s0 = inst & 0x1FFU;
                len = (s0 == 255 || op == 0x20 || op == 0x21) ? 2 : 1;
                if (op == 0x02) {                                  // V_WRITELANE_B32 vdst, s0, lane
                    if (vs1 >= 128 && vs1 <= 192 && s0 < 104 && w.cur[s0] >= 0) {
                        w.wl_slot[vdst][vs1 - 128] = w.cur[s0];
                    } else if (w.emit) {
                        w.vset(vdst, w.vsrc(s0, inst1));
                    }
                } else if (op == 0x01) {                           // V_READLANE_B32 sdst, v_s0, lane
                    const uint32_t vi = (s0 >= 256 && s0 < 512) ? (s0 - 256) : 0xFFFFFFFFu;
                    if (vdst < 104 && vi != 0xFFFFFFFFu && vs1 >= 128 && vs1 <= 192 &&
                        w.wl_slot.count(vi) && w.wl_slot[vi].count(vs1 - 128)) {
                        w.cur[vdst] = w.wl_slot[vi][vs1 - 128];
                        w.svec_sgpr.erase(vdst); w.vector_mask_sgpr.erase(vdst); w.saved_exec.erase(vdst);
                    } else if (w.emit && vdst < 104) {
                        w.svec_sgpr.insert(vdst); w.used_svec.insert(vdst);
                        w.vector_mask_sgpr.erase(vdst); w.saved_exec.erase(vdst);
                        w.line("sv" + std::to_string(vdst) + " = " + w.vsrc(s0, inst1) + ";");
                    }
                } else if (w.emit) {
                    const std::string a = (op == 0x20 || op == 0x21) ? w.vsrc(s0, 0) : w.vsrc(s0, inst1);
                    const std::string lit = std::to_string(inst1) + "u";
                    const std::string e = vop2_expr(op, a, w.vreg(vs1), w.vreg(vdst), lit, w.mask_src(106));
                    if (e.empty()) { w.fail = "VOP2 op " + std::to_string(op); return false; }
                    w.vset(vdst, e);
                }
            }
        } else {
            const uint32_t top9 = (inst >> 23) & 0x1FFU;
            const uint32_t enc6 = (inst >> 26) & 0x3FU;
            if (top9 == 0x17FU) {                                  // ---- SOPP
                const uint32_t op = (inst >> 16) & 0x7FU;
                if (op == 1) {                                       // S_ENDPGM
                    while (!w.vcc_ifs.empty()) {
                        w.line("}");
                        w.exec_expr = w.vcc_ifs.back().saved_exec;
                        w.vcc_ifs.pop_back();
                    }
                    break;
                }
                const uint64_t target = pc + 4 + static_cast<int64_t>(static_cast<int16_t>(inst & 0xFFFFU)) * 4;
                if (!w.loops.empty() && target == w.loops.back().header && pc == w.loops.back().back && (op == 2 || op == 9)) {
                    // Fin d'iteration : EXEC courant -> variable de boucle ; sortie si plus aucun pixel actif
                    const auto L = w.loops.back();
                    const std::string cur = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                    if (cur != L.var) w.line(L.var + " = " + cur + ";");
                    w.line("if (!" + L.var + ") break;");
                    w.line("}");
                    w.exec_expr = L.var;
                    w.loops.pop_back();
                    pc = L.exit;
                    continue;
                }
                if (op == 8 && !w.loops.empty() && target >= w.loops.back().exit) {
                    // S_CBRANCH_EXECZ vers la sortie : break quand le pixel n'est plus actif
                    const auto& L = w.loops.back();
                    const std::string cur = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                    if (cur != L.var) w.line(L.var + " = " + cur + ";");
                    w.line("if (!" + L.var + ") break;");
                    w.exec_expr = L.var;
                }
                if (op == 2) {                                       // S_BRANCH
                    if (!w.vcc_ifs.empty() && pc + 4 == w.vcc_ifs.back().end_pc && target > pc + 4 &&
                        (w.loops.empty() || target <= w.loops.back().exit)) {
                        w.line("} else {");
                        w.vcc_ifs.back().end_pc = target;
                        w.exec_expr = w.vcc_ifs.back().saved_exec;
                        pc += 4;
                        continue;
                    }
                    if (target <= pc && !w.loops.empty()) { w.fail = "branche arriere non structuree"; return false; }
                    if (target <= pc) { w.fail = "boucle non reconnue"; return false; }
                    pc = target; continue;
                }
                if (op == 4 || op == 5 || op == 6 || op == 7) {      // SCC0 / SCC1 / VCCZ / VCCNZ
                    const bool is_vec_vcc = (op == 6 || op == 7) && (w.vector_mask_sgpr.count(106) || w.saved_exec.count(106));
                    if (is_vec_vcc) {
                        if (!w.loops.empty() && target >= w.loops.back().exit) {
                            w.used_mask.insert(106);
                            w.line(std::string("if (") + (op == 6 ? "!" : "") + "m106) break;");
                        } else if (target > pc && w.vcc_ifs.size() < 4 && (w.loops.empty() || target <= w.loops.back().exit)) {
                            w.used_mask.insert(106);
                            w.line(std::string("if (") + (op == 6 ? "" : "!") + "m106) {");
                            w.vcc_ifs.push_back({target, w.exec_expr});
                        } else {
                            w.fail = "branchement sur vcc vectoriel"; return false;
                        }
                    } else {
                        if (target <= pc && !w.loops.empty()) { w.fail = "branche arriere non structuree"; return false; }
                        bool ev = false;
                        if (op == 4 || op == 5) ev = (op == 4) ? (w.scc == 0) : (w.scc != 0);
                        else {
                            const bool z = (w.sval(106) | w.sval(107)) == 0;
                            ev = (op == 6) ? z : !z;
                        }
                        bool taken = false;
                        if (!w.decide(ev, taken)) return false;
                        if (taken) {
                            if (!w.loops.empty() && target >= w.loops.back().exit) {
                                while (!w.vcc_ifs.empty() && w.vcc_ifs.back().end_pc <= w.loops.back().exit) {
                                    w.line("}");
                                    w.exec_expr = w.vcc_ifs.back().saved_exec;
                                    w.vcc_ifs.pop_back();
                                }
                                w.line("}");
                                w.exec_expr = w.loops.back().var;
                                w.loops.pop_back();
                            }
                            pc = target; continue;
                        }
                    }
                } else if (op == 9) {
                    if (target > pc && (target - pc) <= 4096 && w.vcc_ifs.size() < 4 && (w.loops.empty() || target <= w.loops.back().exit)) {
                        if (!w.exec_expr.empty()) {
                            w.vcc_ifs.push_back({target, w.exec_expr});
                            w.set_exec("(" + w.exec_expr + " && !(" + w.exec_expr + "))");
                        }
                    } else {
                        w.fail = "branchement (S_CBRANCH_EXECNZ)"; return false;
                    }
                }
                // S_CBRANCH_EXECZ (8) : jamais pris (les instructions sont predicatees par EXEC)
            } else if (top9 == 0x17DU) {                           // ---- SOP1
                const uint32_t sdst = (inst >> 16) & 0x7FU, op = (inst >> 8) & 0xFFU, s0 = inst & 0xFFU;
                len = (s0 == 255) ? 2 : 1;
                const bool dst_exec = (sdst == 126 || sdst == 127);
                if (op == 10 && sdst == 126) { /* S_WQM_B64 exec : nop */ }
                else if (dst_exec && (op == 3 || op == 4)) {        // S_MOV exec, masque
                    if (sdst == 126) {
                        const std::string m = w.mexpr(s0);
                        if (m.empty()) { w.fail = "s_mov exec depuis s" + std::to_string(s0); return false; }
                        w.set_exec(m);
                    }
                }
                else if (op >= 36 && op <= 43) {                    // S_*_SAVEEXEC_B64
                    const std::string m = w.mexpr(s0);
                    if (m.empty()) { w.fail = "saveexec depuis s" + std::to_string(s0); return false; }
                    const std::string old = w.exec_expr.empty() ? std::string("true") : w.exec_expr;
                    std::string ne;
                    switch (op) {
                        case 36: ne = "(" + m + " && " + old + ")"; break;
                        case 37: ne = "(" + m + " || " + old + ")"; break;
                        case 38: ne = "(" + m + " != " + old + ")"; break;
                        case 39: ne = "(" + m + " && !" + old + ")"; break;
                        case 40: ne = "(" + m + " || !" + old + ")"; break;
                        case 41: ne = "!(" + m + " && " + old + ")"; break;
                        case 42: ne = "!(" + m + " || " + old + ")"; break;
                        default: ne = "(" + m + " == " + old + ")"; break;
                    }
                    if (sdst < 104 || sdst == 106) {
                        w.saved_exec[sdst] = w.exec_expr;
                        w.vector_mask_sgpr.erase(sdst);
                    }
                    w.set_exec(ne);
                    w.scc = 1;
                }
                else if (op == 4 && (sdst < 104 || sdst == 106) && w.is_mask(s0)) {   // copie d'un masque
                    if (s0 == 126) w.saved_exec[sdst] = w.exec_expr;
                    else if (w.saved_exec.count(s0)) w.saved_exec[sdst] = w.saved_exec[s0];
                    else {
                        w.saved_exec.erase(sdst);
                        w.used_mask.insert(sdst);
                        w.vector_mask_sgpr.insert(sdst); w.vector_mask_sgpr.insert(sdst + 1);
                        w.line("m" + std::to_string(sdst) + " = " + w.mexpr(s0) + ";");
                    }
                }
                else if (dst_exec) {
                    w.fail = "SOP1 op " + std::to_string(op) + " vers s" + std::to_string(sdst) + " (src " + std::to_string(s0) + ")";
                    return false;
                }
                else {
                    if (!w.sread_ok(s0)) return false;
                    switch (op) {
                        case 3: if (!w.swrite(sdst, w.ssrc(s0, inst1))) return false; break;
                        case 4:
                            if (!w.swrite64(sdst, static_cast<uint64_t>(w.ssrc(s0, inst1)) |
                                                  (static_cast<uint64_t>(s0 < 104 ? w.sval(s0 + 1) : 0) << 32)))
                                return false;
                            break;
                        case 7: { uint32_t r = ~w.ssrc(s0, inst1); w.scc = r != 0; if (!w.swrite(sdst, r)) return false; break; }
                        case 9: case 10: if (!w.swrite(sdst, w.ssrc(s0, inst1))) return false; if (op == 10 && !w.swrite(sdst + 1, s0 < 104 ? w.sval(s0 + 1) : 0)) return false; break;
                        case 31: if (!w.swrite64(sdst, pc + 4)) return false; break; // S_GETPC_B64
                        default: w.fail = "SOP1 op " + std::to_string(op); return false;
                    }
                }
            } else if (top9 == 0x17EU) {                           // ---- SOPC
                const uint32_t op = (inst >> 16) & 0x7FU, s1 = (inst >> 8) & 0xFFU, s0 = inst & 0xFFU;
                len = (s0 == 255 || s1 == 255) ? 2 : 1;
                if (!w.sread_ok(s0) || !w.sread_ok(s1)) return false;
                const uint32_t a = w.ssrc(s0, inst1), b = w.ssrc(s1, inst1);
                const int32_t ia = static_cast<int32_t>(a), ib = static_cast<int32_t>(b);
                switch (op) {
                    case 0: w.scc = ia == ib; break; case 1: w.scc = ia != ib; break;
                    case 2: w.scc = ia > ib; break;  case 3: w.scc = ia >= ib; break;
                    case 4: w.scc = ia < ib; break;  case 5: w.scc = ia <= ib; break;
                    case 6: w.scc = a == b; break;   case 7: w.scc = a != b; break;
                    case 8: w.scc = a > b; break;    case 9: w.scc = a >= b; break;
                    case 10: w.scc = a < b; break;   case 11: w.scc = a <= b; break;
                    default: w.scc = 0; break;
                }
            } else if (((inst >> 28) & 0xFU) == 0xBU) {            // ---- SOPK
                const uint32_t op = (inst >> 23) & 0x1FU, sdst = (inst >> 16) & 0x7FU;
                const int16_t imm = static_cast<int16_t>(inst & 0xFFFFU);
                if (op != 0 && op != 2 && !w.sread_ok(sdst)) return false;
                uint32_t out32 = 0;
                bool write_dst = false;
                if (!GcnIsa::decode_sopk_scalar(op, w.sval(sdst), imm, w.scc, out32, write_dst)) {
                    w.fail = "SOPK op " + std::to_string(op);
                    return false;
                }
                if (write_dst && !w.swrite(sdst, out32)) return false;
            } else if (((inst >> 30) & 0x3U) == 2U) {              // ---- SOP2
                const uint32_t op = (inst >> 23) & 0x7FU, sdst = (inst >> 16) & 0x7FU;
                const uint32_t s1 = (inst >> 8) & 0xFFU, s0 = inst & 0xFFU;
                len = (s0 == 255 || s1 == 255) ? 2 : 1;
                const bool logic64 = (op >= 15 && op <= 29 && (op & 1));
                if ((sdst == 126 || sdst == 127 || (sdst < 104 || sdst == 106)) && logic64 &&
                    (sdst == 126 || w.is_mask(s0) || w.is_mask(s1))) {
                    // Operation logique sur des masques par pixel (EXEC / VCC / sauvegardes)
                    if (sdst == 127) { pc += static_cast<uint64_t>(len) * 4ULL; continue; }
                    const std::string a = w.mexpr(s0), b = w.mexpr(s1);
                    if (a.empty() || b.empty()) { w.fail = "SOP2 masque inconnu"; return false; }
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
                    if (sdst == 126) w.set_exec(r);
                    else {
                        w.saved_exec.erase(sdst);
                        w.used_mask.insert(sdst);
                        w.vector_mask_sgpr.insert(sdst); w.vector_mask_sgpr.insert(sdst + 1);
                        w.line("m" + std::to_string(sdst) + " = " + r + ";");
                    }
                    w.scc = 1;
                    pc += static_cast<uint64_t>(len) * 4ULL;
                    continue;
                }
                if (sdst == 126 || sdst == 127) { w.fail = "SOP2 vers exec"; return false; }
                if (!w.sread_ok(s0) || !w.sread_ok(s1)) return false;
                const uint32_t a = w.ssrc(s0, inst1), b = w.ssrc(s1, inst1);
                const uint64_t a64 = static_cast<uint64_t>(a) | (static_cast<uint64_t>(s0 < 104 ? w.sval(s0 + 1) : 0) << 32);
                const uint64_t b64 = static_cast<uint64_t>(b) | (static_cast<uint64_t>(s1 < 104 ? w.sval(s1 + 1) : 0) << 32);
                uint32_t r = 0; bool is64 = false; uint64_t r64 = 0;
                if (!GcnIsa::decode_sop2_scalar(op, a, b, a64, b64, w.scc, r, r64, is64)) {
                    w.fail = "SOP2 op " + std::to_string(op);
                    return false;
                }
                if (is64 ? !w.swrite64(sdst, r64) : !w.swrite(sdst, r)) return false;
            } else if (((inst >> 27) & 0x1FU) == 0x18U) {          // ---- SMRD
                const uint32_t op = (inst >> 22) & 0x1FU, sdst = (inst >> 15) & 0x7FU;
                const uint32_t sbase = ((inst >> 9) & 0x3FU) << 1;
                const bool imm = ((inst >> 8) & 1U) != 0;
                const uint32_t off = inst & 0xFFU;
                uint32_t n = 0; bool buf = false;
                switch (op) {
                    case 0: n = 1; break; case 1: n = 2; break; case 2: n = 4; break; case 3: n = 8; break; case 4: n = 16; break;
                    case 8: n = 1; buf = true; break; case 9: n = 2; buf = true; break; case 10: n = 4; buf = true; break;
                    case 11: n = 8; buf = true; break; case 12: n = 16; buf = true; break;
                    case 0x1E: n = 2; break; // S_MEMTIME
                    case 0x1F: n = 0; break; // S_DCACHE_INV
                    default: w.fail = "SMRD op " + std::to_string(op); return false;
                }
                if (!w.sread_ok(sbase) || !w.sread_ok(sbase + 1)) return false;
                uint64_t base = buf ? (static_cast<uint64_t>(w.sval(sbase)) | (static_cast<uint64_t>(w.sval(sbase + 1) & 0xFFFU) << 32))
                                    : (w.sval64(sbase) & 0xFFFFFFFFFFFFULL);
                const uint64_t byte_off = imm ? static_cast<uint64_t>(off) * 4ULL : w.sval(off);
                for (uint32_t d = 0; d < n; ++d) {
                    const uint32_t v = (op == 0x1E) ? 0u : (w.vals ? guest_dword(base + byte_off + d * 4ULL) : 0u);
                    if (!w.swrite(sdst + d, v)) return false;
                }
            } else if (enc6 == 0x32U) {                            // ---- VINTRP
                const uint32_t vdst = (inst >> 18) & 0xFFU, op = (inst >> 16) & 0x3U;
                const uint32_t attr = (inst >> 10) & 0x3FU, chan = (inst >> 8) & 0x3U;
                if (attr >= GCN_PS_MAX_ATTRS) { w.fail = "attribut >= " + std::to_string(GCN_PS_MAX_ATTRS); return false; }
                w.num_attrs = std::max(w.num_attrs, attr + 1);
                if (w.emit && op != 0) {                            // P1 : rien (P2 ecrit le resultat)
                    static const char* ch = "xyzw";
                    w.vset(vdst, "asuint(IN.a" + std::to_string(attr) + "." + ch[chan] + ")");
                }
            } else if (enc6 == 0x34U) {                            // ---- VOP3
                len = 2;
                const uint32_t op = (inst >> 17) & 0x1FFU, vdst = inst & 0xFFU;
                const uint32_t abs_m = (inst >> 8) & 0x7U, clamp = (inst >> 11) & 1U;
                const uint32_t s0 = inst1 & 0x1FFU, s1 = (inst1 >> 9) & 0x1FFU, s2 = (inst1 >> 18) & 0x1FFU;
                const uint32_t omod = (inst1 >> 27) & 0x3U, neg_m = (inst1 >> 29) & 0x7U;
                if (!w.emit && op >= 256) { pc += 8; continue; }
                // Operandes avec modificateurs abs / neg (operations flottantes)
                auto fop = [&](uint32_t s, int i) -> std::string {
                    std::string raw = w.vsrc(s, 0);
                    if (!((abs_m >> i) & 1) && !((neg_m >> i) & 1)) return raw;
                    std::string e = "asfloat(" + raw + ")";
                    if ((abs_m >> i) & 1) e = "abs(" + e + ")";
                    if ((neg_m >> i) & 1) e = "(-" + e + ")";
                    return "asuint(" + e + ")";
                };
                if (op < 256) {                                      // VOPC en VOP3 : resultat -> SGPR (masque)
                    bool is_x = false;
                    const bool is_int_cmp = (op >= 0x80 && op != 0x88 && op != 0x98);
                    const std::string c = cmp_expr(op, is_int_cmp ? w.vsrc(s0, 0) : fop(s0, 0),
                                                   is_int_cmp ? w.vsrc(s1, 0) : fop(s1, 1), is_x);
                    if (c.empty()) { w.fail = "VOP3/VOPC op " + std::to_string(op); return false; }
                    const uint32_t sd = vdst & 0x7F;
                    w.used_mask.insert(sd);
                    w.vector_mask_sgpr.insert(sd);
                    w.vector_mask_sgpr.insert(sd + 1);
                    w.saved_exec.erase(sd);
                    w.line("m" + std::to_string(sd) + " = " + w.ex_and(c) + ";");
                    if (is_x) w.set_exec("m" + std::to_string(sd));
                    pc += 8; continue;
                }
                std::string e;
                const std::string a = fop(s0, 0), b = fop(s1, 1), c = fop(s2, 2);
                const std::string ia = w.vsrc(s0, 0), ib = w.vsrc(s1, 0), ic = w.vsrc(s2, 0);
                bool is_float = true;
                if (op >= 256 && op < 320) {                        // VOP2 en VOP3
                    const uint32_t o2 = op - 256;
                    const bool int_op = (o2 == 0 || (o2 >= 0x09 && o2 <= 0x0C) || (o2 >= 0x11 && o2 <= 0x1E) ||
                                         (o2 >= 0x22 && o2 <= 0x2A) || o2 >= 0x2D);
                    is_float = !int_op;
                    e = vop2_expr(o2, int_op ? ia : a, int_op ? ib : b, w.vreg(vdst), "0u", w.mask_src(s2));
                    if (o2 >= 0x25 && o2 <= 0x2A) is_float = false;
                } else if (op >= 384) {                             // VOP1 en VOP3
                    const uint32_t o1 = op - 384;
                    e = vop1_expr(o1, (o1 >= 0x20 && o1 <= 0x36) ? a : ia);
                    is_float = (o1 >= 0x20 && o1 <= 0x36) || o1 == 5 || o1 == 6 || o1 == 0x0B || (o1 >= 0x11 && o1 <= 0x14);
                } else {
                    e = GcnIsa::vop3_3src_hlsl(op, a, b, c, is_float);
                    if (!e.empty() && !is_float) {
                        e = GcnIsa::vop3_3src_hlsl(op, ia, ib, ic, is_float);
                    }
                }
                if (e.empty()) { w.fail = "VOP3 op " + std::to_string(op); return false; }
                if (is_float && (omod || clamp)) {
                    std::string f = "asfloat(" + e + ")";
                    if (omod == 1) f = "(" + f + " * 2.0f)"; else if (omod == 2) f = "(" + f + " * 4.0f)"; else if (omod == 3) f = "(" + f + " * 0.5f)";
                    if (clamp) f = "saturate(" + f + ")";
                    e = "asuint(" + f + ")";
                }
                w.vset(vdst, e);
            } else if (enc6 == 0x3CU) {                            // ---- MIMG
                len = 2;
                const uint32_t dmask = (inst >> 8) & 0xFU, op = (inst >> 18) & 0x7FU, da = (inst >> 14) & 1U;
                const uint32_t vaddr = inst1 & 0xFFU, vdata = (inst1 >> 8) & 0xFFU;
                const uint32_t srsrc = ((inst1 >> 16) & 0x1FU) << 2, ssamp = ((inst1 >> 21) & 0x1FU) << 2;
                const bool is_load = (op == 0x00 || op == 0x01); // IMAGE_LOAD / IMAGE_LOAD_MIP
                const bool is_resinfo = (op == 0x0E);             // IMAGE_GET_RESINFO
                const bool is_sample = (op >= 0x20 && op <= 0x3F);
                const bool is_gather = (op >= 0x40 && op <= 0x5F);
                if (!(is_load || is_resinfo || is_sample || is_gather)) { w.fail = "MIMG op " + std::to_string(op); return false; }
                const bool is_array = (da != 0);
                if (srsrc + 8 > 104) { w.fail = "srsrc invalide"; return false; }
                GcnPsTexBinding b{};
                for (int d = 0; d < 8; ++d) b.ts_slot[d] = w.cur[srsrc + d];
                const bool no_sampler = is_load || is_resinfo;
                for (int d = 0; d < 4; ++d) b.ss_slot[d] = no_sampler ? -1 : w.cur[ssamp + d];
                b.is_load = no_sampler;
                b.is_array = is_array;
                if (b.ts_slot[0] < 0 || b.ts_slot[1] < 0 || b.ts_slot[2] < 0) { w.fail = "T# non defini"; return false; }
                int ti = -1;
                for (size_t k = 0; k < w.tex.size(); ++k) {
                    if (std::memcmp(w.tex[k].ts_slot, b.ts_slot, sizeof(b.ts_slot)) == 0 &&
                        std::memcmp(w.tex[k].ss_slot, b.ss_slot, sizeof(b.ss_slot)) == 0 &&
                        w.tex[k].is_load == no_sampler && w.tex[k].is_array == is_array) { ti = static_cast<int>(k); break; }
                }
                if (ti >= 0) {
                    b.dim = w.tex[ti].dim;
                } else {
                    if (w.tex.size() >= GCN_PS_MAX_TEX) { w.fail = "plus de 16 textures"; return false; }
                    if (w.vals) {
                        const uint32_t ttype = (w.sval(srsrc + 3) >> 28) & 0xFu;
                        if (ttype == 8u) b.dim = GcnTexDim::Tex1D;
                        else if (ttype == 10u) b.dim = GcnTexDim::Tex3D;
                        else if (ttype == 11u || ttype == 12u || ttype == 13u || ttype == 14u) b.dim = GcnTexDim::Tex2DArray;
                        else if (ttype == 9u) b.dim = GcnTexDim::Tex2D;
                        else b.dim = is_array ? GcnTexDim::Tex2DArray : GcnTexDim::Tex2D;
                    } else if (w.tex.size() < w.tex_dims_hint.size()) {
                        b.dim = w.tex_dims_hint[w.tex.size()];
                    } else {
                        b.dim = is_array ? GcnTexDim::Tex2DArray : GcnTexDim::Tex2D;
                    }
                    w.tex.push_back(b);
                    ti = static_cast<int>(w.tex.size()) - 1;
                }
                if (w.emit) {
                    const std::string T = "T" + std::to_string(ti), SS = "SS" + std::to_string(ti);
                    auto fr = [&](uint32_t i) { return "asfloat(" + w.vreg(vaddr + i) + ")"; };
                    const std::string tv = "t" + std::to_string(step);
                    const std::string swz = "SWZ[" + std::to_string(ti >> 2) + "][" + std::to_string(ti & 3) + "]";
                    static const char* ch = "xyzw";
                    if (is_resinfo) {
                        // IMAGE_GET_RESINFO : largeur, hauteur, profondeur/elements, nombre de mips
                        if (b.dim == GcnTexDim::Tex1D) {
                            w.line("uint " + tv + "w, " + tv + "m; " + T + ".GetDimensions(asuint(" + w.vreg(vaddr) + "), " + tv + "w, " + tv + "m);");
                        } else if (b.dim == GcnTexDim::Tex2D) {
                            w.line("uint " + tv + "w, " + tv + "h, " + tv + "m; " + T + ".GetDimensions(asuint(" + w.vreg(vaddr) + "), " + tv + "w, " + tv + "h, " + tv + "m);");
                        } else {
                            w.line("uint " + tv + "w, " + tv + "h, " + tv + "e, " + tv + "m; " + T + ".GetDimensions(asuint(" + w.vreg(vaddr) + "), " + tv + "w, " + tv + "h, " + tv + "e, " + tv + "m);");
                        }
                        const std::string vals[4] = {
                            tv + "w",
                            (b.dim == GcnTexDim::Tex1D) ? std::string("1u") : (tv + "h"),
                            (b.dim == GcnTexDim::Tex2DArray || b.dim == GcnTexDim::Tex3D) ? (tv + "e") : std::string("1u"),
                            tv + "m"
                        };
                        uint32_t o = 0;
                        for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { w.vset(vdata + o, vals[c]); ++o; }
                    } else if (is_load) {
                        std::string sample;
                        if (b.dim == GcnTexDim::Tex1D) {
                            sample = T + ".Load(int2(asint(" + w.vreg(vaddr) + "), " +
                                     (op == 0x01 ? "asint(" + w.vreg(vaddr + 1) + ")" : std::string("0")) + "))";
                        } else if (b.dim == GcnTexDim::Tex2DArray || b.dim == GcnTexDim::Tex3D) {
                            sample = T + ".Load(int4(asint(" + w.vreg(vaddr) + "), asint(" + w.vreg(vaddr + 1) + "), asint(" + w.vreg(vaddr + 2) + "), " +
                                     (op == 0x01 ? "asint(" + w.vreg(vaddr + 3) + ")" : std::string("0")) + "))";
                        } else {
                            sample = T + ".Load(int3(asint(" + w.vreg(vaddr) + "), asint(" + w.vreg(vaddr + 1) + "), " +
                                     (op == 0x01 ? "asint(" + w.vreg(vaddr + 2) + ")" : std::string("0")) + "))";
                        }
                        w.line("float4 " + tv + " = gcn_swz(" + sample + ", " + swz + ");");
                        uint32_t o = 0;
                        for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { w.vset(vdata + o, "asuint(" + tv + "." + ch[c] + ")"); ++o; }
                    } else {
                        if (is_gather && (b.dim == GcnTexDim::Tex1D || b.dim == GcnTexDim::Tex3D)) {
                            w.fail = "Gather sur 1D/3D non supporte"; return false;
                        }
                        // Echantillonnage generique. Ordre des VGPR d'adresse (ISA SI) :
                        // [offset] [biais] [z de comparaison] [derivees] s [t] [r/slice] [lod | clamp]
                        const uint32_t grp = op & 0x1F;
                        const bool has_o = (grp & 0x10) != 0;
                        const bool has_c = (grp & 0x08) != 0;
                        const uint32_t kind = grp & 0x7;
                        uint32_t a = vaddr;
                        std::string off_expr, bias_expr, ref_expr, ddx, ddy, lod_expr;
                        if (has_o) off_expr = w.vreg(a++);
                        if (kind == 5 || kind == 6) bias_expr = fr(a++ - vaddr);
                        if (has_c) ref_expr = fr(a++ - vaddr);
                        if (kind == 2 || kind == 3) {
                            if (b.dim == GcnTexDim::Tex1D) {
                                ddx = fr(a - vaddr); ddy = fr(a + 1 - vaddr); a += 2;
                            } else if (b.dim == GcnTexDim::Tex3D) {
                                ddx = "float3(" + fr(a - vaddr) + ", " + fr(a + 1 - vaddr) + ", " + fr(a + 2 - vaddr) + ")";
                                ddy = "float3(" + fr(a + 3 - vaddr) + ", " + fr(a + 4 - vaddr) + ", " + fr(a + 5 - vaddr) + ")";
                                a += 6;
                            } else {
                                ddx = "float2(" + fr(a - vaddr) + ", " + fr(a + 1 - vaddr) + ")";
                                ddy = "float2(" + fr(a + 2 - vaddr) + ", " + fr(a + 3 - vaddr) + ")";
                                a += 4;
                            }
                        }
                        std::string uv;
                        if (b.dim == GcnTexDim::Tex1D) {
                            uv = fr(a++ - vaddr);
                            if (has_o) {
                                w.line("uint " + tv + "w; " + T + ".GetDimensions(" + tv + "w);");
                                w.line("float " + tv + "o = float(asint(" + off_expr + " << 26) >> 26) / float(max(" + tv + "w, 1u));");
                                uv = "(" + uv + " + " + tv + "o)";
                            }
                        } else if (b.dim == GcnTexDim::Tex3D) {
                            uv = "float3(" + fr(a - vaddr) + ", " + fr(a + 1 - vaddr) + ", " + fr(a + 2 - vaddr) + ")";
                            a += 3;
                            if (has_o) {
                                w.line("uint " + tv + "w, " + tv + "h, " + tv + "d; " + T + ".GetDimensions(" + tv + "w, " + tv + "h, " + tv + "d);");
                                w.line("float3 " + tv + "o = float3(float(asint(" + off_expr + " << 26) >> 26), float(asint(" + off_expr + " << 18) >> 26), float(asint(" + off_expr + " << 10) >> 26)) / float3(max(" + tv + "w, 1u), max(" + tv + "h, 1u), max(" + tv + "d, 1u));");
                                uv = "(" + uv + " + " + tv + "o)";
                            }
                        } else {
                            uv = "float2(" + fr(a - vaddr) + ", " + fr(a + 1 - vaddr) + ")";
                            a += 2;
                            std::string slice_expr;
                            if (b.dim == GcnTexDim::Tex2DArray) slice_expr = "round(" + fr(a++ - vaddr) + ")";
                            if (has_o) {
                                if (b.dim == GcnTexDim::Tex2DArray) {
                                    w.line("uint " + tv + "w, " + tv + "h, " + tv + "e; " + T + ".GetDimensions(" + tv + "w, " + tv + "h, " + tv + "e);");
                                } else {
                                    w.line("uint " + tv + "w, " + tv + "h; " + T + ".GetDimensions(" + tv + "w, " + tv + "h);");
                                }
                                w.line("float2 " + tv + "o = float2(float(asint(" + off_expr + " << 26) >> 26), float(asint(" + off_expr + " << 18) >> 26)) / float2(max(" + tv + "w, 1u), max(" + tv + "h, 1u));");
                                uv = "(" + uv + " + " + tv + "o)";
                            }
                            if (b.dim == GcnTexDim::Tex2DArray) uv = "float3(" + uv + ", " + slice_expr + ")";
                        }
                        if (kind == 4) lod_expr = fr(a - vaddr);
                        std::string sample;
                        if (is_gather) {
                            int comp = 0;
                            for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { comp = c; break; }
                            static const char* gname[4] = {"GatherRed", "GatherGreen", "GatherBlue", "GatherAlpha"};
                            sample = T + "." + gname[comp] + "(" + SS + ", " + uv + ")";
                        } else if (kind == 2 || kind == 3) sample = T + ".SampleGrad(" + SS + ", " + uv + ", " + ddx + ", " + ddy + ")";
                        else if (kind == 4) sample = T + ".SampleLevel(" + SS + ", " + uv + ", " + lod_expr + ")";
                        else if (kind == 7) sample = T + ".SampleLevel(" + SS + ", " + uv + ", 0.0f)";
                        else if (kind == 5 || kind == 6) sample = T + ".SampleBias(" + SS + ", " + uv + ", clamp(" + bias_expr + ", -15.99f, 15.99f))";
                        else sample = T + ".Sample(" + SS + ", " + uv + ")";
                        if (is_gather) {
                            w.line("float4 " + tv + " = " + sample + ";");
                            if (has_c) {
                                const int ss0 = b.ss_slot[0];
                                const std::string fn = (ss0 >= 0) ? "((" + w.slot_expr(ss0) + " >> 12) & 7u)" : std::string("3u");
                                w.line(tv + " = float4(gcn_cmp(" + ref_expr + ", " + tv + ".x, " + fn + "), gcn_cmp(" + ref_expr + ", " + tv + ".y, " + fn + "), gcn_cmp(" + ref_expr + ", " + tv + ".z, " + fn + "), gcn_cmp(" + ref_expr + ", " + tv + ".w, " + fn + "));");
                            }
                            for (int c = 0; c < 4; ++c) w.vset(vdata + c, "asuint(" + tv + "." + ch[c] + ")");
                        } else {
                            w.line("float4 " + tv + " = gcn_swz(" + sample + ", " + swz + ");");
                            if (has_c) {
                                // Comparaison de profondeur (S#.DEPTH_COMPARE_FUNC) : resultat 0/1 dans .x
                                const int ss0 = b.ss_slot[0];
                                const std::string fn = (ss0 >= 0) ? "((" + w.slot_expr(ss0) + " >> 12) & 7u)" : std::string("3u");
                                w.line(tv + " = gcn_cmp(" + ref_expr + ", " + tv + ".x, " + fn + ").xxxx;");
                            }
                            uint32_t o = 0;
                            for (int c = 0; c < 4; ++c) if (dmask & (1u << c)) { w.vset(vdata + o, "asuint(" + tv + "." + ch[c] + ")"); ++o; }
                        }
                    }
                }
            } else if (enc6 == 0x3EU) {                            // ---- EXP
                len = 2;
                const uint32_t en = inst & 0xFU, target = (inst >> 4) & 0x3FU, compr = (inst >> 10) & 1U;
                if (w.emit && (target == 8 || target == 9)) {
                    // MRTZ (profondeur ecrite par le shader) / export nul (shader de "kill" seul)
                    if (target == 8 && (en & 1u)) {
                        const std::string zv = "asfloat(" + w.vreg(inst1 & 0xFFU) + ")";
                        w.line("oz = " + (w.exec_expr.empty() ? zv : (w.exec_expr + " ? " + zv + " : oz")) + ";");
                        w.has_mrtz = true;
                    }
                    if (!w.exec_expr.empty()) { w.exp_masked = true; w.line("xp = xp || " + w.exec_expr + ";"); }
                    else w.line("xp = true;");
                    w.has_any_exp = true;
                }
                if (w.emit && target <= 7) {
                    w.has_any_exp = true;
                    const std::string mvar = "mrt" + std::to_string(target);
                    if (target > w.max_mrt) w.max_mrt = target;
                    w.line("float4 mprev" + std::to_string(step) + " = " + mvar + ";");
                    const uint32_t v0 = inst1 & 0xFFU, v1 = (inst1 >> 8) & 0xFFU, v2 = (inst1 >> 16) & 0xFFU, v3 = (inst1 >> 24) & 0xFFU;
                    if (compr) {
                        const std::string a = w.vreg(v0), b = w.vreg(v1);
                        const uint32_t fmt = w.cfg.col_format & 0xF;
                        std::string rg = "0.0f, 0.0f", ba = "0.0f, 1.0f";
                        if (fmt == 5) {        // UNORM16
                            if (en & 0x3u) rg = "float(" + a + " & 0xFFFFu) / 65535.0f, float(" + a + " >> 16) / 65535.0f";
                            if (en & 0xCu) ba = "float(" + b + " & 0xFFFFu) / 65535.0f, float(" + b + " >> 16) / 65535.0f";
                        } else if (fmt == 6) { // SNORM16
                            if (en & 0x3u) rg = "clamp(float(asint(" + a + " << 16) >> 16) / 32767.0f, -1.0f, 1.0f), clamp(float(asint(" + a + ") >> 16) / 32767.0f, -1.0f, 1.0f)";
                            if (en & 0xCu) ba = "clamp(float(asint(" + b + " << 16) >> 16) / 32767.0f, -1.0f, 1.0f), clamp(float(asint(" + b + ") >> 16) / 32767.0f, -1.0f, 1.0f)";
                        } else {               // FP16
                            if (en & 0x3u) rg = "f16tof32(" + a + "), f16tof32(" + a + " >> 16)";
                            if (en & 0xCu) ba = "f16tof32(" + b + "), f16tof32(" + b + " >> 16)";
                        }
                        w.line(mvar + " = float4(" + rg + ", " + ba + ");");
                    } else {
                        std::string comps[4] = {"0.0f", "0.0f", "0.0f", "1.0f"};
                        const uint32_t vs[4] = {v0, v1, v2, v3};
                        for (int c = 0; c < 4; ++c) if (en & (1u << c)) comps[c] = "asfloat(" + w.vreg(vs[c]) + ")";
                        w.line(mvar + " = float4(" + comps[0] + ", " + comps[1] + ", " + comps[2] + ", " + comps[3] + ");");
                    }
                    if (!w.exec_expr.empty()) {
                        w.exp_masked = true;
                        w.line(mvar + " = " + w.exec_expr + " ? " + mvar + " : mprev" + std::to_string(step) + ";");
                        w.line("xp = xp || " + w.exec_expr + ";");
                    } else {
                        w.line("xp = true;");
                    }
                    if (target == 0) w.has_mrt0 = true;
                }
            } else if (enc6 == 0x38U || enc6 == 0x3AU) {          // ---- MUBUF / MTBUF
                len = 2;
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
                    else { w.fail = "MUBUF op " + std::to_string(op); return false; }
                }
                if (is_store) { w.fail = "MUBUF/MTBUF store en PS"; return false; }

                const int bidx = w.register_buf(srsrc);
                if (bidx < 0) return false;
                if (w.emit) {
                    const std::string vindex = idxen ? w.vreg(vaddr) : "0u";
                    const std::string voff   = offen ? w.vreg((vaddr + (idxen ? 1u : 0u)) & 0xFFU) : "0u";
                    const std::string s_off  = w.vsrc(soff, 0);
                    const std::string stride_e = "((" + w.vsrc(srsrc + 1, 0) + " >> 16) & 0x3FFFu)";
                    const std::string nrec_e   = w.vsrc(srsrc + 2, 0);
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
                        const std::string r3 = w.vsrc(srsrc + 3, 0);
                        dfmt_e = "((" + r3 + " >> 15) & 0xFu)";
                        nfmt_e = "((" + r3 + " >> 12) & 0x7u)";
                    }
                    const std::string tmp = "pb" + std::to_string(step);
                    w.line("uint4 " + tmp + " = gcn_tbuf_load(PB" + std::to_string(bidx) + ", " + vindex + ", " + nrec_e + ", " + addr_e + ", " + dfmt_e + ", " + nfmt_e + ", " + std::to_string(count) + "u);");
                    static const char* comps[4] = {".x", ".y", ".z", ".w"};
                    for (uint32_t c = 0; c < count && c < 4; ++c) {
                        w.vset((vdata + c) & 0xFFU, tmp + comps[c]);
                    }
                }
            } else if (enc6 == 0x36U) {                            // ---- DS
                w.fail = "LDS (DS)";
                return false;
            } else {
                w.fail = "encodage inconnu 0x" + std::to_string(enc6);
                return false;
            }
        }
        pc += static_cast<uint64_t>(len) * 4ULL;
    }
    if (!w.loops.empty()) { w.fail = "boucle non fermee"; return false; }
    return true;
}

static std::mutex g_prog_mutex;
static std::unordered_map<uint64_t, GcnPsProgram> g_progs;

static uint64_t code_hash(uint64_t pc) {
    uint64_t h = 14695981039346656037ULL;
    for (uint32_t i = 0; i < 4096; ++i) {
        if (!gcn_is_valid_ptr(pc + i * 4ULL, 4)) break;
        const uint32_t wd = *reinterpret_cast<const uint32_t*>(pc + i * 4ULL);
        h = (h ^ wd) * 1099511628211ULL;
        if (wd == 0xBF810000U) break; // S_ENDPGM
    }
    return h;
}

} // namespace

const GcnPsProgram* gcn_get_ps_program(uint64_t pc, const GcnPsConfig& cfg, const uint32_t user_data[16]) {
    if (pc == 0) return nullptr;
    const uint64_t h = code_hash(pc);
    // Decisions des branches scalaires (uniformes) pour ces user data
    std::vector<uint8_t> dec;
    std::vector<GcnTexDim> dims;
    {
        std::vector<uint32_t> tmp(user_data, user_data + 16);
        Walker ew;
        ew.vals = &tmp;
        ew.dec_out = &dec;
        walk(pc, ew);
        for (const auto& t : ew.tex) dims.push_back(t.dim);
    }
    uint64_t dh = 0x84222325CBF29CE4ULL;
    for (uint8_t d : dec) dh = (dh ^ d) * 1099511628211ULL;
    for (GcnTexDim td : dims) dh = (dh ^ static_cast<uint8_t>(td)) * 1099511628211ULL;
    const uint64_t key = h ^ (dec.empty() && dims.empty() ? 0 : dh) ^
                         (static_cast<uint64_t>(cfg.input_addr) * 0x9E3779B97F4A7C15ULL) ^
                         (static_cast<uint64_t>(cfg.input_ena) * 0xBF58476D1CE4E5B9ULL) ^
                         (static_cast<uint64_t>(cfg.col_format & 0xF) << 52) ^ (static_cast<uint64_t>(cfg.flat_mask) << 40);
    std::lock_guard<std::mutex> lk(g_prog_mutex);
    auto it = g_progs.find(key);
    if (it != g_progs.end()) {
        LOG_TRACE(SHADERS, "GCN PS cache hit key=0x%016llX @0x%llX",
                  static_cast<unsigned long long>(key), static_cast<unsigned long long>(pc));
        return &it->second;
    }

    Walker w;
    w.emit = true;
    w.cfg = cfg;
    w.dec_in = &dec;
    w.tex_dims_hint = dims;
    GcnPsProgram prog;
    prog.key = key;
    prog.branch_dec = dec;
    if (!walk(pc, w)) {
        prog.ok = false;
        prog.fail_reason = w.fail;
    } else if (!w.has_mrt0 && !w.has_any_exp) {
        prog.ok = false;
        prog.fail_reason = "aucun export";
    } else {
        std::ostringstream s;
        s << "// PS GCN traduit @0x" << std::hex << pc << " hash=0x" << h << std::dec << "\n";
        s << "cbuffer GcnCB : register(b0) { uint4 S[" << (GCN_PS_MAX_SLOTS / 4) << "]; uint4 SWZ[" << ((GCN_PS_MAX_TEX + 3) / 4) << "]; };\n";
        for (size_t k = 0; k < w.tex.size(); ++k) {
            const char* ttype = "Texture2D";
            if (w.tex[k].dim == GcnTexDim::Tex1D) ttype = "Texture1D";
            else if (w.tex[k].dim == GcnTexDim::Tex2DArray) ttype = "Texture2DArray";
            else if (w.tex[k].dim == GcnTexDim::Tex3D) ttype = "Texture3D";
            s << ttype << " T" << k << " : register(t" << k << ");\n";
            s << "SamplerState SS" << k << " : register(s" << k << ");\n";
        }
        for (size_t k = 0; k < w.bufs.size(); ++k) {
            s << "ByteAddressBuffer PB" << k << " : register(t" << (16 + k) << ");\n";
        }
        s << "struct PSIn {\n    float4 pos : SV_Position;\n";
        for (uint32_t a = 0; a < GCN_PS_MAX_ATTRS; ++a) {
            s << "    " << (((cfg.flat_mask >> a) & 1) ? "nointerpolation " : "") << "float4 a" << a << " : ATTR" << a << ";\n";
        }
        s << "};\n";
        // Swizzle dst_sel du T# (3 bits par canal : 0=0, 1=1, 4..7 = R,G,B,A)
        s << "float gcn_ch(float4 t, uint s) { return s == 0u ? 0.0f : (s == 1u ? 1.0f : (s == 4u ? t.x : (s == 5u ? t.y : (s == 6u ? t.z : (s == 7u ? t.w : 1.0f))))); }\n";
        s << "float4 gcn_swz(float4 t, uint d) { if (d == 0u) return t; return float4(gcn_ch(t, d & 7u), gcn_ch(t, (d >> 3) & 7u), gcn_ch(t, (d >> 6) & 7u), gcn_ch(t, (d >> 9) & 7u)); }\n";
        s << "float gcn_cmp(float r, float v, uint f) { bool b = (f == 1u) ? (r < v) : (f == 2u) ? (r == v) : (f == 3u) ? (r <= v) : (f == 4u) ? (r > v) : (f == 5u) ? (r != v) : (f == 6u) ? (r >= v) : (f == 7u); return b ? 1.0f : 0.0f; }\n";
        s << "bool gcn_class(uint v, uint m) { float f = asfloat(v); bool r = false;\n"
             "  if (f != f) r = r || ((m & 3u) != 0u);\n"
             "  else if (isinf(f)) r = r || ((m & (f < 0 ? 4u : 512u)) != 0u);\n"
             "  else if (f == 0.0f) r = r || ((m & ((v >> 31) != 0u ? 32u : 64u)) != 0u);\n"
             "  else r = r || ((m & (f < 0 ? 8u : 256u)) != 0u);\n"
             "  return r; }\n";
        s << GcnIsa::cube_hlsl_helpers();
        if (!w.bufs.empty()) s << GcnIsa::tbuf_load_hlsl_helper();
        const uint32_t ps_in_mask = cfg.input_addr | cfg.input_ena;
        const bool need_front_face = ((ps_in_mask & (1u << 12)) != 0u);
        const char* ff_param = need_front_face ? ", bool front_face : SV_IsFrontFace" : "";
        const bool multi_out = w.has_mrtz || w.max_mrt > 0;
        if (multi_out) {
            s << "struct PSOut {\n";
            for (uint32_t m = 0; m <= w.max_mrt; ++m) {
                s << "    float4 c" << m << " : SV_Target" << m << ";\n";
            }
            if (w.has_mrtz) s << "    float z : SV_Depth;\n";
            s << "};\nPSOut PSMain(PSIn IN" << ff_param << ") {\n";
        } else {
            s << "float4 PSMain(PSIn IN" << ff_param << ") : SV_Target {\n";
        }
        for (uint32_t v : w.used_vgpr) s << "    uint r" << v << " = 0u;\n";
        for (uint32_t m : w.used_mask) s << "    bool m" << m << " = false;\n";
        for (uint32_t sv : w.used_svec) s << "    uint sv" << sv << " = 0u;\n";
        for (int e = 0; e < w.evar; ++e) s << "    bool e" << e << " = true;\n";
        for (uint32_t m = 0; m <= w.max_mrt; ++m) {
            s << "    float4 mrt" << m << " = float4(0.0f, 0.0f, 0.0f, 1.0f);\n";
        }
        s << "    bool xp = false;\n    float oz = IN.pos.z;\n";
        // VGPR d'entree (SPI_PS_INPUT_ADDR / SPI_PS_INPUT_ENA) : barycentriques puis position ecran / face
        {
            uint32_t vg = 0;
            static const uint32_t sizes[16] = {2, 2, 2, 3, 2, 2, 2, 1, 1, 1, 1, 1, 1, 1, 1, 1};
            for (uint32_t bit = 0; bit < 16; ++bit) {
                if (!((ps_in_mask >> bit) & 1u)) continue;
                const char* comp = nullptr;
                if (bit == 8) comp = "IN.pos.x"; else if (bit == 9) comp = "IN.pos.y";
                else if (bit == 10) comp = "IN.pos.z"; else if (bit == 11) comp = "IN.pos.w";
                if (comp && w.used_vgpr.count(vg)) s << "    r" << vg << " = asuint(" << comp << ");\n";
                if (bit == 12 && w.used_vgpr.count(vg)) s << "    r" << vg << " = (front_face ? 1u : 0u);\n";
                vg += sizes[bit];
            }
        }
        s << w.body.str();
        if (w.exp_masked) s << "    if (!xp) discard;\n";
        if (multi_out) {
            s << "    PSOut o;\n";
            for (uint32_t m = 0; m <= w.max_mrt; ++m) s << "    o.c" << m << " = mrt" << m << ";\n";
            if (w.has_mrtz) s << "    o.z = saturate(oz);\n";
            s << "    return o;\n}\n";
        } else {
            s << "    return mrt0;\n}\n";
        }
        prog.exports_color = w.has_mrt0;
        prog.ok = true;
        prog.hlsl = s.str();
        prog.num_slots = w.nslots;
        prog.num_attrs = w.num_attrs;
        prog.tex = w.tex;
        prog.bufs = w.bufs;
    }
    if (!prog.ok) {
        OrbisLog::log_unimplemented("GCN_INST", prog.fail_reason.c_str(), "GCN PS translation failed");
        LOG_WARN(SHADERS, "GCN PS refuse @0x%llX key=0x%016llX: %s",
                 static_cast<unsigned long long>(pc),
                 static_cast<unsigned long long>(key),
                 prog.fail_reason.c_str());
    } else {
        LOG_DEBUG(SHADERS, "GCN PS traduit @0x%llX key=0x%016llX hash=0x%016llX tex=%llu attrs=%u slots=%u",
                  static_cast<unsigned long long>(pc),
                  static_cast<unsigned long long>(key),
                  static_cast<unsigned long long>(h),
                  static_cast<unsigned long long>(prog.tex.size()),
                  prog.num_attrs, prog.num_slots);
    }
    if (std::getenv("ORBIS_GCN_DEBUG")) {
        std::ostringstream cs;
        for (uint32_t i = 0; i < 64 && gcn_is_valid_ptr(pc + i * 4ULL, 4); ++i) {
            const uint32_t wd = *reinterpret_cast<const uint32_t*>(pc + i * 4ULL);
            cs << " " << std::hex << wd;
            if (wd == 0xBF810000U) break;
        }
        LOG_DEBUG(SHADERS, "[GCN_CODE] @0x%llX:%s", static_cast<unsigned long long>(pc), cs.str().c_str());
    }
    if (prog.ok && std::getenv("ORBIS_GCN_DEBUG")) {
        std::ofstream hf("gcn_ps_all.hlsl", std::ios::app);
        hf << "//==== key=0x" << std::hex << key << std::dec << "\n" << prog.hlsl << "\n";
    }
    auto res = g_progs.emplace(key, std::move(prog));
    return &res.first->second;
}

bool gcn_ps_eval_scalars(const GcnPsProgram& prog, uint64_t pc, const uint32_t user_data[16],
                         std::vector<uint32_t>& slots) {
    if (!prog.ok) return false;
    slots.assign(user_data, user_data + 16);
    Walker w;
    w.emit = false;
    w.vals = &slots;
    std::vector<uint8_t> dec;
    w.dec_out = &dec;
    if (!walk(pc, w)) return false;
    if (dec != prog.branch_dec) return false;
    return slots.size() == prog.num_slots;
}

} // namespace Kernel
