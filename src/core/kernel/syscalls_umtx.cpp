// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <list>
#include <mutex>
#include <optional>
#include <unordered_map>

#include "common/logging/log.h"
#include "core/kernel/process.h"
#include "core/kernel/syscalls_internal.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"

namespace Core {

namespace {

enum class UmtxType : u32 {
    Simple = 0,
    Mutex = 1,
    Cv = 2,
    Rw = 3,
    Sem = 4,
};

struct UmtxKey {
    VAddr addr;
    UmtxType type;
    u32 queue;

    bool operator==(const UmtxKey&) const noexcept = default;
};

struct UmtxKeyHash {
    size_t operator()(const UmtxKey& k) const noexcept {
        return std::hash<VAddr>{}(k.addr) ^ (static_cast<size_t>(k.type) << 1) ^
               (static_cast<size_t>(k.queue) << 8);
    }
};

struct UmtxWaiter {
    std::condition_variable cv;
    bool woken{false};
    s32 owner_pid{0};
};

struct GuestUmutex {
    u32 m_owner;
    u32 m_flags;
    u32 m_ceilings[2];
    u32 m_spare[4];
};

struct GuestUcond {
    u32 c_has_waiters;
    u32 c_flags;
    u32 c_clockid;
    u32 c_spare[1];
};

struct GuestUrwlock {
    s32 rw_state;
    u32 rw_flags;
    u32 rw_blocked_readers;
    u32 rw_blocked_writers;
    u32 rw_spare[4];
};

struct GuestUsem {
    u32 has_waiters;
    u32 count;
    u32 flags;
};

std::mutex g_umtx_mutex;
std::unordered_map<UmtxKey, std::list<UmtxWaiter*>, UmtxKeyHash> g_umtx_queues;
thread_local UmtxWaiter t_umtx_waiter;

u32 AtomicLoadU32(const void* addr) noexcept {
    return std::atomic_ref<u32>(*reinterpret_cast<u32*>(const_cast<void*>(addr)))
        .load(std::memory_order_acquire);
}

u64 AtomicLoadU64(const void* addr) noexcept {
    return std::atomic_ref<u64>(*reinterpret_cast<u64*>(const_cast<void*>(addr)))
        .load(std::memory_order_acquire);
}

bool AtomicCasU32(void* addr, u32& expected, u32 desired) noexcept {
    return std::atomic_ref<u32>(*reinterpret_cast<u32*>(addr))
        .compare_exchange_strong(expected, desired, std::memory_order_acq_rel,
                                 std::memory_order_acquire);
}

bool AtomicCasS32(void* addr, s32& expected, s32 desired) noexcept {
    return std::atomic_ref<s32>(*reinterpret_cast<s32*>(addr))
        .compare_exchange_strong(expected, desired, std::memory_order_acq_rel,
                                 std::memory_order_acquire);
}

void AtomicStoreU32(void* addr, u32 val) noexcept {
    std::atomic_ref<u32>(*reinterpret_cast<u32*>(addr)).store(val, std::memory_order_release);
}

std::list<UmtxWaiter*>::iterator EnqueueWaiter(const UmtxKey& key, Proc* proc) {
    t_umtx_waiter.woken = false;
    t_umtx_waiter.owner_pid = proc != nullptr ? proc->pid : 0;
    auto& q = g_umtx_queues[key];
    return q.insert(q.end(), &t_umtx_waiter);
}

void EraseWaiterIfUnwoken(const UmtxKey& key, std::list<UmtxWaiter*>::iterator it) {
    if (t_umtx_waiter.woken) {
        return;
    }
    if (auto q_it = g_umtx_queues.find(key); q_it != g_umtx_queues.end()) {
        q_it->second.erase(it);
        if (q_it->second.empty()) {
            g_umtx_queues.erase(q_it);
        }
    }
}

s32 WaitInUmtxQueue(std::unique_lock<std::mutex>& lk, const UmtxKey& key,
                    std::chrono::steady_clock::duration* rel_timeout) {
    auto* proc = TryCurProc();
    auto it = EnqueueWaiter(key, proc);
    s32 err = 0;
    {
        Libraries::Kernel::ScopedSafeSuspend safe_suspend;
        if (rel_timeout == nullptr) {
            t_umtx_waiter.cv.wait(lk, [&] { return t_umtx_waiter.woken; });
        } else {
            const auto deadline = std::chrono::steady_clock::now() + *rel_timeout;
            if (!t_umtx_waiter.cv.wait_until(lk, deadline, [&] { return t_umtx_waiter.woken; })) {
                err = POSIX_ETIMEDOUT;
            }
        }
    }
    EraseWaiterIfUnwoken(key, it);
    if (err == 0 && t_umtx_waiter.woken && proc != nullptr &&
        proc->terminating.load(std::memory_order_acquire)) {
        err = POSIX_EINTR;
    }
    return err;
}

s32 WakeUmtxQueueLocked(const UmtxKey& key, s32 count, size_t* remaining_out = nullptr) {
    s32 woken = 0;
    auto q_it = g_umtx_queues.find(key);
    if (q_it != g_umtx_queues.end()) {
        auto& q = q_it->second;
        while (woken < count && !q.empty()) {
            UmtxWaiter* waiter = q.front();
            q.pop_front();
            waiter->woken = true;
            waiter->cv.notify_one();
            ++woken;
        }
        if (remaining_out != nullptr) {
            *remaining_out = q.size();
        }
        if (q.empty()) {
            g_umtx_queues.erase(q_it);
        }
    } else if (remaining_out != nullptr) {
        *remaining_out = 0;
    }
    return woken;
}

s32 WakeUmtxQueue(const UmtxKey& key, s32 count) {
    std::scoped_lock lk{g_umtx_mutex};
    return WakeUmtxQueueLocked(key, count);
}

u32 CurrentUmtxTid() noexcept {
    if (Libraries::Kernel::g_curthread != nullptr) {
        return static_cast<u32>(
            Libraries::Kernel::g_curthread->tid.load(std::memory_order_acquire));
    }
    return 100001U;
}

s32 UmtxUnlockNormal(GuestUmutex* m, u32 tid) {
    constexpr u32 UmutexUnowned = 0;
    constexpr u32 UmutexContested = 0x80000000U;
    u32 owner = AtomicLoadU32(&m->m_owner);
    if ((owner & ~UmutexContested) != tid) {
        return POSIX_EPERM;
    }
    if ((owner & UmutexContested) == 0) {
        if (AtomicCasU32(&m->m_owner, owner, UmutexUnowned)) {
            return 0;
        }
    }
    std::unique_lock lk{g_umtx_mutex};
    const UmtxKey key{reinterpret_cast<VAddr>(m), UmtxType::Mutex, 0};
    auto q_it = g_umtx_queues.find(key);
    const size_t cnt = q_it != g_umtx_queues.end() ? q_it->second.size() : 0;
    u32 expected = owner;
    const u32 target = cnt <= 1 ? UmutexUnowned : UmutexContested;
    if (!AtomicCasU32(&m->m_owner, expected, target)) {
        return POSIX_EINVAL;
    }
    WakeUmtxQueueLocked(key, 1);
    return 0;
}

s32 UmtxLockNormal(GuestUmutex* m, u32 tid, s32 mode,
                   std::optional<std::chrono::nanoseconds> timeout) {
    constexpr u32 UmutexUnowned = 0;
    constexpr u32 UmutexContested = 0x80000000U;
    constexpr u32 UmutexErrorCheck = 0x0002U;
    constexpr s32 ModeWait = 1;
    constexpr s32 ModeTry = 2;

    const u32 flags = AtomicLoadU32(&m->m_flags);
    std::optional<std::chrono::steady_clock::time_point> deadline;
    if (timeout.has_value()) {
        deadline = std::chrono::steady_clock::now() + *timeout;
    }

    for (;;) {
        u32 owner = AtomicLoadU32(&m->m_owner);
        if (mode == ModeWait) {
            if ((owner & ~UmutexContested) == 0) {
                return 0;
            }
        } else {
            u32 expected = UmutexUnowned;
            if (AtomicCasU32(&m->m_owner, expected, tid)) {
                return 0;
            }
            owner = expected;
            if (owner == UmutexContested) {
                expected = UmutexContested;
                if (AtomicCasU32(&m->m_owner, expected, tid | UmutexContested)) {
                    return 0;
                }
                continue;
            }
        }

        if ((flags & UmutexErrorCheck) != 0 && (owner & ~UmutexContested) == tid) {
            return POSIX_EDEADLK;
        }
        if (mode == ModeTry) {
            return POSIX_EBUSY;
        }

        if (deadline.has_value() && std::chrono::steady_clock::now() >= *deadline) {
            return POSIX_ETIMEDOUT;
        }

        std::unique_lock lk{g_umtx_mutex};
        const UmtxKey key{reinterpret_cast<VAddr>(m), UmtxType::Mutex, 0};
        auto* proc = TryCurProc();
        auto it = EnqueueWaiter(key, proc);

        u32 expected = owner;
        const bool cas_ok = AtomicCasU32(&m->m_owner, expected, owner | UmutexContested);
        if (!cas_ok && expected != (owner | UmutexContested)) {
            g_umtx_queues[key].erase(it);
            if (g_umtx_queues[key].empty()) {
                g_umtx_queues.erase(key);
            }
            continue;
        }

        s32 err = 0;
        {
            Libraries::Kernel::ScopedSafeSuspend safe_suspend;
            if (!deadline.has_value()) {
                t_umtx_waiter.cv.wait(lk, [&] { return t_umtx_waiter.woken; });
            } else if (!t_umtx_waiter.cv.wait_until(lk, *deadline,
                                                    [&] { return t_umtx_waiter.woken; })) {
                err = POSIX_ETIMEDOUT;
            }
        }
        EraseWaiterIfUnwoken(key, it);
        if (err != 0) {
            return err;
        }
        if (t_umtx_waiter.woken && proc != nullptr &&
            proc->terminating.load(std::memory_order_acquire)) {
            return POSIX_EINTR;
        }
    }
}

} // namespace

s32 ParseRelTimespec(VAddr uaddr2, std::optional<std::chrono::nanoseconds>& out) {
    out.reset();
    if (uaddr2 == 0) {
        return 0;
    }
    Libraries::Kernel::OrbisKernelTimespec ts{};
    std::memcpy(&ts, reinterpret_cast<const void*>(uaddr2), sizeof(ts));
    if (ts.tv_nsec < 0 || ts.tv_nsec >= 1'000'000'000) {
        return POSIX_EINVAL;
    }
    if (ts.tv_sec < 0) {
        out = std::chrono::nanoseconds{0};
        return 0;
    }
    out = std::chrono::seconds{ts.tv_sec} + std::chrono::nanoseconds{ts.tv_nsec};
    return 0;
}

s32 DispatchUmtxOp(VAddr obj, s32 op, u64 val, VAddr uaddr1, VAddr uaddr2) {
    constexpr s32 OpLock = 0;
    constexpr s32 OpUnlock = 1;
    constexpr s32 OpWait = 2;
    constexpr s32 OpWake = 3;
    constexpr s32 OpMutexTrylock = 4;
    constexpr s32 OpMutexLock = 5;
    constexpr s32 OpMutexUnlock = 6;
    constexpr s32 OpCvWait = 8;
    constexpr s32 OpCvSignal = 9;
    constexpr s32 OpCvBroadcast = 10;
    constexpr s32 OpWaitUint = 11;
    constexpr s32 OpRwRdlock = 12;
    constexpr s32 OpRwWrlock = 13;
    constexpr s32 OpRwUnlock = 14;
    constexpr s32 OpWaitUintPrivate = 15;
    constexpr s32 OpWakePrivate = 16;
    constexpr s32 OpMutexWait = 17;
    constexpr s32 OpMutexWake = 18;
    constexpr s32 OpSemWait = 19;
    constexpr s32 OpSemWake = 20;
    constexpr s32 OpNwakePrivate = 21;
    constexpr s32 OpMutexWake2 = 23;

    constexpr u32 CvWaitAbstime = 0x02U;
    constexpr u32 CvWaitClockId = 0x04U;
    constexpr u32 UrwlockPreferReader = 0x0002U;
    constexpr s32 UrwlockWriteOwner = static_cast<s32>(0x80000000U);
    constexpr s32 UrwlockWriteWaiters = static_cast<s32>(0x40000000U);
    constexpr s32 UrwlockReadWaiters = static_cast<s32>(0x20000000U);
    constexpr s32 UrwlockMaxReaders = 0x1fffffff;
    constexpr u32 RwSharedQueue = 0;
    constexpr u32 RwExclusiveQueue = 1;

    switch (op) {
    case OpWait:
    case OpWaitUint:
    case OpWaitUintPrivate: {
        std::optional<std::chrono::nanoseconds> timeout;
        if (const s32 err = ParseRelTimespec(uaddr2, timeout); err != 0) {
            return err;
        }
        std::unique_lock lk{g_umtx_mutex};
        const UmtxKey key{obj, UmtxType::Simple, 0};
        const bool match =
            op == OpWait
                ? (AtomicLoadU64(reinterpret_cast<const void*>(obj)) == val)
                : (AtomicLoadU32(reinterpret_cast<const void*>(obj)) == static_cast<u32>(val));
        if (!match) {
            return 0;
        }
        if (timeout.has_value() && timeout->count() <= 0) {
            return POSIX_ETIMEDOUT;
        }
        std::chrono::steady_clock::duration dur =
            timeout.has_value() ? *timeout : std::chrono::steady_clock::duration{};
        return WaitInUmtxQueue(lk, key, timeout.has_value() ? &dur : nullptr);
    }
    case OpWake:
    case OpWakePrivate: {
        WakeUmtxQueue({obj, UmtxType::Simple, 0}, static_cast<s32>(val));
        return 0;
    }
    case OpNwakePrivate: {
        const auto count = static_cast<s32>(val);
        const auto* addrs = reinterpret_cast<const VAddr*>(obj);
        std::scoped_lock lk{g_umtx_mutex};
        for (s32 i = 0; i < count; ++i) {
            WakeUmtxQueueLocked({addrs[i], UmtxType::Simple, 0}, std::numeric_limits<s32>::max());
        }
        return 0;
    }
    case OpLock:
    case OpMutexLock:
    case OpMutexTrylock:
    case OpMutexWait: {
        std::optional<std::chrono::nanoseconds> timeout;
        if (op != OpMutexTrylock) {
            if (const s32 err = ParseRelTimespec(uaddr2, timeout); err != 0) {
                return err;
            }
        }
        const s32 mode = op == OpMutexTrylock ? 2 : (op == OpMutexWait ? 1 : 0);
        return UmtxLockNormal(reinterpret_cast<GuestUmutex*>(obj), CurrentUmtxTid(), mode, timeout);
    }
    case OpUnlock:
    case OpMutexUnlock: {
        return UmtxUnlockNormal(reinterpret_cast<GuestUmutex*>(obj), CurrentUmtxTid());
    }
    case OpMutexWake: {
        auto* m = reinterpret_cast<GuestUmutex*>(obj);
        constexpr u32 UmutexUnowned = 0;
        constexpr u32 UmutexContested = 0x80000000U;
        const u32 owner = AtomicLoadU32(&m->m_owner);
        if ((owner & ~UmutexContested) != 0) {
            return 0;
        }
        std::scoped_lock lk{g_umtx_mutex};
        const UmtxKey key{obj, UmtxType::Mutex, 0};
        auto q_it = g_umtx_queues.find(key);
        const size_t cnt = q_it != g_umtx_queues.end() ? q_it->second.size() : 0;
        if (cnt <= 1) {
            u32 expected = UmutexContested;
            AtomicCasU32(&m->m_owner, expected, UmutexUnowned);
        }
        WakeUmtxQueueLocked(key, 1);
        return 0;
    }
    case OpCvWait: {
        auto* cv = reinterpret_cast<GuestUcond*>(obj);
        auto* m = reinterpret_cast<GuestUmutex*>(uaddr1);
        std::optional<std::chrono::steady_clock::duration> rel_wait;
        if (uaddr2 != 0) {
            Libraries::Kernel::OrbisKernelTimespec ts{};
            std::memcpy(&ts, reinterpret_cast<const void*>(uaddr2), sizeof(ts));
            if (ts.tv_nsec < 0 || ts.tv_nsec >= 1'000'000'000) {
                return POSIX_EINVAL;
            }
            if ((val & CvWaitAbstime) != 0) {
                const u32 clockid = (val & CvWaitClockId) != 0
                                        ? AtomicLoadU32(&cv->c_clockid)
                                        : Libraries::Kernel::ORBIS_CLOCK_REALTIME;
                Libraries::Kernel::OrbisKernelTimespec now{};
                if (Libraries::Kernel::posix_clock_gettime(clockid, &now) == -1) {
                    return *Libraries::Kernel::__Error();
                }
                const s64 diff_ns =
                    (ts.tv_sec - now.tv_sec) * 1'000'000'000LL + (ts.tv_nsec - now.tv_nsec);
                rel_wait =
                    diff_ns > 0 ? std::chrono::nanoseconds{diff_ns} : std::chrono::nanoseconds{0};
            } else {
                rel_wait =
                    ts.tv_sec < 0
                        ? std::chrono::nanoseconds{0}
                        : (std::chrono::seconds{ts.tv_sec} + std::chrono::nanoseconds{ts.tv_nsec});
            }
        }

        const UmtxKey key{obj, UmtxType::Cv, 0};
        auto* proc = TryCurProc();
        std::unique_lock lk{g_umtx_mutex};
        auto it = EnqueueWaiter(key, proc);
        AtomicStoreU32(&cv->c_has_waiters, 1);
        lk.unlock();

        const s32 unlock_err = UmtxUnlockNormal(m, CurrentUmtxTid());
        lk.lock();
        if (unlock_err != 0) {
            if (!t_umtx_waiter.woken) {
                EraseWaiterIfUnwoken(key, it);
                if (!g_umtx_queues.contains(key)) {
                    AtomicStoreU32(&cv->c_has_waiters, 0);
                }
            }
            return unlock_err;
        }
        if (t_umtx_waiter.woken) {
            return 0;
        }
        s32 wait_err = 0;
        {
            Libraries::Kernel::ScopedSafeSuspend safe_suspend;
            if (!rel_wait.has_value()) {
                t_umtx_waiter.cv.wait(lk, [&] { return t_umtx_waiter.woken; });
            } else if (rel_wait->count() <= 0 || !t_umtx_waiter.cv.wait_for(lk, *rel_wait, [&] {
                           return t_umtx_waiter.woken;
                       })) {
                wait_err = POSIX_ETIMEDOUT;
            }
        }
        if (!t_umtx_waiter.woken) {
            EraseWaiterIfUnwoken(key, it);
            if (!g_umtx_queues.contains(key)) {
                AtomicStoreU32(&cv->c_has_waiters, 0);
            }
        } else if (wait_err == 0 && proc != nullptr &&
                   proc->terminating.load(std::memory_order_acquire)) {
            wait_err = POSIX_EINTR;
        }
        return wait_err;
    }
    case OpCvSignal: {
        auto* cv = reinterpret_cast<GuestUcond*>(obj);
        std::scoped_lock lk{g_umtx_mutex};
        size_t remaining = 0;
        WakeUmtxQueueLocked({obj, UmtxType::Cv, 0}, 1, &remaining);
        if (remaining == 0) {
            AtomicStoreU32(&cv->c_has_waiters, 0);
        }
        return 0;
    }
    case OpCvBroadcast: {
        auto* cv = reinterpret_cast<GuestUcond*>(obj);
        std::scoped_lock lk{g_umtx_mutex};
        WakeUmtxQueueLocked({obj, UmtxType::Cv, 0}, std::numeric_limits<s32>::max());
        AtomicStoreU32(&cv->c_has_waiters, 0);
        return 0;
    }
    case OpRwRdlock: {
        auto* rw = reinterpret_cast<GuestUrwlock*>(obj);
        std::optional<std::chrono::nanoseconds> timeout;
        if (const s32 err = ParseRelTimespec(uaddr2, timeout); err != 0) {
            return err;
        }
        std::optional<std::chrono::steady_clock::time_point> deadline;
        if (timeout.has_value()) {
            deadline = std::chrono::steady_clock::now() + *timeout;
        }
        const u32 flags = AtomicLoadU32(&rw->rw_flags);
        s32 wrflags = UrwlockWriteOwner;
        if ((val & UrwlockPreferReader) == 0 && (flags & UrwlockPreferReader) == 0) {
            wrflags |= UrwlockWriteWaiters;
        }
        for (;;) {
            s32 state = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
            while ((state & wrflags) == 0) {
                if ((state & UrwlockMaxReaders) == UrwlockMaxReaders) {
                    return POSIX_EAGAIN;
                }
                if (AtomicCasS32(&rw->rw_state, state, state + 1)) {
                    return 0;
                }
            }
            if (deadline.has_value() && std::chrono::steady_clock::now() >= *deadline) {
                return POSIX_ETIMEDOUT;
            }
            std::unique_lock lk{g_umtx_mutex};
            state = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
            while ((state & wrflags) != 0 && (state & UrwlockReadWaiters) == 0) {
                if (AtomicCasS32(&rw->rw_state, state, state | UrwlockReadWaiters)) {
                    break;
                }
            }
            if ((state & wrflags) == 0) {
                continue;
            }
            rw->rw_blocked_readers += 1;
            std::chrono::steady_clock::duration rem{};
            std::chrono::steady_clock::duration* rem_ptr = nullptr;
            if (deadline.has_value()) {
                rem = std::max(std::chrono::steady_clock::duration::zero(),
                               *deadline - std::chrono::steady_clock::now());
                rem_ptr = &rem;
            }
            const s32 wait_err = WaitInUmtxQueue(lk, {obj, UmtxType::Rw, RwSharedQueue}, rem_ptr);
            rw->rw_blocked_readers -= 1;
            if (rw->rw_blocked_readers == 0) {
                s32 cur = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
                while (!AtomicCasS32(&rw->rw_state, cur, cur & ~UrwlockReadWaiters)) {
                }
            }
            if (wait_err != 0) {
                return wait_err;
            }
        }
    }
    case OpRwWrlock: {
        auto* rw = reinterpret_cast<GuestUrwlock*>(obj);
        std::optional<std::chrono::nanoseconds> timeout;
        if (const s32 err = ParseRelTimespec(uaddr2, timeout); err != 0) {
            return err;
        }
        std::optional<std::chrono::steady_clock::time_point> deadline;
        if (timeout.has_value()) {
            deadline = std::chrono::steady_clock::now() + *timeout;
        }
        for (;;) {
            s32 state = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
            while ((state & UrwlockWriteOwner) == 0 && (state & UrwlockMaxReaders) == 0) {
                if (AtomicCasS32(&rw->rw_state, state, state | UrwlockWriteOwner)) {
                    return 0;
                }
            }
            if (deadline.has_value() && std::chrono::steady_clock::now() >= *deadline) {
                return POSIX_ETIMEDOUT;
            }
            std::unique_lock lk{g_umtx_mutex};
            state = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
            while (((state & UrwlockWriteOwner) != 0 || (state & UrwlockMaxReaders) != 0) &&
                   (state & UrwlockWriteWaiters) == 0) {
                if (AtomicCasS32(&rw->rw_state, state, state | UrwlockWriteWaiters)) {
                    break;
                }
            }
            if ((state & UrwlockWriteOwner) == 0 && (state & UrwlockMaxReaders) == 0) {
                continue;
            }
            rw->rw_blocked_writers += 1;
            std::chrono::steady_clock::duration rem{};
            std::chrono::steady_clock::duration* rem_ptr = nullptr;
            if (deadline.has_value()) {
                rem = std::max(std::chrono::steady_clock::duration::zero(),
                               *deadline - std::chrono::steady_clock::now());
                rem_ptr = &rem;
            }
            const s32 wait_err =
                WaitInUmtxQueue(lk, {obj, UmtxType::Rw, RwExclusiveQueue}, rem_ptr);
            rw->rw_blocked_writers -= 1;
            const bool wake_readers = rw->rw_blocked_writers == 0;
            if (wake_readers) {
                s32 cur = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
                while (!AtomicCasS32(&rw->rw_state, cur, cur & ~UrwlockWriteWaiters)) {
                }
            }
            if (wait_err != 0) {
                if (wake_readers && rw->rw_blocked_readers != 0) {
                    WakeUmtxQueueLocked({obj, UmtxType::Rw, RwSharedQueue},
                                        std::numeric_limits<s32>::max());
                }
                return wait_err;
            }
        }
    }
    case OpRwUnlock: {
        auto* rw = reinterpret_cast<GuestUrwlock*>(obj);
        const u32 flags = AtomicLoadU32(&rw->rw_flags);
        s32 state = std::atomic_ref<s32>(rw->rw_state).load(std::memory_order_acquire);
        if ((state & UrwlockWriteOwner) != 0) {
            while (!AtomicCasS32(&rw->rw_state, state, state & ~UrwlockWriteOwner)) {
                if ((state & UrwlockWriteOwner) == 0) {
                    return POSIX_EPERM;
                }
            }
        } else if ((state & UrwlockMaxReaders) != 0) {
            while (!AtomicCasS32(&rw->rw_state, state, state - 1)) {
                if ((state & UrwlockMaxReaders) == 0) {
                    return POSIX_EPERM;
                }
            }
        } else {
            return POSIX_EPERM;
        }
        std::scoped_lock lk{g_umtx_mutex};
        if ((flags & UrwlockPreferReader) == 0) {
            if ((state & UrwlockWriteWaiters) != 0) {
                WakeUmtxQueueLocked({obj, UmtxType::Rw, RwExclusiveQueue}, 1);
            } else if ((state & UrwlockReadWaiters) != 0) {
                WakeUmtxQueueLocked({obj, UmtxType::Rw, RwSharedQueue},
                                    std::numeric_limits<s32>::max());
            }
        } else {
            if ((state & UrwlockReadWaiters) != 0) {
                WakeUmtxQueueLocked({obj, UmtxType::Rw, RwSharedQueue},
                                    std::numeric_limits<s32>::max());
            } else if ((state & UrwlockWriteWaiters) != 0) {
                WakeUmtxQueueLocked({obj, UmtxType::Rw, RwExclusiveQueue}, 1);
            }
        }
        return 0;
    }
    case OpSemWait: {
        auto* sem = reinterpret_cast<GuestUsem*>(obj);
        std::optional<std::chrono::nanoseconds> timeout;
        if (const s32 err = ParseRelTimespec(uaddr2, timeout); err != 0) {
            return err;
        }
        auto* proc = TryCurProc();
        std::unique_lock lk{g_umtx_mutex};
        const UmtxKey key{obj, UmtxType::Sem, 0};
        auto it = EnqueueWaiter(key, proc);
        u32 zero = 0;
        AtomicCasU32(&sem->has_waiters, zero, 1);
        if (AtomicLoadU32(&sem->count) != 0) {
            g_umtx_queues[key].erase(it);
            if (g_umtx_queues[key].empty()) {
                g_umtx_queues.erase(key);
            }
            return 0;
        }
        if (timeout.has_value() && timeout->count() <= 0) {
            g_umtx_queues[key].erase(it);
            if (g_umtx_queues[key].empty()) {
                g_umtx_queues.erase(key);
            }
            return POSIX_ETIMEDOUT;
        }
        s32 wait_err = 0;
        {
            Libraries::Kernel::ScopedSafeSuspend safe_suspend;
            if (!timeout.has_value()) {
                t_umtx_waiter.cv.wait(lk, [&] { return t_umtx_waiter.woken; });
            } else if (!t_umtx_waiter.cv.wait_for(lk, *timeout,
                                                  [&] { return t_umtx_waiter.woken; })) {
                wait_err = POSIX_ETIMEDOUT;
            }
        }
        EraseWaiterIfUnwoken(key, it);
        if (wait_err == 0 && t_umtx_waiter.woken && proc != nullptr &&
            proc->terminating.load(std::memory_order_acquire)) {
            return POSIX_EINTR;
        }
        return wait_err;
    }
    case OpSemWake: {
        auto* sem = reinterpret_cast<GuestUsem*>(obj);
        std::scoped_lock lk{g_umtx_mutex};
        size_t remaining = 0;
        WakeUmtxQueueLocked({obj, UmtxType::Sem, 0}, 1, &remaining);
        if (remaining == 0) {
            AtomicStoreU32(&sem->has_waiters, 0);
        }
        return 0;
    }
    case OpMutexWake2: {
        auto* m = reinterpret_cast<GuestUmutex*>(obj);
        constexpr u32 UmutexContested = 0x80000000U;
        std::scoped_lock lk{g_umtx_mutex};
        const UmtxKey key{obj, UmtxType::Mutex, 0};
        auto q_it = g_umtx_queues.find(key);
        const size_t cnt = q_it != g_umtx_queues.end() ? q_it->second.size() : 0;
        if (cnt == 0) {
            return 0;
        }
        if (cnt > 1) {
            u32 owner = AtomicLoadU32(&m->m_owner);
            while ((owner & UmutexContested) == 0 &&
                   !AtomicCasU32(&m->m_owner, owner, owner | UmutexContested)) {
            }
        }
        WakeUmtxQueueLocked(key, 1);
        return 0;
    }
    default:
        LOG_ERROR(Lib_Kernel, "Unimplemented _umtx_op {}", op);
        return POSIX_EINVAL;
    }
}

void WakeSimpleUmtxKey(VAddr obj) {
    WakeUmtxQueue({obj, UmtxType::Simple, 0}, std::numeric_limits<s32>::max());
}

void WakeProcessUmtxQueues(s32 pid) {
    std::scoped_lock lk{g_umtx_mutex};
    for (auto q_it = g_umtx_queues.begin(); q_it != g_umtx_queues.end();) {
        auto& q = q_it->second;
        for (auto w_it = q.begin(); w_it != q.end();) {
            if ((*w_it)->owner_pid == pid) {
                (*w_it)->woken = true;
                (*w_it)->cv.notify_one();
                w_it = q.erase(w_it);
            } else {
                ++w_it;
            }
        }
        q_it = q.empty() ? g_umtx_queues.erase(q_it) : std::next(q_it);
    }
}

} // namespace Core
