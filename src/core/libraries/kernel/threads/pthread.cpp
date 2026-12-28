// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/arch.h"
#include "common/assert.h"
#include "common/thread.h"
#ifdef _WIN32
#include "common/ntapi.h"
#else
#include <csignal>
#include <pthread.h>
#ifdef __APPLE__
#include <mach/mach.h>
#include <mach/thread_act.h>
#endif
#endif
#include <chrono>
#include <thread>
#include "core/debug_state.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/kernel/syscalls.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/libs.h"
#include "core/signals.h"

#if defined(ARCH_X86_64) || defined(__arm64__) || defined(__aarch64__)
extern "C" void* PS4_SYSV_ABI _runOnAnotherStack(void* arg, void* func, void* stackp, void* stackl,
                                                 void* stackb) asm("_runOnAnotherStack");
#else
void* PS4_SYSV_ABI _runOnAnotherStack(void* arg, void* func, void* stackp, void* stackl,
                                      void* stackb) {
    (void)arg;
    (void)func;
    (void)stackp;
    (void)stackl;
    (void)stackb;
    UNREACHABLE_MSG("_runOnAnotherStack not implemented on target architecture.");
}
#endif

namespace Libraries::Kernel {

void _thread_cleanupspecific();

using ThreadDtor = void PS4_SYSV_ABI (*)();

void PS4_SYSV_ABI _sceKernelSetThreadDtors(ThreadDtor dtor) {
    Core::CurProc().thread_dtor = dtor;
}

#ifndef _WIN32
namespace {
int HostPthreadCancelSignal() noexcept;
void UnblockPthreadCancelSignal();
} // namespace
#endif

static void ExitThread() {
    Pthread* curthread = g_curthread;

    /* Check if there is thread specific data: */
    if (curthread->specific != nullptr && !IsCurrentProcessTerminating()) {
        /* Run the thread-specific data destructors: */
        _thread_cleanupspecific();
    }

    auto* thread_state = ThrState::Instance();
    ASSERT(thread_state->active_threads.fetch_sub(1) != 1);

    curthread->GetLock().lock();
    curthread->state = PthreadState::Dead;
    ASSERT(False(curthread->flags & ThreadFlags::NeedSuspend));

    /*
     * Thread was created with initial refcount 1, we drop the
     * reference count to allow it to be garbage collected.
     */
    curthread->refcount--;
    auto host_ctx = curthread->GetHostContextShared();
    thread_state->TryCollect(curthread); /* thread lock released */

#ifndef _WIN32
    sigset_t signal_set{};
    sigemptyset(&signal_set);
    sigaddset(&signal_set, HostPthreadCancelSignal());
    ASSERT_MSG(::pthread_sigmask(SIG_BLOCK, &signal_set, nullptr) == 0,
               "Failed to block pthread cancellation signal on exit");
#endif

    /*
     * Kernel will do wakeup at the address, so joiner thread
     * will be resumed if it is sleeping at the address.
     */
    {
        std::scoped_lock wait_lock{host_ctx->join_wait_mutex};
        curthread->tid.store(TidTerminated, std::memory_order_release);
        curthread->tid.notify_all();
        host_ctx->join_wait_cv.notify_all();
    }
    host_ctx.reset();

    Core::NativeThread::Exit();
}

void PS4_SYSV_ABI posix_pthread_exit(void* status) {
    Core::ExitCurrentLleThreadIfActive();
    Pthread* curthread = g_curthread;

    /* Check if this thread is already in the process of exiting: */
    ASSERT_MSG(!curthread->cancelling, "Thread {} has called pthread_exit from a destructor",
               fmt::ptr(curthread));

    /* Flag this thread as exiting. */
    curthread->cancelling = true;
    curthread->no_cancel = true;
    curthread->cancel_async = false;
    curthread->CancelPoint() = false;

    /* Save the return value: */
    curthread->ret = status;
    while (curthread->cleanup != nullptr) {
        PthreadCleanup* old = curthread->cleanup;
        curthread->cleanup = old->prev;
        old->routine(old->routine_arg);
        if (old->onheap) {
            delete old;
        }
    }
    if (auto* dtor = Core::CurProc().thread_dtor;
        dtor != nullptr && !IsCurrentProcessTerminating()) {
        (dtor)();
    }
    ExitThread();
}

static int JoinThread(PthreadT pthread, void** thread_return, const OrbisKernelTimespec* abstime) {
    Pthread* curthread = g_curthread;

    if (pthread == nullptr) {
        return POSIX_EINVAL;
    }

    if (pthread == curthread) {
        return POSIX_EDEADLK;
    }

    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->FindThread(pthread, true); ret != 0) {
        return POSIX_ESRCH;
    }

    int ret = 0;
    if (True(pthread->flags & ThreadFlags::Detached)) {
        ret = POSIX_EINVAL;
    } else if (pthread->joiner != nullptr) {
        /* Multiple joiners are not supported. */
        ret = POSIX_ENOTSUP;
    }
    if (ret) {
        pthread->GetLock().unlock();
        return ret;
    }
    /* Set the running thread to be the joiner: */
    pthread->joiner = curthread;
    {
        std::scoped_lock lock{curthread->GetLock()};
        curthread->GetHostContext()->join_target = pthread;
    }
    pthread->GetLock().unlock();

    const auto backout_join = [](void* arg) PS4_SYSV_ABI {
        auto* pthread2 = static_cast<Pthread*>(arg);
        Pthread* current = g_curthread;
        {
            std::scoped_lock lk{current->GetLock()};
            current->GetHostContext()->join_target = nullptr;
        }
        std::scoped_lock lk{pthread2->GetLock()};
        pthread2->joiner = nullptr;
    };

    PthreadCleanup cup{};
    cup.routine = backout_join;
    cup.routine_arg = pthread;
    cup.onheap = 0;
    cup.prev = curthread->cleanup;
    curthread->cleanup = &cup;

    curthread->CancelPoint() = true;
    PthreadTestCancel();

    auto target_ctx = pthread->GetHostContextShared();
    std::unique_lock wait_lock{target_ctx->join_wait_mutex};
    const auto finished_or_cancelled = [&] {
        return pthread->tid.load(std::memory_order_acquire) == TidTerminated ||
               curthread->ShouldCancel() || IsCurrentProcessTerminating();
    };
    while (pthread->tid.load(std::memory_order_acquire) != TidTerminated) {
        if (curthread->ShouldCancel() || IsCurrentProcessTerminating()) {
            wait_lock.unlock();
            target_ctx.reset();
            PthreadTestCancel();
        }
        ScopedSafeSuspend safe_suspend;
        if (abstime == nullptr) {
            target_ctx->join_wait_cv.wait(wait_lock, finished_or_cancelled);
        } else if (!target_ctx->join_wait_cv.wait_until(wait_lock, abstime->TimePoint(),
                                                        finished_or_cancelled)) {
            ret = POSIX_ETIMEDOUT;
            break;
        }
    }
    wait_lock.unlock();

    curthread->CancelPoint() = false;
    {
        std::scoped_lock lock{curthread->GetLock()};
        curthread->GetHostContext()->join_target = nullptr;
    }
    curthread->cleanup = cup.prev;

    if (ret == POSIX_ETIMEDOUT) {
        backout_join(pthread);
        return ret;
    }

    void* tmp = pthread->ret;
    pthread->GetLock().lock();
    pthread->flags |= ThreadFlags::Detached;
    pthread->joiner = nullptr;
    thread_state->TryCollect(pthread); /* thread lock released */
    if (thread_return != nullptr) {
        *thread_return = tmp;
    }

    return 0;
}

int PS4_SYSV_ABI posix_pthread_join(PthreadT pthread, void** thread_return) {
    return JoinThread(pthread, thread_return, nullptr);
}

int PS4_SYSV_ABI posix_pthread_timedjoin_np(PthreadT pthread, void** thread_return,
                                            const OrbisKernelTimespec* abstime) {
    if (abstime == nullptr || abstime->tv_sec < 0 || abstime->tv_nsec < 0 ||
        abstime->tv_nsec >= 1000000000) {
        return POSIX_EINVAL;
    }

    return JoinThread(pthread, thread_return, abstime);
}

int PS4_SYSV_ABI posix_pthread_detach(PthreadT pthread) {
    if (pthread == nullptr) {
        return POSIX_EINVAL;
    }

    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->FindThread(pthread, true); ret != 0) {
        return ret;
    }

    /* Check if the thread is already detached or has a joiner. */
    if (True(pthread->flags & ThreadFlags::Detached) || pthread->joiner != nullptr) {
        pthread->GetLock().unlock();
        return POSIX_EINVAL;
    }

    /* Flag the thread as detached. */
    pthread->flags |= ThreadFlags::Detached;
    thread_state->TryCollect(pthread); /* thread lock released */
    return 0;
}

