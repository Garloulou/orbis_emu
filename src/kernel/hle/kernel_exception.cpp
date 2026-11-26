// =========================================================================
// libkernel : gestionnaires d'exceptions / signaux (sceKernelRaiseException)
// =========================================================================

#include "kernel/hle/hle_internal.h"
#include "kernel/hle/thread_internal.h"

namespace Kernel {

using SceExceptionHandler = void (SYSV_ABI *)(int, void*);
static std::mutex g_exc_mutex;
static SceExceptionHandler g_exception_handlers[64] = {nullptr};
static uintptr_t g_signal_trampoline_addr = 0;

struct alignas(16) SceSignalFrame {
    uint8_t  uctx[512];   // +0x000: SceKernelUcontext (0x48..0xb8 GPRs, 0xe0 RIP, 0xf0 RFLAGS, 0xf8 RSP)
    uint64_t xmm[32];     // +0x200: xmm0..xmm15 (16 * 16 octets)
    uint64_t gprs[16];    // +0x300: rax,rcx,rdx,rbx,rsp,rbp,rsi,rdi,r8..r15
    uint64_t rflags;      // +0x380
    uint64_t orig_rip;    // +0x388
    uint64_t handler;     // +0x390
    uint64_t signum;      // +0x398
};

static_assert(offsetof(SceSignalFrame, uctx)   == 0x000, "SceSignalFrame uctx offset");
static_assert(offsetof(SceSignalFrame, xmm)    == 0x200, "SceSignalFrame xmm offset");
static_assert(offsetof(SceSignalFrame, gprs)   == 0x300, "SceSignalFrame gprs offset");
static_assert(offsetof(SceSignalFrame, rflags) == 0x380, "SceSignalFrame rflags offset");

static void populate_uctx_stack_only(uint8_t* uctx, uintptr_t sp, uintptr_t ip) {
    std::memset(uctx, 0, 512);
    *reinterpret_cast<uint64_t*>(uctx + 0xe0) = ip;
    *reinterpret_cast<uint64_t*>(uctx + 0xf8) = sp;
}

static void hle_signal_trampoline_dispatch(SceSignalFrame* frame) {
    restore_current_tcb_fs();
    if (frame && frame->handler) {
        auto fn = reinterpret_cast<SceExceptionHandler>(frame->handler);
        fn(static_cast<int>(frame->signum), frame->uctx);
        restore_current_tcb_fs();
    }
}

void init_signal_trampoline(uint8_t* pool_page, size_t& pool_offset) {
#ifdef _WIN32
    if (!pool_page || g_signal_trampoline_addr != 0) return;
    constexpr size_t STUB_BYTES = 512;
    if (pool_offset + STUB_BYTES > 256 * 1024) return;

    uint8_t* code = pool_page + pool_offset;
    pool_offset += STUB_BYTES;
    size_t i = 0;

    auto emit8  = [&](uint8_t b) { code[i++] = b; };
    auto emit32 = [&](uint32_t v) { std::memcpy(&code[i], &v, 4); i += 4; };
    auto emit64 = [&](uint64_t v) { std::memcpy(&code[i], &v, 8); i += 8; };

    // Entree: RSP == SceSignalFrame* (aligne 16 octets)
    emit8(0x48); emit8(0x89); emit8(0xE1);             // mov rcx, rsp (arg1 Win64)
    emit8(0x48); emit8(0x83); emit8(0xEC); emit8(0x20); // sub rsp, 32 (shadow space Win64)
    emit8(0x48); emit8(0xB8);
    emit64(reinterpret_cast<uintptr_t>(&hle_signal_trampoline_dispatch));
    emit8(0xFF); emit8(0xD0);                         // call rax
    emit8(0x48); emit8(0x83); emit8(0xC4); emit8(0x20); // add rsp, 32

    // Restaurer xmm0..xmm15 depuis [rsp + 0x200 + reg*16]
    for (int r = 0; r < 16; ++r) {
        if (r >= 8) emit8(0x44);
        emit8(0x0F); emit8(0x10);
        emit8(static_cast<uint8_t>(0x84 | ((r & 7) << 3)));
        emit8(0x24);
        emit32(static_cast<uint32_t>(0x200 + r * 16));
    }

    // Restaurer RFLAGS depuis [rsp + 0x380]
    emit8(0x48); emit8(0x8B); emit8(0x84); emit8(0x24); emit32(0x380); // mov rax, [rsp+0x380]
    emit8(0x50);                                                     // push rax
    emit8(0x9D);                                                     // popfq

    // Restaurer les 15 GPRs sauf RSP (reg != 4)
    for (int r = 0; r < 16; ++r) {
        if (r == 4) continue;
        emit8(static_cast<uint8_t>(0x48 | (r >= 8 ? 0x04 : 0x00)));
        emit8(0x8B);
        emit8(static_cast<uint8_t>(0x84 | ((r & 7) << 3)));
        emit8(0x24);
        emit32(static_cast<uint32_t>(0x300 + r * 8));
    }

    // Restaurer RSP depuis [rsp + 0x320] puis saut indirect vers [orig_rsp - 136]
    emit8(0x48); emit8(0x8B); emit8(0xA4); emit8(0x24); emit32(0x320); // mov rsp, [rsp+0x320]
    emit8(0xFF); emit8(0xA4); emit8(0x24); emit32(static_cast<uint32_t>(-136)); // jmp [rsp-0x88]

    g_signal_trampoline_addr = reinterpret_cast<uintptr_t>(code);
#else
    (void)pool_page; (void)pool_offset;
#endif
}

#ifndef _WIN32
static void posix_signal_bridge(int sig, siginfo_t* info, void* uctx_raw) {
    (void)info;
    restore_current_tcb_fs();
    SceExceptionHandler handler = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        if (sig > 0 && sig < 64) handler = g_exception_handlers[sig];
    }
    if (handler) {
        uint8_t fake_uctx[512];
        populate_uctx_stack_only(fake_uctx, reinterpret_cast<uintptr_t>(&uctx_raw), 0);
        handler(sig, fake_uctx);
        restore_current_tcb_fs();
    }
}
#endif

