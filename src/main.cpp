#include "common/log.h"
#include "common/session_info.h"
#include "core/memory.h"
#include "core/syscalls.h"
#include "common/profiler.h"
#include "common/discord_rpc.h"
#include "common/emu_config.h"
#include "gpu/render_backend.h"
#include "loader/loader.h"
#include <iostream>
#include <fstream>
#include <iomanip>
#include <vector>
#include <cstring>
#include <cstdio>
#include <chrono>
#include <filesystem>
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <mutex>
#include <string>

// Flux fichier global dans le dossier de la ROM chargee
static std::ofstream g_log_file;

// Duplique std::cout et std::cerr vers la console ET vers le fichier .log
// Thread-safe : chaque thread accumule sa ligne dans un tampon local, puis la ligne complete
// est ecrite d'un bloc sous un verrou global (avant : caracteres de plusieurs threads entrelaces).
static std::mutex g_log_mutex;

class TeeStreambuf : public std::streambuf {
public:
    TeeStreambuf(std::streambuf* console_buf, std::streambuf* file_buf, int slot)
        : console_buf_(console_buf), file_buf_(file_buf), slot_(slot) {}

protected:
    int overflow(int c) override {
        if (c == EOF) return !EOF;
        std::string& line = line_buffer();
        line.push_back(static_cast<char>(c));
        if (c == '\n' || line.size() >= 4096) emit(line);
        return c;
    }

    std::streamsize xsputn(const char* s, std::streamsize n) override {
        std::string& line = line_buffer();
        for (std::streamsize i = 0; i < n; ++i) {
            line.push_back(s[i]);
            if (s[i] == '\n' || line.size() >= 4096) emit(line);
        }
        return n;
    }

    // std::unitbuf appelle sync() apres chaque << : on ne vide que les lignes completes,
    // sinon les fragments de plusieurs threads se melangent a nouveau.
    int sync() override { return 0; }

private:
    std::string& line_buffer() {
        static thread_local std::string s_lines[2];
        return s_lines[slot_ & 1];
    }
    void emit(std::string& line) {
        if (OrbisLog::g_initialized.load(std::memory_order_acquire)) {
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
            if (!line.empty()) {
                OrbisLog::write_raw(OrbisLog::Comp::EMU,
                                    slot_ == 1 ? OrbisLog::Level::ERR : OrbisLog::Level::INFO,
                                    line.data(), line.size());
            }
            line.clear();
            return;
        }
        std::lock_guard<std::mutex> lk(g_log_mutex);
        if (console_buf_) {
            console_buf_->sputn(line.data(), static_cast<std::streamsize>(line.size()));
            console_buf_->pubsync();
        }
        if (file_buf_) {
            file_buf_->sputn(line.data(), static_cast<std::streamsize>(line.size()));
            file_buf_->pubsync(); // Flush immediat a chaque ligne (anti-perte sur crash)
        }
        line.clear();
    }

    std::streambuf* console_buf_;
    std::streambuf* file_buf_;
    int slot_;
};

#define MAIN_LOG_INFO(tag, msg) \
    std::cout << "[" << tag << "] " << msg << "\n"

#define MAIN_LOG_HEX(tag, label, val) \
    std::cout << "[" << tag << "] " << label << " : 0x" << std::hex << (val) << std::dec << "\n"

#define MAIN_LOG_ERR(tag, msg) \
    std::cerr << "[" << tag << "][ERREUR] " << msg << "\n"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mmsystem.h>
#include <atomic>

std::atomic<uint64_t> g_veh_fs_restore_count{0};

static std::atomic<bool> g_in_crash_dump{false};

static bool rip_in_host_module(uint64_t rip) {
    HMODULE m = nullptr;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                              reinterpret_cast<LPCSTR>(rip), &m) && m;
}