#ifdef WIN32
static DWORD RunThread(void* arg) {
#else
static void* RunThread(void* arg) {
#endif
    auto* curthread = static_cast<Pthread*>(arg);
    g_curthread = curthread;
    g_curhostthread = curthread->GetHostContext();
    if (g_curhostthread->owner_proc != nullptr) {
        Core::SetCurProc(g_curhostthread->owner_proc);
    }
    Common::SetCurrentThreadName(curthread->GetName().c_str());
    DebugState.AddCurrentThreadToGuestList();
    if (curthread->tcb) {
        Core::InitializeTLS();
    }

    curthread->GetHostContext()->native_thr->Initialize();

#ifndef _WIN32
    UnblockPthreadCancelSignal();
#endif

    /* Run the current thread's start routine with argument: */
    auto* const stack =
        (void*)(((size_t)curthread->attr.stackaddr_attr + curthread->attr.stacksize_attr) & (~15));
    auto* const stack_base =
        static_cast<char*>(curthread->attr.stackaddr_attr) + curthread->attr.stacksize_attr;
    void* ret =
        Core::RunOnGuestStack(curthread->arg, (void*)curthread->start_routine,
                              Core::NativeStack{stack, curthread->attr.stackaddr_attr, stack_base});

    /* Remove thread from tracking */
    DebugState.RemoveCurrentThreadFromGuestList();
    posix_pthread_exit(ret);
#ifdef WIN32
    return 0;
#else
    return nullptr;
#endif
}

int CreatePthread(PthreadT* thread, const PthreadAttrT* attr, PthreadEntryFunc start_routine,
                  void* arg, const char* name) {
    if (IsCurrentProcessTerminating()) {
        PthreadTestCancel();
    }
    Pthread* curthread = g_curthread;
    auto* thread_state = ThrState::Instance();
    Pthread* new_thread = thread_state->Alloc(curthread);
    if (new_thread == nullptr) {
        return POSIX_EAGAIN;
    }

    auto* host_ctx = new_thread->GetHostContext();
    const Cpuset* attr_cpuset = nullptr;
    size_t attr_cpusetsize = 0;
    if (attr == nullptr || *attr == nullptr) {
        new_thread->attr = DefaultPthreadAttr();
    } else {
        new_thread->attr = *(*attr);
        attr_cpuset = new_thread->attr.cpuset;
        attr_cpusetsize = new_thread->attr.cpusetsize;
        new_thread->attr.cpuset = nullptr;
        new_thread->attr.cpusetsize = 0;
    }

    const u64 allowed_mask = GetProcessCpuMask();
    u64 initial_mask = allowed_mask;
    if (attr_cpuset != nullptr) {
        u64 req_mask = 0;
        memcpy(&req_mask, attr_cpuset, std::min(attr_cpusetsize, KernCpusetSize));
        if ((req_mask & ~allowed_mask) != 0) {
            thread_state->Free(curthread, new_thread);
            return POSIX_EPERM;
        }
        if (req_mask == 0) {
            thread_state->Free(curthread, new_thread);
            return POSIX_EDEADLK;
        }
        initial_mask = req_mask;
    } else if (curthread != nullptr) {
        if (const auto* cur_ctx = curthread->GetHostContext();
            cur_ctx != nullptr && cur_ctx->affinity_mask != 0) {
            initial_mask = cur_ctx->affinity_mask;
        }
    }
    host_ctx->affinity_mask = initial_mask;
    if (curthread != nullptr && new_thread->attr.sched_inherit == PthreadInheritSched) {
        if (True(curthread->attr.flags & PthreadAttrFlags::ScopeSystem)) {
            new_thread->attr.flags |= PthreadAttrFlags::ScopeSystem;
        } else {
            new_thread->attr.flags &= ~PthreadAttrFlags::ScopeSystem;
        }
        new_thread->attr.prio = curthread->attr.prio;
        new_thread->attr.sched_policy = curthread->attr.sched_policy;
    }

    static std::atomic<int> TidCounter = 100001;
    new_thread->tid = ++TidCounter;

    if (thread_state->CreateStack(&new_thread->attr) != 0) {
        /* Insufficient memory to create a stack: */
        thread_state->Free(curthread, new_thread);
        return POSIX_EAGAIN;
    }

    /*
     * Write a magic value to the thread structure
     * to help identify valid ones:
     */
    new_thread->magic = Pthread::ThrMagic;
    new_thread->start_routine = start_routine;
    new_thread->arg = arg;
    new_thread->cancel_enable = true;
    new_thread->cancel_async = false;

    if (name) {
        new_thread->SetName(name);
    } else {
        new_thread->SetName(fmt::format("Thread{}", new_thread->tid.load()));
    }

    ASSERT(new_thread->attr.suspend == 0);
    new_thread->state = PthreadState::Running;

    if (True(new_thread->attr.flags & PthreadAttrFlags::Detached)) {
        new_thread->flags |= ThreadFlags::Detached;
    }

    /* Add the new thread. */
    new_thread->refcount = 1;
    thread_state->Link(curthread, new_thread);

    /* Return thread pointer eariler so that new thread can use it. */
    (*thread) = new_thread;

    /* Create thread */
    if (host_ctx->owner_proc == nullptr) {
        host_ctx->owner_proc = &Core::CurProc();
    }
    host_ctx->native_thr = std::make_unique<Core::NativeThread>(Core::NativeThread());
    int ret = host_ctx->native_thr->Create(RunThread, new_thread);

    ASSERT_MSG(ret == 0, "Failed to create thread with error {}", ret);

    if (attr_cpuset != nullptr) {
        const Cpuset cpuset{.bits = initial_mask, ._reserved = 0};
        new_thread->SetAffinity(&cpuset);
    }
    if (ret) {
        *thread = nullptr;
    }
    return ret;
}

void InitializePrimaryThread(Core::NativeThread& native_thread, VAddr stack_start,
                             size_t stack_size) {
    ASSERT_MSG(g_curthread == nullptr, "Primary libkernel thread is already initialized");
    auto* thread_state = ThrState::Instance();
    Pthread* thread = thread_state->Alloc(nullptr);
    ASSERT_MSG(thread, "Unable to allocate the primary libkernel thread record");

    static std::atomic<int> TidCounter = 100000;
    thread->tid = ++TidCounter;
    thread->magic = Pthread::ThrMagic;
    auto* host_ctx = thread->GetHostContext();
    host_ctx->owner_proc = &Core::CurProc();
    host_ctx->name = "Game:Main";
    host_ctx->affinity_mask = GetProcessCpuMask();
    thread->attr = DefaultPthreadAttr();
    thread->attr.stackaddr_attr = reinterpret_cast<void*>(stack_start);
    thread->attr.stacksize_attr = stack_size;
    thread->attr.guardsize_attr = 0;
    thread->attr.flags |= PthreadAttrFlags::StackUser;
    host_ctx->native_thr = std::make_unique<Core::NativeThread>(native_thread);
    thread->cancel_enable = true;
    thread->state = PthreadState::Running;
    thread->refcount = 1;
    thread_state->Link(nullptr, thread);
    thread->tlflags = ThreadListFlags::InTdList;
    g_curhostthread = host_ctx;
    g_curthread = thread;
}

int PS4_SYSV_ABI posix_pthread_create_name_np(PthreadT* thread, const PthreadAttrT* attr,
                                              PthreadEntryFunc start_routine, void* arg,
                                              const char* name) {
    auto* memory = Core::Memory::Instance();
    if (name && !memory->IsValidMapping(reinterpret_cast<VAddr>(name))) {
        return POSIX_EFAULT;
    }
    return CreatePthread(thread, attr, start_routine, arg, name);
}

int PS4_SYSV_ABI posix_pthread_create(PthreadT* thread, const PthreadAttrT* attr,
                                      PthreadEntryFunc start_routine, void* arg) {
    return CreatePthread(thread, attr, start_routine, arg, nullptr);
}

int PS4_SYSV_ABI posix_pthread_getthreadid_np() {
    return g_curthread->tid;
}

int PS4_SYSV_ABI posix_pthread_getname_np(PthreadT thread, char* name) {
    if (thread == g_curthread) {
        // Can skip locking and reference logic if thread is curthread.
        const std::string thread_name = thread->GetName();
        std::memcpy(name, thread_name.data(), std::min<size_t>(thread_name.size(), 32));
        return ORBIS_OK;
    }

    // Find the thread in the list of active threads.
    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->RefAdd(thread, false); ret != 0) {
        return POSIX_ESRCH;
    }

    // Lock the thread.
    thread->GetLock().lock();

    // Get the thread name
    if (thread->state != PthreadState::Dead) {
        const std::string thread_name = thread->GetName();
        std::memcpy(name, thread_name.data(), std::min<size_t>(thread_name.size(), 32));
    }

    // Unlock and remove reference.
    thread->GetLock().unlock();
    thread_state->RefDelete(thread);
    return ORBIS_OK;
}

int PS4_SYSV_ABI posix_pthread_equal(PthreadT thread1, PthreadT thread2) {
    return (thread1 == thread2 ? 1 : 0);
}

PthreadT PS4_SYSV_ABI posix_pthread_self() {
    return g_curthread;
}

void PS4_SYSV_ABI posix_pthread_yield() {
    std::this_thread::yield();
}

void PS4_SYSV_ABI sched_yield() {
    std::this_thread::yield();
}

int PS4_SYSV_ABI posix_getpid() {
    return Core::CurProc().pid;
}

int PS4_SYSV_ABI posix_pthread_once(PthreadOnce* once_control,
                                    void PS4_SYSV_ABI (*init_routine)()) {
    for (;;) {
        auto state = once_control->state.load();
        if (state == PthreadOnceState::Done) {
            return 0;
        }
        if (state == PthreadOnceState::NeverDone) {
            if (once_control->state.compare_exchange_strong(state, PthreadOnceState::InProgress,
                                                            std::memory_order_acquire)) {
                break;
            }
        } else if (state == PthreadOnceState::InProgress) {
            if (once_control->state.compare_exchange_strong(state, PthreadOnceState::Wait,
                                                            std::memory_order_acquire)) {
                ScopedSafeSuspend safe_suspend;
                once_control->state.wait(PthreadOnceState::Wait);
            }
        } else if (state == PthreadOnceState::Wait) {
            ScopedSafeSuspend safe_suspend;
            once_control->state.wait(state);
        } else {
            return POSIX_EINVAL;
        }
    }

    const auto once_cancel_handler = [](void* arg) PS4_SYSV_ABI {
        auto* once_control2 = static_cast<PthreadOnce*>(arg);
        auto state = PthreadOnceState::InProgress;
        if (once_control2->state.compare_exchange_strong(state, PthreadOnceState::NeverDone,
                                                         std::memory_order_release)) {
            return;
        }

        once_control2->state.store(PthreadOnceState::NeverDone, std::memory_order_release);
        once_control2->state.notify_all();
    };

    PthreadCleanup cup{};
    cup.routine = once_cancel_handler;
    cup.routine_arg = once_control;
    cup.onheap = 0;
    cup.prev = g_curthread->cleanup;
    g_curthread->cleanup = &cup;
    init_routine();
    g_curthread->cleanup = cup.prev;

    auto state = PthreadOnceState::InProgress;
    if (once_control->state.compare_exchange_strong(state, PthreadOnceState::Done,
                                                    std::memory_order_release)) {
        return 0;
    }
    once_control->state.store(PthreadOnceState::Done);
    once_control->state.notify_all();
    return 0;
}

int PS4_SYSV_ABI posix_sched_get_priority_max(SchedPolicy policy) {
    if (policy != SchedPolicy::Fifo && policy != SchedPolicy::RoundRobin) {
        return POSIX_EINVAL;
    }
    return ORBIS_KERNEL_PRIO_FIFO_HIGHEST;
}

int PS4_SYSV_ABI posix_sched_get_priority_min(SchedPolicy policy) {
    if (policy != SchedPolicy::Fifo && policy != SchedPolicy::RoundRobin) {
        return POSIX_EINVAL;
    }
    return ORBIS_KERNEL_PRIO_FIFO_LOWEST;
}

int PS4_SYSV_ABI posix_pthread_rename_np(PthreadT thread, const char* name) {
    LOG_INFO(Kernel_Pthread, "thread = {}, name = {}", thread ? thread->GetName() : "null",
             name ? name : "(null)");
    auto* thread_state = ThrState::Instance();
    auto* memory = Core::Memory::Instance();

    if (thread == g_curthread) {
        // If the requested thread is curthread, skip locking and reference logic.
        const std::string new_name = name ? name : "";
        thread->SetName(new_name);
        Common::SetThreadName(
            reinterpret_cast<void*>(thread->GetHostContext()->native_thr->GetHandle()),
            new_name.c_str());
        if (name && False(thread->attr.flags & PthreadAttrFlags::StackUser)) {
            VAddr stack_addr = std::bit_cast<VAddr>(thread->attr.stackaddr_attr);
            memory->NameVirtualRange(stack_addr, thread->attr.stacksize_attr, name);
        }
        return ORBIS_OK;
    }

    // Find the thread in the list of active threads.
    if (int ret = thread_state->RefAdd(thread, false); ret != 0) {
        return POSIX_ESRCH;
    }

    // Lock the thread.
    thread->GetLock().lock();

    // Set the thread and thread stack names.
    if (thread->state != PthreadState::Dead) {
        const std::string new_name = name ? name : "";
        thread->SetName(new_name);
        Common::SetThreadName(
            reinterpret_cast<void*>(thread->GetHostContext()->native_thr->GetHandle()),
            new_name.c_str());
        if (name && False(thread->attr.flags & PthreadAttrFlags::StackUser)) {
            VAddr stack_addr = std::bit_cast<VAddr>(thread->attr.stackaddr_attr);
            memory->NameVirtualRange(stack_addr, thread->attr.stacksize_attr, name);
        }
    }

    // Unlock and remove reference.
    thread->GetLock().unlock();
    thread_state->RefDelete(thread);
    return ORBIS_OK;
}