static void install_exception_handler_impl(int signum, void* handler) {
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        g_exception_handlers[signum] = reinterpret_cast<SceExceptionHandler>(handler);
    }
#ifndef _WIN32
    struct sigaction sa{};
    sa.sa_sigaction = posix_signal_bridge;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(signum, &sa, nullptr);
#endif
}

static void remove_exception_handler_impl(int signum) {
    std::lock_guard<std::mutex> lock(g_exc_mutex);
    g_exception_handlers[signum] = nullptr;
}

bool has_pending_exception() {
    return t_this_thread && t_this_thread->pending_sig.load(std::memory_order_acquire) != 0;
}

void deliver_pending_exception_on_current_thread() {
    auto self = t_this_thread;
    if (!self) return;
    int sig = self->pending_sig.exchange(0, std::memory_order_acq_rel);
    if (sig <= 0 || sig >= 64) return;

    SceExceptionHandler handler = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        handler = g_exception_handlers[sig];
    }
    if (handler) {
        uint8_t uctx[512];
        populate_uctx_stack_only(uctx, reinterpret_cast<uintptr_t>(uctx), 0);
        restore_current_tcb_fs();
        handler(sig, uctx);
        restore_current_tcb_fs();
    }
}

ScopedWaitGuard::ScopedWaitGuard(std::function<void()> wake) {
    m_obj = t_this_thread;
    if (m_obj) {
        std::lock_guard<std::mutex> wlk(m_obj->wait_mtx);
        m_obj->wake_fn = std::move(wake);
        m_obj->in_hle_wait.store(true, std::memory_order_release);
    }
}

ScopedWaitGuard::~ScopedWaitGuard() {
    if (m_obj) {
        std::lock_guard<std::mutex> wlk(m_obj->wait_mtx);
        m_obj->in_hle_wait.store(false, std::memory_order_release);
        m_obj->wake_fn = nullptr;
    }
}

static int invoke_raise_exception(uintptr_t thread_id, int signum) {
    if (signum <= 0 || signum >= 64) return -0x7FFDFFEA; // EINVAL

    std::shared_ptr<HostThreadObj> target;
    {
        std::lock_guard<std::mutex> lock(g_thread_mutex);
        auto it = g_threads.find(thread_id);
        if (it == g_threads.end() || it->second->finished) {
            return -0x7FFDFFFD; // SCE_KERNEL_ERROR_ESRCH (0x80020003)
        }
        target = it->second;
    }

    SceExceptionHandler handler = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_exc_mutex);
        handler = g_exception_handlers[signum];
    }
    if (!handler) return 0;

    if (t_this_thread && target->id == t_this_thread->id) {
        uint8_t uctx[512];
        populate_uctx_stack_only(uctx, reinterpret_cast<uintptr_t>(uctx), 0);
        handler(signum, uctx);
        restore_current_tcb_fs();
        return 0;
    }

