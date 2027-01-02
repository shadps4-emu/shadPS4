// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <thread>
#include <unordered_map>
#ifndef _WIN32
#include <csignal>
#include <pthread.h>
#endif
#include "common/alignment.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/errno.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/kernel/syscalls.h"
#include "core/kernel/syscalls_internal.h"
#include "core/libraries/kernel/aio.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/regmgr.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"
#include "core/libraries/net/net_kernel.h"
#include "core/signals.h"
#include "core/thread.h"
#include "core/tls.h"

namespace Core {

namespace {

thread_local void* g_guest_fsbase = nullptr;

bool IsSystemProcess(const Proc& proc) noexcept {
    return proc.process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM ||
           proc.p_dynlib.is_system_proc;
}

struct NamedObject {
    std::string name;
    VAddr obj;
    u32 flags;
};

std::mutex g_namedobj_mutex;
s32 g_next_namedobj_id = 1;
std::unordered_map<s32, NamedObject> g_namedobjs;

std::mutex g_kenv_mutex;
std::unordered_map<std::string, std::string> g_kenv_vars;

std::atomic<u32> g_gpo_bits{0};

struct MdbgCoredumpState {
    std::mutex mutex;
    std::condition_variable cv;
    bool ready{false};
    bool unregister_requested{false};
    bool handler_exited{false};
};

std::mutex g_mdbg_mutex;
std::unordered_map<s32, std::shared_ptr<MdbgCoredumpState>> g_mdbg_states;

std::shared_ptr<MdbgCoredumpState> GetOrCreateMdbgState(s32 pid) {
    std::scoped_lock lk{g_mdbg_mutex};
    auto& state = g_mdbg_states[pid];
    if (!state) {
        state = std::make_shared<MdbgCoredumpState>();
    }
    return state;
}

struct GuestThrParam {
    VAddr start_func;
    VAddr arg;
    VAddr stack_base;
    u64 stack_size;
    VAddr tls_base;
    u64 tls_size;
    VAddr child_tid;
    VAddr parent_tid;
    s32 flags;
    VAddr rtp;
    VAddr spare[3];
};
static_assert(sizeof(GuestThrParam) == 0x68);

struct GuestRtprio {
    u16 type;
    u16 prio;
};

struct LleThreadRecord {
    Libraries::Kernel::Pthread thread{};
    std::shared_ptr<Libraries::Kernel::HostThreadContext> host_ctx =
        std::make_shared<Libraries::Kernel::HostThreadContext>();
    s32 tid{};
};

struct LleThreadLaunchArgs {
    std::shared_ptr<LleThreadRecord> rec;
    GuestThrParam param;
    Core::Proc* owner_proc;
};

std::mutex g_lle_threads_mutex;
std::unordered_map<s32, std::shared_ptr<LleThreadRecord>> g_lle_threads;
std::atomic<s32> g_next_lle_tid{100100};
thread_local std::jmp_buf* t_lle_exit_jmp = nullptr;
thread_local VAddr t_lle_exit_state_addr = 0;

template <typename Fn>
s32 WithGuestThreadByTid(const s64 tid64, Fn&& fn) {
    if (tid64 <= Libraries::Kernel::TidTerminated || tid64 > std::numeric_limits<s32>::max()) {
        return POSIX_ESRCH;
    }
    const s32 target_tid = static_cast<s32>(tid64);
    std::shared_ptr<LleThreadRecord> lle_rec;
    {
        std::scoped_lock lk{g_lle_threads_mutex};
        if (auto it = g_lle_threads.find(target_tid); it != g_lle_threads.end()) {
            lle_rec = it->second;
        }
    }
    if (lle_rec) {
        return fn(lle_rec->thread, lle_rec->host_ctx.get());
    }
    auto* thread_state = Libraries::Kernel::ThrState::Instance();
    auto* thr_thread = thread_state->FindAndRefThreadByTid(target_tid);
    if (thr_thread == nullptr) {
        return POSIX_ESRCH;
    }
    auto host_ctx = thr_thread->GetHostContextShared();
    const s32 ret = fn(*thr_thread, host_ctx.get());
    thread_state->RefDelete(thr_thread);
    return ret;
}

#ifdef _WIN32
DWORD LleThreadEntry(void* raw) {
#else
void* LleThreadEntry(void* raw) {
#endif
    std::unique_ptr<LleThreadLaunchArgs> args(static_cast<LleThreadLaunchArgs*>(raw));
    auto rec = std::move(args->rec);
    const GuestThrParam param = args->param;
    Libraries::Kernel::g_curthread = &rec->thread;
    Libraries::Kernel::g_curhostthread = rec->host_ctx.get();
    if (args->owner_proc != nullptr) {
        Core::SetCurProc(args->owner_proc);
    }
    Common::SetCurrentThreadName(rec->host_ctx->name.c_str());
    DebugState.AddCurrentThreadToGuestList();
    rec->host_ctx->native_thr->Initialize();
    g_guest_fsbase = reinterpret_cast<void*>(param.tls_base);
    if (param.tls_base != 0) {
        Core::SetTcbBase(reinterpret_cast<void*>(param.tls_base));
    }
#ifndef _WIN32
    {
        sigset_t emptyset{};
        sigemptyset(&emptyset);
        pthread_sigmask(SIG_SETMASK, &emptyset, nullptr);
    }
    pthread_detach(pthread_self());
#endif

    std::jmp_buf exit_jmp{};
    t_lle_exit_state_addr = 0;
    t_lle_exit_jmp = &exit_jmp;
    if (setjmp(exit_jmp) == 0) {
#if defined(ARCH_X86_64) || defined(__arm64__) || defined(__aarch64__)
        auto* const stack_top =
            reinterpret_cast<void*>((param.stack_base + param.stack_size) & ~15ULL);
        auto* const stack_limit = reinterpret_cast<void*>(param.stack_base);
        auto* const stack_base = reinterpret_cast<void*>(param.stack_base + param.stack_size);
        Core::RunOnGuestStack(reinterpret_cast<void*>(param.arg),
                              reinterpret_cast<void*>(param.start_func),
                              Core::NativeStack{stack_top, stack_limit, stack_base});
#else
        UNREACHABLE_MSG("LLE threads not implemented on target architecture.");
#endif
    }
    t_lle_exit_jmp = nullptr;
    const VAddr exit_state_addr = t_lle_exit_state_addr;
    t_lle_exit_state_addr = 0;
    DebugState.RemoveCurrentThreadFromGuestList();
    {
        std::scoped_lock lk{rec->host_ctx->lock};
#ifndef _WIN32
        sigset_t signal_set{};
        sigfillset(&signal_set);
        ::pthread_sigmask(SIG_BLOCK, &signal_set, nullptr);
#endif
        rec->thread.tid.store(Libraries::Kernel::TidTerminated, std::memory_order_release);
        rec->thread.tid.notify_all();
    }
    {
        std::scoped_lock lk{g_lle_threads_mutex};
        g_lle_threads.erase(rec->tid);
    }
    Libraries::Kernel::ThrState::Instance()->UnregisterHostContext(&rec->thread);
    Libraries::Kernel::g_curthread = nullptr;
    Libraries::Kernel::g_curhostthread = nullptr;
    if (exit_state_addr != 0) {
        std::atomic_ref<s32>(*reinterpret_cast<s32*>(exit_state_addr))
            .store(1, std::memory_order_release);
        WakeSimpleUmtxKey(exit_state_addr);
    }
#ifdef _WIN32
    return 0;
#else
    return nullptr;
#endif
}

s32 LaunchLleGuestThread(const GuestThrParam& param, s64* out_tid) {
    auto rec = std::make_shared<LleThreadRecord>();
    const s32 new_tid = g_next_lle_tid.fetch_add(1, std::memory_order_relaxed);
    rec->tid = new_tid;
    rec->thread.tid.store(new_tid, std::memory_order_release);
    rec->thread.magic = Libraries::Kernel::Pthread::ThrMagic;
    rec->thread.start_routine =
        reinterpret_cast<Libraries::Kernel::PthreadEntryFunc>(param.start_func);
    rec->host_ctx->name = fmt::format("Thread{}", new_tid);
    rec->thread.attr = Libraries::Kernel::DefaultPthreadAttr();
    rec->thread.attr.stackaddr_attr = reinterpret_cast<void*>(param.stack_base);
    rec->thread.attr.stacksize_attr = param.stack_size;
    rec->host_ctx->owner_proc = &CurProc();
    rec->host_ctx->native_thr = std::make_unique<NativeThread>();
    if (param.rtp != 0) {
        GuestRtprio rtp{};
        std::memcpy(&rtp, reinterpret_cast<const void*>(param.rtp), sizeof(rtp));
        rec->thread.attr.prio = rtp.prio;
    }
    if (param.child_tid != 0) {
        const s64 tid64 = new_tid;
        std::memcpy(reinterpret_cast<void*>(param.child_tid), &tid64, sizeof(tid64));
    }
    if (param.parent_tid != 0) {
        const s64 tid64 = new_tid;
        std::memcpy(reinterpret_cast<void*>(param.parent_tid), &tid64, sizeof(tid64));
    }
    if (out_tid != nullptr) {
        *out_tid = new_tid;
    }
    Libraries::Kernel::ThrState::Instance()->RegisterHostContext(&rec->thread, rec->host_ctx);
    {
        std::scoped_lock lk{g_lle_threads_mutex};
        g_lle_threads[new_tid] = rec;
    }
    auto* launch = new LleThreadLaunchArgs{rec, param, &CurProc()};
    if (rec->host_ctx->native_thr->Create(LleThreadEntry, launch) != 0) {
        delete launch;
        {
            std::scoped_lock lk{g_lle_threads_mutex};
            g_lle_threads.erase(new_tid);
        }
        Libraries::Kernel::ThrState::Instance()->UnregisterHostContext(&rec->thread);
        return POSIX_EAGAIN;
    }
    return 0;
}

s32 DeliverSignalToPidThread(Proc& proc, s64 target_tid, s32 sig) {
    if (sig != 0 && (sig < 1 || sig > 128)) {
        return POSIX_EINVAL;
    }
    return WithGuestThreadByTid(target_tid,
                                [&proc, sig](Libraries::Kernel::Pthread& thread,
                                             Libraries::Kernel::HostThreadContext* host_ctx) {
                                    if (host_ctx == nullptr || host_ctx->owner_proc != &proc) {
                                        return POSIX_ESRCH;
                                    }
                                    if (sig != 0) {
                                        thread.QueueSignal(sig);
                                        if (!thread.IsSignalBlocked(sig)) {
                                            thread.WakeForSignal();
                                        }
                                    }
                                    return 0;
                                });
}

} // namespace

static void PS4_SYSV_ABI DispatchGuestSyscallImpl(void* raw_regs);

extern "C" void DispatchGuestSyscall(SyscallRegs* regs) {
    auto* host_ctx = Libraries::Kernel::g_curhostthread;
    const VAddr prev_rsp =
        host_ctx != nullptr
            ? host_ctx->active_syscall_guest_rsp.exchange(regs->rsp, std::memory_order_release)
            : 0;
    const VAddr prev_rip =
        host_ctx != nullptr
            ? host_ctx->active_syscall_guest_rip.exchange(regs->rip, std::memory_order_release)
            : 0;
    SCOPE_EXIT {
        if (host_ctx != nullptr) {
            host_ctx->active_syscall_guest_rsp.store(prev_rsp, std::memory_order_release);
            host_ctx->active_syscall_guest_rip.store(prev_rip, std::memory_order_release);
        }
    };
    RunOnHostSyscallStack(regs, &DispatchGuestSyscallImpl);
}

static void PS4_SYSV_ABI DispatchGuestSyscallImpl(void* raw_regs) {
    using namespace Libraries::Kernel;
    auto* regs = static_cast<SyscallRegs*>(raw_regs);
    const u64 num = regs->rax;
    const u64 arg1 = regs->rdi;
    const u64 arg2 = regs->rsi;
    const u64 arg3 = regs->rdx;
    const u64 arg4 = regs->r10;
    const u64 arg5 = regs->r8;
    const u64 arg6 = regs->r9;

    *Libraries::Kernel::__Error() = 0;
    if (num != 1 && num != 431 && num != 601 &&
        CurProc().terminating.load(std::memory_order_acquire)) {
        ExitCurrentLleThreadIfActive();
        regs->rax = static_cast<u32>(POSIX_EINTR);
        regs->rflags |= 1ULL;
        return;
    }
    const VAddr prev_caller = g_guest_caller_address;
    g_guest_caller_address = regs->rip;
    SCOPE_EXIT {
        g_guest_caller_address = prev_caller;
        if (num != 1 && num != 431 && num != 601 &&
            CurProc().terminating.load(std::memory_order_acquire)) {
            ExitCurrentLleThreadIfActive();
        }
    };

    regs->rdx = 0;
    regs->rflags &= ~1ULL;
    s32 bsd_err = 0;
    switch (num) {
    case 1: { // sys_exit
        const s32 status = static_cast<s32>(arg1);
        LOG_INFO(Lib_Kernel, "sys_exit({})", status);
        if (CurProc().pid != PrimaryProc().pid) {
            Libraries::Kernel::exit(status);
            return;
        }
        std::quick_exit(status);
    }
    case 2:     // sys_fork
    case 66:    // sys_vfork
    case 251:   // sys_rfork
    case 377:   // afs3_syscall
    case 384:   // __mac_get_proc
    case 385:   // __mac_set_proc
    case 386:   // __mac_get_fd
    case 387:   // __mac_get_file
    case 388:   // __mac_set_fd
    case 389:   // __mac_set_file
    case 409:   // __mac_get_pid
    case 410:   // __mac_get_link
    case 411:   // __mac_set_link
    case 415: { // __mac_execve
        bsd_err = POSIX_ENOSYS;
        break;
    }
    case 26:    // sys_ptrace
    case 45:    // sys_ktrace
    case 55:    // sys_reboot
    case 85:    // sys_swapon
    case 304:   // sys_kldload
    case 305:   // sys_kldunload
    case 444: { // sys_kldunloadf
        bsd_err = POSIX_EPERM;
        break;
    }
    case 44: { // sys_profil
        regs->rax = 0;
        return;
    }
    case 306:   // sys_kldfind
    case 308:   // sys_kldstat
    case 309:   // sys_kldfirstmod
    case 337: { // sys_kldsym
        bsd_err = POSIX_ENOENT;
        break;
    }
    case 307: { // sys_kldnext
        regs->rax = 0;
        return;
    }
    case 3: { // sys_read
        const s64 ret = posix_read(static_cast<s32>(arg1), reinterpret_cast<void*>(arg2), arg3);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 4: { // sys_write
        const s64 ret =
            posix_write(static_cast<s32>(arg1), reinterpret_cast<const void*>(arg2), arg3);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 5: { // sys_open
        const s32 ret = posix_open(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2),
                                   static_cast<u16>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 6: { // sys_close
        const s32 ret = posix_close(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 7: { // sys_wait4
        const auto ret = posix_wait4(static_cast<s32>(arg1), reinterpret_cast<s32*>(arg2),
                                     static_cast<s32>(arg3), reinterpret_cast<void*>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 9: { // sys_link
        const auto ret =
            posix_link(reinterpret_cast<const char*>(arg1), reinterpret_cast<const char*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 10: { // sys_unlink
        const auto ret = posix_unlink(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 12: { // sys_chdir
        const auto ret = posix_chdir(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 13: { // sys_fchdir
        const auto ret = posix_fchdir(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 14: { // sys_mknod
        const auto ret = posix_mknod(reinterpret_cast<const char*>(arg1), static_cast<u16>(arg2),
                                     static_cast<u32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 15: { // sys_chmod
        const auto ret = posix_chmod(reinterpret_cast<const char*>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 16: { // sys_chown
        bsd_err = POSIX_EPERM;
        break;
    }
    case 20: { // sys_getpid
        regs->rax = static_cast<u64>(CurProc().pid);
        return;
    }
    case 21: { // sys_mount
        const auto ret =
            posix_mount(reinterpret_cast<const char*>(arg1), reinterpret_cast<const char*>(arg2),
                        static_cast<s32>(arg3), reinterpret_cast<void*>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 22: { // sys_unmount
        const auto ret = posix_unmount(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 23: { // sys_setuid
        const auto ret = posix_setuid(static_cast<u32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 24: { // sys_getuid
        regs->rax = static_cast<u64>(posix_getuid());
        return;
    }
    case 25: { // sys_geteuid
        regs->rax = static_cast<u64>(posix_geteuid());
        return;
    }
    case 43: { // sys_getegid
        regs->rax = static_cast<u64>(posix_getegid());
        return;
    }
    case 47: { // sys_getgid
        regs->rax = static_cast<u64>(posix_getgid());
        return;
    }
    case 253: { // sys_issetugid
        regs->rax = 0;
        return;
    }
    case 27: { // sys_recvmsg
        const auto ret = Libraries::Net::sys_recvmsg(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<Libraries::Net::OrbisNetMsghdr*>(arg2), static_cast<int>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 28: { // sys_sendmsg
        const auto ret = Libraries::Net::sys_sendmsg(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<const Libraries::Net::OrbisNetMsghdr*>(arg2), static_cast<int>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 29: { // sys_recvfrom
        const auto ret = Libraries::Net::sys_recvfrom(
            static_cast<Libraries::Net::OrbisNetId>(arg1), reinterpret_cast<void*>(arg2), arg3,
            static_cast<int>(arg4), reinterpret_cast<Libraries::Net::OrbisNetSockaddr*>(arg5),
            reinterpret_cast<u32*>(arg6));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 30: { // sys_accept
        const auto ret =
            Libraries::Net::sys_accept(static_cast<Libraries::Net::OrbisNetId>(arg1),
                                       reinterpret_cast<Libraries::Net::OrbisNetSockaddr*>(arg2),
                                       reinterpret_cast<u32*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 31: { // sys_getpeername
        const auto ret = Libraries::Net::sys_getpeername(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<Libraries::Net::OrbisNetSockaddr*>(arg2),
            reinterpret_cast<u32*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 32: { // sys_getsockname
        const auto ret = Libraries::Net::sys_getsockname(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<Libraries::Net::OrbisNetSockaddr*>(arg2),
            reinterpret_cast<u32*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 33: { // sys_access
        const s32 ret = posix_access(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 34: { // sys_chflags
        const auto ret = posix_chflags(reinterpret_cast<const char*>(arg1), arg2);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 35: { // sys_fchflags
        const auto ret = posix_fchflags(static_cast<s32>(arg1), arg2);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 36: { // sys_sync
        posix_sync();
        regs->rax = 0;
        return;
    }
    case 37: { // sys_kill
        const auto ret = posix_kill(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 39: { // sys_getppid
        regs->rax = static_cast<u64>(CurProc().ppid);
        return;
    }
    case 49: { // sys_getlogin
        const auto ret = posix_getlogin(reinterpret_cast<char*>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 50: { // sys_setlogin
        const auto ret = posix_setlogin(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 41: { // sys_dup
        const auto ret = posix_dup(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 42: { // sys_pipe
        s32 fds[2]{};
        if (posix_pipe(fds) == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(fds[0]);
        regs->rdx = static_cast<u64>(fds[1]);
        return;
    }
    case 53: { // sys_sigaltstack
        const auto ret = posix_sigaltstack(
            reinterpret_cast<const Libraries::Kernel::OrbisKernelExceptionHandlerStack*>(arg1),
            reinterpret_cast<Libraries::Kernel::OrbisKernelExceptionHandlerStack*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 54: { // sys_ioctl
        const s32 ret = kernel_ioctl(static_cast<s32>(arg1), static_cast<u32>(arg2),
                                     reinterpret_cast<void*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 56: { // sys_revoke
        const auto ret = posix_revoke(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 57: { // sys_symlink
        const auto ret =
            posix_symlink(reinterpret_cast<const char*>(arg1), reinterpret_cast<const char*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 58: { // sys_readlink
        const auto ret = posix_readlink(reinterpret_cast<const char*>(arg1),
                                        reinterpret_cast<char*>(arg2), static_cast<size_t>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 59: { // sys_execve
        const auto ret =
            posix_execve(reinterpret_cast<const char*>(arg1), reinterpret_cast<char* const*>(arg2),
                         reinterpret_cast<char* const*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 60: { // sys_umask
        regs->rax = static_cast<u64>(posix_umask(static_cast<s32>(arg1)));
        return;
    }
    case 61: { // sys_chroot
        const auto ret = posix_chroot(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 65: { // sys_msync
        const s32 ret = posix_msync(reinterpret_cast<void*>(arg1), arg2, static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 73: { // sys_munmap
        const s32 ret = posix_munmap(static_cast<VAddr>(arg1), arg2);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 74: { // sys_mprotect
        const s32 ret = posix_mprotect(static_cast<VAddr>(arg1), arg2, static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 75: { // sys_madvise
        const s32 ret = posix_madvise(reinterpret_cast<void*>(arg1), arg2, static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 78: { // sys_mincore
        const s32 ret =
            posix_mincore(reinterpret_cast<const void*>(arg1), arg2, reinterpret_cast<u8*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 79: { // sys_getgroups
        const auto ret = posix_getgroups(static_cast<u32>(arg1), reinterpret_cast<u32*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 80: { // sys_setgroups
        const auto ret =
            posix_setgroups(static_cast<s32>(arg1), reinterpret_cast<const u32*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 82: { // sys_setpgid
        const auto ret = posix_setpgid(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 83: { // sys_setitimer
        const auto ret = posix_setitimer(static_cast<u32>(arg1),
                                         reinterpret_cast<const OrbisKernelItimerval*>(arg2),
                                         reinterpret_cast<OrbisKernelItimerval*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 86: { // sys_getitimer
        const auto ret =
            posix_getitimer(static_cast<u32>(arg1), reinterpret_cast<OrbisKernelItimerval*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 89: { // sys_getdtablesize
        OrbisKernelRlimit rl{};
        if (posix_getrlimit(8 /*RLIMIT_NOFILE*/, &rl) == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(rl.rlim_cur);
        return;
    }
    case 90: { // sys_dup2
        const s32 ret = posix_dup2(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 92: { // sys_fcntl
        const s32 ret =
            posix_fcntl(static_cast<s32>(arg1), static_cast<s32>(arg2), static_cast<s64>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 93: { // sys_select
        const s32 ret =
            posix_select(static_cast<s32>(arg1), reinterpret_cast<GuestFdSet*>(arg2),
                         reinterpret_cast<GuestFdSet*>(arg3), reinterpret_cast<GuestFdSet*>(arg4),
                         reinterpret_cast<OrbisKernelTimeval*>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 95: { // sys_fsync
        const auto ret = posix_fsync(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 96: { // sys_setpriority
        const auto ret = posix_setpriority(static_cast<s32>(arg1), static_cast<s32>(arg2),
                                           static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 97: { // sys_socket
        const auto ret = Libraries::Net::sys_socket(static_cast<int>(arg1), static_cast<int>(arg2),
                                                    static_cast<int>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 98: { // sys_connect
        const auto ret = Libraries::Net::sys_connect(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<const Libraries::Net::OrbisNetSockaddr*>(arg2),
            static_cast<u32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 99: { // __sys_netcontrol
        const auto ret = Libraries::Net::sys_netcontrol(
            static_cast<Libraries::Net::OrbisNetId>(arg1), static_cast<int>(arg2),
            reinterpret_cast<void*>(arg3), static_cast<u32>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 100: { // sys_getpriority
        const auto ret = posix_getpriority(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 101: { // __sys_netabort
        const auto ret = Libraries::Net::sys_netabort(static_cast<Libraries::Net::OrbisNetId>(arg1),
                                                      static_cast<int>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 102: { // __sys_netgetsockinfo
        const auto ret = Libraries::Net::sys_netgetsockinfo(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<Libraries::Net::OrbisNetSockInfo*>(arg2), static_cast<s32>(arg3),
            static_cast<s32>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 104: { // sys_bind
        const auto ret = Libraries::Net::sys_bind(
            static_cast<Libraries::Net::OrbisNetId>(arg1),
            reinterpret_cast<const Libraries::Net::OrbisNetSockaddr*>(arg2),
            static_cast<u32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 105: { // sys_setsockopt
        const auto ret = Libraries::Net::sys_setsockopt(
            static_cast<Libraries::Net::OrbisNetId>(arg1), static_cast<int>(arg2),
            static_cast<int>(arg3), reinterpret_cast<const void*>(arg4), static_cast<u32>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 106: { // sys_listen
        const auto ret = Libraries::Net::sys_listen(static_cast<Libraries::Net::OrbisNetId>(arg1),
                                                    static_cast<int>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 113: { // __sys_socketex
        const auto ret = Libraries::Net::sys_socketex(
            reinterpret_cast<const char*>(arg1), static_cast<int>(arg2), static_cast<int>(arg3),
            static_cast<int>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 114: { // __sys_socketclose
        const auto ret =
            Libraries::Net::sys_socketclose(static_cast<Libraries::Net::OrbisNetId>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 118: { // sys_getsockopt
        const auto ret = Libraries::Net::sys_getsockopt(
            static_cast<Libraries::Net::OrbisNetId>(arg1), static_cast<int>(arg2),
            static_cast<int>(arg3), reinterpret_cast<void*>(arg4), reinterpret_cast<u32*>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 116: { // sys_gettimeofday
        const s32 ret = posix_gettimeofday(reinterpret_cast<OrbisKernelTimeval*>(arg1),
                                           reinterpret_cast<OrbisKernelTimezone*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 117: { // sys_getrusage
        const auto ret =
            posix_getrusage(static_cast<s32>(arg1), reinterpret_cast<OrbisKernelRusage*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 122: { // sys_settimeofday
        const auto ret = posix_settimeofday(reinterpret_cast<OrbisKernelTimeval*>(arg1),
                                            reinterpret_cast<OrbisKernelTimezone*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 123: { // sys_fchown
        const auto ret =
            posix_fchown(static_cast<s32>(arg1), static_cast<u32>(arg2), static_cast<u32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 124: { // sys_fchmod
        const auto ret = posix_fchmod(static_cast<s32>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 125: { // __sys_netgetiflist
        const auto ret = Libraries::Net::sys_netgetiflist(
            reinterpret_cast<void*>(arg1), static_cast<s32>(arg2), static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 126: { // sys_setreuid
        const auto ret = posix_setreuid(static_cast<u32>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 127: { // sys_setregid
        const auto ret = posix_setregid(static_cast<u32>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 120: { // sys_readv
        const s64 ret =
            posix_readv(static_cast<s32>(arg1), reinterpret_cast<const OrbisKernelIovec*>(arg2),
                        static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 121: { // sys_writev
        const s64 ret =
            posix_writev(static_cast<s32>(arg1), reinterpret_cast<const OrbisKernelIovec*>(arg2),
                         static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 128: { // sys_rename
        const s32 ret =
            posix_rename(reinterpret_cast<const char*>(arg1), reinterpret_cast<const char*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 131: { // sys_flock
        const auto ret = posix_flock(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 132: { // sys_mkfifo
        const auto ret = posix_mkfifo(reinterpret_cast<const char*>(arg1), static_cast<u16>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 133: { // sys_sendto
        const auto ret = Libraries::Net::sys_sendto(
            static_cast<Libraries::Net::OrbisNetId>(arg1), reinterpret_cast<const void*>(arg2),
            arg3, static_cast<int>(arg4),
            reinterpret_cast<const Libraries::Net::OrbisNetSockaddr*>(arg5),
            static_cast<u32>(arg6));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 134: { // sys_shutdown
        const auto ret = Libraries::Net::sys_shutdown(static_cast<Libraries::Net::OrbisNetId>(arg1),
                                                      static_cast<int>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 135: { // sys_socketpair
        const auto ret =
            Libraries::Net::sys_socketpair(static_cast<int>(arg1), static_cast<int>(arg2),
                                           static_cast<int>(arg3), reinterpret_cast<int*>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 136: { // sys_mkdir
        const s32 ret = posix_mkdir(reinterpret_cast<const char*>(arg1), static_cast<u16>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 137: { // sys_rmdir
        const s32 ret = posix_rmdir(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 138: { // sys_utimes
        const auto ret = posix_utimes(reinterpret_cast<const char*>(arg1),
                                      reinterpret_cast<const OrbisKernelTimeval*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 140: { // sys_adjtime
        const auto ret = posix_adjtime(reinterpret_cast<const OrbisKernelTimeval*>(arg1),
                                       reinterpret_cast<OrbisKernelTimeval*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 141: { // __sys_kqueueex
        const auto ret = posix_kqueue();
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 147: { // sys_setsid
        CurProc().sid = CurProc().pid;
        CurProc().pgid = CurProc().pid;
        regs->rax = static_cast<u64>(CurProc().pid);
        return;
    }
    case 310: { // sys_getsid
        const auto ret = posix_getsid(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 314: { // sys_aio_return
        const auto ret = posix_aio_return(reinterpret_cast<OrbisPosixAiocb*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 315: { // sys_aio_suspend
        const auto ret = posix_aio_suspend(reinterpret_cast<const OrbisPosixAiocb* const*>(arg1),
                                           static_cast<s32>(arg2),
                                           reinterpret_cast<const OrbisKernelTimespec*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 316: { // sys_aio_cancel
        const auto ret =
            posix_aio_cancel(static_cast<s32>(arg1), reinterpret_cast<OrbisPosixAiocb*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 317: { // sys_aio_error
        const auto ret = posix_aio_error(reinterpret_cast<const OrbisPosixAiocb*>(arg1));
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 165: { // sys_sysarch
        constexpr s32 Amd64GetFsBase = 128;
        constexpr s32 Amd64SetFsBase = 129;
        const s32 op = static_cast<s32>(arg1);
        if (op == Amd64SetFsBase) {
            if (arg2 == 0) {
                bsd_err = POSIX_EFAULT;
                break;
            }
            void* base{};
            std::memcpy(&base, reinterpret_cast<const void*>(arg2), sizeof(base));
            g_guest_fsbase = base;
            if (base != nullptr) {
                SetTcbBase(base);
            }
            regs->rax = 0;
            return;
        }
        if (op == Amd64GetFsBase) {
            if (arg2 == 0) {
                bsd_err = POSIX_EFAULT;
                break;
            }
            void* base =
                g_guest_fsbase != nullptr
                    ? g_guest_fsbase
                    : (g_curthread != nullptr ? static_cast<void*>(g_curthread->tcb) : nullptr);
            std::memcpy(reinterpret_cast<void*>(arg2), &base, sizeof(base));
            regs->rax = 0;
            return;
        }
        LOG_WARNING(Lib_Kernel, "sys_sysarch: unhandled op {}", op);
        bsd_err = POSIX_EINVAL;
        break;
    }
    case 188: { // sys_stat
        const s32 ret = posix_stat(reinterpret_cast<const char*>(arg1),
                                   reinterpret_cast<OrbisKernelStat*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 189: { // sys_fstat
        const s32 ret =
            posix_fstat(static_cast<s32>(arg1), reinterpret_cast<OrbisKernelStat*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 190: { // sys_lstat
        const s32 ret = posix_lstat(reinterpret_cast<const char*>(arg1),
                                    reinterpret_cast<OrbisKernelStat*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 191: { // sys_pathconf
        const auto ret =
            posix_pathconf(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 192: { // sys_fpathconf
        const auto ret = posix_fpathconf(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 182: { // sys_setegid
        const auto ret = posix_setegid(static_cast<u32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 183: { // sys_seteuid
        const auto ret = posix_seteuid(static_cast<u32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 194: { // sys_getrlimit
        const auto ret =
            posix_getrlimit(static_cast<s32>(arg1), reinterpret_cast<OrbisKernelRlimit*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 195: { // sys_setrlimit
        const auto ret = posix_setrlimit(static_cast<s32>(arg1),
                                         reinterpret_cast<const OrbisKernelRlimit*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 196: { // sys_getdirentries
        const s64 ret = posix_getdents(static_cast<s32>(arg1), reinterpret_cast<char*>(arg2),
                                       static_cast<u64>(arg3));
        if (ret >= 0 && arg4 != 0) {
            const s64 pos = posix_lseek(static_cast<s32>(arg1), 0, 1 /*SEEK_CUR*/);
            std::memcpy(reinterpret_cast<void*>(arg4), &pos, sizeof(pos));
        }
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 202: { // sys_sysctl
        const s32 ret =
            posix_sysctl(reinterpret_cast<const s32*>(arg1), static_cast<u32>(arg2),
                         reinterpret_cast<void*>(arg3), reinterpret_cast<size_t*>(arg4),
                         reinterpret_cast<const void*>(arg5), static_cast<size_t>(arg6));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 203: { // sys_mlock
        const auto ret = posix_mlock(reinterpret_cast<const void*>(arg1), arg2);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 204: { // sys_munlock
        const auto ret = posix_munlock(reinterpret_cast<const void*>(arg1), arg2);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 206: { // sys_futimes
        const auto ret = posix_futimes(static_cast<s32>(arg1),
                                       reinterpret_cast<const OrbisKernelTimeval*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 209: { // sys_poll
        const s32 ret = posix_poll(reinterpret_cast<OrbisPollFd*>(arg1), static_cast<u32>(arg2),
                                   static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 232: { // sys_clock_gettime
        const s32 ret = posix_clock_gettime(static_cast<u32>(arg1),
                                            reinterpret_cast<OrbisKernelTimespec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 233: { // sys_clock_settime
        const auto ret = posix_clock_settime(static_cast<s32>(arg1),
                                             reinterpret_cast<OrbisKernelTimespec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 234: { // sys_clock_getres
        const s32 ret = posix_clock_getres(static_cast<u32>(arg1),
                                           reinterpret_cast<OrbisKernelTimespec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 235: { // sys_ktimer_create
        const auto ret =
            posix_ktimer_create(static_cast<u32>(arg1), reinterpret_cast<const void*>(arg2),
                                reinterpret_cast<s32*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 236: { // sys_ktimer_delete
        const auto ret = posix_ktimer_delete(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 237: { // sys_ktimer_settime
        const auto ret = posix_ktimer_settime(static_cast<s32>(arg1), static_cast<s32>(arg2),
                                              reinterpret_cast<const OrbisKernelItimerspec*>(arg3),
                                              reinterpret_cast<OrbisKernelItimerspec*>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 238: { // sys_ktimer_gettime
        const auto ret = posix_ktimer_gettime(static_cast<s32>(arg1),
                                              reinterpret_cast<OrbisKernelItimerspec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 239: { // sys_ktimer_getoverrun
        const auto ret = posix_ktimer_getoverrun(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 240: { // sys_nanosleep
        const s32 ret = posix_nanosleep(reinterpret_cast<const OrbisKernelTimespec*>(arg1),
                                        reinterpret_cast<OrbisKernelTimespec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 272: { // sys_getdents
        const s64 ret = posix_getdents(static_cast<s32>(arg1), reinterpret_cast<char*>(arg2),
                                       static_cast<u64>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 254: { // sys_lchown
        const auto ret = posix_lchown(reinterpret_cast<const char*>(arg1), static_cast<u32>(arg2),
                                      static_cast<u32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 255: { // sys_aio_read
        const auto ret = posix_aio_read(reinterpret_cast<OrbisPosixAiocb*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 256: { // sys_aio_write
        const auto ret = posix_aio_write(reinterpret_cast<OrbisPosixAiocb*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 274: { // sys_lchmod
        const auto ret = posix_lchmod(reinterpret_cast<const char*>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 276: { // sys_lutimes
        const auto ret = posix_lutimes(reinterpret_cast<const char*>(arg1),
                                       reinterpret_cast<const OrbisKernelTimeval*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 289: { // sys_preadv
        const auto ret =
            posix_preadv(static_cast<s32>(arg1), reinterpret_cast<const OrbisKernelIovec*>(arg2),
                         static_cast<s32>(arg3), static_cast<s64>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 290: { // sys_pwritev
        const auto ret =
            posix_pwritev(static_cast<s32>(arg1), reinterpret_cast<const OrbisKernelIovec*>(arg2),
                          static_cast<s32>(arg3), static_cast<s64>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 324: { // sys_mlockall
        const auto ret = posix_mlockall(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 325: { // sys_munlockall
        const auto ret = posix_munlockall();
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 326: { // sys___getcwd
        const auto ret = posix_getcwd(reinterpret_cast<char*>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 327: { // sys_sched_setparam
        if (arg2 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (arg1 != 0 && static_cast<s32>(arg1) != CurProc().pid) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        SchedParam param{};
        std::memcpy(&param, reinterpret_cast<const void*>(arg2), sizeof(param));
        if (g_curthread != nullptr) {
            g_curthread->attr.prio = param.sched_priority;
        }
        regs->rax = 0;
        return;
    }
    case 328: { // sys_sched_getparam
        if (arg2 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (arg1 != 0 && static_cast<s32>(arg1) != CurProc().pid) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        SchedParam param{};
        param.sched_priority =
            g_curthread != nullptr ? g_curthread->attr.prio : ORBIS_KERNEL_PRIO_FIFO_DEFAULT;
        std::memcpy(reinterpret_cast<void*>(arg2), &param, sizeof(param));
        regs->rax = 0;
        return;
    }
    case 329: { // sys_sched_setscheduler
        if (arg3 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (arg1 != 0 && static_cast<s32>(arg1) != CurProc().pid) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        const auto policy = static_cast<SchedPolicy>(static_cast<u32>(arg2));
        if (policy != SchedPolicy::Fifo && policy != SchedPolicy::Other &&
            policy != SchedPolicy::RoundRobin) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        SchedParam param{};
        std::memcpy(&param, reinterpret_cast<const void*>(arg3), sizeof(param));
        if (g_curthread != nullptr) {
            g_curthread->attr.sched_policy = policy;
            g_curthread->attr.prio = param.sched_priority;
        }
        regs->rax = 0;
        return;
    }
    case 330: { // sys_sched_getscheduler
        if (arg1 != 0 && static_cast<s32>(arg1) != CurProc().pid) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        const SchedPolicy policy =
            g_curthread != nullptr ? g_curthread->attr.sched_policy : SchedPolicy::Fifo;
        regs->rax = static_cast<u64>(policy);
        return;
    }
    case 331: { // sys_sched_yield
        std::this_thread::yield();
        regs->rax = 0;
        return;
    }
    case 332:   // sys_sched_get_priority_max
    case 333: { // sys_sched_get_priority_min
        const auto policy = static_cast<SchedPolicy>(static_cast<u32>(arg1));
        const bool is_max = (num == 332);
        s32 prio = 0;
        switch (policy) {
        case SchedPolicy::Fifo:
            prio = is_max ? ORBIS_KERNEL_PRIO_FIFO_HIGHEST : ORBIS_KERNEL_PRIO_FIFO_LOWEST;
            break;
        case SchedPolicy::Other:
            prio = is_max ? ORBIS_KERNEL_PRIO_OTHER_HIGHEST : ORBIS_KERNEL_PRIO_OTHER_LOWEST;
            break;
        case SchedPolicy::RoundRobin:
            prio = is_max ? ORBIS_KERNEL_PRIO_RR_HIGHEST : ORBIS_KERNEL_PRIO_RR_LOWEST;
            break;
        default:
            regs->rax = static_cast<u32>(POSIX_EINVAL);
            regs->rflags |= 1ULL;
            return;
        }
        regs->rax = static_cast<u64>(prio);
        return;
    }
    case 334: { // sys_sched_rr_get_interval
        if (arg2 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (arg1 != 0 && static_cast<s32>(arg1) != CurProc().pid) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        constexpr OrbisKernelTimespec Quantum{.tv_sec = 0, .tv_nsec = 20'000'000};
        std::memcpy(reinterpret_cast<void*>(arg2), &Quantum, sizeof(Quantum));
        regs->rax = 0;
        return;
    }
    case 335: { // sys_utrace
        if (arg2 > 2048) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        if (arg2 > 0 && arg1 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 359: { // sys_aio_waitcomplete
        const auto ret = posix_aio_waitcomplete(reinterpret_cast<OrbisPosixAiocb**>(arg1),
                                                reinterpret_cast<const OrbisKernelTimespec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 340: { // sys_sigprocmask
        if (const s32 sys_err = posix_sigprocmask(
                static_cast<s32>(arg1), reinterpret_cast<const Libraries::Kernel::Sigset*>(arg2),
                reinterpret_cast<Libraries::Kernel::Sigset*>(arg3));
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 341: { // sys_sigsuspend
        const auto ret = posix_sigsuspend(reinterpret_cast<const Libraries::Kernel::Sigset*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 343: { // sys_sigpending
        const auto ret = posix_sigpending(reinterpret_cast<Libraries::Kernel::Sigset*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 345: { // sys_sigtimedwait
        const auto ret =
            posix_sigtimedwait(reinterpret_cast<const Libraries::Kernel::Sigset*>(arg1),
                               reinterpret_cast<Libraries::Kernel::Siginfo*>(arg2),
                               reinterpret_cast<const OrbisKernelTimespec*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 346: { // sys_sigwaitinfo
        const auto ret = posix_sigwaitinfo(reinterpret_cast<const Libraries::Kernel::Sigset*>(arg1),
                                           reinterpret_cast<Libraries::Kernel::Siginfo*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 362: { // sys_kqueue
        const auto ret = posix_kqueue();
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 363: { // sys_kevent
        const s32 ret =
            posix_kevent(static_cast<s32>(arg1), reinterpret_cast<OrbisKernelEvent*>(arg2), arg3,
                         reinterpret_cast<OrbisKernelEvent*>(arg4), arg5,
                         reinterpret_cast<OrbisKernelTimespec*>(arg6));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 378: { // sys_nmount
        const auto ret = posix_nmount(reinterpret_cast<const OrbisKernelIovec*>(arg1),
                                      static_cast<u32>(arg2), static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 379: { // sys_mtypeprotect
        if (const KernelError kerr = Memory::Instance()->ProtectType(
                static_cast<VAddr>(arg1), arg2, static_cast<DmemMemoryType>(static_cast<s32>(arg3)),
                static_cast<MemoryProt>(static_cast<s32>(arg4)));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 390: { // sys_kenv
        constexpr s32 KenvGet = 0;
        constexpr s32 KenvSet = 1;
        constexpr s32 KenvUnset = 2;
        constexpr s32 KenvDump = 3;
        constexpr size_t KenvNameMax = 128;
        constexpr size_t KenvValMax = 128;

        const s32 what = static_cast<s32>(arg1);
        const char* name_ptr = reinterpret_cast<const char*>(arg2);
        char* value_ptr = reinterpret_cast<char*>(arg3);
        const s32 len = static_cast<s32>(arg4);

        std::scoped_lock lk{g_kenv_mutex};
        if (what == KenvDump) {
            if (len < 0) {
                bsd_err = POSIX_EINVAL;
                break;
            }
            size_t needed = 0;
            size_t done = 0;
            const size_t buflen = static_cast<size_t>(len);
            for (const auto& [k, v] : g_kenv_vars) {
                const std::string entry = k + "=" + v;
                const size_t entry_len = entry.size() + 1;
                needed += entry_len;
                if (value_ptr != nullptr && done < buflen) {
                    const size_t chunk = std::min(entry_len, buflen - done);
                    std::memcpy(value_ptr + done, entry.data(), chunk);
                    done += chunk;
                }
            }
            regs->rax = (done == needed) ? 0 : needed;
            return;
        }
        if (name_ptr == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        const auto* sep = std::memchr(name_ptr, '\0', KenvNameMax);
        if (sep == nullptr) {
            bsd_err = POSIX_ENAMETOOLONG;
            break;
        }
        const size_t name_len = static_cast<const char*>(sep) - name_ptr;
        const std::string key(name_ptr, name_len);
        if (what == KenvGet) {
            const auto it = g_kenv_vars.find(key);
            if (it == g_kenv_vars.end()) {
                bsd_err = POSIX_ENOENT;
                break;
            }
            if (len < 0) {
                bsd_err = POSIX_EINVAL;
                break;
            }
            if (len > 0 && value_ptr == nullptr) {
                bsd_err = POSIX_EFAULT;
                break;
            }
            const size_t out_len = std::min(it->second.size() + 1, static_cast<size_t>(len));
            if (out_len > 0) {
                std::memcpy(value_ptr, it->second.c_str(), out_len);
            }
            regs->rax = out_len;
            return;
        }
        if (what == KenvSet) {
            if (len < 1) {
                bsd_err = POSIX_EINVAL;
                break;
            }
            if (value_ptr == nullptr) {
                bsd_err = POSIX_EFAULT;
                break;
            }
            const size_t max_copy = std::min<size_t>(static_cast<size_t>(len), KenvValMax);
            const auto* val_end = std::memchr(value_ptr, '\0', max_copy);
            const size_t val_len =
                val_end != nullptr ? static_cast<const char*>(val_end) - value_ptr : max_copy;
            g_kenv_vars[key] = std::string(value_ptr, val_len);
            regs->rax = 0;
            return;
        }
        if (what == KenvUnset) {
            if (g_kenv_vars.erase(key) == 0) {
                bsd_err = POSIX_ENOENT;
                break;
            }
            regs->rax = 0;
            return;
        }
        bsd_err = POSIX_EINVAL;
        break;
    }
    case 391: { // sys_lchflags
        const auto ret = posix_lchflags(reinterpret_cast<const char*>(arg1), arg2);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 392: { // sys_uuidgen
        auto* const store = reinterpret_cast<OrbisKernelUuid*>(arg1);
        const s32 count = static_cast<s32>(arg2);
        if (count < 1 || count > 2048) {
            regs->rax = static_cast<u32>(POSIX_EINVAL);
            regs->rflags |= 1ULL;
            return;
        }
        if (store == nullptr) {
            regs->rax = static_cast<u32>(POSIX_EFAULT);
            regs->rflags |= 1ULL;
            return;
        }
        for (s32 i = 0; i < count; ++i) {
            const s32 ret = sceKernelUuidCreate(&store[i]);
            if (ret != ORBIS_OK) {
                regs->rax = static_cast<u32>(ret & 0xffffU);
                regs->rflags |= 1ULL;
                return;
            }
        }
        regs->rax = 0;
        return;
    }
    case 393: { // sys_sendfile
        s32 flags = 0;
        std::memcpy(&flags, reinterpret_cast<const void*>(regs->rsp + 8), sizeof(flags));
        const auto ret = posix_sendfile(
            static_cast<s32>(arg1), static_cast<s32>(arg2), static_cast<s64>(arg3), arg4,
            reinterpret_cast<const void*>(arg5), reinterpret_cast<s64*>(arg6), flags);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 395: { // sys_getfsstat
        const auto ret = posix_getfsstat(reinterpret_cast<OrbisKernelStatfs*>(arg1),
                                         static_cast<s64>(arg2), static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 396: { // sys_statfs
        const auto ret = posix_statfs(reinterpret_cast<const char*>(arg1),
                                      reinterpret_cast<OrbisKernelStatfs*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 397: { // sys_fstatfs
        const auto ret =
            posix_fstatfs(static_cast<s32>(arg1), reinterpret_cast<OrbisKernelStatfs*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 400: { // sys_ksem_close
        const auto ret = posix_ksem_close(static_cast<s64>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 401: { // sys_ksem_post
        const auto ret = posix_ksem_post(static_cast<s64>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 402: { // sys_ksem_wait
        const auto ret = posix_ksem_wait(static_cast<s64>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 403: { // sys_ksem_trywait
        const auto ret = posix_ksem_trywait(static_cast<s64>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 404: { // sys_ksem_init
        const auto ret = posix_ksem_init(reinterpret_cast<s64*>(arg1), static_cast<u32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 405: { // sys_ksem_open
        const auto ret =
            posix_ksem_open(reinterpret_cast<s64*>(arg1), reinterpret_cast<const char*>(arg2),
                            static_cast<s32>(arg3), static_cast<u16>(arg4), static_cast<u32>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 406: { // sys_ksem_unlink
        const auto ret = posix_ksem_unlink(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 407: { // sys_ksem_getvalue
        const auto ret = posix_ksem_getvalue(static_cast<s64>(arg1), reinterpret_cast<s32*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 408: { // sys_ksem_destroy
        const auto ret = posix_ksem_destroy(static_cast<s64>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 416: { // sys_sigaction
        const auto ret = Libraries::Kernel::SysSigaction(
            static_cast<s32>(arg1), reinterpret_cast<const Libraries::Kernel::Sigaction*>(arg2),
            reinterpret_cast<Libraries::Kernel::Sigaction*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 417: { // sys_sigreturn
        const auto* ucp = reinterpret_cast<const Libraries::Kernel::Ucontext*>(arg1);
        if (ucp == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        Libraries::Kernel::ApplyActiveSigreturn(ucp);
        posix_sigprocmask(POSIX_SIG_SETMASK, &ucp->uc_sigmask, nullptr);
        regs->rax = 0;
        return;
    }
    case 421: { // sys_getcontext
        auto* const ucp = reinterpret_cast<Libraries::Kernel::Ucontext*>(arg1);
        if (ucp == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (g_curthread != nullptr) {
            Libraries::Kernel::GetThreadUserContext(*g_curthread,
                                                    Libraries::Kernel::g_curhostthread, ucp);
        } else {
            std::memset(ucp, 0, sizeof(*ucp));
        }
        ucp->uc_mcontext.mc_rax = 0;
        posix_sigprocmask(POSIX_SIG_BLOCK, nullptr, &ucp->uc_sigmask);
        regs->rax = 0;
        return;
    }
    case 422: { // sys_setcontext
        const auto* const ucp = reinterpret_cast<const Libraries::Kernel::Ucontext*>(arg1);
        if (ucp == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        posix_sigprocmask(POSIX_SIG_SETMASK, &ucp->uc_sigmask, nullptr);
        if (g_curthread != nullptr) {
            Libraries::Kernel::SetThreadUserContext(*g_curthread,
                                                    Libraries::Kernel::g_curhostthread, ucp);
        }
        regs->rax = 0;
        return;
    }
    case 423: { // sys_swapcontext
        auto* const oucp = reinterpret_cast<Libraries::Kernel::Ucontext*>(arg1);
        const auto* const ucp = reinterpret_cast<const Libraries::Kernel::Ucontext*>(arg2);
        if (oucp == nullptr || ucp == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (g_curthread != nullptr) {
            Libraries::Kernel::GetThreadUserContext(*g_curthread,
                                                    Libraries::Kernel::g_curhostthread, oucp);
            oucp->uc_mcontext.mc_rax = 0;
            posix_sigprocmask(POSIX_SIG_BLOCK, nullptr, &oucp->uc_sigmask);
            posix_sigprocmask(POSIX_SIG_SETMASK, &ucp->uc_sigmask, nullptr);
            Libraries::Kernel::SetThreadUserContext(*g_curthread,
                                                    Libraries::Kernel::g_curhostthread, ucp);
        } else {
            std::memset(oucp, 0, sizeof(*oucp));
        }
        regs->rax = 0;
        return;
    }
    case 429: { // sys_sigwait
        if (const s32 sys_err =
                posix_sigwait(reinterpret_cast<const Libraries::Kernel::Sigset*>(arg1),
                              reinterpret_cast<s32*>(arg2));
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 430: { // sys_thr_create
        if (arg1 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        Libraries::Kernel::Ucontext uc{};
        std::memcpy(&uc, reinterpret_cast<const void*>(arg1), sizeof(uc));
        if (uc.uc_mcontext.mc_rip == 0) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        GuestThrParam param{};
        param.start_func = uc.uc_mcontext.mc_rip;
        param.arg = uc.uc_mcontext.mc_rdi;
        param.stack_base = uc.uc_stack.ss_sp != nullptr ? reinterpret_cast<VAddr>(uc.uc_stack.ss_sp)
                                                        : uc.uc_mcontext.mc_rsp;
        param.stack_size = uc.uc_stack.ss_size != 0 ? uc.uc_stack.ss_size : 64_KB;
        param.parent_tid = arg2;
        if (const s32 err = LaunchLleGuestThread(param, nullptr); err != 0) {
            bsd_err = err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 431: { // sys_thr_exit
        if (t_lle_exit_jmp != nullptr) {
            t_lle_exit_state_addr = arg1;
            std::longjmp(*t_lle_exit_jmp, 1);
        }
        if (arg1 != 0) {
            std::atomic_ref<s32>(*reinterpret_cast<s32*>(arg1)).store(1, std::memory_order_release);
            WakeSimpleUmtxKey(arg1);
        }
        regs->rax = 0;
        return;
    }
    case 432: { // sys_thr_self
        if (arg1 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        const s64 tid =
            g_curthread != nullptr ? g_curthread->tid.load(std::memory_order_acquire) : 100001;
        std::memcpy(reinterpret_cast<void*>(arg1), &tid, sizeof(tid));
        regs->rax = 0;
        return;
    }
    case 433: { // sys_thr_kill
        const s64 target_tid = static_cast<s64>(arg1);
        const s32 sig = static_cast<s32>(arg2);
        if (sig != 0 && (sig < 1 || sig > 128)) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        auto& cur_proc = CurProc();
        if (target_tid == -1) {
            std::vector<std::shared_ptr<LleThreadRecord>> lle_targets;
            {
                std::scoped_lock lk{g_lle_threads_mutex};
                for (const auto& [_, rec] : g_lle_threads) {
                    if (rec != nullptr && &rec->thread != g_curthread &&
                        rec->host_ctx->owner_proc == &cur_proc) {
                        lle_targets.push_back(rec);
                    }
                }
            }
            auto* thread_state = Libraries::Kernel::ThrState::Instance();
            std::vector<Libraries::Kernel::Pthread*> hle_targets;
            {
                std::scoped_lock lk{thread_state->thread_list_lock};
                for (Libraries::Kernel::Pthread* td : thread_state->threads) {
                    if (td == nullptr || td == g_curthread) {
                        continue;
                    }
                    auto* ctx = td->GetHostContext();
                    if (ctx != nullptr && ctx->owner_proc == &cur_proc) {
                        hle_targets.push_back(td);
                    }
                }
            }
            std::vector<Libraries::Kernel::Pthread*> held_refs;
            for (Libraries::Kernel::Pthread* td : hle_targets) {
                if (thread_state->RefAdd(td, false) == 0) {
                    held_refs.push_back(td);
                }
            }
            if (lle_targets.empty() && held_refs.empty()) {
                bsd_err = POSIX_ESRCH;
                break;
            }
            if (sig != 0) {
                for (const auto& rec : lle_targets) {
                    rec->thread.QueueSignal(sig);
                    if (!rec->thread.IsSignalBlocked(sig)) {
                        rec->thread.WakeForSignal();
                    }
                }
                for (Libraries::Kernel::Pthread* td : held_refs) {
                    td->QueueSignal(sig);
                    if (!td->IsSignalBlocked(sig)) {
                        td->WakeForSignal();
                    }
                }
            }
            for (Libraries::Kernel::Pthread* td : held_refs) {
                thread_state->RefDelete(td);
            }
            regs->rax = 0;
            return;
        }
        const s32 err = DeliverSignalToPidThread(cur_proc, target_tid, sig);
        if (err != 0) {
            bsd_err = err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 434: { // sys__umtx_lock
        if (const s32 sys_err = DispatchUmtxOp(arg1, 0 /*OpLock*/, 0, 0, 0); sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 435: { // sys__umtx_unlock
        if (const s32 sys_err = DispatchUmtxOp(arg1, 1 /*OpUnlock*/, 0, 0, 0); sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 441: { // sys_ksem_timedwait
        const auto ret = posix_ksem_timedwait(static_cast<s64>(arg1),
                                              reinterpret_cast<const OrbisKernelTimespec*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 442: { // sys_thr_suspend
        auto* host_ctx = Libraries::Kernel::g_curhostthread;
        if (host_ctx == nullptr) {
            regs->rax = 0;
            return;
        }
        std::optional<std::chrono::nanoseconds> timeout;
        if (const s32 err = ParseRelTimespec(arg1, timeout); err != 0) {
            bsd_err = err;
            break;
        }
        std::unique_lock lk{host_ctx->thr_suspend_mutex};
        bool ok = true;
        {
            Libraries::Kernel::ScopedSafeSuspend safe_suspend;
            if (timeout.has_value()) {
                ok = host_ctx->thr_suspend_cv.wait_for(lk, *timeout,
                                                       [&] { return host_ctx->thr_suspend_woken; });
            } else {
                host_ctx->thr_suspend_cv.wait(lk, [&] { return host_ctx->thr_suspend_woken; });
            }
        }
        host_ctx->thr_suspend_woken = false;
        if (!ok) {
            bsd_err = POSIX_ETIMEDOUT;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 443: { // sys_thr_wake
        auto& cur_proc = CurProc();
        const s32 err = WithGuestThreadByTid(
            static_cast<s64>(arg1), [&cur_proc](Libraries::Kernel::Pthread&,
                                                Libraries::Kernel::HostThreadContext* host_ctx) {
                if (host_ctx == nullptr || host_ctx->owner_proc != &cur_proc) {
                    return POSIX_ESRCH;
                }
                {
                    std::scoped_lock lk{host_ctx->thr_suspend_mutex};
                    host_ctx->thr_suspend_woken = true;
                }
                host_ctx->thr_suspend_cv.notify_one();
                return 0;
            });
        if (err != 0) {
            bsd_err = err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 454: { // sys__umtx_op
        if (const s32 sys_err = DispatchUmtxOp(arg1, static_cast<s32>(arg2), arg3, arg4, arg5);
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 455: { // sys_thr_new
        if (arg1 == 0 || arg2 == 0 || arg2 > sizeof(GuestThrParam)) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        GuestThrParam param{};
        std::memcpy(&param, reinterpret_cast<const void*>(arg1), arg2);
        if (param.start_func == 0) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        if (const s32 err = LaunchLleGuestThread(param, nullptr); err != 0) {
            bsd_err = err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 456: { // sys_sigqueue
        if (static_cast<s32>(arg1) <= 0 || arg2 > 128) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        const auto ret = posix_kill(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = 0;
        return;
    }
    case 457: { // sys_kmq_open
        const auto ret =
            posix_kmq_open(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2),
                           static_cast<u16>(arg3), reinterpret_cast<const OrbisMqAttr*>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 458: { // sys_kmq_setattr
        const auto ret =
            posix_kmq_setattr(static_cast<s32>(arg1), reinterpret_cast<const OrbisMqAttr*>(arg2),
                              reinterpret_cast<OrbisMqAttr*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 459: { // sys_kmq_timedreceive
        const auto ret = posix_kmq_timedreceive(
            static_cast<s32>(arg1), reinterpret_cast<char*>(arg2), arg3,
            reinterpret_cast<u32*>(arg4), reinterpret_cast<const OrbisKernelTimespec*>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 460: { // sys_kmq_timedsend
        const auto ret = posix_kmq_timedsend(
            static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2), arg3,
            static_cast<u32>(arg4), reinterpret_cast<const OrbisKernelTimespec*>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 461: { // sys_kmq_notify
        const auto ret =
            posix_kmq_notify(static_cast<s32>(arg1), reinterpret_cast<const void*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 462: { // sys_kmq_unlink
        const auto ret = posix_kmq_unlink(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 464: { // sys_thr_set_name
        const s64 target_tid = static_cast<s64>(arg1);
        const char* name = reinterpret_cast<const char*>(arg2);
        if (target_tid == -1) {
            const s32 ret = sceKernelSetProcessName(name);
            if (ret < 0) {
                bsd_err = static_cast<s32>(ret & 0xffffU);
                break;
            }
            regs->rax = 0;
            return;
        }
        if (name == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (g_curthread != nullptr &&
            g_curthread->tid.load(std::memory_order_acquire) == target_tid) {
            g_curthread->SetName(name);
            Common::SetCurrentThreadName(name);
        }
        std::scoped_lock lk{g_lle_threads_mutex};
        if (auto it = g_lle_threads.find(static_cast<s32>(target_tid)); it != g_lle_threads.end()) {
            it->second->host_ctx->name = name;
        }
        regs->rax = 0;
        return;
    }
    case 465: { // sys_aio_fsync
        const auto ret =
            posix_aio_fsync(static_cast<s32>(arg1), reinterpret_cast<OrbisPosixAiocb*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 466: { // sys_rtprio_thread
        constexpr s32 RtpLookup = 0;
        constexpr s32 RtpSet = 1;
        const s32 func = static_cast<s32>(arg1);
        if (arg3 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        GuestRtprio rtp{};
        std::memcpy(&rtp, reinterpret_cast<const void*>(arg3), sizeof(rtp));
        if (func == RtpLookup) {
            rtp.type = 2; // RTP_PRIO_NORMAL
            rtp.prio = g_curthread != nullptr ? static_cast<u16>(g_curthread->attr.prio) : 0;
            std::memcpy(reinterpret_cast<void*>(arg3), &rtp, sizeof(rtp));
            regs->rax = 0;
            return;
        }
        if (func == RtpSet) {
            if (g_curthread != nullptr) {
                g_curthread->attr.prio = rtp.prio;
            }
            regs->rax = 0;
            return;
        }
        bsd_err = POSIX_EINVAL;
        break;
    }
    case 475: { // sys_pread
        const auto ret = posix_pread(static_cast<s32>(arg1), reinterpret_cast<void*>(arg2),
                                     static_cast<u64>(arg3), static_cast<s64>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 476: { // sys_pwrite
        const auto ret = posix_pwrite(static_cast<s32>(arg1), reinterpret_cast<void*>(arg2),
                                      static_cast<u64>(arg3), static_cast<s64>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 477: { // sys_mmap
        const VAddr ret =
            posix_mmap(static_cast<VAddr>(arg1), arg2, static_cast<s32>(arg3),
                       static_cast<s32>(arg4), static_cast<s32>(arg5), static_cast<s64>(arg6));
        if (ret == static_cast<VAddr>(-1)) {
            const s32 err = *Libraries::Kernel::__Error();
            bsd_err = err != 0 ? err : POSIX_ENOMEM;
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 478: { // sys_lseek
        const s64 ret =
            posix_lseek(static_cast<s32>(arg1), static_cast<s64>(arg2), static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 479: { // sys_truncate
        const auto ret =
            posix_truncate(reinterpret_cast<const char*>(arg1), static_cast<s64>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 480: { // sys_ftruncate
        const auto ret = posix_ftruncate(static_cast<s32>(arg1), static_cast<s64>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 481: { // sys_thr_kill2
        const s32 pid = static_cast<s32>(arg1);
        const s64 target_tid = static_cast<s64>(arg2);
        const s32 sig = static_cast<s32>(arg3);
        Proc* target_proc = nullptr;
        for (const auto& p : ListProcs()) {
            if (p && p->pid == pid && !p->exited) {
                target_proc = p.get();
                break;
            }
        }
        if (target_proc == nullptr) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        const s32 err = DeliverSignalToPidThread(*target_proc, target_tid, sig);
        if (err != 0) {
            bsd_err = err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 482: { // sys_shm_open
        const auto ret = posix_shm_open(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2),
                                        static_cast<u16>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 483: { // sys_shm_unlink
        const auto ret = posix_shm_unlink(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 484: { // sys_cpuset
        if (arg1 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        const s32 setid = 1;
        std::memcpy(reinterpret_cast<void*>(arg1), &setid, sizeof(setid));
        regs->rax = 0;
        return;
    }
    case 485: { // sys_cpuset_setid
        const s32 which = static_cast<s32>(arg1);
        if (which < 1 || which > 5) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 486: { // sys_cpuset_getid
        const s32 level = static_cast<s32>(arg1);
        const s32 which = static_cast<s32>(arg2);
        if (level < 1 || level > 3 || which < 1 || which > 5 || (level == 3 && which != 3)) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        if (arg4 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        const s32 id = 1;
        std::memcpy(reinterpret_cast<void*>(arg4), &id, sizeof(id));
        regs->rax = 0;
        return;
    }
    case 487: { // sys_cpuset_getaffinity
        const u64 cpusetsize = arg4;
        if (cpusetsize < sizeof(u64) || cpusetsize > 128) {
            bsd_err = POSIX_ERANGE;
            break;
        }
        if (arg5 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        std::memset(reinterpret_cast<void*>(arg5), 0, cpusetsize);
        const Cpuset mask = g_curhostthread != nullptr && g_curhostthread->affinity.bits != 0
                                ? g_curhostthread->affinity
                                : Cpuset{0xffULL, 0};
        std::memcpy(reinterpret_cast<void*>(arg5), &mask, std::min<u64>(cpusetsize, sizeof(mask)));
        regs->rax = 0;
        return;
    }
    case 488: { // sys_cpuset_setaffinity
        const u64 cpusetsize = arg4;
        if (cpusetsize < sizeof(u64) || cpusetsize > 128) {
            bsd_err = POSIX_ERANGE;
            break;
        }
        if (arg5 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        Cpuset mask{};
        std::memcpy(&mask, reinterpret_cast<const void*>(arg5),
                    std::min<u64>(cpusetsize, sizeof(mask)));
        if (g_curhostthread != nullptr) {
            g_curhostthread->affinity = mask;
        }
        regs->rax = 0;
        return;
    }
    case 490: { // sys_fchmodat
        const auto ret = posix_fchmodat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                        static_cast<u32>(arg3), static_cast<s32>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 491: { // sys_fchownat
        const auto ret =
            posix_fchownat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                           static_cast<u32>(arg3), static_cast<u32>(arg4), static_cast<s32>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 493: { // sys_fstatat
        const auto ret =
            posix_fstatat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                          reinterpret_cast<OrbisKernelStat*>(arg3), static_cast<s32>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 494: { // sys_futimesat
        const auto ret =
            posix_futimesat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                            reinterpret_cast<const OrbisKernelTimeval*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 495: { // sys_linkat
        const auto ret = posix_linkat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                      static_cast<s32>(arg3), reinterpret_cast<const char*>(arg4),
                                      static_cast<s32>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 496: { // sys_mkdirat
        const auto ret = posix_mkdirat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                       static_cast<u16>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 497: { // sys_mkfifoat
        const auto ret = posix_mkfifoat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                        static_cast<u16>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 498: { // sys_mknodat
        const auto ret = posix_mknodat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                       static_cast<u16>(arg3), static_cast<u32>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 499: { // sys_openat
        const s32 ret = posix_openat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                     static_cast<s32>(arg3), static_cast<u16>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 501: { // sys_renameat
        const auto ret =
            posix_renameat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                           static_cast<s32>(arg3), reinterpret_cast<const char*>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 502: { // sys_symlinkat
        const auto ret =
            posix_symlinkat(reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2),
                            reinterpret_cast<const char*>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 503: { // sys_unlinkat
        const auto ret = posix_unlinkat(static_cast<s32>(arg1), reinterpret_cast<const char*>(arg2),
                                        static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 516: { // sys_cap_enter
        CurProc().cap_mode = true;
        regs->rax = 0;
        return;
    }
    case 517: { // sys_cap_getmode
        if (arg1 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        const u32 mode = CurProc().cap_mode ? 1 : 0;
        std::memcpy(reinterpret_cast<void*>(arg1), &mode, sizeof(mode));
        regs->rax = 0;
        return;
    }
    case 522: { // sys_pselect
        const s32 ret = posix_pselect(static_cast<s32>(arg1), reinterpret_cast<void*>(arg2),
                                      reinterpret_cast<void*>(arg3), reinterpret_cast<void*>(arg4),
                                      reinterpret_cast<const OrbisKernelTimespec*>(arg5),
                                      reinterpret_cast<const Sigset*>(arg6));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 532: { // __sys_regmgr_call
        const s32 ret =
            __sys_regmgr_call(static_cast<u32>(arg1), static_cast<u32>(arg2),
                              reinterpret_cast<void*>(arg3), reinterpret_cast<void*>(arg4), arg5);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 533: { // sys_jitshm_create
        const auto ret =
            sys_jitshm_create(reinterpret_cast<const char*>(arg1), arg2, static_cast<s32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 534: { // sys_jitshm_alias
        const auto ret = sys_jitshm_alias(static_cast<s32>(arg1), static_cast<s32>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 535:   // __sys_dl_get_list
    case 536:   // __sys_dl_get_info
    case 604:   // __sys_dl_get_metadata
    case 656:   // __sys_dynlib_get_info_for_libdbg
    case 672: { // __sys_dynlib_get_list_for_libdbg
        const s32 pid = static_cast<s32>(arg1);
        const auto target =
            (pid == 0 || pid == -1 || pid == CurProc().pid) ? nullptr : FindProc(pid);
        const bool alive = (pid == 0 || pid == -1 || pid == CurProc().pid)
                               ? !CurProc().exited
                               : (target && !target->exited);
        bsd_err = alive ? POSIX_EPERM : POSIX_ESRCH;
        break;
    }
    case 538: { // sys_evf_create
        u64 ef = 0;
        const s32 ret = sceKernelCreateEventFlag(&ef, reinterpret_cast<const char*>(arg1),
                                                 static_cast<u32>(arg2), arg3, nullptr);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(static_cast<s32>(ef));
        return;
    }
    case 539: { // sys_evf_delete
        const s32 ret = sceKernelDeleteEventFlag(arg1);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 540: { // sys_evf_open
        u64 ef = 0;
        const s32 ret = sceKernelOpenEventFlag(&ef, reinterpret_cast<const char*>(arg1));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(static_cast<s32>(ef));
        return;
    }
    case 541: { // sys_evf_close
        const s32 ret = sceKernelCloseEventFlag(arg1);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 542: { // sys_evf_wait
        const s32 ret =
            sceKernelWaitEventFlag(arg1, arg2, static_cast<u32>(arg3), reinterpret_cast<u64*>(arg4),
                                   reinterpret_cast<u32*>(arg5));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 543: { // sys_evf_trywait
        const s32 ret = sceKernelPollEventFlag(arg1, arg2, static_cast<u32>(arg3),
                                               reinterpret_cast<u64*>(arg4));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 544: { // sys_evf_set
        const s32 ret = sceKernelSetEventFlag(arg1, arg2);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 545: { // sys_evf_clear
        const s32 ret = sceKernelClearEventFlag(arg1, arg2);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 546: { // sys_evf_cancel
        const s32 ret = sceKernelCancelEventFlag(arg1, arg2, reinterpret_cast<int*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 547: { // sys_query_memory_protection
        if (arg2 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        struct QueryMemProtOut {
            VAddr start;
            VAddr end;
            u32 prot;
            u32 flags;
        };
        QueryMemProtOut out{};
        VmEntryFlags eflags{};
        const auto err =
            Memory::Instance()->QueryProtection(arg1, &out.start, &out.end, &out.prot, &eflags);
        if (err == KernelError::Ok &&
            True(eflags & (VmEntryFlags::GrowsDown | VmEntryFlags::GrowsUp))) {
            out.flags = 0x3000U;
        }
        if (err == KernelError::Ok) {
            std::memcpy(reinterpret_cast<void*>(arg2), &out, sizeof(out));
        }
        if (err != KernelError::Ok) {
            bsd_err = ToErrno(err);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 548: { // sys_batch_map
        const s32 ret = sceKernelBatchMap2(reinterpret_cast<OrbisKernelBatchMapEntry*>(arg3),
                                           static_cast<s32>(arg4), reinterpret_cast<s32*>(arg5),
                                           static_cast<s32>(arg2));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 549: { // sys_osem_create
        u64 sem = 0;
        const s32 ret =
            sceKernelCreateSema(&sem, reinterpret_cast<const char*>(arg1), static_cast<u32>(arg2),
                                static_cast<s32>(arg3), static_cast<s32>(arg4), nullptr);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(static_cast<s32>(sem));
        return;
    }
    case 550: { // sys_osem_delete
        const s32 ret = sceKernelDeleteSema(arg1);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 551: { // sys_osem_open
        u64 sem = 0;
        const s32 ret = sceKernelOpenSema(&sem, reinterpret_cast<const char*>(arg1));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(static_cast<s32>(sem));
        return;
    }
    case 552: { // sys_osem_close
        const s32 ret = sceKernelCloseSema(arg1);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 553: { // sys_osem_wait
        const s32 ret =
            sceKernelWaitSema(arg1, static_cast<s32>(arg2), reinterpret_cast<u32*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 554: { // sys_osem_trywait
        const s32 ret = sceKernelPollSema(arg1, static_cast<s32>(arg2));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 555: { // sys_osem_post
        const s32 ret = sceKernelSignalSema(arg1, static_cast<s32>(arg2));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 556: { // sys_osem_cancel
        const s32 ret =
            sceKernelCancelSema(arg1, static_cast<s32>(arg2), reinterpret_cast<s32*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 557: { // __sys_namedobj_create
        const char* name = reinterpret_cast<const char*>(arg1);
        if (name == nullptr) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        if (std::strlen(name) >= 32) {
            bsd_err = POSIX_ENAMETOOLONG;
            break;
        }
        std::scoped_lock lk{g_namedobj_mutex};
        const s32 id = g_next_namedobj_id++;
        g_namedobjs.emplace(id, NamedObject{name, arg2, static_cast<u32>(arg3)});
        regs->rax = static_cast<u64>(id);
        return;
    }
    case 558: { // __sys_namedobj_delete
        std::scoped_lock lk{g_namedobj_mutex};
        if (g_namedobjs.erase(static_cast<s32>(arg1)) == 0) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 559: { // sys_set_vm_container
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_EPERM;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 560:   // __sys_debug_init
    case 573:   // mdbg_call
    case 619:   // __sys_test_debug_rwmem
    case 621:   // sys_suspend_system
    case 631:   // __sys_resume_internal_hdd
    case 640: { // __sys_set_uevt
        bsd_err = POSIX_EPERM;
        break;
    }
    case 561:   // __sys_suspend_process
    case 562:   // __sys_resume_process
    case 614:   // sys_prepare_to_suspend_process
    case 651: { // sys_prepare_to_resume_process
        const s32 pid = static_cast<s32>(arg1);
        const auto holder =
            (pid == 0 || pid == -1 || pid == CurProc().pid) ? nullptr : FindProc(pid);
        Proc* target = (pid == 0 || pid == -1 || pid == CurProc().pid) ? &CurProc() : holder.get();
        if (target == nullptr || target->exited) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        if ((num == 561 || num == 614) && target->pid == PrimaryProc().pid) {
            bsd_err = POSIX_EPERM;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 563:   // __sys_opmc_enable
    case 564:   // __sys_opmc_disable
    case 565:   // __sys_opmc_set_ctl
    case 566:   // __sys_opmc_set_ctr
    case 567:   // __sys_opmc_get_ctr
    case 625:   // __sys_opmc_set_hw
    case 626: { // __sys_opmc_get_hw
        bsd_err = POSIX_ESRCH;
        break;
    }
    case 568: { // sys_budget_create
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_ENOSYS;
            break;
        }
        s64 id = 0;
        const s32 ret = sceKernelCreateBudget(
            &id, reinterpret_cast<const char*>(arg1), static_cast<s32>(arg2), arg3,
            static_cast<s32>(arg4), reinterpret_cast<const OrbisKernelResourceLimit*>(arg5));
        if (ret != ORBIS_OK) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(id);
        return;
    }
    case 569: { // sys_budget_delete
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_ENOSYS;
            break;
        }
        const s32 ret = sceKernelDeleteBudget(static_cast<s64>(arg1));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 570: { // sys_budget_get_resource
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_ENOSYS;
            break;
        }
        const s32 ret = sceKernelGetResourceLimit(static_cast<s32>(arg1),
                                                  reinterpret_cast<OrbisKernelResourceLimit*>(arg2),
                                                  reinterpret_cast<s32*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 571: { // sys_budget_set
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_ENOSYS;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 572: { // sys_virtual_query
        const KernelError err =
            Memory::Instance()->VirtualQuery(static_cast<VAddr>(arg1), static_cast<s32>(arg2),
                                             reinterpret_cast<OrbisVirtualQueryInfo*>(arg3));
        if (err != KernelError::Ok) {
            bsd_err = ToErrno(err);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 585: { // sys_is_in_sandbox
        regs->rax = static_cast<u64>(1);
        return;
    }
    case 586: { // sys_dmem_container
        const s32 req = static_cast<s32>(arg1);
        if (req == -1) {
            regs->rax = static_cast<u64>(1);
            return;
        }
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_EPERM;
            break;
        }
        regs->rax = static_cast<u64>(req);
        return;
    }
    case 587: { // sys_get_authinfo
        const s32 ret = get_authinfo(static_cast<s32>(arg1), reinterpret_cast<AuthInfoData*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 588: { // sys_mname
        Memory::Instance()->NameVirtualRange(static_cast<VAddr>(arg1), arg2,
                                             reinterpret_cast<const char*>(arg3));
        regs->rax = 0;
        return;
    }
    case 589:
    case 590:
    case 597:
    case 600: // sceKernelSandboxPath
    case 603: // __sys_rdup
    case 611: // sceKernelGetPagingStatsOfAllThreads
    case 613: // sceKernelGetResidentCount
    case 615: // sceKernelGetResidentFmemCount
    case 618: // sceKernelGetPagingStatsOfAllObjects
    case 620:
    case 641: // sceKernelGetCpuUsageProc
    case 642: // sceKernelInternalGetMapStatistics
    case 646: // sceKernelInternalGetKmemStatistics
    case 661:
    case 665:
    case 667: // sceKernelGetBioUsageAll
    case 668:
    case 674: // sceKernelVirtualQueryAll
    case 675: // sceKernelReserve2mbPage
    case 678:
    case 679: {
        bsd_err = POSIX_ENOSYS;
        break;
    }
    case 591: { // sys_dynlib_dlsym
        if (const KernelError kerr =
                SysDynlibDlsym(CurProc(), static_cast<s32>(arg1),
                               reinterpret_cast<const char*>(arg2), reinterpret_cast<void**>(arg3));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 592: { // sys_dynlib_get_list
        if (const KernelError kerr = SysDynlibGetList(CurProc(), reinterpret_cast<s32*>(arg1), arg2,
                                                      reinterpret_cast<u64*>(arg3));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 593: { // sys_dynlib_get_info
        if (const KernelError kerr = SysDynlibGetInfo(
                CurProc(), static_cast<s32>(arg1), reinterpret_cast<OrbisKernelModuleInfo*>(arg2));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 594: { // sys_dynlib_load_prx
        if (const KernelError kerr =
                SysDynlibLoadPrx(CurProc(), reinterpret_cast<const char*>(arg1),
                                 static_cast<u32>(arg2), reinterpret_cast<s32*>(arg3));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 595: { // sys_dynlib_unload_prx
        if (const KernelError kerr = SysDynlibUnloadPrx(CurProc(), static_cast<s32>(arg1));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 596: { // sys_dynlib_do_copy_relocations
        if (const KernelError kerr = SysDynlibDoCopyRelocations(CurProc());
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 598: { // sys_dynlib_get_proc_param
        if (const KernelError kerr = SysDynlibGetProcParam(
                CurProc(), reinterpret_cast<VAddr*>(arg1), reinterpret_cast<u64*>(arg2));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 599: { // sys_dynlib_process_needed_and_relocate
        if (const KernelError kerr = SysDynlibProcessNeededAndRelocate(CurProc());
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 601: { // sys_mdbg_service
        constexpr u64 OpWaitRequest = 0x8;
        constexpr u64 OpUnregister = 0x9;
        constexpr u64 OpLock = 0xb;
        constexpr u64 OpWaitReady = 0xc;
        constexpr u64 OpDone = 0xd;
        constexpr u64 OpEnterCallback = 0x13;
        constexpr u64 OpHandlerReady = 0x14;

        auto& proc = CurProc();
        switch (arg1) {
        case OpLock:
        case OpEnterCallback:
            regs->rax = 0;
            return;
        case OpHandlerReady: {
            auto state = GetOrCreateMdbgState(proc.pid);
            {
                std::scoped_lock lk{state->mutex};
                state->ready = true;
                state->unregister_requested = false;
                state->handler_exited = false;
            }
            state->cv.notify_all();
            regs->rax = 0;
            return;
        }
        case OpWaitReady: {
            auto state = GetOrCreateMdbgState(proc.pid);
            std::unique_lock lk{state->mutex};
            state->cv.wait(lk, [&] {
                return state->ready || state->unregister_requested ||
                       proc.terminating.load(std::memory_order_acquire);
            });
            regs->rax = 0;
            return;
        }
        case OpWaitRequest: {
            if (arg2 == 0 || arg3 < 5) {
                regs->rax = static_cast<u32>(POSIX_EINVAL);
                regs->rflags |= 1ULL;
                return;
            }
            auto state = GetOrCreateMdbgState(proc.pid);
            {
                std::unique_lock lk{state->mutex};
                state->cv.wait(lk, [&] {
                    return state->unregister_requested ||
                           proc.terminating.load(std::memory_order_acquire);
                });
            }
            std::memset(reinterpret_cast<void*>(arg2), 0, arg3);
            reinterpret_cast<u8*>(arg2)[4] = 1;
            regs->rax = 0;
            return;
        }
        case OpUnregister: {
            auto state = GetOrCreateMdbgState(proc.pid);
            std::unique_lock lk{state->mutex};
            state->unregister_requested = true;
            state->cv.notify_all();
            state->cv.wait(lk, [&] {
                return state->handler_exited || !state->ready ||
                       proc.terminating.load(std::memory_order_acquire);
            });
            state->ready = false;
            regs->rax = 0;
            return;
        }
        case OpDone: {
            if (arg2 == 1) {
                auto state = GetOrCreateMdbgState(proc.pid);
                {
                    std::scoped_lock lk{state->mutex};
                    state->handler_exited = true;
                    state->ready = false;
                }
                state->cv.notify_all();
            }
            regs->rax = 0;
            return;
        }
        default:
            regs->rax = static_cast<u32>(POSIX_ENOSYS);
            regs->rflags |= 1ULL;
            return;
        }
    }
    case 602: { // sys_randomized_path
        const char* word = sceKernelGetFsSandboxRandomWord();
        const size_t word_len = std::strlen(word);
        if (arg2 != 0 && arg3 != 0) {
            size_t cap{};
            std::memcpy(&cap, reinterpret_cast<const void*>(arg3), sizeof(cap));
            if (cap <= word_len) {
                bsd_err = POSIX_ENOMEM;
                break;
            }
            std::memcpy(reinterpret_cast<void*>(arg2), word, word_len + 1);
            std::memcpy(reinterpret_cast<void*>(arg3), &word_len, sizeof(word_len));
        }
        regs->rax = 0;
        return;
    }
    case 605: { // __sys_workaround8849
        regs->rax = 0;
        return;
    }
    case 606: { // __sys_is_development_mode
        regs->rax = static_cast<u64>(Libraries::Kernel::sceKernelIsDevelopmentMode());
        return;
    }
    case 607: { // get_self_auth_info
        const s32 ret = get_self_auth_info(reinterpret_cast<const char*>(arg1),
                                           reinterpret_cast<AuthInfoData*>(arg2));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 608: { // sys_dynlib_get_info_ex
        auto* const out_info = reinterpret_cast<OrbisKernelModuleInfoEx*>(arg3);
        const KernelError err =
            SysDynlibGetInfoEx(CurProc(), static_cast<s32>(arg1), static_cast<u32>(arg2), out_info);
        if (err != KernelError::Ok) {
            bsd_err = ToErrno(err);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 609: { // sys_budget_getid
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_ENOSYS;
            break;
        }
        s64 id = 0;
        const s32 ret = sceKernelGetBudget(&id);
        if (ret != ORBIS_OK) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(id);
        return;
    }
    case 610: { // sys_get_process_type
        const s32 ret = sceKernelGetProcessType(static_cast<s32>(arg1));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 612: { // sys_get_proc_type_info
        if (const KernelError kerr = SysGetProcTypeInfo(CurProc(), reinterpret_cast<void*>(arg1));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 616: { // sys_get_proc_or_thread_name
        const s64 id = static_cast<s64>(arg1);
        auto* const out_name = reinterpret_cast<char*>(arg2);
        if (id < 100000) {
            const s32 ret = sceKernelGetProcessName(static_cast<s32>(id), out_name);
            if (ret < 0) {
                bsd_err = static_cast<s32>(ret & 0xffffU);
                break;
            }
            regs->rax = 0;
            return;
        }
        if (out_name == nullptr) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        std::string thread_name;
        bool found = false;
        if (g_curthread != nullptr && g_curthread->tid.load(std::memory_order_acquire) == id) {
            thread_name = g_curthread->GetName();
            found = true;
        } else {
            std::scoped_lock lk{g_lle_threads_mutex};
            if (auto it = g_lle_threads.find(static_cast<s32>(id)); it != g_lle_threads.end()) {
                thread_name = it->second->host_ctx->name;
                found = true;
            }
        }
        if (!found) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        const size_t copy_len = std::min<size_t>(thread_name.size(), 31);
        std::memcpy(out_name, thread_name.data(), copy_len);
        out_name[copy_len] = '\0';
        regs->rax = 0;
        return;
    }
    case 617: { // sceKernelSetGPO
        g_gpo_bits.store(static_cast<u32>(arg1), std::memory_order_release);
        regs->rax = 0;
        return;
    }
    case 622: { // sys_ipmimgr_call
        const auto ret =
            ipmimgr_call(static_cast<u32>(arg1), static_cast<u32>(arg2),
                         reinterpret_cast<s32*>(arg3), reinterpret_cast<void*>(arg4), arg5, arg6);
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 623: { // sceKernelGetGPO
        if (arg1 == 0) {
            regs->rax = static_cast<u32>(ORBIS_KERNEL_ERROR_EINVAL);
            return;
        }
        const u32 val = g_gpo_bits.load(std::memory_order_acquire);
        std::memcpy(reinterpret_cast<void*>(arg1), &val, sizeof(val));
        regs->rax = 0;
        return;
    }
    case 624: { // get_vm_map_timestamp
        regs->rax = Memory::Instance()->GetVmMap().lock.Timestamp();
        return;
    }
    case 627: { // sys_opmc_enable
        bsd_err = POSIX_ESRCH;
        break;
    }
    case 628: { // sys_dmem_mmap
        VAddr addr = static_cast<VAddr>(arg1);
        const u32 raw_flags = static_cast<u32>(arg5);
        const u32 alignment_shift =
            Core::GetMapAlignment(static_cast<Core::MemoryMapFlags>(raw_flags));
        if ((arg5 >> 32) != 0 || alignment_shift >= 31) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        const s32 flags =
            static_cast<s32>(raw_flags & ~static_cast<u32>(Core::MemoryMapFlags::AlignmentMask));
        const u64 alignment = alignment_shift != 0 ? (1ULL << alignment_shift) : 0ULL;
        const KernelError err = Memory::Instance()->MapDirectMemory(
            &addr, arg2, static_cast<s32>(arg3), static_cast<s32>(arg4), flags,
            static_cast<PAddr>(arg6), alignment);
        if (err != KernelError::Ok) {
            bsd_err = ToErrno(err);
            break;
        }
        regs->rax = static_cast<u64>(addr);
        return;
    }
    case 629: { // sys_physhm_open
        const auto ret = posix_physhm_open(reinterpret_cast<const char*>(arg1),
                                           static_cast<s32>(arg2), static_cast<u16>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 630: { // sys_physhm_unlink
        const auto ret = posix_physhm_unlink(reinterpret_cast<const char*>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 632: { // sys_thr_suspend_ucontext
        if (const s32 sys_err = WithGuestThreadByTid(
                static_cast<s64>(arg1),
                [](Libraries::Kernel::Pthread& thread,
                   Libraries::Kernel::HostThreadContext* host_ctx) {
                    return Libraries::Kernel::SuspendThreadUserContext(thread, host_ctx);
                });
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 633: { // sys_thr_resume_ucontext
        if (const s32 sys_err = WithGuestThreadByTid(
                static_cast<s64>(arg1),
                [](Libraries::Kernel::Pthread& thread,
                   Libraries::Kernel::HostThreadContext* host_ctx) {
                    return Libraries::Kernel::ResumeThreadUserContext(thread, host_ctx);
                });
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 634: { // sys_thr_get_ucontext
        auto* const ctx = reinterpret_cast<Libraries::Kernel::Ucontext*>(arg2);
        if (ctx == nullptr) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        if (const s32 sys_err = WithGuestThreadByTid(
                static_cast<s64>(arg1),
                [ctx](Libraries::Kernel::Pthread& thread,
                      Libraries::Kernel::HostThreadContext* host_ctx) {
                    return Libraries::Kernel::GetThreadUserContext(thread, host_ctx, ctx);
                });
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 635: { // sys_thr_set_ucontext
        const auto* const ctx = reinterpret_cast<const Libraries::Kernel::Ucontext*>(arg2);
        if (ctx == nullptr) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        if (const s32 sys_err = WithGuestThreadByTid(
                static_cast<s64>(arg1),
                [ctx](Libraries::Kernel::Pthread& thread,
                      Libraries::Kernel::HostThreadContext* host_ctx) {
                    return Libraries::Kernel::SetThreadUserContext(thread, host_ctx, ctx);
                });
            sys_err != 0) {
            bsd_err = sys_err;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 636: { // sys_set_timezone_info
        const s32 ret = sceKernelSetTimezoneInfo(reinterpret_cast<const TimezoneTransition*>(arg1),
                                                 static_cast<s32>(arg2));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 637: { // set_phys_fmem_limit
        if (!IsSystemProcess(CurProc())) {
            bsd_err = POSIX_EPERM;
            break;
        }
        regs->rax = 0;
        return;
    }
    case 638: { // sys_utc_to_localtime
        const s32 ret = sceKernelConvertUtcToLocaltime(
            static_cast<time_t>(arg1), reinterpret_cast<time_t*>(arg2),
            reinterpret_cast<OrbisTimesec*>(arg3), reinterpret_cast<s32*>(arg4));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 639: { // sys_localtime_to_utc
        const s32 ret = sceKernelConvertLocaltimeToUtc(
            static_cast<time_t>(arg1), static_cast<s64>(arg2), reinterpret_cast<time_t*>(arg3),
            reinterpret_cast<OrbisTimesec*>(arg4), reinterpret_cast<s32*>(arg5));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 643: { // sys_enable_dmem_aliasing
        Memory::Instance()->GetDmemManager().SetAliasing(
            static_cast<DmemAliasingMode>(static_cast<u32>(arg1)));
        regs->rax = 0;
        return;
    }
    case 647: { // sys_get_sdk_compiled_version
        s32 ver = 0;
        const s32 ret =
            sceKernelGetCompiledSdkVersionByPath(reinterpret_cast<const char*>(arg1), &ver);
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(static_cast<u32>(ver));
        return;
    }
    case 648: { // sys_notify_app_state_changed
        const s32 state = static_cast<s32>(arg1);
        if (state < 1 || state > 8) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        CurProc().app_state = state;
        regs->rax = 0;
        return;
    }
    case 649: { // sys_dynlib_get_obj_member
        if (const KernelError kerr =
                SysDynlibGetObjMember(CurProc(), static_cast<s32>(arg1), static_cast<u32>(arg2),
                                      reinterpret_cast<VAddr*>(arg3));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 650: { // sys_budget_get_ptype
        const s32 ret = sceKernelGetProcessTypeOfBudget(static_cast<s64>(arg1));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 652: { // sys_terminate_process
        const s32 pid = static_cast<s32>(arg1);
        const auto holder =
            (pid == 0 || pid == -1 || pid == CurProc().pid) ? nullptr : FindProc(pid);
        Proc* target = (pid == 0 || pid == -1 || pid == CurProc().pid) ? &CurProc() : holder.get();
        if (target == nullptr || target->exited) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        if (target->pid == PrimaryProc().pid) {
            bsd_err = POSIX_EPERM;
            break;
        }
        Libraries::Kernel::TerminateChildProcess(*target, static_cast<s32>(arg2), 0);
        regs->rax = 0;
        return;
    }
    case 653: { // sys_blockpool_open
        const auto ret = blockpool_open(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 654: { // sys_blockpool_map
        const auto ret = blockpool_map(static_cast<VAddr>(arg1), arg2, static_cast<s32>(arg3),
                                       static_cast<s32>(arg4), static_cast<u32>(arg5));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 655: { // sys_blockpool_unmap
        const auto ret = blockpool_unmap(static_cast<VAddr>(arg1), arg2, static_cast<u32>(arg3));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 657: { // sys_blockpool_batch
        const auto ret = blockpool_batch(
            reinterpret_cast<const OrbisKernelMemoryPoolBatchEntry*>(arg1), static_cast<s32>(arg2),
            reinterpret_cast<s32*>(arg3), static_cast<u32>(arg4));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 658: { // sys_fdatasync
        const s32 ret = posix_fdatasync(static_cast<s32>(arg1));
        if (ret == -1) {
            bsd_err = *Libraries::Kernel::__Error();
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 659: { // sys_dynlib_get_list2
        if (const KernelError kerr = SysDynlibGetList2(CurProc(), reinterpret_cast<s32*>(arg1),
                                                       arg2, reinterpret_cast<u64*>(arg3));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 660: { // sys_dynlib_get_info2
        if (const KernelError kerr = SysDynlibGetInfo2(
                CurProc(), static_cast<s32>(arg1), reinterpret_cast<OrbisKernelModuleInfo*>(arg2));
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 662: { // sys_aio_multi_delete
        const s32 ret =
            sceKernelAioDeleteRequests(reinterpret_cast<OrbisKernelAioSubmitId*>(arg1),
                                       static_cast<s32>(arg2), reinterpret_cast<s32*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 663: { // sys_aio_multi_wait
        const u32 mode = static_cast<u32>(arg4);
        const s32 ret = sceKernelAioWaitRequests(
            reinterpret_cast<OrbisKernelAioSubmitId*>(arg1), static_cast<s32>(arg2),
            reinterpret_cast<s32*>(arg3), mode == 0 ? 1U : mode, reinterpret_cast<u32*>(arg5));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 664: { // sys_aio_multi_poll
        const s32 ret =
            sceKernelAioPollRequests(reinterpret_cast<OrbisKernelAioSubmitId*>(arg1),
                                     static_cast<s32>(arg2), reinterpret_cast<s32*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 666: { // sys_aio_multi_cancel
        const s32 ret =
            sceKernelAioCancelRequests(reinterpret_cast<OrbisKernelAioSubmitId*>(arg1),
                                       static_cast<s32>(arg2), reinterpret_cast<s32*>(arg3));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 669: { // sys_aio_submit_cmd
        auto* const req = reinterpret_cast<OrbisKernelAioRWRequest*>(arg2);
        const s32 size = static_cast<s32>(arg3);
        const s32 prio = static_cast<s32>(arg4);
        auto* const id = reinterpret_cast<OrbisKernelAioSubmitId*>(arg5);
        s32 ret = ORBIS_KERNEL_ERROR_EINVAL;
        switch (arg1) {
        case 0x1:
            ret = sceKernelAioSubmitReadCommands(req, size, prio, id);
            break;
        case 0x1001:
            ret = sceKernelAioSubmitReadCommandsMultiple(req, size, prio, id);
            break;
        case 0x2:
            ret = sceKernelAioSubmitWriteCommands(req, size, prio, id);
            break;
        case 0x1002:
            ret = sceKernelAioSubmitWriteCommandsMultiple(req, size, prio, id);
            break;
        default:
            break;
        }
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 670: { // sys_aio_init
        const s32 ret =
            sceKernelAioInitializeImpl(reinterpret_cast<void*>(arg1), static_cast<s32>(arg2));
        if (ret < 0) {
            bsd_err = static_cast<s32>(ret & 0xffffU);
            break;
        }
        regs->rax = static_cast<u64>(ret);
        return;
    }
    case 671: { // get_page_table_stats
        if (arg3 == 0 || arg4 == 0) {
            bsd_err = POSIX_EFAULT;
            break;
        }
        const s32 pid = static_cast<s32>(arg1);
        const auto target =
            (pid == 0 || pid == -1 || pid == CurProc().pid) ? nullptr : FindProc(pid);
        const bool alive = (pid == 0 || pid == -1 || pid == CurProc().pid)
                               ? !CurProc().exited
                               : (target && !target->exited);
        if (!alive) {
            bsd_err = POSIX_ESRCH;
            break;
        }
        auto& vm_map = Memory::Instance()->GetVmMap();
        std::shared_lock lk{vm_map.lock};
        const u32 count = vm_map.Count();
        const u32 pages = static_cast<u32>(vm_map.Size() / DmemManager::PAGE_SIZE);
        std::memcpy(reinterpret_cast<void*>(arg3), &count, sizeof(count));
        std::memcpy(reinterpret_cast<void*>(arg4), &pages, sizeof(pages));
        regs->rax = 0;
        return;
    }
    case 673: { // sys_memory_pool_move
        if (arg4 != 0) {
            bsd_err = POSIX_EINVAL;
            break;
        }
        if (const KernelError kerr = Memory::Instance()->PoolMove(arg1, arg2, arg3);
            kerr != KernelError::Ok) {
            bsd_err = ToErrno(kerr);
            break;
        }
        regs->rax = 0;
        return;
    }
    case 676: { // sys_yield_cpumode
        std::this_thread::yield();
        regs->rax = 0;
        return;
    }
    case 677: { // sys_get_phys_page_size
        u64 page_size = DmemManager::PAGE_SIZE;
        if (arg1 != 0) {
            auto& vm_map = Memory::Instance()->GetVmMap();
            std::shared_lock lk{vm_map.lock};
            const auto [entry, found] = vm_map.LookupEntryReadOnly(static_cast<VAddr>(arg1));
            if (found && (entry->IsBlockpool() || True(entry->ext_flags & VmExtFlags::Page2MB))) {
                page_size = 2_MB;
            }
        }
        regs->rax = page_size;
        return;
    }
    default:
        LOG_ERROR(Lib_Kernel,
                  "Unimplemented guest syscall {} ({:#x}) at rip={:#x} args=({:#x}, {:#x}, {:#x}, "
                  "{:#x}, {:#x}, {:#x})",
                  num, num, regs->rip, arg1, arg2, arg3, arg4, arg5, arg6);
        bsd_err = POSIX_ENOSYS;
        break;
    }
    regs->rax = static_cast<u32>(bsd_err != 0 ? bsd_err : POSIX_EINVAL);
    regs->rflags |= 1ULL;
}

void ExitCurrentLleThreadIfActive() {
    if (t_lle_exit_jmp != nullptr) {
        std::longjmp(*t_lle_exit_jmp, 1);
    }
}

void TerminateLleProcessThreads(Proc& proc) {
    {
        std::shared_ptr<MdbgCoredumpState> state;
        {
            std::scoped_lock lk{g_mdbg_mutex};
            if (auto it = g_mdbg_states.find(proc.pid); it != g_mdbg_states.end()) {
                state = it->second;
            }
        }
        if (state) {
            {
                std::scoped_lock lk{state->mutex};
                state->unregister_requested = true;
            }
            state->cv.notify_all();
        }
    }
    std::vector<std::shared_ptr<LleThreadRecord>> targets;
    {
        std::scoped_lock lk{g_lle_threads_mutex};
        for (const auto& [tid, rec] : g_lle_threads) {
            if (rec != nullptr && &rec->thread != Libraries::Kernel::g_curthread &&
                rec->host_ctx->owner_proc == &proc) {
                targets.push_back(rec);
            }
        }
    }
    if (targets.empty()) {
        std::scoped_lock lk{g_mdbg_mutex};
        g_mdbg_states.erase(proc.pid);
        return;
    }

    const auto wake_targets = [&] {
        WakeProcessUmtxQueues(proc.pid);
        for (const auto& rec : targets) {
            bool is_suspended = false;
            {
                std::scoped_lock lk{rec->host_ctx->lock};
                is_suspended = True(rec->thread.flags & Libraries::Kernel::ThreadFlags::Suspended);
            }
            if (is_suspended) {
                Libraries::Kernel::ResumeThreadUserContext(rec->thread, rec->host_ctx.get());
            }
            rec->thread.cancel_pending.store(true, std::memory_order_release);
            rec->host_ctx->signal_sema.release();
            {
                std::scoped_lock lk{rec->host_ctx->thr_suspend_mutex};
                rec->host_ctx->thr_suspend_woken = true;
            }
            rec->host_ctx->thr_suspend_cv.notify_all();
            {
                std::scoped_lock lk{rec->host_ctx->lock};
                if (rec->host_ctx->native_thr && rec->thread.tid.load(std::memory_order_acquire) !=
                                                     Libraries::Kernel::TidTerminated) {
                    Libraries::Kernel::InterruptPthreadForCancellation(&rec->thread,
                                                                       rec->host_ctx.get());
                }
            }
        }
    };

    wake_targets();
    constexpr int MaxWaitIterations = 2000;
    for (int iter = 0; iter < MaxWaitIterations; ++iter) {
        bool any_alive = false;
        for (const auto& rec : targets) {
            if (rec->thread.tid.load(std::memory_order_acquire) !=
                Libraries::Kernel::TidTerminated) {
                any_alive = true;
                break;
            }
        }
        if (!any_alive) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if ((iter % 25) == 0) {
            wake_targets();
        }
    }
    {
        std::scoped_lock lk{g_mdbg_mutex};
        g_mdbg_states.erase(proc.pid);
    }
}

} // namespace Core