void PS4_SYSV_ABI posix_pthread_set_name_np(PthreadT thread, const char* name) {
    posix_pthread_rename_np(thread, name);
}

int PS4_SYSV_ABI posix_pthread_getschedparam(PthreadT pthread, SchedPolicy* policy,
                                             SchedParam* param) {
    if (policy == nullptr || param == nullptr) {
        return POSIX_EINVAL;
    }

    if (pthread == g_curthread) {
        /*
         * Avoid searching the thread list when it is the current
         * thread.
         */
        std::scoped_lock lk{g_curthread->GetLock()};
        *policy = g_curthread->attr.sched_policy;
        param->sched_priority = g_curthread->attr.prio;
        return 0;
    }
    auto* thread_state = ThrState::Instance();
    /* Find the thread in the list of active threads. */
    if (int ret = thread_state->RefAdd(pthread, /*include dead*/ false); ret != 0) {
        return ret;
    }
    pthread->GetLock().lock();
    *policy = pthread->attr.sched_policy;
    param->sched_priority = pthread->attr.prio;
    pthread->GetLock().unlock();
    thread_state->RefDelete(pthread);
    return 0;
}

int PS4_SYSV_ABI posix_pthread_setschedparam(PthreadT pthread, SchedPolicy policy,
                                             const SchedParam* param) {
    if (pthread == nullptr || param == nullptr ||
        (policy != SchedPolicy::Fifo && policy != SchedPolicy::RoundRobin) ||
        param->sched_priority < ORBIS_KERNEL_PRIO_FIFO_LOWEST ||
        param->sched_priority > ORBIS_KERNEL_PRIO_FIFO_HIGHEST) {
        return POSIX_EINVAL;
    }

    auto* thread_state = ThrState::Instance();
    if (pthread == g_curthread) {
        g_curthread->GetLock().lock();
    } else if (int ret = thread_state->FindThread(pthread, /*include dead*/ false); ret != 0) {
        return ret;
    }

    if (pthread->attr.sched_policy == policy &&
        (policy == SchedPolicy::Other || pthread->attr.prio == param->sched_priority)) {
        pthread->attr.prio = param->sched_priority;
        pthread->GetLock().unlock();
        return 0;
    }

    // TODO: _thr_setscheduler
    pthread->attr.sched_policy = policy;
    pthread->attr.prio = param->sched_priority;
    pthread->GetLock().unlock();
    return 0;
}

