#include "kernel/profiler.h"
#include "kernel/syscalls.h"
#include "loader/loader.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace Kernel {

#ifdef _WIN32

static std::string describe_address(uint64_t addr, uint64_t& out_off) {
    out_off = addr;
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(addr), &mod) && mod) {
        char path[MAX_PATH] = {};
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* base = std::strrchr(path, '\\');
        out_off = addr - reinterpret_cast<uint64_t>(mod);
        return base ? base + 1 : path;
    }
    if (auto* mgr = SyscallManager::instance()) {
        if (auto* ld = mgr->get_module_loader()) {
            if (const auto* m = ld->find_module_by_addr(addr)) {
                out_off = addr - m->base_address;
                return "[guest] " + m->name;
            }
        }
    }
    return "[inconnu]";
}

static void profiler_thread(double seconds) {
    const DWORD self_tid = GetCurrentThreadId();
    const DWORD pid = GetCurrentProcessId();
    std::unordered_map<DWORD, HANDLE> threads;
    std::unordered_map<uint64_t, uint32_t> rip_hits;      // RIP arrondi a 16 octets
    std::unordered_map<DWORD, uint32_t> thread_hits;
    uint64_t total = 0;

    auto refresh_threads = [&]() {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) return;
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == pid && te.th32ThreadID != self_tid &&
                    threads.find(te.th32ThreadID) == threads.end()) {
                    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION,
                                          FALSE, te.th32ThreadID);
                    if (h) threads[te.th32ThreadID] = h;
                }
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    };

    const auto t_end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    auto next_refresh = std::chrono::steady_clock::now();
    std::vector<std::pair<DWORD, uint64_t>> batch;
    while (std::chrono::steady_clock::now() < t_end) {
        if (std::chrono::steady_clock::now() >= next_refresh) {
            refresh_threads();
            next_refresh = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        }
        batch.clear();
        for (auto it = threads.begin(); it != threads.end();) {
            // Aucune allocation pendant que le thread cible est suspendu (il peut tenir le verrou du tas)
            if (SuspendThread(it->second) == static_cast<DWORD>(-1)) {
                CloseHandle(it->second);
                it = threads.erase(it);
                continue;
            }
            CONTEXT ctx{};
            ctx.ContextFlags = CONTEXT_CONTROL;
            BOOL ok = GetThreadContext(it->second, &ctx);
            ResumeThread(it->second);
            if (ok) batch.emplace_back(it->first, ctx.Rip);
            ++it;
        }
        for (const auto& [tid, rip] : batch) {
            // Ignorer les threads endormis dans le noyau (NtWait*, Sleep) : on cherche le CPU actif
            rip_hits[rip & ~0xFULL]++;
            thread_hits[tid]++;
            ++total;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (auto& kv : threads) CloseHandle(kv.second);

    // Agregation par module
    std::unordered_map<std::string, uint64_t> mod_hits;
    struct Row { std::string mod; uint64_t off; uint32_t hits; };
    std::vector<Row> rows;
    rows.reserve(rip_hits.size());
    for (const auto& [rip, hits] : rip_hits) {
        uint64_t off = 0;
        std::string m = describe_address(rip, off);
        mod_hits[m] += hits;
        rows.push_back({m, off, hits});
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.hits > b.hits; });
    std::vector<std::pair<std::string, uint64_t>> mods(mod_hits.begin(), mod_hits.end());
    std::sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) { return a.second > b.second; });

    std::cout << "\n=============== PROFIL (" << total << " echantillons, " << seconds << " s) ===============\n";
    std::cout << "--- Par module ---\n";
    for (size_t i = 0; i < mods.size() && i < 25; ++i) {
        std::cout << "  " << (mods[i].second * 1000 / std::max<uint64_t>(total, 1)) / 10.0 << "%  " << mods[i].first << "\n";
    }
    std::cout << "--- Adresses les plus chaudes ---\n";
    for (size_t i = 0; i < rows.size() && i < 200; ++i) {
        std::cout << "  PROF " << rows[i].hits << " " << rows[i].mod << "+0x" << std::hex << rows[i].off << std::dec << "\n";
    }
    std::cout << "==========================================================\n";
    std::cout.flush();
}

void start_sampling_profiler_if_requested() {
    const char* env = std::getenv("ORBIS_PROFILE");
    if (!env || !*env) return;
    double seconds = std::atof(env);
    if (seconds <= 0.0) seconds = 10.0;
    std::cout << "[Profiler] Echantillonnage actif pendant " << seconds << " s.\n";
    std::thread(profiler_thread, seconds).detach();
}

#else
void start_sampling_profiler_if_requested() {}
#endif

} // namespace Kernel
