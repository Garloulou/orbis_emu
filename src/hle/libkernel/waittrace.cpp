// Trace des attentes bloquantes des threads invites (diagnostic des blocages)
#include "hle/hle_internal.h"
#include "gpu/gcn/gcn_vm.h"
#include "common/log.h"
#include <map>

namespace Kernel {

namespace {
struct WaitEntry { const char* what; uint64_t obj; uint64_t ret; std::chrono::steady_clock::time_point t0; uint64_t bt[8]{}; };
std::mutex g_wt_mtx;
std::unordered_map<DWORD, WaitEntry> g_waits;
struct TickEntry { const char* what; uint64_t ret; uint64_t count; uint64_t bt[8]; };
std::map<std::pair<DWORD, const char*>, TickEntry> g_ticks;
struct WaitSum { uint64_t total_us = 0; uint64_t n = 0; uint64_t obj = 0; };
std::map<std::pair<const char*, uint64_t>, WaitSum> g_wsum; // (quoi, ret) -> temps total attendu
bool wt_enabled() {
    static const bool on = [] {
        const bool env_on = std::getenv("ORBIS_TRACE_WAIT") != nullptr;
        const uint32_t dl_s = OrbisLog::config().deadlock_timeout_s;
        if (!env_on && dl_s == 0) return false;
        // ORBIS_WATCH=adresse_hex : journalise chaque changement du dword (horodatage [TL])
        if (const char* wa = std::getenv("ORBIS_WATCH")) {
            const uint64_t addr = std::strtoull(wa, nullptr, 16);
            std::thread([addr] {
                const auto t0 = std::chrono::steady_clock::now();
                uint32_t last = 0xFFFFFFFFu;
                for (;;) {
                    if (gcn_is_valid_ptr(addr, 4)) {
                        const uint32_t v = *reinterpret_cast<volatile const uint32_t*>(addr);
                        if (v != last) {
                            std::cout << "[TL] " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count()
                                      << " WATCH 0x" << std::hex << addr << " = " << std::dec << v << "\n";
                            last = v;
                        }
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(200));
                }
            }).detach();
        }
        std::thread([] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::seconds(5));
                // ORBIS_PEEK=adr:taille,... : copie de la memoire invitee (desassemblage hors ligne)
                if (const char* pk = std::getenv("ORBIS_PEEK")) {
                    std::string spec(pk);
                    size_t pos = 0;
                    while (pos < spec.size()) {
                        size_t comma = spec.find(',', pos);
                        std::string item = spec.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
                        pos = (comma == std::string::npos) ? spec.size() : comma + 1;
                        const size_t colon = item.find(':');
                        if (colon == std::string::npos) continue;
                        const uint64_t a = std::strtoull(item.c_str(), nullptr, 16);
                        const uint64_t n = std::strtoull(item.c_str() + colon + 1, nullptr, 16);
                        FILE* fp = std::fopen(("peek_" + item.substr(0, colon) + ".bin").c_str(), "wb");
                        if (!fp) continue;
                        for (uint64_t o = 0; o < n; o += 16) {
                            MEMORY_BASIC_INFORMATION mbi{};
                            if (!VirtualQuery(reinterpret_cast<void*>(a + o), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
                                (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) break;
                            std::fwrite(reinterpret_cast<const void*>(a + o), 1, 16, fp);
                        }
                        std::fclose(fp);
                    }
                }
                std::lock_guard<std::mutex> lk(g_wt_mtx);
                const auto now = std::chrono::steady_clock::now();
                const int64_t dl_ms = static_cast<int64_t>(std::max<uint32_t>(2, OrbisLog::config().deadlock_timeout_s)) * 1000LL;
                size_t stuck_count = 0;
                for (const auto& [tid, e] : g_waits) {
                    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - e.t0).count();
                    if (ms >= dl_ms) ++stuck_count;
                }
                if (stuck_count > 0) {
                    LOG_WARN(KERNEL, "Blocage potentiel detecte: %llu thread(s) en attente > %lld ms (total=%llu)",
                             static_cast<unsigned long long>(stuck_count), static_cast<long long>(dl_ms),
                             static_cast<unsigned long long>(g_waits.size()));
                    for (const auto& [tid, e] : g_waits) {
                        const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - e.t0).count();
                        LOG_WARN(KERNEL, "  tid=%lu wait=%s obj=0x%llX ret=0x%llX duree=%lld ms pile=[%llX %llX %llX %llX %llX %llX]",
                                 static_cast<unsigned long>(tid), e.what,
                                 static_cast<unsigned long long>(e.obj),
                                 static_cast<unsigned long long>(e.ret),
                                 static_cast<long long>(ms),
                                 static_cast<unsigned long long>(e.bt[0]),
                                 static_cast<unsigned long long>(e.bt[1]),
                                 static_cast<unsigned long long>(e.bt[2]),
                                 static_cast<unsigned long long>(e.bt[3]),
                                 static_cast<unsigned long long>(e.bt[4]),
                                 static_cast<unsigned long long>(e.bt[5]));
                    }
                }
                for (auto& [key, e] : g_ticks) {
                    const DWORD tid = key.first;
                    if (e.count == 0) {
                        continue;
                    }
                    std::cout << "[WAIT_TRACE] tid=" << tid << " BOUCLE " << e.what << " x" << e.count
                              << " ret=0x" << std::hex << e.ret << " pile:";
                    for (uint64_t a : e.bt) if (a) std::cout << " 0x" << a;
                    std::cout << std::dec << "\n";
                    e.count = 0;
                }
                for (auto& [k, ws] : g_wsum) {
                    if (ws.total_us >= 200000) {
                        std::cout << "[WAIT_TRACE] CUMUL " << k.first << " ret=0x" << std::hex << k.second << " obj=0x" << ws.obj << std::dec
                                  << " " << ws.total_us / 1000 << " ms en " << ws.n << " attentes\n";
                    }
                    ws = WaitSum{};
                }
                std::cout.flush();
            }
        }).detach();
        return true;
    }();
    return on;
}
} // namespace

