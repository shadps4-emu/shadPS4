// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <condition_variable>
#include <limits>
#include <list>
#include <mutex>
#include <semaphore>

#include "core/libraries/kernel/sync/semaphore.h"

#include "common/logging/log.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

constexpr s32 ORBIS_KERNEL_SEM_VALUE_MAX = 0x7FFFFFFF;

struct PthreadSem {
    explicit PthreadSem(s32 value_) : value{value_} {}

    std::atomic<s32> value;
    std::mutex wait_mutex;
    std::list<Pthread*> waiters;
};

class ScopedPthreadCritical {
public:
    explicit ScopedPthreadCritical(Pthread* thread_) : thread{thread_} {
        if (thread != nullptr) {
            thread->critical_count.fetch_add(1, std::memory_order_acq_rel);
        }
    }

    ~ScopedPthreadCritical() {
        if (thread == nullptr) {
            return;
        }
        const int previous = thread->critical_count.fetch_sub(1, std::memory_order_acq_rel);
        ASSERT(previous > 0);
        if (previous == 1) {
            PthreadCancelInterrupt();
        }
    }

private:
    Pthread* thread;
};

static bool PthreadSemTryAcquire(PthreadSem* sem) {
    s32 value = sem->value.load(std::memory_order_acquire);
    while (value > 0) {
        if (sem->value.compare_exchange_weak(value, value - 1, std::memory_order_acq_rel,
                                             std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

static s32 PthreadSemWait(PthreadSem* sem, const OrbisKernelTimespec* abstime, u64 usec = 0) {
    const bool is_reltime = abstime == THR_RELTIME;
    auto reltime_deadline = std::chrono::steady_clock::time_point{};
    bool first_sleep = true;

    for (;;) {
        // libkernel checks and decrements the value before validating a timeout.
        if (PthreadSemTryAcquire(sem)) {
            return 0;
        }
        if (!is_reltime && abstime != nullptr &&
            (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1'000'000'000)) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }

        ASSERT_MSG(g_curthread != nullptr, "POSIX semaphore wait requires a guest pthread");
        PthreadTestCancel();
        Pthread* curthread = g_curthread;

        bool cancel_before_wait = false;
        {
            ScopedPthreadCritical critical{curthread};
            std::scoped_lock lock{sem->wait_mutex};
            if (PthreadSemTryAcquire(sem)) {
                return 0;
            }

            // This is the host equivalent of entering a cancellation-point umtx wait. Resetting
            // the predicate and publishing the waiter are serialized with sem_post.
            curthread->CancelPoint() = true;
            curthread->ClearWake();
            if (curthread->ShouldCancel() || IsCurrentProcessTerminating()) {
                curthread->CancelPoint() = false;
                cancel_before_wait = true;
            } else {
                sem->waiters.push_back(curthread);
            }
        }
        if (cancel_before_wait) {
            PthreadTestCancel();
        }

        bool woke = false;
        if (is_reltime) {
            if (first_sleep) {
                const auto now = std::chrono::steady_clock::now();
                const auto max_relative = std::chrono::duration_cast<std::chrono::microseconds>(
                                              std::chrono::steady_clock::time_point::max() - now)
                                              .count();
                reltime_deadline = usec > static_cast<u64>(max_relative)
                                       ? std::chrono::steady_clock::time_point::max()
                                       : now + std::chrono::microseconds(usec);
                first_sleep = false;
                woke = curthread->Sleep(THR_RELTIME, usec);
            } else if (const auto current = std::chrono::steady_clock::now();
                       current < reltime_deadline) {
                const auto remaining =
                    std::chrono::ceil<std::chrono::microseconds>(reltime_deadline - current);
                woke = curthread->Sleep(THR_RELTIME, static_cast<u64>(remaining.count()));
            }
        } else {
            woke = curthread->Sleep(abstime, 0, ClockId::Realtime);
        }

        {
            ScopedPthreadCritical critical{curthread};
            std::scoped_lock lock{sem->wait_mutex};
            sem->waiters.remove(curthread);
            curthread->CancelPoint() = false;
        }

        // A post racing the timeout wins if its token is still available, as in libkernel's
        // value recheck after _umtx_op returns.
        if (PthreadSemTryAcquire(sem)) {
            return 0;
        }
        PthreadTestCancel();
        if (!woke) {
            *__Error() = POSIX_ETIMEDOUT;
            return -1;
        }
    }
}

class OrbisSem {
public:
    OrbisSem(s32 init_count, s32 max_count, std::string_view name, bool is_fifo)
        : name{name}, token_count{init_count}, max_count{max_count}, init_count{init_count},
          is_fifo{is_fifo} {}
    ~OrbisSem() = default;

    s32 Wait(bool can_block, s32 need_count, u32* timeout) {
        std::unique_lock lk{mutex};
        if (token_count >= need_count) {
            token_count -= need_count;
            return ORBIS_OK;
        }
        if (!can_block) {
            return ORBIS_KERNEL_ERROR_EBUSY;
        }
        if (IsCurrentProcessTerminating()) {
            return ORBIS_KERNEL_ERROR_ECANCELED;
        }

        if (timeout && *timeout == 0) {
            return ORBIS_KERNEL_ERROR_ETIMEDOUT;
        }

        // Create waiting thread object and add it into the list of waiters.
        WaitingThread waiter{need_count, is_fifo};
        const auto it = AddWaiter(&waiter);

        // Perform the wait.
        const s32 result = waiter.Wait(lk, timeout);
        if (result == ORBIS_KERNEL_ERROR_ETIMEDOUT) {
            wait_list.erase(it);
        }
        return result;
    }

    bool Signal(s32 signal_count) {
        std::scoped_lock lk{mutex};
        if (token_count + signal_count > max_count) {
            return false;
        }
        token_count += signal_count;

        // Wake up threads in order of priority.
        for (auto it = wait_list.begin(); it != wait_list.end();) {
            auto* waiter = *it;
            if (waiter->need_count > token_count) {
                ++it;
                continue;
            }
            it = wait_list.erase(it);
            token_count -= waiter->need_count;
            waiter->was_signaled = true;
            waiter->sem.release();
        }

        return true;
    }

    s32 Cancel(s32 set_count, s32* num_waiters) {
        std::scoped_lock lk{mutex};
        if (num_waiters) {
            *num_waiters = static_cast<s32>(wait_list.size());
        }
        for (auto* waiter : wait_list) {
            waiter->was_canceled = true;
            waiter->sem.release();
        }
        wait_list.clear();
        token_count = set_count < 0 ? init_count : set_count;
        return ORBIS_OK;
    }

    void Delete() {
        std::scoped_lock lk{mutex};
        for (auto* waiter : wait_list) {
            waiter->was_deleted = true;
            waiter->sem.release();
        }
        wait_list.clear();
    }

    void CancelWaitersByPid(s32 pid) {
        std::scoped_lock lk{mutex};
        for (auto it = wait_list.begin(); it != wait_list.end();) {
            WaitingThread* waiter = *it;
            if (waiter->owner_pid == pid) {
                waiter->was_canceled = true;
                waiter->sem.release();
                it = wait_list.erase(it);
            } else {
                ++it;
            }
        }
    }

public:
    struct WaitingThread {
        BinarySemaphore sem;
        u32 priority;
        s32 need_count;
        std::string thr_name;
        bool was_signaled{};
        bool was_deleted{};
        bool was_canceled{};
        s32 owner_pid{};

        explicit WaitingThread(s32 need_count, bool is_fifo)
            : sem{0}, priority{0}, need_count{need_count} {
            // Retrieve calling thread priority for sorting into waiting threads list.
            if (!is_fifo) {
                priority = g_curthread->attr.prio;
            }

            thr_name = g_curthread->GetName();
            const auto* cur_proc = Core::TryCurProc();
            owner_pid = cur_proc ? cur_proc->pid : 0;
        }

        [[nodiscard]] s32 GetResult() const {
            if (was_signaled) {
                return ORBIS_OK;
            }
            if (was_deleted) {
                return ORBIS_KERNEL_ERROR_EACCES;
            }
            if (was_canceled) {
                return ORBIS_KERNEL_ERROR_ECANCELED;
            }
            return ORBIS_KERNEL_ERROR_ETIMEDOUT;
        }

        s32 Wait(std::unique_lock<std::mutex>& lk, u32* timeout) {
            lk.unlock();
            if (!timeout) {
                // Wait indefinitely until we are woken up.
                {
                    ScopedSafeSuspend safe_suspend;
                    sem.acquire();
                }
                lk.lock();
            } else {
                // Wait until timeout runs out, recording how much remaining time there was.
                const auto start = std::chrono::high_resolution_clock::now();
                {
                    ScopedSafeSuspend safe_suspend;
                    sem.try_acquire_for(std::chrono::microseconds(*timeout));
                }
                const auto end = std::chrono::high_resolution_clock::now();
                const auto time =
                    std::chrono::duration_cast<std::chrono::microseconds>(end - start).count();
                lk.lock();
                if (was_signaled) {
                    *timeout -= time;
                } else {
                    *timeout = 0;
                }
            }
            return GetResult();
        }
    };

    using WaitList = std::list<WaitingThread*>;

    WaitList::iterator AddWaiter(WaitingThread* waiter) {
        // Insert at the end of the list for FIFO order.
        if (is_fifo) {
            wait_list.push_back(waiter);
            return --wait_list.end();
        }
        // Find the first with lower priority (greater number) than us and insert right before it.
        auto it = wait_list.begin();
        while (it != wait_list.end() && (*it)->priority <= waiter->priority) {
            ++it;
        }
        return wait_list.insert(it, waiter);
    }

    WaitList wait_list;
    std::string name;
    std::atomic<s32> token_count;
    std::mutex mutex;
    s32 max_count;
    s32 init_count;
    bool is_fifo;
};

constexpr u32 ORBIS_KERNEL_SEMA_ATTR_OPEN = 0x100;

using OrbisKernelSema = u64;

static NamedKernelRegistry<OrbisSem> g_orbis_sems{0x2001};

s32 PS4_SYSV_ABI sceKernelCreateSema(OrbisKernelSema* sem, const char* pName, u32 attr,
                                     s32 initCount, s32 maxCount, const void* pOptParam) {
    if (!sem || !pName || pOptParam != nullptr || (attr & ~0x103u) != 0 || (attr & 0x3u) > 2 ||
        initCount < 0 || maxCount <= 0 || initCount > maxCount) {
        LOG_ERROR(Lib_Kernel, "Semaphore creation parameters are invalid!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (std::strlen(pName) >= 32) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    auto obj = std::make_shared<OrbisSem>(initCount, maxCount, pName, (attr & 0x3u) == 1);
    const auto* cur_proc = Core::TryCurProc();
    *sem = g_orbis_sems.Create(pName, (attr & ORBIS_KERNEL_SEMA_ATTR_OPEN) != 0, obj,
                               cur_proc ? cur_proc->pid : 0);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelOpenSema(OrbisKernelSema* sem, const char* pName) {
    if (!sem || !pName) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (std::strlen(pName) >= 32) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    const auto* cur_proc = Core::TryCurProc();
    const u64 handle = g_orbis_sems.Open(pName, cur_proc ? cur_proc->pid : 0);
    if (handle == 0) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *sem = handle;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelCloseSema(OrbisKernelSema sem) {
    return g_orbis_sems.Close(sem) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH;
}

s32 PS4_SYSV_ABI sceKernelWaitSema(OrbisKernelSema sem, s32 needCount, u32* pTimeout) {
    auto obj = g_orbis_sems.Get(sem);
    if (!obj) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const s32 result = obj->Wait(true, needCount, pTimeout);
    if (IsCurrentProcessTerminating()) {
        obj.reset();
        PthreadTestCancel();
    }
    return result;
}

s32 PS4_SYSV_ABI sceKernelSignalSema(OrbisKernelSema sem, s32 signalCount) {
    auto obj = g_orbis_sems.Get(sem);
    if (!obj) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (!obj->Signal(signalCount)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelPollSema(OrbisKernelSema sem, s32 needCount) {
    auto obj = g_orbis_sems.Get(sem);
    if (!obj) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    return obj->Wait(false, needCount, nullptr);
}

s32 PS4_SYSV_ABI sceKernelCancelSema(OrbisKernelSema sem, s32 setCount, s32* pNumWaitThreads) {
    auto obj = g_orbis_sems.Get(sem);
    if (!obj) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    return obj->Cancel(setCount, pNumWaitThreads);
}

s32 PS4_SYSV_ABI sceKernelDeleteSema(OrbisKernelSema sem) {
    auto obj = g_orbis_sems.Delete(sem);
    if (!obj) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    obj->Delete();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_sem_init(PthreadSem** sem, s32 /*pshared*/, u32 value) {
    if (value > ORBIS_KERNEL_SEM_VALUE_MAX) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (sem != nullptr) {
        *sem = new PthreadSem(static_cast<s32>(value));
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_sem_destroy(PthreadSem** sem) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    delete *sem;
    *sem = nullptr;
    return 0;
}

s32 PS4_SYSV_ABI posix_sem_wait(PthreadSem** sem) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return PthreadSemWait(*sem, nullptr);
}

s32 PS4_SYSV_ABI posix_sem_trywait(PthreadSem** sem) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (!PthreadSemTryAcquire(*sem)) {
        *__Error() = POSIX_EAGAIN;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_sem_timedwait(PthreadSem** sem, const OrbisKernelTimespec* t) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return PthreadSemWait(*sem, t);
}

s32 PS4_SYSV_ABI posix_sem_reltimedwait_np(PthreadSem** sem, u32 usec) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return PthreadSemWait(*sem, THR_RELTIME, usec);
}

s32 PS4_SYSV_ABI posix_sem_post(PthreadSem** sem) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    ScopedPthreadCritical critical{g_curthread};
    // Atomically check for overflow and increment in one step.
    s32 current = (*sem)->value.load();
    do {
        if (current == ORBIS_KERNEL_SEM_VALUE_MAX) {
            *__Error() = POSIX_EOVERFLOW;
            return -1;
        }
    } while (!(*sem)->value.compare_exchange_weak(current, current + 1));

    {
        std::scoped_lock lock{(*sem)->wait_mutex};
        // libkernel wakes every waiter after incrementing the value. Only waiters that win the
        // value CAS return; the rest publish themselves again and continue waiting.
        for (Pthread* waiter : (*sem)->waiters) {
            waiter->Wake();
        }
        (*sem)->waiters.clear();
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_sem_getvalue(PthreadSem** sem, s32* sval) {
    if (sem == nullptr || *sem == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (sval) {
        *sval = (*sem)->value;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_sem_setname(PthreadSem** sem, const char* name) {
    if (!name) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI scePthreadSemInit(PthreadSem** sem, s32 flag, u32 value, const char* name) {
    if (flag != 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    s32 ret = posix_sem_init(sem, 0, value);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI scePthreadSemDestroy(PthreadSem** sem) {
    s32 ret = posix_sem_destroy(sem);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI scePthreadSemWait(PthreadSem** sem) {
    s32 ret = posix_sem_wait(sem);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI scePthreadSemTrywait(PthreadSem** sem) {
    s32 ret = posix_sem_trywait(sem);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI scePthreadSemTimedwait(PthreadSem** sem, u32 usec) {
    s32 ret = posix_sem_reltimedwait_np(sem, usec);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI scePthreadSemPost(PthreadSem** sem) {
    s32 ret = posix_sem_post(sem);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI scePthreadSemGetvalue(PthreadSem** sem, s32* sval) {
    s32 ret = posix_sem_getvalue(sem, sval);
    if (ret != 0) {
        return ErrnoToSceKernelError(*__Error());
    }

    return ORBIS_OK;
}

void WakeProcessSemaphores(s32 pid) {
    g_orbis_sems.ForEachObject([pid](OrbisSem& sem) { sem.CancelWaitersByPid(pid); });
}

void CleanupProcessSemaphores(s32 pid) {
    WakeProcessSemaphores(pid);
    g_orbis_sems.EraseByPid(pid);
}

void RegisterSemaphore(HleModuleDefinition& module) {
    // Orbis
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&sceKernelCreateSema>("188x57JYp0g");
    lib.Export<&sceKernelOpenSema>("MwhHNKdBXq8");
    lib.Export<&sceKernelCloseSema>("HBkUky2PZPA");
    lib.Export<&sceKernelWaitSema>("Zxa0VhQVTsk");
    lib.Export<&sceKernelSignalSema>("4czppHBiriw");
    lib.Export<&sceKernelPollSema>("12wOHk8ywb0");
    lib.Export<&sceKernelCancelSema>("4DM06U2BNEY");
    lib.Export<&sceKernelDeleteSema>("R1Jvn8bSCW8");

    auto& lib_psmkit = module.AddLibrary("libkernel_psmkit", 1, "libkernel");
    lib_psmkit.Export<&sceKernelOpenSema>("MwhHNKdBXq8");

    // Posix
    lib.Export<&posix_sem_init>("pDuPEf3m4fI");
    lib.Export<&posix_sem_destroy>("cDW233RAwWo");
    lib.Export<&posix_sem_wait>("YCV5dGGBcCo");
    lib.Export<&posix_sem_trywait>("WBWzsRifCEA");
    lib.Export<&posix_sem_timedwait>("w5IHyvahg-o");
    lib.Export<&posix_sem_reltimedwait_np>("4SbrhCozqQU");
    lib.Export<&posix_sem_post>("IKP8typ0QUk");
    lib.Export<&posix_sem_getvalue>("Bq+LRV-N6Hk");
    lib.Export<&posix_sem_setname>("-wUggz2S5yk");
    lib.Export<&scePthreadSemInit>("GEnUkDZoUwY");
    lib.Export<&scePthreadSemDestroy>("Vwc+L05e6oE");
    lib.Export<&scePthreadSemWait>("C36iRE0F5sE");
    lib.Export<&scePthreadSemTrywait>("H2a+IN9TP0E");
    lib.Export<&scePthreadSemTimedwait>("fjN6NQHhK8k");
    lib.Export<&scePthreadSemPost>("aishVAiFaYM");
    lib.Export<&scePthreadSemGetvalue>("DjpBvGlaWbQ");

    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_sem_init>("pDuPEf3m4fI");
    lib_posix.Export<&posix_sem_destroy>("cDW233RAwWo");
    lib_posix.Export<&posix_sem_wait>("YCV5dGGBcCo");
    lib_posix.Export<&posix_sem_trywait>("WBWzsRifCEA");
    lib_posix.Export<&posix_sem_timedwait>("w5IHyvahg-o");
    lib_posix.Export<&posix_sem_reltimedwait_np>("4SbrhCozqQU");
    lib_posix.Export<&posix_sem_post>("IKP8typ0QUk");
    lib_posix.Export<&posix_sem_getvalue>("Bq+LRV-N6Hk");
}

} // namespace Libraries::Kernel