// from_veh = true : appele en "first chance" par le Vectored Exception Handler.
// from_veh = false : filtre des exceptions non gerees (dernier recours).
static LONG crash_handler_impl(EXCEPTION_POINTERS* ep, bool from_veh) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;

    // Laisser passer silencieusement les exceptions C++ (MSVC/MinGW), SetThreadName (0x406D1388) et logs de debug Windows
    if (code == 0xE06D7363 || code == 0x20474343 || code == 0x21474343 ||
        code == 0xE0474343 || code == 0x40010006 || code == 0x4001000A || code == 0x406D1388) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    if (code == EXCEPTION_STACK_OVERFLOW) {
        char buf[512];
        int n = std::snprintf(buf, sizeof(buf),
            "[VEH] STACK OVERFLOW TID=%lu RIP=0x%llX RSP=0x%llX RBP=0x%llX\n",
            static_cast<unsigned long>(GetCurrentThreadId()),
            static_cast<unsigned long long>(ep->ContextRecord->Rip),
            static_cast<unsigned long long>(ep->ContextRecord->Rsp),
            static_cast<unsigned long long>(ep->ContextRecord->Rbp));
        if (n > 0) {
            DWORD written = 0;
            WriteFile(GetStdHandle(STD_ERROR_HANDLE), buf, static_cast<DWORD>(n), &written, nullptr);
        }
    }
    // Restauration rapide et silencieuse de FS_BASE (aucune E/S ici)
    if (code == EXCEPTION_ACCESS_VIOLATION) {
        uintptr_t target_tcb = Kernel::t_tcb_addr ? Kernel::t_tcb_addr : Kernel::g_main_tcb_addr;
        if (target_tcb != 0 && Kernel::get_current_fs_base() == 0) {
            // Windows peut remettre FS_BASE a 0 a chaque changement de contexte, y compris
            // entre l'ecriture et la verification : on reessaie au lieu de declarer un crash
            // (crashs aleatoires sur "mov rax, fs:[0]" dans les threads du jeu).
            for (int attempt = 0; attempt < 64; ++attempt) {
                Kernel::set_current_fs_base(target_tcb);
                if (Kernel::get_current_fs_base() == target_tcb) {
                    g_veh_fs_restore_count.fetch_add(1, std::memory_order_relaxed);
                    return EXCEPTION_CONTINUE_EXECUTION;
                }
            }
        }
    }

    // Émulation SSE4a (AMD Jaguar PS4) : INSERTQ (F2 0F 78 modrm ib ib) & EXTRQ (66 0F 78 modrm ib ib)
    if (code == EXCEPTION_ILLEGAL_INSTRUCTION) {
        const uint8_t* ip = reinterpret_cast<const uint8_t*>(ep->ContextRecord->Rip);
        if ((ip[0] == 0xF2 || ip[0] == 0x66) && ip[1] == 0x0F && ip[2] == 0x78 && ((ip[3] & 0xC0) == 0xC0)) {
            M128A* xmms = &ep->ContextRecord->Xmm0;
            uint8_t modrm = ip[3];
            uint8_t dst_reg = (modrm >> 3) & 7;
            uint8_t src_reg = modrm & 7;
            uint8_t len = ip[4] & 0x3F;
            uint8_t idx = ip[5] & 0x3F;
            uint64_t mask = (len == 0) ? ~0ULL : ((1ULL << len) - 1ULL);
            if (ip[0] == 0xF2) { // INSERTQ xmm_dst, xmm_src, len, idx
                uint64_t dst_lo = xmms[dst_reg].Low;
                uint64_t src_lo = xmms[src_reg].Low & mask;
                dst_lo = (dst_lo & ~(mask << idx)) | (src_lo << idx);
                xmms[dst_reg].Low = dst_lo;
            } else { // EXTRQ xmm_dst, len, idx (src_reg == dst_reg)
                uint64_t dst_lo = xmms[src_reg].Low;
                xmms[src_reg].Low = (dst_lo >> idx) & mask;
            }
            LOG_TRACE(CPU, "Emulated %s RIP=0x%llX dst=xmm%u src=xmm%u len=%u idx=%u",
                      (ip[0] == 0xF2) ? "INSERTQ" : "EXTRQ",
                      static_cast<unsigned long long>(ep->ContextRecord->Rip),
                      dst_reg, src_reg, len, idx);
            ep->ContextRecord->Rip += 6;
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }

    // Watchpoint PAGE_GUARD
    if (code == STATUS_GUARD_PAGE_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        const uint64_t fault_addr = ep->ExceptionRecord->ExceptionInformation[1];
        const bool is_write = ep->ExceptionRecord->ExceptionInformation[0] == 1;
        LOG_WARN(MEMORY, "Watchpoint %s a 0x%llX depuis RIP=0x%llX",
                 is_write ? "WRITE" : "READ",
                 static_cast<unsigned long long>(fault_addr),
                 static_cast<unsigned long long>(ep->ContextRecord->Rip));
        return EXCEPTION_CONTINUE_EXECUTION;
    }

    // Exception dans le code hote (ntdll, d3d11, emulateur...) vue en "first chance" : elle peut
    // etre geree normalement par le SEH de la DLL. On la laisse passer ; si personne ne la gere,
    // le filtre non gere (from_veh=false) l'affichera. Evite les faux crashs et les boucles du VEH.
    if (from_veh && rip_in_host_module(ep->ContextRecord->Rip)) {
        // Diagnostic : ORBIS_CRASH_HOST=1 journalise les violations d'acces dans l'emulateur
        // (pile hote, offsets dans orbis_emu.exe a passer a addr2line).
        static const bool s_host = std::getenv("ORBIS_CRASH_HOST") != nullptr;
        if (s_host && code == EXCEPTION_ACCESS_VIOLATION) {
            const uintptr_t exe = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            CONTEXT uc = *ep->ContextRecord;
            std::cerr << "[CRASH HOTE] acces 0x" << std::hex << ep->ExceptionRecord->ExceptionInformation[1] << " pile :";
            for (int fr = 0; fr < 16 && uc.Rip; ++fr) {
                DWORD64 img = 0;
                PRUNTIME_FUNCTION rf = RtlLookupFunctionEntry(uc.Rip, &img, nullptr);
                std::cerr << " " << (img == exe ? "exe+0x" : "0x") << (img == exe ? uc.Rip - exe : uc.Rip);
                if (!rf) break;
                PVOID hd = nullptr; DWORD64 ef = 0;
                RtlVirtualUnwind(UNW_FLAG_NHANDLER, img, uc.Rip, rf, &uc, &hd, &ef, nullptr);
            }
            std::cerr << std::dec << "\n";
            std::cerr.flush();
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }
    // Anti-reentrance : un crash pendant le dump (tas corrompu, ex: 0xc0000374) bouclait a l'infini.
    if (g_in_crash_dump.exchange(true)) {
        TerminateProcess(GetCurrentProcess(), 0xDEAD);
        return EXCEPTION_CONTINUE_SEARCH;
    }

    // Ecrit a la fois dans la console et dans <rom>.log grace a TeeStreambuf
    std::cerr << "\n=================== CRASH DETECTE ===================\n";
    std::cerr << "  Code Exception   : 0x" << std::hex << code << std::dec << "\n";
    std::cerr << "  Adresse RIP      : 0x" << std::hex << ep->ContextRecord->Rip << std::dec;
    if (Kernel::SyscallManager::instance() && Kernel::SyscallManager::instance()->get_module_loader()) {
        if (const auto* m = Kernel::SyscallManager::instance()->get_module_loader()->find_module_by_addr(ep->ContextRecord->Rip)) {
            std::cerr << " (" << m->name << "+0x" << std::hex << (ep->ContextRecord->Rip - m->base_address) << std::dec << ")";
        }
    }
    {
        HMODULE host_mod = nullptr;
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCSTR>(ep->ContextRecord->Rip), &host_mod) && host_mod) {
            char mod_path[MAX_PATH] = {};
            GetModuleFileNameA(host_mod, mod_path, MAX_PATH);
            std::cerr << " [host: " << mod_path << "+0x" << std::hex
                      << (ep->ContextRecord->Rip - reinterpret_cast<uintptr_t>(host_mod)) << std::dec << "]";
        }
    }
    std::cerr << "\n";
    MEMORY_BASIC_INFORMATION mbi_rip{};
    if (ep->ContextRecord->Rip >= 0x10000 &&
        VirtualQuery(reinterpret_cast<const void*>(ep->ContextRecord->Rip - 16), &mbi_rip, sizeof(mbi_rip)) &&
        mbi_rip.State == MEM_COMMIT) {
        const uint8_t* ip = reinterpret_cast<const uint8_t*>(ep->ContextRecord->Rip);
        if (std::getenv("ORBIS_CRASH_CODE")) {
            std::cerr << "  CODE RIP-96 (" << std::hex << (ep->ContextRecord->Rip - 96) << "): ";
            for (int k = -96; k < 32; ++k) std::cerr << std::setw(2) << std::setfill('0') << (int)ip[k];
            std::cerr << std::dec << "\n";
            const uint64_t regs[3] = {ep->ContextRecord->Rdi, ep->ContextRecord->Rsi, ep->ContextRecord->Rdx};
            const char* rn[3] = {"RDI", "RSI", "RDX"};
            for (int r = 0; r < 3; ++r) {
                MEMORY_BASIC_INFORMATION mb{};
                if (regs[r] > 0x10000 && VirtualQuery(reinterpret_cast<void*>(regs[r]), &mb, sizeof(mb)) && mb.State == MEM_COMMIT) {
                    const char* sp = reinterpret_cast<const char*>(regs[r]); std::string s;
                    for (int q = 0; q < 80 && sp[q] >= 0x20 && sp[q] < 0x7f; ++q) s.push_back(sp[q]);
                    if (s.size() >= 3) std::cerr << "  " << rn[r] << " str : \"" << s << "\"\n";
                }
            }
        }
        std::cerr << "  Bytes @ RIP-16   : ";
        for (int k = -16; k < 16; ++k) {
            if (k == 0) std::cerr << "| ";
            std::cerr << std::setw(2) << std::setfill('0') << std::hex << (int)ip[k] << " ";
        }
        std::cerr << std::dec << "\n";
    }
    std::cerr << "  RSP              : 0x" << std::hex << ep->ContextRecord->Rsp << std::dec << "\n";
    std::cerr << "  FS_BASE actuel   : 0x" << std::hex << Kernel::get_current_fs_base() << std::dec << "\n";
    std::cerr << "  Restaurations FS : " << g_veh_fs_restore_count.load(std::memory_order_relaxed) << "\n";
    std::cerr << "  RAX              : 0x" << std::hex << ep->ContextRecord->Rax << std::dec << "\n";
    std::cerr << "  RBX              : 0x" << std::hex << ep->ContextRecord->Rbx << std::dec << "\n";
    std::cerr << "  RCX              : 0x" << std::hex << ep->ContextRecord->Rcx << std::dec << "\n";
    std::cerr << "  RDX              : 0x" << std::hex << ep->ContextRecord->Rdx << std::dec << "\n";
    std::cerr << "  RSI              : 0x" << std::hex << ep->ContextRecord->Rsi << std::dec << "\n";
    std::cerr << "  RDI              : 0x" << std::hex << ep->ContextRecord->Rdi << std::dec << "\n";
    std::cerr << "  RBP              : 0x" << std::hex << ep->ContextRecord->Rbp << std::dec << "\n";
    std::cerr << "  R12 / R14 / R15  : 0x" << std::hex << ep->ContextRecord->R12
              << " / 0x" << ep->ContextRecord->R14
              << " / 0x" << ep->ContextRecord->R15 << std::dec << "\n";
    std::cerr << "  R8 / R9 / R10    : 0x" << std::hex << ep->ContextRecord->R8
              << " / 0x" << ep->ContextRecord->R9
              << " / 0x" << ep->ContextRecord->R10 << std::dec << "\n";
    std::cerr << "  R11 / R13        : 0x" << std::hex << ep->ContextRecord->R11
              << " / 0x" << ep->ContextRecord->R13 << std::dec << "\n";
    auto try_str = [&](const char* lbl, uint64_t ptr) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (ptr >= 0x10000 && VirtualQuery(reinterpret_cast<const void*>(ptr), &mbi, sizeof(mbi)) &&
            mbi.State == MEM_COMMIT && (mbi.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE))) {
            const char* s = reinterpret_cast<const char*>(ptr);
            std::string out;
            for (int i = 0; i < 96 && s[i] >= 0x20 && s[i] < 0x7F; ++i) out.push_back(s[i]);
            if (out.size() >= 4) std::cerr << "  " << lbl << " str      : \"" << out << "\"\n";
        }
    };
    try_str("RDI", ep->ContextRecord->Rdi);
    try_str("R15", ep->ContextRecord->R15);
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        std::cerr << "  Acces memoire a  : 0x" << std::hex << ep->ExceptionRecord->ExceptionInformation[1]
                  << " (" << (ep->ExceptionRecord->ExceptionInformation[0] == 1 ? "ECRITURE" : "LECTURE") << ")\n";
    }
    std::cerr << "\n  --- DUMP DE LA PILE (CALLSTACK) ---\n";
    uint64_t* sp = reinterpret_cast<uint64_t*>(ep->ContextRecord->Rsp);
    MEMORY_BASIC_INFORMATION mbi_sp{};
    if (sp && VirtualQuery(sp, &mbi_sp, sizeof(mbi_sp)) && mbi_sp.State == MEM_COMMIT) {
        const size_t max_q = (reinterpret_cast<uintptr_t>(mbi_sp.BaseAddress) + mbi_sp.RegionSize -
                              reinterpret_cast<uintptr_t>(sp)) / 8;
        for (int i = 0; i < 48 && static_cast<size_t>(i) < max_q; ++i) {
            std::cerr << "  [RSP+" << std::setw(2) << std::setfill('0') << std::hex << (i * 8) << "] : 0x"
                      << sp[i];
            HMODULE sm = nullptr;
            if (sp[i] >= 0x10000 &&
                GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                   reinterpret_cast<LPCSTR>(sp[i]), &sm) && sm) {
                char mp[MAX_PATH] = {};
                GetModuleFileNameA(sm, mp, MAX_PATH);
                const char* base = std::strrchr(mp, '\\');
                std::cerr << " (" << (base ? base + 1 : mp) << "+0x" << (sp[i] - reinterpret_cast<uintptr_t>(sm)) << ")";
            }
            std::cerr << std::dec << "\n";
        }
    }
    std::cerr << "=====================================================\n";
    std::cerr.flush();

    if (g_log_file.is_open()) {
        g_log_file.flush();
        g_log_file.close();
    }
    OrbisLog::flush();
    OrbisLog::shutdown();
    // Pas de std::exit : il relance les destructeurs / atexit dans un etat corrompu (nouveau crash).
    TerminateProcess(GetCurrentProcess(), 1);
    return EXCEPTION_CONTINUE_SEARCH;
}