#ifdef _WIN32
    if (!target->ready.load(std::memory_order_acquire)) {
        std::unique_lock<std::mutex> lk(target->wait_mtx);
        target->sleep_cv.wait_for(lk, std::chrono::milliseconds(50), [&]() {
            return target->ready.load(std::memory_order_acquire) || target->finished;
        });
    }
    if (target->finished || !target->native_handle) return -0x7FFDFFFD;

    for (int attempt = 0; attempt < 100; ++attempt) {
        if (target->finished) return -0x7FFDFFFD;

        if (target->in_hle_wait.load(std::memory_order_acquire)) {
            target->pending_sig.store(signum, std::memory_order_seq_cst);
            for (int w = 0; w < 50; ++w) {
                if (target->pending_sig.load(std::memory_order_acquire) == 0 || target->finished) {
                    return 0;
                }
                std::function<void()> wake;
                {
                    std::lock_guard<std::mutex> wlk(target->wait_mtx);
                    wake = target->wake_fn;
                }
                if (wake) wake();
                target->sleep_cv.notify_all();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            if (target->pending_sig.exchange(0, std::memory_order_acq_rel) == 0) {
                return 0;
            }
            continue;
        }

        if (SuspendThread(target->native_handle) == static_cast<DWORD>(-1)) {
            return -0x7FFDFFFD;
        }

        CONTEXT ctx{};
        ctx.ContextFlags = CONTEXT_ALL;
        BOOL got_ctx = GetThreadContext(target->native_handle, &ctx);
        HMODULE host_mod = nullptr;
        BOOL in_host_module = got_ctx && GetModuleHandleExA(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCSTR>(ctx.Rip), &host_mod);

        if (got_ctx && !in_host_module && g_signal_trampoline_addr != 0 &&
            ctx.Rsp > reinterpret_cast<uintptr_t>(target->stack_addr) + 4096) {
            uint64_t slot_orig_rip = ctx.Rsp - 136;
            uint64_t frame_addr = (slot_orig_rip - sizeof(SceSignalFrame)) & ~15ULL;

            *reinterpret_cast<uint64_t*>(slot_orig_rip) = ctx.Rip;
            auto* frame = reinterpret_cast<SceSignalFrame*>(frame_addr);
            std::memset(frame, 0, sizeof(SceSignalFrame));

            // Layout PS4 SceKernelUcontext: GPRs a +0x48..+0xb8, RIP a +0xe0, RFLAGS a +0xf0, RSP a +0xf8
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x48) = ctx.Rdi;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x50) = ctx.Rsi;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x58) = ctx.Rdx;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x60) = ctx.Rcx;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x68) = ctx.R8;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x70) = ctx.R9;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x78) = ctx.Rax;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x80) = ctx.Rbx;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x88) = ctx.Rbp;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x90) = ctx.R10;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0x98) = ctx.R11;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xa0) = ctx.R12;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xa8) = ctx.R13;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xb0) = ctx.R14;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xb8) = ctx.R15;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xe0) = ctx.Rip;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xf0) = ctx.EFlags;
            *reinterpret_cast<uint64_t*>(frame->uctx + 0xf8) = ctx.Rsp;

            std::memcpy(&frame->xmm[0], &ctx.Xmm0, 16 * 16);
            frame->gprs[0]  = ctx.Rax; frame->gprs[1]  = ctx.Rcx;
            frame->gprs[2]  = ctx.Rdx; frame->gprs[3]  = ctx.Rbx;
            frame->gprs[4]  = ctx.Rsp; frame->gprs[5]  = ctx.Rbp;
            frame->gprs[6]  = ctx.Rsi; frame->gprs[7]  = ctx.Rdi;
            frame->gprs[8]  = ctx.R8;  frame->gprs[9]  = ctx.R9;
            frame->gprs[10] = ctx.R10; frame->gprs[11] = ctx.R11;
            frame->gprs[12] = ctx.R12; frame->gprs[13] = ctx.R13;
            frame->gprs[14] = ctx.R14; frame->gprs[15] = ctx.R15;
            frame->rflags   = ctx.EFlags;
            frame->orig_rip = ctx.Rip;
            frame->handler  = reinterpret_cast<uint64_t>(handler);
            frame->signum   = static_cast<uint64_t>(signum);

            ctx.Rsp = frame_addr;
            ctx.Rip = g_signal_trampoline_addr;
            SetThreadContext(target->native_handle, &ctx);
            ResumeThread(target->native_handle);
            return 0;
        }

        ResumeThread(target->native_handle);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return -0x7FFDFFFD;
#else
    if (!target->has_native_pthread) return -0x7FFDFFFD;
    return (pthread_kill(target->native_pthread, signum) == 0) ? 0 : -0x7FFDFFFD;
#endif
}

static int SYSV_ABI hle_sceKernelInstallExceptionHandler(int signum, void* handler) {
    if (signum <= 0 || signum >= 64) return -0x7FFDFFEA;
    install_exception_handler_impl(signum, handler);
    return 0;
}

static int SYSV_ABI hle_sceKernelRemoveExceptionHandler(int signum) {
    if (signum <= 0 || signum >= 64) return -0x7FFDFFEA;
    remove_exception_handler_impl(signum);
    return 0;
}

static int SYSV_ABI hle_sceKernelRaiseException(uintptr_t thread, int signum) {
    return invoke_raise_exception(thread, signum);
}

// -------------------------------------------------------------------------
// Enregistrement des symboles HLE de ce module
// -------------------------------------------------------------------------
void register_kernel_exception(SyscallManager& mgr) {
    REG_HLE("sceKernelInstallExceptionHandler", hle_sceKernelInstallExceptionHandler);
    REG_HLE("sceKernelRemoveExceptionHandler", hle_sceKernelRemoveExceptionHandler);
    REG_HLE("sceKernelRaiseException", hle_sceKernelRaiseException);
}

} // namespace Kernel