WaitTraceScope::WaitTraceScope(const char* what, uint64_t obj, uint64_t ret, const uint64_t* guest_stack) : on(wt_enabled()) {
    if (on) wait_trace_begin(what, obj, ret, guest_stack);
}
void wait_trace_begin(const char* what, uint64_t obj, uint64_t ret, const uint64_t* gs) {
    WaitEntry we{what, obj, ret, std::chrono::steady_clock::now(), {}};
    if (gs) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(gs, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            const uint64_t end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
            const int lim = static_cast<int>(std::min<uint64_t>(256, (end - reinterpret_cast<uint64_t>(gs)) / 8));
            int n = 0;
            for (int i = 0; i < lim && n < 8; ++i) {
                const uint64_t v = gs[i];
                if (v >= 0x400000 && v < 0x10000000) we.bt[n++] = v;
            }
        }
    }
    std::lock_guard<std::mutex> lk(g_wt_mtx);
    g_waits.emplace(GetCurrentThreadId(), we);
}
void wait_trace_tick(const char* what, uint64_t ret, const uint64_t* gs) {
    if (!wt_enabled()) return;
    std::lock_guard<std::mutex> lk(g_wt_mtx);
    {
        static const auto t_start = std::chrono::steady_clock::now();
        const char c0 = what[0];
        static const bool s_tl = []() { const char* e = std::getenv("ORBIS_TRACE_WAIT"); return e && *e == '1'; }();
        if (s_tl && ((c0 == 'S' && std::strncmp(what, "Submit", 6) == 0) || std::strcmp(what, "SetEventFlag") == 0 || std::strcmp(what, "SignalSema") == 0)) {
            std::cout << "[TL] " << std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t_start).count()
                      << " tid=" << GetCurrentThreadId() << " " << what << " ret=0x" << std::hex << ret << std::dec << "\n";
        }
    }
    auto& e = g_ticks[{GetCurrentThreadId(), what}];
    e.what = what; e.ret = ret; ++e.count;
    // Diagnostic P.T. : objet compteur de taches attendu en boucle (adresse de retour 0xa6d97a)
    if (std::getenv("ORBIS_PT_JOBDBG") && (e.count % 400) == 1) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (VirtualQuery(gs, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
            const uint64_t end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
            const int lim = static_cast<int>(std::min<uint64_t>(128, (end - reinterpret_cast<uint64_t>(gs)) / 8));
            for (int i = 2; i < lim; ++i) {
                if (gs[i] == 0xa6d97aULL) {
                    const uint64_t obj = gs[i - 2];
                    std::cout << "[JOBDBG] objet=0x" << std::hex << obj;
                    if (gcn_is_valid_ptr(obj, 0x40)) {
                        const uint32_t* w = reinterpret_cast<const uint32_t*>(obj);
                        for (int k = 0; k < 16; ++k) std::cout << " " << w[k];
                    }
                    std::cout << std::dec << "\n";
                    break;
                }
            }
        }
    }
    if ((e.count & 1023) == 1) {
        // Pseudo pile : valeurs de la pile invitee qui ressemblent a des adresses de code de l'eboot
        int n = 0;
        int lim = 0;
        {
            MEMORY_BASIC_INFORMATION mbi{};
            if (VirtualQuery(gs, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT) {
                const uint64_t end = reinterpret_cast<uint64_t>(mbi.BaseAddress) + mbi.RegionSize;
                lim = static_cast<int>(std::min<uint64_t>(256, (end - reinterpret_cast<uint64_t>(gs)) / 8));
            }
        }
        for (int i = 0; i < lim && n < 8; ++i) {
            const uint64_t v = gs[i];
            if (v >= 0x400000 && v < 0x4000000) e.bt[n++] = v;
        }
        for (; n < 8; ++n) e.bt[n] = 0;
    }
}
void wait_trace_end() {
    std::lock_guard<std::mutex> lk(g_wt_mtx);
    auto it = g_waits.find(GetCurrentThreadId());
    if (it != g_waits.end()) {
        auto& ws = g_wsum[{it->second.what, it->second.ret}];
        ws.total_us += std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - it->second.t0).count();
        ++ws.n; ws.obj = it->second.obj;
        const auto dur = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - it->second.t0).count();
        if (dur >= 200) {
            static const auto t_start2 = std::chrono::steady_clock::now();
            std::cout << "[TL] fin attente " << it->second.what << " obj=0x" << std::hex << it->second.obj << " ret=0x" << it->second.ret << std::dec
                      << " duree=" << dur << "ms tid=" << GetCurrentThreadId() << "\n";
            (void)t_start2;
        }
        g_waits.erase(it);
    }
}

} // namespace Kernel