static LONG WINAPI veh_handler(EXCEPTION_POINTERS* ep) { return crash_handler_impl(ep, true); }
static LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* ep) { return crash_handler_impl(ep, false); }
#endif

static void print_banner() {
    std::cout << "====================================================\n";
    std::cout << "       ORBIS MINIMAL PS4 EMULATOR (MVP)            \n";
    std::cout << "  Architecture: x86-64 | OS: Orbis OS (FreeBSD)     \n";
    std::cout << "  Formats: ELF64, PS4 SELF & PRX Multi-Modules      \n";
    std::cout << "  Standards: C++20 | SysV AMD64 ABI Bridge          \n";
    std::cout << "====================================================\n\n";
}

static int run_ps4_binary(Kernel::VirtualMemoryManager& vm, uintptr_t entry_point, uintptr_t stack_top, uintptr_t args_ptr) {
    MAIN_LOG_INFO("Execution", "Preparation du pont d'appel (ABI Bridge)...");
    Kernel::install_guest_debug_hooks();
    MAIN_LOG_HEX("Execution", "Point d'entree guest (_start)", entry_point);
    MAIN_LOG_HEX("Execution", "Stack Pointer initial (RSP)", stack_top);
    MAIN_LOG_HEX("Execution", "Structure arguments/auxv (RDI)", args_ptr);

#ifdef _WIN32
    MAIN_LOG_INFO("ABI-Bridge", "Branche active : WINDOWS x64 (RCX/RDX/R8) -> PS4 SysV AMD64 (RDI/RSI=0/RDX=0)");
    const uint8_t thunk[] = {
        0x55,                                           // push rbp
        0x41, 0x57,                                     // push r15
        0x41, 0x56,                                     // push r14
        0x41, 0x55,                                     // push r13
        0x41, 0x54,                                     // push r12
        0x57,                                           // push rdi
        0x56,                                           // push rsi
        0x53,                                           // push rbx
        0x49, 0x89, 0xE7,                               // mov r15, rsp
        0x48, 0x89, 0xD4,                               // mov rsp, rdx (stack_top)
        0x48, 0x31, 0xC0,                               // xor rax, rax
        0x48, 0x89, 0x04, 0x24,                         // mov [rsp], rax
        0x48, 0x89, 0x44, 0x24, 0x08,                   // mov [rsp+8], rax
        0x48, 0x89, 0xE5,                               // mov rbp, rsp (sentinel frame [0, 0])
        0x4C, 0x89, 0xC7,                               // mov rdi, r8  (args_ptr)
        0x48, 0x31, 0xF6,                               // xor rsi, rsi (cleanup = NULL)
        0x48, 0x31, 0xD2,                               // xor rdx, rdx (envp)
        0xFF, 0xD1,                                     // call rcx     (entry_point)
        0x4C, 0x89, 0xFC,                               // mov rsp, r15
        0x5B,                                           // pop rbx
        0x5E,                                           // pop rsi
        0x5F,                                           // pop rdi
        0x41, 0x5C,                                     // pop r12
        0x41, 0x5D,                                     // pop r13
        0x41, 0x5E,                                     // pop r14
        0x41, 0x5F,                                     // pop r15
        0x5D,                                           // pop rbp
        0xC3                                            // ret
    };
#else
    MAIN_LOG_INFO("ABI-Bridge", "Branche active : LINUX/POSIX x64 (RDI/RSI/RDX) -> PS4 SysV AMD64 (RDI/RSI=0/RDX=0)");
    const uint8_t thunk[] = {
        0x55,                                           // push rbp
        0x41, 0x57,                                     // push r15
        0x41, 0x56,                                     // push r14
        0x41, 0x55,                                     // push r13
        0x41, 0x54,                                     // push r12
        0x53,                                           // push rbx
        0x49, 0x89, 0xE7,                               // mov r15, rsp
        0x48, 0x89, 0xF4,                               // mov rsp, rsi (stack_top)
        0x48, 0x89, 0xD0,                               // mov rax, rdx
        0x49, 0x89, 0xFB,                               // mov r11, rdi
        0x48, 0x89, 0xC7,                               // mov rdi, rax (args_ptr)
        0x48, 0x31, 0xF6,                               // xor rsi, rsi (cleanup = NULL)
        0x48, 0x31, 0xD2,                               // xor rdx, rdx
        0x48, 0x31, 0xC0,                               // xor rax, rax
        0x41, 0xFF, 0xD3,                               // call r11     (entry_point)
        0x4C, 0x89, 0xFC,                               // mov rsp, r15
        0x5B,                                           // pop rbx
        0x41, 0x5C,                                     // pop r12
        0x41, 0x5D,                                     // pop r13
        0x41, 0x5E,                                     // pop r14
        0x41, 0x5F,                                     // pop r15
        0x5D,                                           // pop rbp
        0xC3                                            // ret
    };
#endif

    void* exec_page = vm.allocate(0, Kernel::VirtualMemoryManager::PAGE_SIZE, Kernel::MemoryProtection::ReadWriteExecute);
    if (!exec_page) {
        MAIN_LOG_ERR("ABI-Bridge", "Impossible d'allouer le trampoline d'execution.");
        return -1;
    }

    MAIN_LOG_HEX("ABI-Bridge", "Page trampoline RWX allouee a", reinterpret_cast<uintptr_t>(exec_page));
    MAIN_LOG_INFO("ABI-Bridge", "Copie du shellcode bridge (" + std::to_string(sizeof(thunk)) + " octets)...");
    std::memcpy(exec_page, thunk, sizeof(thunk));

    using BridgeFunc = int (*)(uintptr_t entry, uintptr_t stack, uintptr_t args);
    auto bridge = reinterpret_cast<BridgeFunc>(exec_page);

    MAIN_LOG_INFO("Execution", ">>> SAUT DANS LE CODE GUEST PS4 (_start) <<<\n");
    auto t_start = std::chrono::steady_clock::now();
    int return_code = bridge(entry_point, stack_top, args_ptr);
    auto t_end = std::chrono::steady_clock::now();
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(t_end - t_start).count();

    MAIN_LOG_INFO("Execution", "<<< RETOUR DU CODE GUEST PS4 (duree: " + std::to_string(elapsed_ms) + " ms) >>>");
#ifdef _WIN32
    MAIN_LOG_INFO("VEH", "Restaurations automatiques de FS_BASE effectuees : " +
             std::to_string(g_veh_fs_restore_count.load(std::memory_order_relaxed)));
#endif

    vm.free(exec_page, Kernel::VirtualMemoryManager::PAGE_SIZE);
    MAIN_LOG_INFO("ABI-Bridge", "Page trampoline RWX liberee.");
    return return_code;
}