int PS4_SYSV_ABI scePthreadGetprio(PthreadT thread, int* priority) {
    SchedParam param;
    SchedPolicy policy;

    int ret = posix_pthread_getschedparam(thread, &policy, &param);
    if (ret != 0) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *priority = param.sched_priority;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_setprio(PthreadT thread, int prio) {
    if (thread == nullptr) {
        return POSIX_ESRCH;
    }
    SchedParam param;
    param.sched_priority = prio;

    auto* thread_state = ThrState::Instance();
    if (thread != g_curthread) {
        const int ret = thread_state->RefAdd(thread, /*include dead*/ false);
        if (ret != 0) {
            return ret;
        }
    }

    thread->GetLock().lock();
    if (thread->attr.sched_policy == SchedPolicy::Other || thread->attr.prio == prio) {
        thread->attr.prio = prio;
    } else {
        // TODO: _thr_setscheduler
        thread->attr.prio = prio;
    }

    thread->GetLock().unlock();
    if (thread != g_curthread) {
        thread_state->RefDelete(thread);
    }
    return 0;
}

enum class PthreadCancelState : u32 {
    Enable = 0,
    Disable = 1,
};

enum class PthreadCancelType : u32 {
    Deferred = 0,
    Asynchronous = 2,
};

#define POSIX_PTHREAD_CANCELED ((void*)1)

bool IsCurrentProcessTerminating() noexcept {
    auto* ctx = g_curhostthread;
    return ctx != nullptr && ctx->owner_proc != nullptr &&
           ctx->owner_proc->terminating.load(std::memory_order_acquire);
}

namespace {

void PS4_SYSV_ABI GuestForceExitTrampoline() {
    Core::ExitCurrentLleThreadIfActive();
    posix_pthread_exit(POSIX_PTHREAD_CANCELED);
}

bool RedirectGuestIfTerminating(Ucontext& uc) noexcept {
    Pthread* curthread = g_curthread;
    if (curthread == nullptr || curthread->cancelling || curthread->InCritical() ||
        !IsCurrentProcessTerminating()) {
        return false;
    }
    auto& addr_space = Core::Memory::Instance()->GetAddressSpace();
    const VAddr rip = uc.uc_mcontext.mc_rip;
    if (rip == reinterpret_cast<uintptr_t>(&GuestForceExitTrampoline)) {
        return false;
    }
    const bool in_guest =
        (rip >= addr_space.SystemManagedVirtualBase() &&
         rip < addr_space.SystemReservedVirtualBase() + addr_space.SystemReservedVirtualSize()) ||
        (rip >= addr_space.UserVirtualBase() &&
         rip < addr_space.UserVirtualBase() + addr_space.UserVirtualSize());
    if (!in_guest) {
        return false;
    }
    uc.uc_mcontext.mc_rsp = (uc.uc_mcontext.mc_rsp & ~15ULL) - 128 - 8;
    uc.uc_mcontext.mc_rip = reinterpret_cast<uintptr_t>(&GuestForceExitTrampoline);
    uc.SyncHostFromGuest();
    return true;
}

#ifdef _WIN32
void PthreadCancelApc(void*, void*, void*, PCONTEXT ctx) {
    PthreadCancelInterrupt();
    if (ctx != nullptr) {
        Ucontext uc{ctx};
        RedirectGuestIfTerminating(uc);
    }
}
#else
int HostPthreadCancelSignal() noexcept {
#if defined(__APPLE__) || defined(__FreeBSD__)
    return SIGUSR2;
#else
    return SIGRTMAX;
#endif
}

void UnblockPthreadCancelSignal() {
    sigset_t signal_set{};
    sigemptyset(&signal_set);
    sigaddset(&signal_set, HostPthreadCancelSignal());
    ASSERT_MSG(::pthread_sigmask(SIG_UNBLOCK, &signal_set, nullptr) == 0,
               "Failed to unblock pthread cancellation signal");
}

void HostPthreadCancelSignalHandler(int, siginfo_t* info, void* raw_context) {
    PthreadCancelInterrupt();
    if (info != nullptr && raw_context != nullptr) {
        Ucontext uc{info, reinterpret_cast<ucontext_t*>(raw_context)};
        RedirectGuestIfTerminating(uc);
    }
}

void InstallPthreadCancelSignalHandler() {
    struct sigaction action{};
    action.sa_sigaction = HostPthreadCancelSignalHandler;
    // Async cancellation may terminate from this handler. Keep it on the normal guest stack
    // because NativeThread::Exit tears down the alternate fault stack.
    action.sa_flags = SA_SIGINFO;
    sigfillset(&action.sa_mask);
    ASSERT_MSG(sigaction(HostPthreadCancelSignal(), &action, nullptr) == 0,
               "Failed to register pthread cancellation signal handler");
    UnblockPthreadCancelSignal();
}
#endif

} // namespace

void EnsurePthreadCancelSignalHandler() {
#ifndef _WIN32
    static std::once_flag cancel_handler_once;
    std::call_once(cancel_handler_once, [] { InstallPthreadCancelSignalHandler(); });
#endif
}

void InterruptPthreadForCancellation(Pthread* thread, HostThreadContext* host_ctx) noexcept {
    HostThreadContext* ctx =
        host_ctx != nullptr ? host_ctx : (thread != nullptr ? thread->GetHostContext() : nullptr);
    if (ctx == nullptr || !ctx->native_thr) {
        return;
    }
#ifdef _WIN32
    USER_APC_OPTION option{};
    option.UserApcFlags = QueueUserApcFlagsSpecialUserApc;
    const u64 result = NtQueueApcThreadEx(reinterpret_cast<HANDLE>(ctx->native_thr->GetHandle()),
                                          option, PthreadCancelApc, nullptr, nullptr, nullptr);
    if (result != 0) {
        LOG_ERROR(Lib_Kernel, "Failed to deliver pthread cancellation APC: {:#x}", result);
    }
#else
    const auto native_thread = reinterpret_cast<pthread_t>(ctx->native_thr->GetHandle());
    const int result = pthread_kill(native_thread, HostPthreadCancelSignal());
    if (result != 0 && result != ESRCH) {
        LOG_ERROR(Lib_Kernel, "Failed to deliver pthread cancellation signal: {}", result);
    }
#endif
}

void PthreadTestCancel() {
    const Pthread* curthread = g_curthread;
    if (!curthread->InCritical() && (curthread->ShouldCancel() || IsCurrentProcessTerminating()))
        [[unlikely]] {
        posix_pthread_exit(POSIX_PTHREAD_CANCELED);
    }
}

void PthreadCancelInterrupt() noexcept {
    Pthread* curthread = g_curthread;
    // posix_pthread_cancel has already released the thread's host wake semaphore. Matching
    // libkernel's SIGTHR handler, a cancellation point must finish its normal wake/relock path;
    // only asynchronous cancellation outside a cancellation point exits immediately.
    if (curthread != nullptr && !curthread->CancelPoint().load(std::memory_order_acquire) &&
        curthread->cancel_async.load(std::memory_order_acquire)) {
        PthreadTestCancel();
    }
}

#ifndef _WIN32
bool IsPthreadCancelSignal(int native_signal) noexcept {
    return native_signal == HostPthreadCancelSignal();
}
#endif

int PS4_SYSV_ABI posix_pthread_cancel(PthreadT thread) {
    auto* thread_state = ThrState::Instance();
    const int ret = thread_state->FindThread(thread, /*include dead*/ false);
    if (ret != 0) {
        return ret;
    }

    Pthread* join_target = thread->GetHostContext()->join_target;
    bool newly_pending;
    if (join_target != nullptr) {
        std::scoped_lock wait_lock{join_target->GetHostContext()->join_wait_mutex};
        newly_pending = !thread->cancel_pending.exchange(true);
    } else {
        newly_pending = !thread->cancel_pending.exchange(true);
    }
    // libkernel interrupts the target only when cancellation first becomes pending. The
    // per-thread wake predicate is the host equivalent and is drained before each wait.
    if (newly_pending) {
        thread->Wake();
        thread->SignalSema().release();
        if (join_target != nullptr) {
            join_target->GetHostContext()->join_wait_cv.notify_all();
        }
        if (thread != g_curthread) {
            InterruptPthreadForCancellation(thread);
        }
    }
    const bool cancel_self =
        thread == g_curthread && thread->cancel_async.load() && !thread->CancelPoint().load();
    thread->GetLock().unlock();

    if (cancel_self) {
        PthreadTestCancel();
    }
    return 0;
}

int PS4_SYSV_ABI posix_pthread_setcancelstate(PthreadCancelState state,
                                              PthreadCancelState* oldstate) {
    Pthread* curthread = g_curthread;
    int oldval = curthread->cancel_enable;
    switch (state) {
    case PthreadCancelState::Disable:
        curthread->cancel_enable = false;
        break;
    case PthreadCancelState::Enable:
        curthread->cancel_enable = true;
        PthreadTestCancel();
        break;
    default:
        return POSIX_EINVAL;
    }

    if (oldstate) {
        *oldstate = oldval ? PthreadCancelState::Enable : PthreadCancelState::Disable;
    }
    return 0;
}

int PS4_SYSV_ABI posix_pthread_setcanceltype(PthreadCancelType type, PthreadCancelType* oldtype) {
    Pthread* curthread = g_curthread;
    const bool old_async = curthread->cancel_async.load();
    switch (type) {
    case PthreadCancelType::Deferred:
        curthread->cancel_async = false;
        break;
    case PthreadCancelType::Asynchronous:
        curthread->cancel_async = true;
        PthreadTestCancel();
        break;
    default:
        return POSIX_EINVAL;
    }

    if (oldtype != nullptr) {
        *oldtype = old_async ? PthreadCancelType::Asynchronous : PthreadCancelType::Deferred;
    }
    return 0;
}

void PS4_SYSV_ABI posix_pthread_testcancel() {
    PthreadTestCancel();
}

int PS4_SYSV_ABI scePthreadCancel(PthreadT thread) {
    const int ret = posix_pthread_cancel(thread);
    return ret == 0 ? ORBIS_OK : ErrnoToSceKernelError(ret);
}

int PS4_SYSV_ABI scePthreadSetcancelstate(PthreadCancelState state, PthreadCancelState* oldstate) {
    const int ret = posix_pthread_setcancelstate(state, oldstate);
    return ret == 0 ? ORBIS_OK : ErrnoToSceKernelError(ret);
}

int PS4_SYSV_ABI scePthreadSetcanceltype(PthreadCancelType type, PthreadCancelType* oldtype) {
    const int ret = posix_pthread_setcanceltype(type, oldtype);
    return ret == 0 ? ORBIS_OK : ErrnoToSceKernelError(ret);
}

void PS4_SYSV_ABI scePthreadTestcancel() {
    PthreadTestCancel();
}

static void SigIgnHandler(int sig) {
    LOG_DEBUG(Lib_Kernel, "called, sig: {}", sig);
}

static bool SigDflHandler(int sig) {
    switch (sig) {
    case POSIX_SIGBUS:
    case POSIX_SIGSEGV:
        return false;
    case POSIX_SIGHUP:
    case POSIX_SIGINT:
    case POSIX_SIGQUIT:
    case POSIX_SIGILL:
    case POSIX_SIGABRT:
    case POSIX_SIGEMT:
    case POSIX_SIGFPE:
    case POSIX_SIGKILL:
    case POSIX_SIGSYS:
    case POSIX_SIGPIPE:
    case POSIX_SIGALRM:
    case POSIX_SIGTERM:
    case POSIX_SIGSTOP:
    case POSIX_SIGTSTP:
    case POSIX_SIGTTIN:
    case POSIX_SIGTTOU:
    case POSIX_SIGXCPU:
    case POSIX_SIGXFSZ:
    case POSIX_SIGVTALRM:
    case POSIX_SIGPROF:
    case POSIX_SIGUSR1:
    case POSIX_SIGUSR2:
    case POSIX_SIGTRAP:
        return false;
    default:
        LOG_DEBUG(Lib_Kernel, "called, sig: {}", sig);
        return true;
    }
}

bool Pthread::IsSignalBlocked(s32 sig) const {
    const s32 index = sig - 1;
    auto* ctx = GetHostContext();
    return ctx ? ((ctx->guest_sigmask[index >> 5].load(std::memory_order_acquire) >> (index & 31)) &
                  1)
               : false;
}

void Pthread::QueueSignal(s32 sig) {
    auto* ctx = GetHostContext();
    if (!ctx)
        return;
    ctx->pending_signal_counts[sig - 1].fetch_add(1, std::memory_order_release);

    if (ctx->in_sigwait.load(std::memory_order_acquire)) {
        ctx->signal_sema.release();
    }
}

bool Pthread::ConsumeSignal(s32 sig) {
    auto* ctx = GetHostContext();
    if (!ctx)
        return false;
    auto& pending = ctx->pending_signal_counts[sig - 1];

    u32 count = pending.load(std::memory_order_acquire);
    while (count != 0) {
        if (pending.compare_exchange_weak(count, count - 1, std::memory_order_acq_rel,
                                          std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

s32 Pthread::FindPendingSignal(const Sigset& set) const {
    auto* ctx = GetHostContext();
    if (!ctx)
        return 0;
    for (s32 sig = 1; sig <= 128; sig++) {
        if (posix_sigismember(const_cast<Sigset*>(&set), sig) == 0) {
            continue;
        }

        if (ctx->pending_signal_counts[sig - 1].load(std::memory_order_acquire) != 0) {
            return sig;
        }
    }

    return 0;
}

s32 Pthread::FindPendingUnblockedSignal() const {
    auto* ctx = GetHostContext();
    if (!ctx)
        return 0;
    for (s32 sig = 1; sig <= 128; sig++) {
        if (IsSignalBlocked(sig)) {
            continue;
        }
        if (ctx->in_sigwait.load(std::memory_order_acquire) &&
            posix_sigismember(&ctx->sigwait_set, sig) != 0) {
            continue;
        }
        if (ctx->pending_signal_counts[sig - 1].load(std::memory_order_acquire) != 0) {
            return sig;
        }
    }
    return 0;
}

bool Pthread::HasPendingSignal() const {
    auto* ctx = GetHostContext();
    if (!ctx)
        return false;
    for (s32 sig = 1; sig <= 128; sig++) {
        if (ctx->pending_signal_counts[sig - 1].load(std::memory_order_acquire) != 0) {
            return true;
        }
    }

    return false;
}

bool Pthread::HasDeliverableSignal() const {
    return FindPendingUnblockedSignal() != 0;
}

#ifdef _WIN32
static void ExceptionHandler(void*, void*, void*, PCONTEXT ctx) {
    Ucontext u{ctx};
    Siginfo i{
        ._si_signo = 0,
        ._si_errno = 0,
        ._si_code = POSIX_SI_LWP,
        ._si_addr = (void*)u.uc_mcontext.mc_rip,
    };
    g_curthread->DispatchPendingSignals(&i, &u);
}
#endif

void Pthread::WakeForSignal() {
    auto* ctx = GetHostContext();
    if (!ctx || !ctx->native_thr)
        return;
#ifdef _WIN32
    USER_APC_OPTION option;
    option.UserApcFlags = QueueUserApcFlagsSpecialUserApc;

    u64 res = NtQueueApcThreadEx(reinterpret_cast<HANDLE>(ctx->native_thr->GetHandle()), option,
                                 ExceptionHandler, nullptr, nullptr, nullptr);
    ASSERT(res == 0);
#else
    pthread_kill(reinterpret_cast<pthread_t>(ctx->native_thr->GetHandle()), SIGUSR1);
#endif
}

void Pthread::SetGuestSigmask(Sigset const& mask) {
    auto* ctx = GetHostContext();
    if (!ctx)
        return;
    for (size_t i = 0; i < 4; i++) {
        ctx->guest_sigmask[i].store(mask.bits[i], std::memory_order_release);
    }
}

void Pthread::GetGuestSigmask(Sigset& mask) {
    auto* ctx = GetHostContext();
    if (!ctx)
        return;
    for (size_t i = 0; i < 4; i++) {
        mask.bits[i] = ctx->guest_sigmask[i].load(std::memory_order_acquire);
    }
}

struct WrapperArgs {
    Pthread* thr;
    Sigaction const* action;
    s32 sig;
    Siginfo* info;
    Ucontext* context;
};

static void PS4_SYSV_ABI CallbackWrapper(void* arg) {
    WrapperArgs& a = *reinterpret_cast<WrapperArgs*>(arg);

    if (a.action->sa_flags & POSIX_SA_SIGINFO) {
        auto sigaction_handler = a.action->__sigaction_handler.sigaction;
        if (sigaction_handler != nullptr) {
            sigaction_handler(a.sig, a.info, a.context);
        }
    } else {
        auto signal_handler = a.action->__sigaction_handler.handler;
        if (signal_handler != nullptr) {
            signal_handler(a.sig);
        }
    }
}

namespace {
thread_local Ucontext* t_active_dispatch_ucontext = nullptr;
thread_local bool t_active_sigreturn_applied = false;
} // namespace

bool ApplyActiveSigreturn(const Ucontext* ucp) {
    if (ucp == nullptr || t_active_dispatch_ucontext == nullptr) {
        return false;
    }
    *t_active_dispatch_ucontext = *ucp;
    t_active_sigreturn_applied = true;
    return true;
}

bool Pthread::DispatchSignal(s32 sig, Siginfo* info, Ucontext* context) {
    if (sig < 1 || sig > 128 || IsSignalBlocked(sig)) {
        return false;
    }

    // the handler is allowed to change the installed action so a copy is needed
    auto* host_ctx = GetHostContext();
    auto& proc = (host_ctx != nullptr && host_ctx->owner_proc != nullptr) ? *host_ctx->owner_proc
                                                                          : Core::CurProc();
    if (proc.terminating.load(std::memory_order_acquire)) {
        return false;
    }
    const auto action = proc.posix_actions[sig - 1];

    auto handler = action.__sigaction_handler.handler;

    if (reinterpret_cast<uintptr_t>(handler) == POSIX_SIG_IGN) {
        SigIgnHandler(sig);
        return true;
    }

    if (reinterpret_cast<uintptr_t>(handler) == POSIX_SIG_DFL) {
        return SigDflHandler(sig);
    }

    Sigset old_mask{};
    GetGuestSigmask(old_mask);

    Sigset new_mask = old_mask;

    for (size_t i = 0; i < 4; i++) {
        new_mask.bits[i] |= action.sa_mask.bits[i];
    }

    if ((action.sa_flags & POSIX_SA_NODEFER) == 0) {
        posix_sigaddset(&new_mask, sig);
    }

    SetGuestSigmask(new_mask);

    if (action.sa_flags & POSIX_SA_RESETHAND) {
        proc.posix_actions[sig - 1] = {};
    }

    WrapperArgs arg{this, &action, sig, info, context};
    const Ucontext* const prev_host_dispatch_ucontext =
        host_ctx != nullptr
            ? host_ctx->active_dispatch_ucontext.exchange(context, std::memory_order_release)
            : nullptr;
    Ucontext* const prev_dispatch_ucontext = t_active_dispatch_ucontext;
    const bool prev_sigreturn_applied = t_active_sigreturn_applied;
    t_active_dispatch_ucontext = context;
    t_active_sigreturn_applied = false;

    if ((action.sa_flags & POSIX_SA_ONSTACK) && !(SigAltStack().ss_flags & POSIX_SS_DISABLE) &&
        !(SigAltStack().ss_flags & POSIX_SS_ONSTACK)) {
        SigAltStack().ss_flags |= POSIX_SS_ONSTACK;

        auto* stack = reinterpret_cast<void*>(
            (reinterpret_cast<uintptr_t>(SigAltStack().ss_sp) + SigAltStack().ss_size) & (~15ull));
        auto* stack_base = static_cast<char*>(SigAltStack().ss_sp) + SigAltStack().ss_size;
        _runOnAnotherStack(&arg, reinterpret_cast<void*>(CallbackWrapper), stack,
                           SigAltStack().ss_sp, stack_base);

        SigAltStack().ss_flags &= ~POSIX_SS_ONSTACK;
    } else {
        CallbackWrapper(&arg);
    }

    const bool sigreturn_applied = t_active_sigreturn_applied;
    t_active_dispatch_ucontext = prev_dispatch_ucontext;
    t_active_sigreturn_applied = prev_sigreturn_applied;
    if (host_ctx != nullptr) {
        host_ctx->active_dispatch_ucontext.store(prev_host_dispatch_ucontext,
                                                 std::memory_order_release);
    }

    if (context) {
        context->SyncHostFromGuest();
    }

    if (!sigreturn_applied) {
        SetGuestSigmask(old_mask);
    }

    if (in_sigsuspend.load(std::memory_order_acquire)) {
        SigsuspendInterrupted().store(true, std::memory_order_release);
        SignalSema().release();
    }

    return true;
}

bool Pthread::DispatchPendingSignals(Siginfo* info, Ucontext* context) {
    const s32 sig = FindPendingUnblockedSignal();
    if (sig == 0) {
        return false;
    }

    if (info) {
        info->_si_signo = sig;
    }

    if (InSigwait().load(std::memory_order_acquire) && posix_sigismember(&SigwaitSet(), sig) != 0) {
        SignalSema().release();
        return false;
    }

    if (!ConsumeSignal(sig)) {
        return false;
    }

    return DispatchSignal(sig, info, context);
}

int Pthread::SetAffinity(const Cpuset* cpuset) {
    const auto processor_count = std::thread::hardware_concurrency();
    if (processor_count < 8) {
        return 0;
    }
    if (cpuset == nullptr) {
        return POSIX_EINVAL;
    }

    auto* host_ctx = GetHostContext();
    if (!host_ctx || !host_ctx->native_thr) {
        return POSIX_ESRCH;
    }
    uintptr_t handle = host_ctx->native_thr->GetHandle();
    if (handle == 0) {
        return POSIX_ESRCH;
    }

    // We don't use this currently because some games gets performance problems
    // when applying affinity even on strong hardware
    /*
    u64 mask = cpuset->bits;
    #ifdef _WIN64
        DWORD_PTR affinity_mask = static_cast<DWORD_PTR>(mask);
        if (!SetThreadAffinityMask(reinterpret_cast<HANDLE>(handle), affinity_mask)) {
            return POSIX_EINVAL;
        }

    #elif defined(__linux__)
        cpu_set_t cpu_set;
        CPU_ZERO(&cpu_set);

        u64 mask = cpuset->bits;
        for (int cpu = 0; cpu < std::min(64, CPU_SETSIZE); ++cpu) {
            if (mask & (1ULL << cpu)) {
                CPU_SET(cpu, &cpu_set);
            }
        }

        int result =
            pthread_setaffinity_np(static_cast<pthread_t>(handle), sizeof(cpu_set_t), &cpu_set);
        if (result != 0) {
            return POSIX_EINVAL;
        }
    #endif
    */
    return 0;
}

int PS4_SYSV_ABI posix_pthread_getaffinity_np(PthreadT thread, size_t cpusetsize, Cpuset* cpusetp) {
    if (thread == nullptr) {
        return POSIX_EINVAL;
    }

    auto* thread_state = ThrState::Instance();
    if (thread == g_curthread) {
        g_curthread->GetLock().lock();
    } else if (const auto ret = thread_state->FindThread(thread, /*include dead*/ false);
               ret != 0) {
        return ret;
    }

    int ret = 0;
    if (cpusetsize < KernCpusetSize || cpusetsize > MaxCpusetSize) {
        ret = POSIX_ERANGE;
    } else if (cpusetp == nullptr) {
        ret = POSIX_EFAULT;
    } else {
        const auto* host_ctx = thread->GetHostContext();
        const u64 mask = (host_ctx != nullptr && host_ctx->affinity_mask != 0)
                             ? host_ctx->affinity_mask
                             : GetProcessCpuMask();
        memcpy(cpusetp, &mask, KernCpusetSize);
        if (cpusetsize > KernCpusetSize) {
            memset(reinterpret_cast<u8*>(cpusetp) + KernCpusetSize, 0, cpusetsize - KernCpusetSize);
        }
    }

    thread->GetLock().unlock();
    return ret;
}

int PS4_SYSV_ABI posix_pthread_setaffinity_np(PthreadT thread, size_t cpusetsize,
                                              const Cpuset* cpusetp) {
    if (thread == nullptr) {
        return POSIX_EINVAL;
    }

    auto* thread_state = ThrState::Instance();
    if (thread == g_curthread) {
        g_curthread->GetLock().lock();
    } else if (const auto ret = thread_state->FindThread(thread, /*include dead*/ false);
               ret != 0) {
        return ret;
    }

    int ret = 0;
    if (cpusetsize < KernCpusetSize || cpusetsize > MaxCpusetSize) {
        ret = POSIX_ERANGE;
    } else if (cpusetp == nullptr) {
        ret = POSIX_EFAULT;
    } else {
        const auto* bytes = reinterpret_cast<const u8*>(cpusetp);
        for (size_t i = KernCpusetSize; i < cpusetsize; ++i) {
            if (bytes[i] != 0) {
                ret = POSIX_EINVAL;
                break;
            }
        }
        if (ret == 0) {
            u64 req_mask = 0;
            memcpy(&req_mask, cpusetp, KernCpusetSize);
            const u64 allowed_mask = GetProcessCpuMask();
            if ((req_mask & ~allowed_mask) != 0) {
                ret = POSIX_EPERM;
            } else if (req_mask == 0) {
                ret = POSIX_EDEADLK;
            } else {
                if (auto* host_ctx = thread->GetHostContext()) {
                    host_ctx->affinity_mask = req_mask;
                }
                const Cpuset cpuset{.bits = req_mask, ._reserved = 0};
                ret = thread->SetAffinity(&cpuset);
            }
        }
    }
    thread->GetLock().unlock();
    return ret;
}

int PS4_SYSV_ABI posix_cpuset_getaffinity(s32 level, s32 which, s64 id, size_t cpusetsize,
                                          Cpuset* cpusetp) {
    constexpr s32 CPU_LEVEL_ROOT = 1;
    constexpr s32 CPU_LEVEL_CPUSET = 2;
    constexpr s32 CPU_LEVEL_WHICH = 3;
    constexpr s32 CPU_WHICH_TID = 1;
    constexpr s32 CPU_WHICH_PID = 2;
    constexpr u64 AllPhysicalCpusMask = 0xffULL;

    if (cpusetsize < KernCpusetSize || cpusetsize > MaxCpusetSize) {
        *__Error() = POSIX_ERANGE;
        return -1;
    }
    if (cpusetp == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (level != CPU_LEVEL_ROOT && level != CPU_LEVEL_CPUSET && level != CPU_LEVEL_WHICH) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    u64 out_mask = 0;
    auto* thread_state = ThrState::Instance();
    if (which == CPU_WHICH_TID) {
        Pthread* target = nullptr;
        if (id == -1) {
            target = g_curthread;
            if (target == nullptr) {
                *__Error() = POSIX_ESRCH;
                return -1;
            }
            target->GetLock().lock();
        } else {
            std::scoped_lock lk{thread_state->thread_list_lock};
            for (Pthread* td : thread_state->threads) {
                if (td->tid == id) {
                    td->GetLock().lock();
                    if (td->state != PthreadState::Dead) {
                        target = td;
                        break;
                    }
                    td->GetLock().unlock();
                }
            }
            if (target == nullptr) {
                *__Error() = POSIX_ESRCH;
                return -1;
            }
        }

        if (level == CPU_LEVEL_ROOT || level == CPU_LEVEL_CPUSET) {
            out_mask = AllPhysicalCpusMask;
        } else {
            const auto* host_ctx = target->GetHostContext();
            out_mask = (host_ctx != nullptr && host_ctx->affinity_mask != 0)
                           ? host_ctx->affinity_mask
                           : GetProcessCpuMask();
        }
        target->GetLock().unlock();
    } else if (which == CPU_WHICH_PID) {
        if (id != -1 && id != GLOBAL_PID) {
            *__Error() = POSIX_ESRCH;
            return -1;
        }
        if (level == CPU_LEVEL_ROOT || level == CPU_LEVEL_CPUSET) {
            out_mask = AllPhysicalCpusMask;
        } else {
            std::scoped_lock lk{thread_state->thread_list_lock};
            for (Pthread* td : thread_state->threads) {
                td->GetLock().lock();
                if (td->state != PthreadState::Dead) {
                    const auto* host_ctx = td->GetHostContext();
                    out_mask |= (host_ctx != nullptr && host_ctx->affinity_mask != 0)
                                    ? host_ctx->affinity_mask
                                    : GetProcessCpuMask();
                }
                td->GetLock().unlock();
            }
            if (out_mask == 0) {
                out_mask = GetProcessCpuMask();
            }
        }
    } else {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    memcpy(cpusetp, &out_mask, KernCpusetSize);
    if (cpusetsize > KernCpusetSize) {
        memset(reinterpret_cast<u8*>(cpusetp) + KernCpusetSize, 0, cpusetsize - KernCpusetSize);
    }
    return 0;
}

int PS4_SYSV_ABI posix_cpuset_setaffinity(s32 level, s32 which, s64 id, size_t cpusetsize,
                                          const Cpuset* cpusetp) {
    constexpr s32 CPU_LEVEL_WHICH = 3;
    constexpr s32 CPU_WHICH_TID = 1;

    if (cpusetsize < KernCpusetSize || cpusetsize > MaxCpusetSize) {
        *__Error() = POSIX_ERANGE;
        return -1;
    }
    if (cpusetp == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (level != CPU_LEVEL_WHICH || which != CPU_WHICH_TID) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const auto* bytes = reinterpret_cast<const u8*>(cpusetp);
    for (size_t i = KernCpusetSize; i < cpusetsize; ++i) {
        if (bytes[i] != 0) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
    }

    u64 req_mask = 0;
    memcpy(&req_mask, cpusetp, KernCpusetSize);
    const u64 allowed_mask = GetProcessCpuMask();
    if ((req_mask & ~allowed_mask) != 0) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (req_mask == 0) {
        *__Error() = POSIX_EDEADLK;
        return -1;
    }

    auto* thread_state = ThrState::Instance();
    Pthread* target = nullptr;
    if (id == -1) {
        target = g_curthread;
        if (target == nullptr) {
            *__Error() = POSIX_ESRCH;
            return -1;
        }
        target->GetLock().lock();
    } else {
        std::scoped_lock lk{thread_state->thread_list_lock};
        for (Pthread* td : thread_state->threads) {
            if (td->tid == id) {
                td->GetLock().lock();
                if (td->state != PthreadState::Dead) {
                    target = td;
                    break;
                }
                td->GetLock().unlock();
            }
        }
        if (target == nullptr) {
            *__Error() = POSIX_ESRCH;
            return -1;
        }
    }

    if (auto* host_ctx = target->GetHostContext()) {
        host_ctx->affinity_mask = req_mask;
    }
    const Cpuset cpuset{.bits = req_mask, ._reserved = 0};
    const int ret = target->SetAffinity(&cpuset);
    target->GetLock().unlock();
    if (ret != 0) {
        *__Error() = ret;
        return -1;
    }
    return 0;
}

int PS4_SYSV_ABI scePthreadGetaffinity(PthreadT thread, u64* mask) {
    Cpuset cpuset;
    const int ret = posix_pthread_getaffinity_np(thread, sizeof(Cpuset), &cpuset);
    if (ret == 0) {
        *mask = cpuset.bits;
    }
    return ret;
}

int PS4_SYSV_ABI scePthreadSetaffinity(PthreadT thread, const u64 mask) {
    const Cpuset cpuset = {.bits = mask};
    return posix_pthread_setaffinity_np(thread, sizeof(Cpuset), &cpuset);
}

int SuspendThreadUserContext(Pthread& thread, HostThreadContext* host_ctx) {
    if (&thread == g_curthread || (host_ctx != nullptr && host_ctx == g_curhostthread)) {
        return 0;
    }
    if (host_ctx == nullptr) {
        return POSIX_ESRCH;
    }
    bool already_suspended = false;
    {
        std::scoped_lock lk{host_ctx->lock};
        already_suspended = True(thread.flags & ThreadFlags::Suspended);
        thread.flags |= ThreadFlags::Suspended;
    }
    if (already_suspended) {
        return 0;
    }

#ifdef __APPLE__
    if (host_ctx->native_thr) {
        pthread_t pthr = reinterpret_cast<pthread_t>(host_ctx->native_thr->GetHandle());
        if (pthr) {
            mach_port_t mach_th = pthread_mach_thread_np(pthr);
            auto& addr_space = Core::Memory::Instance()->GetAddressSpace();
            const VAddr guest_start = addr_space.SystemManagedVirtualBase();
            const VAddr guest_end = addr_space.UserVirtualBase() + addr_space.UserVirtualSize();
            constexpr int MaxSafePointAttempts = 2000;
            for (int attempt = 0; attempt < MaxSafePointAttempts; ++attempt) {
                if (thread_suspend(mach_th) != KERN_SUCCESS) {
                    break;
                }
                if (thread.tid.load(std::memory_order_acquire) == TidTerminated) {
                    break;
                }
                x86_thread_state64_t state{};
                mach_msg_type_number_t count = x86_THREAD_STATE64_COUNT;
                const bool got_state = thread_get_state(mach_th, x86_THREAD_STATE64,
                                                        reinterpret_cast<thread_state_t>(&state),
                                                        &count) == KERN_SUCCESS;
                const bool in_guest =
                    got_state && state.__rip >= guest_start && state.__rip < guest_end;
                const bool in_safe_wait =
                    host_ctx->safe_suspend_depth.load(std::memory_order_acquire) > 0;
                if (in_guest || in_safe_wait || attempt + 1 == MaxSafePointAttempts) {
                    break;
                }
                thread_resume(mach_th);
                if (attempt < 64) {
                    std::this_thread::yield();
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            }
        }
    }
#elif defined(_WIN64)
    if (host_ctx->native_thr) {
        HANDLE h = reinterpret_cast<HANDLE>(host_ctx->native_thr->GetHandle());
        if (h) {
            SuspendThread(h);
        }
    }
#else
    if (host_ctx->native_thr) {
        pthread_t pthr = reinterpret_cast<pthread_t>(host_ctx->native_thr->GetHandle());
        if (pthr) {
            auto& addr_space = Core::Memory::Instance()->GetAddressSpace();
            host_ctx->suspend_guest_start.store(addr_space.SystemManagedVirtualBase(),
                                                std::memory_order_relaxed);
            host_ctx->suspend_guest_end.store(addr_space.UserVirtualBase() +
                                                  addr_space.UserVirtualSize(),
                                              std::memory_order_relaxed);
            host_ctx->suspend_force.store(false, std::memory_order_release);
            host_ctx->suspend_requested.store(true, std::memory_order_release);
            constexpr int MaxSafePointAttempts = 2000;
            for (int attempt = 0;
                 attempt < MaxSafePointAttempts &&
                 !host_ctx->is_suspended_in_signal.load(std::memory_order_acquire) &&
                 thread.tid.load(std::memory_order_acquire) != TidTerminated;
                 ++attempt) {
                if (attempt + 1 == MaxSafePointAttempts) {
                    host_ctx->suspend_force.store(true, std::memory_order_release);
                }
                pthread_kill(pthr, SIGSLEEP);
                if (attempt < 64) {
                    std::this_thread::yield();
                } else {
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            }
        }
    }
#endif

    return 0;
}

int ResumeThreadUserContext(Pthread& thread, HostThreadContext* host_ctx) {
    if (&thread == g_curthread || (host_ctx != nullptr && host_ctx == g_curhostthread)) {
        return 0;
    }
    if (host_ctx == nullptr) {
        return POSIX_ESRCH;
    }
    bool was_suspended = false;
    {
        std::scoped_lock lk{host_ctx->lock};
        was_suspended = True(thread.flags & ThreadFlags::Suspended);
        thread.flags &= ~ThreadFlags::Suspended;
    }
    if (!was_suspended) {
        return 0;
    }

#ifdef __APPLE__
    if (host_ctx->native_thr) {
        pthread_t pthr = reinterpret_cast<pthread_t>(host_ctx->native_thr->GetHandle());
        if (pthr) {
            mach_port_t mach_th = pthread_mach_thread_np(pthr);
            thread_resume(mach_th);
        }
    }
#elif defined(_WIN64)
    if (host_ctx->native_thr) {
        HANDLE h = reinterpret_cast<HANDLE>(host_ctx->native_thr->GetHandle());
        if (h) {
            ResumeThread(h);
        }
    }
#else
    if (host_ctx->native_thr) {
        pthread_t pthr = reinterpret_cast<pthread_t>(host_ctx->native_thr->GetHandle());
        if (pthr) {
            host_ctx->suspend_requested.store(false, std::memory_order_release);
            pthread_kill(pthr, SIGSLEEP);
        }
    }
#endif

    return 0;
}

int GetThreadUserContext(Pthread& thread, const HostThreadContext* host_ctx, Ucontext* ctx) {
    if (ctx == nullptr) {
        return POSIX_EINVAL;
    }
    const uintptr_t stack_base = reinterpret_cast<uintptr_t>(thread.attr.stackaddr_attr);
    const size_t stack_size = thread.attr.stacksize_attr;
    const uintptr_t stack_top = stack_base + stack_size;
    const uintptr_t start_pc = reinterpret_cast<uintptr_t>(thread.start_routine);

    std::memset(ctx, 0, sizeof(Ucontext));

    bool got_state = false;
    if (&thread == g_curthread || (host_ctx != nullptr && host_ctx == g_curhostthread)) {
#ifdef ARCH_X86_64
        uint64_t cur_rsp = 0, cur_rbp = 0;
        asm volatile("movq %%rsp, %0\n movq %%rbp, %1\n" : "=r"(cur_rsp), "=r"(cur_rbp));
        ctx->uc_mcontext.mc_rsp = cur_rsp;
        ctx->uc_mcontext.mc_rbp = cur_rbp;
        ctx->uc_mcontext.mc_rip = Core::g_guest_caller_address;
        got_state = true;
#endif
    } else if (host_ctx != nullptr) {
#ifdef __APPLE__
        if (host_ctx->native_thr) {
            pthread_t pthr = reinterpret_cast<pthread_t>(host_ctx->native_thr->GetHandle());
            if (pthr) {
                mach_port_t mach_th = pthread_mach_thread_np(pthr);
                x86_thread_state64_t state;
                mach_msg_type_number_t count = x86_THREAD_STATE64_COUNT;
                if (thread_get_state(mach_th, x86_THREAD_STATE64, (thread_state_t)&state, &count) ==
                    KERN_SUCCESS) {
                    ctx->uc_mcontext.mc_rax = state.__rax;
                    ctx->uc_mcontext.mc_rbx = state.__rbx;
                    ctx->uc_mcontext.mc_rcx = state.__rcx;
                    ctx->uc_mcontext.mc_rdx = state.__rdx;
                    ctx->uc_mcontext.mc_rdi = state.__rdi;
                    ctx->uc_mcontext.mc_rsi = state.__rsi;
                    ctx->uc_mcontext.mc_rbp = state.__rbp;
                    ctx->uc_mcontext.mc_rsp = state.__rsp;
                    ctx->uc_mcontext.mc_r8 = state.__r8;
                    ctx->uc_mcontext.mc_r9 = state.__r9;
                    ctx->uc_mcontext.mc_r10 = state.__r10;
                    ctx->uc_mcontext.mc_r11 = state.__r11;
                    ctx->uc_mcontext.mc_r12 = state.__r12;
                    ctx->uc_mcontext.mc_r13 = state.__r13;
                    ctx->uc_mcontext.mc_r14 = state.__r14;
                    ctx->uc_mcontext.mc_r15 = state.__r15;
                    ctx->uc_mcontext.mc_rip = state.__rip;
                    ctx->uc_mcontext.mc_rflags = state.__rflags;
                    ctx->uc_mcontext.mc_cs = state.__cs;
                    ctx->uc_mcontext.mc_fs = state.__fs;
                    ctx->uc_mcontext.mc_gs = state.__gs;
                    got_state = true;
                }
            }
        }
#elif defined(_WIN64)
        if (host_ctx->native_thr) {
            HANDLE h = reinterpret_cast<HANDLE>(host_ctx->native_thr->GetHandle());
            if (h) {
                CONTEXT win_ctx{};
                win_ctx.ContextFlags = CONTEXT_FULL;
                if (GetThreadContext(h, &win_ctx)) {
                    ctx->uc_mcontext.mc_rax = win_ctx.Rax;
                    ctx->uc_mcontext.mc_rbx = win_ctx.Rbx;
                    ctx->uc_mcontext.mc_rcx = win_ctx.Rcx;
                    ctx->uc_mcontext.mc_rdx = win_ctx.Rdx;
                    ctx->uc_mcontext.mc_rdi = win_ctx.Rdi;
                    ctx->uc_mcontext.mc_rsi = win_ctx.Rsi;
                    ctx->uc_mcontext.mc_rbp = win_ctx.Rbp;
                    ctx->uc_mcontext.mc_rsp = win_ctx.Rsp;
                    ctx->uc_mcontext.mc_r8 = win_ctx.R8;
                    ctx->uc_mcontext.mc_r9 = win_ctx.R9;
                    ctx->uc_mcontext.mc_r10 = win_ctx.R10;
                    ctx->uc_mcontext.mc_r11 = win_ctx.R11;
                    ctx->uc_mcontext.mc_r12 = win_ctx.R12;
                    ctx->uc_mcontext.mc_r13 = win_ctx.R13;
                    ctx->uc_mcontext.mc_r14 = win_ctx.R14;
                    ctx->uc_mcontext.mc_r15 = win_ctx.R15;
                    ctx->uc_mcontext.mc_rip = win_ctx.Rip;
                    ctx->uc_mcontext.mc_rflags = win_ctx.EFlags;
                    ctx->uc_mcontext.mc_cs = win_ctx.SegCs;
                    ctx->uc_mcontext.mc_fs = win_ctx.SegFs;
                    ctx->uc_mcontext.mc_gs = win_ctx.SegGs;
                    got_state = true;
                }
            }
        }
#else
        if (host_ctx->is_suspended_in_signal) {
            ctx->uc_mcontext = host_ctx->suspended_context;
            got_state = true;
        }
#endif
    }

    if (stack_base != 0 && stack_size != 0) {
        if (!got_state || ctx->uc_mcontext.mc_rsp < stack_base ||
            ctx->uc_mcontext.mc_rsp >= stack_top) {
            bool recovered = false;
            if (host_ctx != nullptr) {
                if (const auto* active_uc =
                        host_ctx->active_dispatch_ucontext.load(std::memory_order_acquire);
                    active_uc != nullptr && active_uc->uc_mcontext.mc_rsp >= stack_base &&
                    active_uc->uc_mcontext.mc_rsp < stack_top) {
                    ctx->uc_mcontext = active_uc->uc_mcontext;
                    recovered = true;
                } else if (void* raw_trap_ctx =
                               host_ctx->active_trap_host_ucontext.load(std::memory_order_acquire);
                           raw_trap_ctx != nullptr) {
#ifdef _WIN32
                    const Ucontext trap_uc{static_cast<PCONTEXT>(raw_trap_ctx)};
#else
                    const Ucontext trap_uc{nullptr, static_cast<ucontext_t*>(raw_trap_ctx)};
#endif
                    if (trap_uc.uc_mcontext.mc_rsp >= stack_base &&
                        trap_uc.uc_mcontext.mc_rsp < stack_top) {
                        ctx->uc_mcontext = trap_uc.uc_mcontext;
                        recovered = true;
                    }
                }
                if (!recovered) {
                    const VAddr syscall_rsp =
                        host_ctx->active_syscall_guest_rsp.load(std::memory_order_acquire);
                    if (syscall_rsp >= stack_base && syscall_rsp < stack_top) {
                        ctx->uc_mcontext.mc_rsp = syscall_rsp;
                        const VAddr syscall_rip =
                            host_ctx->active_syscall_guest_rip.load(std::memory_order_acquire);
                        if (syscall_rip != 0) {
                            ctx->uc_mcontext.mc_rip = syscall_rip;
                        }
                        recovered = true;
                    }
                }
            }
            if (!recovered) {
                ctx->uc_mcontext.mc_rsp = (stack_top - 0x100) & ~static_cast<uintptr_t>(0xF);
                ctx->uc_mcontext.mc_rbp = ctx->uc_mcontext.mc_rsp;
            }
        }
    }
    if (ctx->uc_mcontext.mc_rip == 0) {
        ctx->uc_mcontext.mc_rip = start_pc;
    }

    return 0;
}

int SetThreadUserContext(Pthread& thread, const HostThreadContext* host_ctx, const Ucontext* ctx) {
    if (ctx == nullptr) {
        return POSIX_EINVAL;
    }
    if (&thread == g_curthread) {
        return 0;
    }
    if (host_ctx == nullptr) {
        return POSIX_ESRCH;
    }
#ifdef __APPLE__
    if (host_ctx->native_thr) {
        pthread_t pthr = reinterpret_cast<pthread_t>(host_ctx->native_thr->GetHandle());
        if (pthr) {
            mach_port_t mach_th = pthread_mach_thread_np(pthr);
            x86_thread_state64_t state{};
            mach_msg_type_number_t count = x86_THREAD_STATE64_COUNT;
            if (thread_get_state(mach_th, x86_THREAD_STATE64,
                                 reinterpret_cast<thread_state_t>(&state),
                                 &count) == KERN_SUCCESS) {
                state.__rax = ctx->uc_mcontext.mc_rax;
                state.__rbx = ctx->uc_mcontext.mc_rbx;
                state.__rcx = ctx->uc_mcontext.mc_rcx;
                state.__rdx = ctx->uc_mcontext.mc_rdx;
                state.__rdi = ctx->uc_mcontext.mc_rdi;
                state.__rsi = ctx->uc_mcontext.mc_rsi;
                state.__rbp = ctx->uc_mcontext.mc_rbp;
                state.__rsp = ctx->uc_mcontext.mc_rsp;
                state.__r8 = ctx->uc_mcontext.mc_r8;
                state.__r9 = ctx->uc_mcontext.mc_r9;
                state.__r10 = ctx->uc_mcontext.mc_r10;
                state.__r11 = ctx->uc_mcontext.mc_r11;
                state.__r12 = ctx->uc_mcontext.mc_r12;
                state.__r13 = ctx->uc_mcontext.mc_r13;
                state.__r14 = ctx->uc_mcontext.mc_r14;
                state.__r15 = ctx->uc_mcontext.mc_r15;
                state.__rip = ctx->uc_mcontext.mc_rip;
                thread_set_state(mach_th, x86_THREAD_STATE64,
                                 reinterpret_cast<thread_state_t>(&state), count);
            }
        }
    }
#elif defined(_WIN64)
    if (host_ctx->native_thr) {
        HANDLE h = reinterpret_cast<HANDLE>(host_ctx->native_thr->GetHandle());
        if (h) {
            CONTEXT win_ctx{};
            win_ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
            if (GetThreadContext(h, &win_ctx)) {
                win_ctx.Rax = ctx->uc_mcontext.mc_rax;
                win_ctx.Rbx = ctx->uc_mcontext.mc_rbx;
                win_ctx.Rcx = ctx->uc_mcontext.mc_rcx;
                win_ctx.Rdx = ctx->uc_mcontext.mc_rdx;
                win_ctx.Rdi = ctx->uc_mcontext.mc_rdi;
                win_ctx.Rsi = ctx->uc_mcontext.mc_rsi;
                win_ctx.Rbp = ctx->uc_mcontext.mc_rbp;
                win_ctx.Rsp = ctx->uc_mcontext.mc_rsp;
                win_ctx.R8 = ctx->uc_mcontext.mc_r8;
                win_ctx.R9 = ctx->uc_mcontext.mc_r9;
                win_ctx.R10 = ctx->uc_mcontext.mc_r10;
                win_ctx.R11 = ctx->uc_mcontext.mc_r11;
                win_ctx.R12 = ctx->uc_mcontext.mc_r12;
                win_ctx.R13 = ctx->uc_mcontext.mc_r13;
                win_ctx.R14 = ctx->uc_mcontext.mc_r14;
                win_ctx.R15 = ctx->uc_mcontext.mc_r15;
                win_ctx.Rip = ctx->uc_mcontext.mc_rip;
                SetThreadContext(h, &win_ctx);
            }
        }
    }
#endif
    return 0;
}

int PS4_SYSV_ABI posix_pthread_suspend_user_context_np(PthreadT thread) {
    if (thread == nullptr) {
        return POSIX_EINVAL;
    }
    if (thread == g_curthread) {
        return 0;
    }
    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->RefAdd(thread, false); ret != 0) {
        return ret;
    }
    auto host_ctx = thread->GetHostContextShared();
    const int ret = SuspendThreadUserContext(*thread, host_ctx.get());
    thread_state->RefDelete(thread);
    return ret;
}

int PS4_SYSV_ABI posix_pthread_resume_user_context_np(PthreadT thread) {
    if (thread == nullptr) {
        return POSIX_EINVAL;
    }
    if (thread == g_curthread) {
        return 0;
    }
    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->RefAdd(thread, false); ret != 0) {
        return ret;
    }
    auto host_ctx = thread->GetHostContextShared();
    const int ret = ResumeThreadUserContext(*thread, host_ctx.get());
    thread_state->RefDelete(thread);
    return ret;
}

int PS4_SYSV_ABI posix_pthread_get_user_context_np(PthreadT thread, Ucontext* ctx) {
    if (thread == nullptr || ctx == nullptr) {
        return POSIX_EINVAL;
    }
    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->RefAdd(thread, false); ret != 0) {
        return ret;
    }
    auto host_ctx = thread->GetHostContextShared();
    const int ret = GetThreadUserContext(*thread, host_ctx.get(), ctx);
    thread_state->RefDelete(thread);
    return ret;
}

int PS4_SYSV_ABI posix_pthread_set_user_context_np(PthreadT thread, const Ucontext* ctx) {
    if (thread == nullptr || ctx == nullptr) {
        return POSIX_EINVAL;
    }
    auto* thread_state = ThrState::Instance();
    if (int ret = thread_state->RefAdd(thread, false); ret != 0) {
        return ret;
    }
    auto host_ctx = thread->GetHostContextShared();
    const int ret = SetThreadUserContext(*thread, host_ctx.get(), ctx);
    thread_state->RefDelete(thread);
    return ret;
}

int PS4_SYSV_ABI posix_pthread_suspend_np(PthreadT thread) {
    return posix_pthread_suspend_user_context_np(thread);
}

int PS4_SYSV_ABI posix_pthread_resume_np(PthreadT thread) {
    return posix_pthread_resume_user_context_np(thread);
}

void TerminateProcessThreads(Core::Proc& proc, bool exclude_current) {
    auto* thread_state = ThrState::Instance();
    Pthread* self = exclude_current ? g_curthread : nullptr;
    std::vector<Pthread*> targets;
    {
        std::scoped_lock lk{thread_state->thread_list_lock};
        for (Pthread* td : thread_state->threads) {
            if (td == nullptr || td == self) {
                continue;
            }
            auto* ctx = td->GetHostContext();
            if (ctx != nullptr && ctx->owner_proc == &proc) {
                targets.push_back(td);
            }
        }
    }

    std::vector<Pthread*> held_refs;
    held_refs.reserve(targets.size());
    for (Pthread* td : targets) {
        if (thread_state->RefAdd(td, /*include_dead*/ true) == 0) {
            held_refs.push_back(td);
        }
    }

    for (Pthread* td : held_refs) {
        bool is_suspended = false;
        {
            std::scoped_lock lk{td->GetLock()};
            is_suspended = True(td->flags & ThreadFlags::Suspended);
        }
        if (is_suspended) {
            posix_pthread_resume_user_context_np(td);
        }
    }

    const auto wake_thread = [](Pthread* td) {
        auto ctx = td->GetHostContextShared();
        td->cancel_pending.store(true, std::memory_order_release);
        td->Wake();
        if (td->in_sigsuspend.load(std::memory_order_acquire) ||
            (ctx != nullptr && ctx->in_sigwait.load(std::memory_order_acquire))) {
            td->SignalSema().release();
        }
        if (ctx != nullptr) {
            if (Pthread* join_target = ctx->join_target; join_target != nullptr) {
                if (auto jt_ctx = join_target->GetHostContextShared()) {
                    jt_ctx->join_wait_cv.notify_all();
                }
            }
            if (td != g_curthread && ctx->native_thr &&
                td->tid.load(std::memory_order_acquire) != TidTerminated) {
                InterruptPthreadForCancellation(td);
            }
        }
    };

    for (Pthread* td : held_refs) {
        wake_thread(td);
    }

    constexpr int MaxWaitIterations = 2000;
    for (int iter = 0; iter < MaxWaitIterations; ++iter) {
        bool any_alive = false;
        for (Pthread* td : held_refs) {
            if (td->tid.load(std::memory_order_acquire) != TidTerminated) {
                any_alive = true;
                wake_thread(td);
            }
        }
        if (!any_alive) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const uintptr_t main_handle = proc.main_thread.GetHandle();
    if (!exclude_current) {
        proc.main_thread.Join();
    }

    for (Pthread* td : held_refs) {
        auto ctx = td->GetHostContextShared();
        if (ctx != nullptr) {
            {
                std::scoped_lock wait_lock{ctx->join_wait_mutex};
            }
            if (ctx->native_thr) {
                if (exclude_current || ctx->native_thr->GetHandle() != main_handle) {
                    ctx->native_thr->Join();
                }
                ctx->native_thr.reset();
            }
        }
        if (td->tid.load(std::memory_order_acquire) == TidTerminated) {
            std::scoped_lock lk{td->GetLock()};
            td->flags |= ThreadFlags::Detached;
        }
        thread_state->RefDelete(td);
    }

    Core::TerminateLleProcessThreads(proc);
}

void RegisterThread(HleModuleDefinition& module) {
    EnsurePthreadCancelSignalHandler();

    // Posix
    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_pthread_once>("Z4QosVuAsA0");
    lib_posix.Export<&posix_pthread_equal>("7Xl257M4VNI");
    lib_posix.Export<&posix_sched_get_priority_max>("CBNtXOoef-E");
    lib_posix.Export<&posix_sched_get_priority_min>("m0iS6jNsXds");
    lib_posix.Export<&posix_pthread_self>("EotR8a3ASf4");
    lib_posix.Export<&posix_pthread_yield>("B5GmVDKwpn0");
    lib_posix.Export<&posix_pthread_detach>("+U1R4WtXvoc");
    lib_posix.Export<&posix_pthread_exit>("FJrT5LuUBAU");
    lib_posix.Export<&posix_pthread_join>("h9CcP3J0oVM");
    lib_posix.Export<&posix_pthread_timedjoin_np>("PkS44IGrDkM");
    lib_posix.Export<&posix_pthread_create>("OxhIB8LB-PQ");
    lib_posix.Export<&posix_pthread_create_name_np>("Jmi+9w9u0E4");
    lib_posix.Export<&posix_pthread_cancel>("0D4-FVvEikw");
    lib_posix.Export<&posix_pthread_setcancelstate>("lZzFeSxPl08");
    lib_posix.Export<&posix_pthread_setcanceltype>("2dEhvvjlq30");
    lib_posix.Export<&posix_pthread_testcancel>("nYBrkGDqxh8");
    lib_posix.Export<&posix_pthread_setprio>("a2P9wYGeZvc");
    lib_posix.Export<&posix_pthread_rename_np>("9vyP6Z7bqzc");
    lib_posix.Export<&posix_pthread_getschedparam>("FIs3-UQT9sg");
    lib_posix.Export<&posix_pthread_setschedparam>("Xs9hdiD7sAA");
    lib_posix.Export<&sched_yield>("6XG4B33N09g");
    lib_posix.Export<&posix_getpid>("HoLVWNanBBc");

    // Posix-Kernel
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_pthread_once>("Z4QosVuAsA0");
    lib.Export<&posix_pthread_self>("EotR8a3ASf4");
    lib.Export<&posix_pthread_create>("OxhIB8LB-PQ");
    lib.Export<&posix_pthread_create_name_np>("Jmi+9w9u0E4");
    lib.Export<&posix_pthread_cancel>("0D4-FVvEikw");
    lib.Export<&posix_pthread_setcancelstate>("lZzFeSxPl08");
    lib.Export<&posix_pthread_setcanceltype>("2dEhvvjlq30");
    lib.Export<&posix_pthread_testcancel>("nYBrkGDqxh8");
    lib.Export<&posix_sched_get_priority_max>("CBNtXOoef-E");
    lib.Export<&posix_sched_get_priority_min>("m0iS6jNsXds");
    lib.Export<&posix_pthread_setschedparam>("Xs9hdiD7sAA");
    lib.Export<&posix_pthread_rename_np>("9vyP6Z7bqzc");
    lib.Export<&posix_pthread_detach>("+U1R4WtXvoc");
    lib.Export<&posix_pthread_equal>("7Xl257M4VNI");
    lib.Export<&posix_pthread_join>("h9CcP3J0oVM");
    lib.Export<&posix_pthread_exit>("FJrT5LuUBAU");
    lib.Export<&posix_pthread_timedjoin_np>("PkS44IGrDkM");
    lib.Export<&posix_pthread_getaffinity_np>("Jb2uGFMr688");
    lib.Export<&posix_pthread_setaffinity_np>("5KWrg7-ZqvE");
    lib.Export<&posix_cpuset_getaffinity>("Pdgml4rbxYk");
    lib.Export<&posix_cpuset_setaffinity>("0Ma-LQjv6So");
    lib.Export<&posix_pthread_getthreadid_np>("3eqs37G74-s");
    lib.Export<&posix_pthread_rename_np>("9vyP6Z7bqzc");
    lib.Export<&posix_pthread_getschedparam>("FIs3-UQT9sg");

    // Orbis
    lib.ExportOrbis<&posix_pthread_once>("14bOACANTBo");
    lib.ExportOrbis<&posix_pthread_rename_np>("GBUY7ywdULE");
    lib.ExportOrbis<&posix_pthread_create_name_np>("6UgtwV+0zb4");
    lib.ExportOrbis<&posix_pthread_detach>("4qGrR6eoP9Y");
    lib.ExportOrbis<&posix_pthread_join>("onNY9Byn-W8");
    lib.ExportOrbis<&posix_pthread_getschedparam>("P41kTWUS3EI");
    lib.ExportOrbis<&posix_pthread_setschedparam>("oIRFTjoILbg");
    lib.ExportOrbis<&posix_pthread_getname_np>("How7B8Oet6k");
    lib.Export<&posix_pthread_getname_np>("9HzfhdtESio");
    lib.Export<&posix_pthread_exit>("3kg7rT0NQIs");
    lib.Export<&posix_pthread_self>("aI+OeCz8xrQ");
    lib.Export<&scePthreadCancel>("qBDmpCyGssE");
    lib.Export<&scePthreadSetcancelstate>("OAmWq+OHSjw");
    lib.Export<&scePthreadSetcanceltype>("sCJd99Phct0");
    lib.Export<&scePthreadTestcancel>("LapIb799SSE");
    lib.Export<&posix_pthread_set_name_np>("oxMp8uPqa+U");
    lib.Export<&posix_pthread_equal>("3PtV6p3QNX4");
    lib.Export<&posix_pthread_yield>("T72hz6ffq08");
    lib.Export<&posix_pthread_getthreadid_np>("EI-5-jlq2dE");
    lib.Export<&scePthreadGetprio>("1tKyG7RlMJo");
    lib.ExportOrbis<&posix_pthread_setprio>("W0Hpm2X0uPE");
    lib.Export<&_sceKernelSetThreadDtors>("rNhWz+lvOMU");
    lib.Export<&sched_yield>("6XG4B33N09g");
    lib.Export<&posix_getpid>("HoLVWNanBBc");
    lib.ExportOrbis<&scePthreadGetaffinity>("rcrVFJsQWRY");
    lib.ExportOrbis<&scePthreadSetaffinity>("bt3CTBKmGyI");

    // User Context & Suspend/Resume
    lib.Export<&posix_pthread_suspend_user_context_np>("cfjAjVTFG6A");
    lib.Export<&posix_pthread_resume_user_context_np>("QRdE7dBfNks");
    lib.Export<&posix_pthread_get_user_context_np>("YkGOXpJEtO8");
    lib.Export<&posix_pthread_set_user_context_np>("el9stmu6290");
    lib.Export<&posix_pthread_suspend_np>("4e9dMKt+UYA");
    lib.Export<&posix_pthread_resume_np>("BYM3L--ojzI");

    auto& lib_psmkit = module.AddLibrary("libkernel_psmkit", 1, "libkernel");
    lib_psmkit.Export<&posix_pthread_suspend_user_context_np>("cfjAjVTFG6A");
    lib_psmkit.Export<&posix_pthread_resume_user_context_np>("QRdE7dBfNks");
    lib_psmkit.Export<&posix_pthread_get_user_context_np>("YkGOXpJEtO8");
    lib_psmkit.Export<&posix_pthread_set_user_context_np>("el9stmu6290");
    lib_psmkit.Export<&posix_pthread_suspend_np>("4e9dMKt+UYA");
    lib_psmkit.Export<&posix_pthread_resume_np>("BYM3L--ojzI");
}

} // namespace Libraries::Kernel