static std::string resolve_pkg_to_eboot(const std::string& input_path, const char* argv0) {
    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path p(input_path);
    std::string ext = p.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (ext != ".pkg") {
        return input_path;
    }

    fs::path exe_dir = argv0 ? fs::path(argv0).parent_path() : fs::current_path(ec);
    if (exe_dir.empty()) exe_dir = fs::current_path(ec);

    fs::path cache_root;
    // pkg_cache : orbis_emu.ini, ORBIS_PKG_CACHE ou dossier de stockage choisi dans le launcher
    {
        const std::string cfg_cache = Kernel::EmuConfig::instance().get("pkg_cache");
        if (!cfg_cache.empty()) cache_root = cfg_cache;
    }
    if (cache_root.empty()) {
        cache_root = exe_dir / "pkg_cache";
    }

    // PKG de patch (A0101, A0102...) : ne contient que les fichiers modifies, sans assets ni libc.prx.
    // On extrait d'abord le PKG de base (A0100) du meme dossier puis le patch PAR-DESSUS.
    fs::path base_pkg;
    {
        const std::string stem = p.stem().string();
        const size_t apos = stem.find("-A0");
        if (apos != std::string::npos && apos + 6 <= stem.size()) {
            const int app_ver = std::atoi(stem.substr(apos + 2, 4).c_str());
            if (app_ver > 100) {
                const std::string prefix = stem.substr(0, apos) + "-A0100";
                std::error_code dec;
                for (const auto& e : fs::directory_iterator(p.parent_path(), dec)) {
                    const std::string n = e.path().filename().string();
                    if (n.rfind(prefix, 0) == 0 && e.path().extension() == ".pkg") { base_pkg = e.path(); break; }
                }
                if (base_pkg.empty()) {
                    std::cerr << "[PKG][AVERTISSEMENT] " << p.filename().string()
                              << " est un PATCH (A0" << stem.substr(apos + 2, 4) << ") : il ne contient pas le jeu complet.\n"
                              << "          Placez le PKG de base (" << prefix << "...pkg) dans le meme dossier.\n";
                } else {
                    std::cout << "[PKG] Patch detecte : base " << base_pkg.filename().string() << " + patch.\n";
                }
            }
        }
    }
    fs::path out_dir = cache_root / (base_pkg.empty() ? p.stem() : base_pkg.stem());
    auto find_eboot = [&]() -> std::string {
        if (fs::exists(out_dir / "uroot" / "eboot.bin", ec)) {
            return (out_dir / "uroot" / "eboot.bin").string();
        }
        if (fs::exists(out_dir / "eboot.bin", ec)) {
            return (out_dir / "eboot.bin").string();
        }
        return {};
    };

    // Marqueur : le patch a deja ete applique par-dessus la base dans ce cache
    const fs::path patch_marker = out_dir / (".patch_applied_" + p.stem().string());
    if (std::string existing = find_eboot();
        !existing.empty() && (base_pkg.empty() || fs::exists(patch_marker, ec))) {
        std::cout << "[PKG] Cache trouve : " << existing << "\n";
        return existing;
    }

    fs::path pkgtool;
    if (const char* env_pt = std::getenv("ORBIS_PKGTOOL")) {
        if (*env_pt && fs::exists(env_pt, ec)) pkgtool = env_pt;
    }
    if (pkgtool.empty()) {
        const fs::path candidates[] = {
            exe_dir / "PkgTool.exe",
            exe_dir / "tools" / "PkgTool" / "PkgTool.exe",
            exe_dir / ".." / "tools" / "PkgTool" / "PkgTool.exe",
            exe_dir / ".." / ".." / "tools" / "PkgTool" / "PkgTool.exe",
        };
        for (const auto& c : candidates) {
            if (fs::exists(c, ec)) { pkgtool = fs::weakly_canonical(c, ec); break; }
        }
    }
    if (pkgtool.empty()) {
        pkgtool = "PkgTool.exe";
    }

    fs::create_directories(out_dir, ec);
    std::cout << "[PKG] Extraction automatique de " << p.filename().string()
              << " vers " << out_dir.string() << "...\n";

#ifdef _WIN32
    auto run_pkgtool_on = [&](const fs::path& pkg, const std::string& extra_args) -> DWORD {
        std::string cmd = "\"" + pkgtool.string() + "\" pkg_extract " + extra_args +
                          "\"" + pkg.string() + "\" \"" + out_dir.string() + "\"";
        STARTUPINFOA si{};
        PROCESS_INFORMATION pi{};
        si.cb = sizeof(si);
        std::vector<char> cmd_buf(cmd.begin(), cmd.end());
        cmd_buf.push_back('\0');
        if (!CreateProcessA(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
            return 0xFFFFFFFFu;
        }
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD exit_code = 1;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        return exit_code;
    };
    auto extract_pkg = [&](const fs::path& pkg) -> DWORD {
        DWORD rc = run_pkgtool_on(pkg, "");
        if (rc != 0) {
            std::cout << "[PKG] Nouvel essai avec --passcode 0000...0000...\n";
            rc = run_pkgtool_on(pkg, "--passcode 00000000000000000000000000000000 ");
        }
        return rc;
    };
    DWORD exit_code = 0;
    if (!base_pkg.empty() && find_eboot().empty()) {
        std::cout << "[PKG] Extraction du jeu de base " << base_pkg.filename().string() << "...\n";
        exit_code = extract_pkg(base_pkg);
    }
    if (exit_code == 0) {
        exit_code = extract_pkg(p); // patch (ou PKG simple) par-dessus
        if (exit_code == 0 && !base_pkg.empty()) {
            std::ofstream(patch_marker.string()) << p.filename().string() << "\n";
        }
    }
    if (exit_code == 0xFFFFFFFFu) {
        std::cerr << "[PKG][ERREUR] Impossible de lancer PkgTool.exe (" << pkgtool.string()
                  << "). Definissez ORBIS_PKGTOOL ou placez PkgTool.exe a cote de orbis_emu.exe.\n";
        return {};
    }
    if (exit_code != 0) {
        std::cerr << "[PKG][ERREUR] PkgTool a echoue (code=" << exit_code << ").\n";
        return {};
    }
#else
    std::string cmd = "\"" + pkgtool.string() + "\" pkg_extract \"" + p.string() + "\" \"" + out_dir.string() + "\"";
    if (std::system(cmd.c_str()) != 0) {
        std::cerr << "[PKG][ERREUR] Extraction echouee.\n";
        return {};
    }
#endif

    std::string extracted = find_eboot();
    if (extracted.empty()) {
        std::cerr << "[PKG][ERREUR] eboot.bin introuvable apres extraction dans " << out_dir.string() << "\n";
    }
    return extracted;
}

int main(int argc, char** argv) {
    setvbuf(stdout, nullptr, _IONBF, 0);
    setvbuf(stderr, nullptr, _IONBF, 0);
    std::cout << std::unitbuf;
    std::cerr << std::unitbuf;

    if (argc < 2) {
        print_banner();
        std::cerr << "Usage :\n";
        std::cerr << "  " << argv[0] << " <chemin_vers_fichier.elf | eboot.bin | jeu.pkg>\n\n";
        std::cerr << "Exemple :\n";
        std::cerr << "  " << argv[0] << " eboot.bin\n";
        std::cerr << "  " << argv[0] << " CUSA07023.pkg\n";
        return 1;
    }

    const std::string elf_path = resolve_pkg_to_eboot(argv[1], argv[0]);
    if (elf_path.empty()) {
        return 1;
    }

    std::string game_root = ".";
    {
        size_t last_slash = elf_path.find_last_of("\\/");
        if (last_slash != std::string::npos) {
            game_root = elf_path.substr(0, last_slash);
        }
    }

    OrbisLog::LogConfig log_cfg;
    OrbisLog::apply_cli_and_env(argc, argv, log_cfg);
    const OrbisLog::ParamSfoData sfo = OrbisLog::parse_param_sfo(game_root);
    const std::string eboot_sha256 = OrbisLog::compute_file_sha256(elf_path);
    OrbisLog::init_session(sfo.title_id, elf_path, log_cfg);
    OrbisLog::set_thread_name("main");

    std::streambuf* orig_cout = std::cout.rdbuf();
    std::streambuf* orig_cerr = std::cerr.rdbuf();
    TeeStreambuf tee_cout(orig_cout, nullptr, 0);
    TeeStreambuf tee_cerr(orig_cerr, nullptr, 1);

    // Toujours installe pour serialiser std::cout/std::cerr vers OrbisLog
    std::cout.rdbuf(&tee_cout);
    std::cerr.rdbuf(&tee_cerr);

    print_banner();

    OrbisLog::write_session_info_json(OrbisLog::session_dir(), elf_path, game_root, sfo, eboot_sha256,
                                      Kernel::active_render_backend().name(), {});
    LOG_INFO(EMU, "Session de logs initialisee : %s (TITLE_ID=%s, SHA256=%.12s)",
             OrbisLog::session_dir().c_str(),
             sfo.title_id.empty() ? "UNKNOWN" : sfo.title_id.c_str(),
             eboot_sha256.c_str());
    Kernel::EmuConfig::instance().load_game_config(sfo.title_id);

#ifdef _WIN32
    timeBeginPeriod(1);
    {
        ULONG guarantee = 65536;
        SetThreadStackGuarantee(&guarantee);
    }
    MAIN_LOG_INFO("Platform", "Systeme hote detecte : Windows (_WIN32, Timer 1ms actif)");
    AddVectoredExceptionHandler(1, veh_handler);
    SetUnhandledExceptionFilter(unhandled_filter);
    MAIN_LOG_INFO("VEH", "Vectored Exception Handler (crash + auto-fix FS_BASE silencieux) enregistre.");
#else
    MAIN_LOG_INFO("Platform", "Systeme hote detecte : Linux / Unix (non-_WIN32)");
#endif

    MAIN_LOG_INFO("Args", "Cible demandee : " + elf_path);

    MAIN_LOG_INFO("Kernel", "Initialisation du gestionnaire de memoire virtuelle...");
    Kernel::VirtualMemoryManager vm;

    MAIN_LOG_INFO("Kernel", "Initialisation des tables HLE et NID PS4...");
    Kernel::SyscallManager syscalls(vm);

    MAIN_LOG_INFO("VFS", "Racine du jeu (/app0) resolue vers : " + game_root);
    syscalls.set_game_root(game_root);
    Kernel::DiscordRichPresence::start(game_root, elf_path);

    MAIN_LOG_INFO("Loader", "Chargement du binaire : " + elf_path);
    Loader::ElfLoader loader(vm);
    loader.set_game_root(game_root);

    auto t0 = std::chrono::steady_clock::now();
    if (!loader.load(elf_path)) {
        MAIN_LOG_ERR("Loader", "Echec du chargement du fichier.");
        std::cout.rdbuf(orig_cout);
        std::cerr.rdbuf(orig_cerr);
        OrbisLog::shutdown();
        return 1;
    }
    auto t1 = std::chrono::steady_clock::now();
    MAIN_LOG_INFO("Loader", "Binaire charge avec succes (" +
             std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count()) + " ms).");

    // Mise a jour de session_info.json avec les modules charges
    {
        std::vector<OrbisLog::ModuleInfoEntry> mods;
        for (int mid : loader.get_module_ids()) {
            if (const auto* m = loader.get_module(mid)) {
                mods.push_back({m->name, static_cast<uint64_t>(m->base_address),
                                static_cast<uint64_t>(m->total_size),
                                OrbisLog::compute_file_sha256(m->filepath)});
            }
        }
        OrbisLog::write_session_info_json(OrbisLog::session_dir(), elf_path, game_root, sfo, eboot_sha256,
                                          Kernel::active_render_backend().name(), mods);
    }

    MAIN_LOG_INFO("Loader", "Application des relocations dynamiques et resolution des NID...");
    if (!loader.apply_relocations(syscalls)) {
        MAIN_LOG_ERR("Loader", "Echec lors de l'application des relocations.");
        std::cout.rdbuf(orig_cout);
        std::cerr.rdbuf(orig_cerr);
        OrbisLog::shutdown();
        return 1;
    }
    auto t2 = std::chrono::steady_clock::now();
    MAIN_LOG_INFO("Loader", "Relocations appliquees avec succes (" +
             std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count()) + " ms).");

    MAIN_LOG_INFO("Loader", "Resume des segments et metadonnees du module :");
    loader.print_info();

    constexpr size_t STACK_SIZE = 8 * 1024 * 1024;
    MAIN_LOG_INFO("Memory", "Allocation de la pile du thread principal (" + std::to_string(STACK_SIZE / (1024 * 1024)) + " Mo)...");
    void* stack_base = vm.allocate(0, STACK_SIZE, Kernel::MemoryProtection::ReadWrite);
    if (!stack_base) {
        MAIN_LOG_ERR("Memory", "Impossible d'allouer la pile de 8 Mo.");
        std::cout.rdbuf(orig_cout);
        std::cerr.rdbuf(orig_cerr);
        OrbisLog::shutdown();
        return 1;
    }
    uintptr_t stack_top = reinterpret_cast<uintptr_t>(stack_base) + STACK_SIZE;
    MAIN_LOG_HEX("Memory", "Pile allouee - Base", reinterpret_cast<uintptr_t>(stack_base));
    MAIN_LOG_HEX("Memory", "Pile allouee - Top ", stack_top);

#ifdef _WIN32
    uintptr_t old_fs = Kernel::get_current_fs_base();
    MAIN_LOG_HEX("TLS", "FS_BASE Windows d'origine sauvegarde", old_fs);
#endif

    // Initialisation du bloc TCB / TLS principal (avec copie PT_TLS de l'executable)
    MAIN_LOG_INFO("TLS", "Allocation du bloc TCB / TLS principal (PT_TLS)...");
    uintptr_t tcb_addr = Kernel::SyscallManager::allocate_thread_tcb(vm);
    if (tcb_addr) {
        MAIN_LOG_HEX("TLS", "Bloc TLS / TCB alloue et configure a", tcb_addr);
    } else {
        MAIN_LOG_INFO("TLS", "Aucun bloc TCB/TLS alloue (tcb_addr == 0).");
    }

    // Reservation d'une zone au sommet de la pile pour arguments / environnement / auxv
    constexpr size_t ARGS_SPACE = 8192;
    uintptr_t ps4_sp = Kernel::VirtualMemoryManager::align_down(stack_top - ARGS_SPACE, 16);
    std::memset(reinterpret_cast<void*>(ps4_sp), 0, ARGS_SPACE);
    MAIN_LOG_HEX("Stack/Auxv", "Zone arguments/auxv alignee sur 16 octets a", ps4_sp);

    char* str_space = reinterpret_cast<char*>(ps4_sp + 1024);
    std::string app_name = "/app0/eboot.bin";
    std::memcpy(str_space, app_name.c_str(), app_name.size() + 1);
    uintptr_t argv0_ptr = reinterpret_cast<uintptr_t>(str_space);

    uint8_t* rand_space = reinterpret_cast<uint8_t*>(ps4_sp + 2048);
    for (int i = 0; i < 16; ++i) rand_space[i] = static_cast<uint8_t>(i * 17 + 42);
    uintptr_t rand_ptr = reinterpret_cast<uintptr_t>(rand_space);

    void* phdr_space = reinterpret_cast<void*>(ps4_sp + 2080);
    size_t phdrs_bytes = loader.get_phnum() * sizeof(Elf64_Phdr);
    if (loader.get_phdr_table() && phdrs_bytes > 0) {
        std::memcpy(phdr_space, loader.get_phdr_table(), phdrs_bytes);
        MAIN_LOG_INFO("Stack/Auxv", "Table PHDR copiee sur la pile (" + std::to_string(loader.get_phnum()) +
                 " entrees, " + std::to_string(phdrs_bytes) + " octets).");
    } else {
        MAIN_LOG_INFO("Stack/Auxv", "Aucune table PHDR disponible a copier.");
    }
    uintptr_t phdr_ptr = reinterpret_cast<uintptr_t>(phdr_space);

    uint64_t* args_block = reinterpret_cast<uint64_t*>(ps4_sp);
    size_t idx = 0;
    args_block[idx++] = 1;              // argc = 1
    args_block[idx++] = argv0_ptr;      // argv[0] = "/app0/eboot.bin"
    args_block[idx++] = 0;              // argv NULL terminator
    args_block[idx++] = 0;              // envp NULL terminator

    auto add_auxv = [&](uint64_t type, uint64_t val) {
        args_block[idx++] = type;
        args_block[idx++] = val;
    };

    add_auxv(AT_PHDR, phdr_ptr);
    add_auxv(AT_PHENT, sizeof(Elf64_Phdr));
    add_auxv(AT_PHNUM, loader.get_phnum());
    add_auxv(AT_PAGESZ, 4096);
    add_auxv(AT_BASE, loader.get_base_address());
    add_auxv(AT_FLAGS, 0);
    add_auxv(AT_ENTRY, loader.get_entry_point());
    add_auxv(AT_UID, 1000);
    add_auxv(AT_EUID, 1000);
    add_auxv(AT_GID, 1000);
    add_auxv(AT_EGID, 1000);
    add_auxv(AT_SECURE, 0);
    add_auxv(AT_RANDOM, rand_ptr);
    add_auxv(AT_EXECFN, argv0_ptr);
    add_auxv(AT_NULL, 0);

    uintptr_t args_ptr = reinterpret_cast<uintptr_t>(args_block);
    MAIN_LOG_INFO("Stack/Auxv", "Vecteur auxiliaire (auxv) construit (" + std::to_string(idx) + " qwords) :");
    MAIN_LOG_HEX("Stack/Auxv", "  AT_BASE ", loader.get_base_address());
    MAIN_LOG_HEX("Stack/Auxv", "  AT_ENTRY", loader.get_entry_point());
    MAIN_LOG_HEX("Stack/Auxv", "  AT_PHDR ", phdr_ptr);

    // Initialisation des modules PRX dependants (libc.prx, libSceFios2.prx, mono-ps4.prx, etc.)
    MAIN_LOG_INFO("Modules", "Lancement de initialize_modules() (init des PRX dependants)...");
    char* init_argv[] = { str_space, nullptr };
    char* init_envp[] = { nullptr };
    auto t_mod0 = std::chrono::steady_clock::now();
    loader.initialize_modules(syscalls, 1, init_argv, init_envp);
    auto t_mod1 = std::chrono::steady_clock::now();
    MAIN_LOG_INFO("Modules", "initialize_modules() termine (" +
             std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(t_mod1 - t_mod0).count()) + " ms).");

    MAIN_LOG_INFO("Kernel", "Enregistrement de la pile principale et restauration du registre FS du TCB...");
    Kernel::SyscallManager::set_main_thread_stack(stack_base, STACK_SIZE);
    Kernel::restore_current_tcb_fs();

    Kernel::start_sampling_profiler_if_requested();
#ifdef _WIN32
    NT_TIB* tib = reinterpret_cast<NT_TIB*>(NtCurrentTeb());
    PVOID orig_stack_base = tib->StackBase;
    PVOID orig_stack_limit = tib->StackLimit;
    tib->StackBase = reinterpret_cast<PVOID>(stack_top);
    tib->StackLimit = stack_base;
#endif
    int exit_code = run_ps4_binary(vm, loader.get_entry_point(), ps4_sp - 32, args_ptr);
#ifdef _WIN32
    tib->StackBase = orig_stack_base;
    tib->StackLimit = orig_stack_limit;
#endif

#ifdef _WIN32
    timeEndPeriod(1);
    if (tcb_addr) {
        MAIN_LOG_HEX("TLS", "Restauration du FS_BASE Windows d'origine", old_fs);
        Kernel::set_current_fs_base(old_fs);
    }
#endif

    MAIN_LOG_INFO("Cleanup", "Fin de l'execution du binaire PS4. Code de sortie : " + std::to_string(exit_code));

    if (tcb_addr) {
        MAIN_LOG_INFO("Cleanup", "Liberation du bloc TCB / TLS...");
        Kernel::SyscallManager::free_thread_tcb(vm, tcb_addr);
    }
    MAIN_LOG_INFO("Cleanup", "Liberation de la pile principale...");
    vm.free(stack_base, STACK_SIZE);

    Kernel::DiscordRichPresence::stop();
    MAIN_LOG_INFO("Cleanup", "Arret propre de l'emulateur.");

    std::cout.rdbuf(orig_cout);
    std::cerr.rdbuf(orig_cerr);
    OrbisLog::shutdown();
    if (g_log_file.is_open()) {
        g_log_file.close();
    }
    return exit_code;
}