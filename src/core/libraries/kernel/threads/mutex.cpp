// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <thread>
#include <fmt/format.h>

#include "common/arch.h"
#include "common/assert.h"
#include "common/types.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

static constexpr u32 MUTEX_ADAPTIVE_SPINS = 2000;
static std::mutex MutxStaticLock;

#define THR_MUTEX_INITIALIZER ((PthreadMutex*)NULL)
#define THR_ADAPTIVE_MUTEX_INITIALIZER ((PthreadMutex*)1)
#define THR_MUTEX_DESTROYED ((PthreadMutex*)2)

#if defined(ARCH_X86_64)
#define CPU_SPINWAIT __asm__ volatile("pause")
#elif defined(ARCH_ARM64)
#define CPU_SPINWAIT __asm__ volatile("yield")
#endif

#define CHECK_AND_INIT_MUTEX                                                                       \
    if (PthreadMutex* m = *mutex; m <= THR_MUTEX_DESTROYED) [[unlikely]] {                         \
        if (m == THR_MUTEX_DESTROYED) {                                                            \
            return POSIX_EINVAL;                                                                   \
        }                                                                                          \
        if (s32 ret = InitStatic(g_curthread, mutex); ret) {                                       \
            return ret;                                                                            \
        }                                                                                          \
        m = *mutex;                                                                                \
    }

static constexpr PthreadMutexAttr PthreadMutexattrDefault = {
    .m_type = PthreadMutexType::ErrorCheck, .m_protocol = PthreadMutexProt::None, .m_ceiling = 0};

static constexpr PthreadMutexAttr PthreadMutexattrAdaptiveDefault = {
    .m_type = PthreadMutexType::AdaptiveNp, .m_protocol = PthreadMutexProt::None, .m_ceiling = 0};

using CallocFun = void* (*)(size_t, size_t);

static s32 MutexInit(PthreadMutexT* mutex, const PthreadMutexAttr* mutex_attr, const char* name) {
    const PthreadMutexAttr* attr;
    if (mutex_attr == nullptr) {
        attr = &PthreadMutexattrDefault;
    } else {
        attr = mutex_attr;
        if (attr->m_type < PthreadMutexType::ErrorCheck || attr->m_type >= PthreadMutexType::Max) {
            return POSIX_EINVAL;
        }
        if (attr->m_protocol > PthreadMutexProt::Protect) {
            return POSIX_EINVAL;
        }
    }
    auto* pmutex = new (std::nothrow) PthreadMutex{};
    if (pmutex == nullptr) {
        return POSIX_ENOMEM;
    }

    if (name) {
        pmutex->name = name;
    } else {
        static std::atomic<s32> MutexId{0};
        pmutex->name = fmt::format("Mutex{}", MutexId.fetch_add(1));
    }

    pmutex->m_flags = PthreadMutexFlags(attr->m_type);
    pmutex->m_owner.store(nullptr, std::memory_order_relaxed);
    pmutex->m_count = 0;
    pmutex->m_spinloops = 0;
    pmutex->m_yieldloops = 0;
    pmutex->m_protocol = attr->m_protocol;
    if (attr->m_type == PthreadMutexType::AdaptiveNp) {
        pmutex->m_spinloops = MUTEX_ADAPTIVE_SPINS;
        // pmutex->m_yieldloops = _thr_yieldloops;
    }

    *mutex = pmutex;
    return 0;
}

static s32 InitStatic(Pthread* thread, PthreadMutexT* mutex) {
    std::scoped_lock lk{MutxStaticLock};

    if (*mutex == THR_MUTEX_INITIALIZER) {
        return MutexInit(mutex, &PthreadMutexattrDefault, nullptr);
    } else if (*mutex == THR_ADAPTIVE_MUTEX_INITIALIZER) {
        return MutexInit(mutex, &PthreadMutexattrAdaptiveDefault, nullptr);
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_init(PthreadMutexT* mutex,
                                          const PthreadMutexAttrT* mutex_attr) {
    return MutexInit(mutex, mutex_attr ? *mutex_attr : nullptr, nullptr);
}

s32 PS4_SYSV_ABI posix_pthread_mutex_setname_np(PthreadMutexT* mutex, const char* name) {
    if (!name) {
        name = "SceNoNameMutex";
    }
    if (*mutex) {
        (*mutex)->name = name;
    }
    return 0;
}

s32 PS4_SYSV_ABI scePthreadMutexInit(PthreadMutexT* mutex, const PthreadMutexAttrT* mutex_attr,
                                     const char* name) {
    return MutexInit(mutex, mutex_attr ? *mutex_attr : nullptr, name);
}

s32 PS4_SYSV_ABI posix_pthread_mutex_destroy(PthreadMutexT* mutex) {
    PthreadMutexT m = *mutex;
    if (m < THR_MUTEX_DESTROYED) {
        return 0;
    }
    if (m == THR_MUTEX_DESTROYED) {
        return POSIX_EINVAL;
    }
    if (m->m_owner.load(std::memory_order_acquire) != nullptr) {
        return POSIX_EBUSY;
    }
    *mutex = THR_MUTEX_DESTROYED;
    delete m;
    return 0;
}

s32 PthreadMutex::SelfTryLock() {
    switch (Type()) {
    case PthreadMutexType::ErrorCheck:
    case PthreadMutexType::Normal:
    case PthreadMutexType::AdaptiveNp:
        return POSIX_EBUSY;
    case PthreadMutexType::Recursive: {
        /* Increment the lock count: */
        if (m_count + 1 > 0) {
            m_count++;
            return 0;
        }
        return POSIX_EAGAIN;
    }
    default:
        return POSIX_EINVAL;
    }
}

s32 PthreadMutex::SelfLock(const OrbisKernelTimespec* abstime, u64 usec) {
    const auto DoSleep = [&] {
        ScopedSafeSuspend safe_suspend;
        if (abstime == THR_RELTIME) {
            std::this_thread::sleep_for(std::chrono::microseconds(usec));
            return POSIX_ETIMEDOUT;
        } else {
            if (abstime->tv_sec < 0 || abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000) {
                return POSIX_EINVAL;
            } else {
                std::this_thread::sleep_until(abstime->TimePoint());
                return POSIX_ETIMEDOUT;
            }
        }
    };
    switch (Type()) {
    case PthreadMutexType::ErrorCheck:
    case PthreadMutexType::AdaptiveNp: {
        if (abstime) {
            return DoSleep();
        }
        /*
         * POSIX specifies that mutexes should return
         * EDEADLK if a recursive lock is detected.
         */
        return POSIX_EDEADLK;
    }
    case PthreadMutexType::Normal: {
        /*
         * What SS2 define as a 'normal' mutex.  Intentionally
         * deadlock on attempts to get a lock you already own.
         */
        if (abstime) {
            return DoSleep();
        }
        UNREACHABLE_MSG("Mutex deadlock occured");
        return 0;
    }
    case PthreadMutexType::Recursive: {
        /* Increment the lock count: */
        if (m_count + 1 > 0) {
            m_count++;
            return 0;
        }
        return POSIX_EAGAIN;
    }
    default:
        return POSIX_EINVAL;
    }
}

s32 PthreadMutex::Lock(const OrbisKernelTimespec* abstime, u64 usec) {
    Pthread* curthread = g_curthread;
    if (m_owner.load(std::memory_order_acquire) == curthread) {
        return SelfLock(abstime, usec);
    }

    /*
     * For adaptive mutexes, spin for a bit in the expectation
     * that if the application requests this mutex type then
     * the lock is likely to be released quickly and it is
     * faster than entering the kernel
     */
    if (m_protocol == PthreadMutexProt::None) [[likely]] {
        s32 count = m_spinloops;
        while (count--) {
            if (m_lock.try_lock()) {
                m_owner.store(curthread, std::memory_order_release);
                return 0;
            }
            CPU_SPINWAIT;
        }

        count = m_yieldloops;
        while (count--) {
            std::this_thread::yield();
            if (m_lock.try_lock()) {
                m_owner.store(curthread, std::memory_order_release);
                return 0;
            }
        }
    }

    s32 ret = 0;
    if (abstime == nullptr) {
        if (!m_lock.try_lock()) {
            ScopedSafeSuspend safe_suspend;
            while (!m_lock.try_lock_for(std::chrono::milliseconds(5))) {
                if (IsCurrentProcessTerminating()) {
                    posix_pthread_exit(reinterpret_cast<void*>(1));
                }
            }
        }
    } else if (abstime != THR_RELTIME && (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1000000000))
        [[unlikely]] {
        ret = POSIX_EINVAL;
    } else {
        ScopedSafeSuspend safe_suspend;
        if (abstime == THR_RELTIME) {
            ret = m_lock.try_lock_for(std::chrono::microseconds(usec)) ? 0 : POSIX_ETIMEDOUT;
        } else {
            ret = m_lock.try_lock_until(abstime->TimePoint()) ? 0 : POSIX_ETIMEDOUT;
        }
    }
    if (ret == 0) {
        m_owner.store(curthread, std::memory_order_release);
    }
    return ret;
}

s32 PthreadMutex::TryLock() {
    Pthread* curthread = g_curthread;
    if (m_owner.load(std::memory_order_acquire) == curthread) {
        return SelfTryLock();
    }
    const s32 ret = m_lock.try_lock() ? 0 : POSIX_EBUSY;
    if (ret == 0) {
        m_owner.store(curthread, std::memory_order_release);
    }
    return ret;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_trylock(PthreadMutexT* mutex) {
    CHECK_AND_INIT_MUTEX
    return (*mutex)->TryLock();
}

s32 PS4_SYSV_ABI posix_pthread_mutex_lock(PthreadMutexT* mutex) {
    CHECK_AND_INIT_MUTEX
    return (*mutex)->Lock(nullptr);
}

s32 PS4_SYSV_ABI posix_pthread_mutex_timedlock(PthreadMutexT* mutex,
                                               const OrbisKernelTimespec* abstime) {
    CHECK_AND_INIT_MUTEX
    return (*mutex)->Lock(abstime);
}

s32 PS4_SYSV_ABI posix_pthread_mutex_reltimedlock_np(PthreadMutexT* mutex, u64 usec) {
    CHECK_AND_INIT_MUTEX
    return (*mutex)->Lock(THR_RELTIME, usec);
}

s32 PthreadMutex::Unlock() {
    Pthread* curthread = g_curthread;
    /*
     * Check if the running thread is not the owner of the mutex.
     */
    if (m_owner.load(std::memory_order_acquire) != curthread) [[unlikely]] {
        return POSIX_EPERM;
    }

    if (Type() == PthreadMutexType::Recursive && m_count > 0) [[unlikely]] {
        m_count--;
    } else {
        const bool deferred = True(m_flags & PthreadMutexFlags::Deferred);
        m_flags &= ~PthreadMutexFlags::Deferred;

        m_owner.store(nullptr, std::memory_order_release);
        m_lock.unlock();

        if (curthread->will_sleep == 0 && deferred) {
            curthread->WakeAll();
        }
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_unlock(PthreadMutexT* mutex) {
    PthreadMutex* mp = *mutex;
    if (mp <= THR_MUTEX_DESTROYED) [[unlikely]] {
        if (mp == THR_MUTEX_DESTROYED) {
            return POSIX_EINVAL;
        }
        return POSIX_EPERM;
    }
    return mp->Unlock();
}

s32 PS4_SYSV_ABI posix_pthread_mutex_getspinloops_np(PthreadMutexT* mutex, int* count) {
    CHECK_AND_INIT_MUTEX
    *count = (*mutex)->m_spinloops;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_setspinloops_np(PthreadMutexT* mutex, s32 count) {
    CHECK_AND_INIT_MUTEX(*mutex)->m_spinloops = count;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_getyieldloops_np(PthreadMutexT* mutex, int* count) {
    CHECK_AND_INIT_MUTEX
    *count = (*mutex)->m_yieldloops;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_setyieldloops_np(PthreadMutexT* mutex, s32 count) {
    CHECK_AND_INIT_MUTEX(*mutex)->m_yieldloops = count;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutex_isowned_np(PthreadMutexT* mutex) {
    PthreadMutex* m = *mutex;
    if (m <= THR_MUTEX_DESTROYED) {
        return 0;
    }
    return m->m_owner.load(std::memory_order_acquire) == g_curthread;
}

s32 PthreadMutex::IsOwned(Pthread* curthread) const {
    if (this <= THR_MUTEX_DESTROYED) [[unlikely]] {
        if (this == THR_MUTEX_DESTROYED) {
            return POSIX_EINVAL;
        }
        return POSIX_EPERM;
    }
    if (m_owner.load(std::memory_order_acquire) != curthread) {
        return POSIX_EPERM;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_init(PthreadMutexAttrT* attr) {
    auto pattr = new (std::nothrow) PthreadMutexAttr{};
    if (pattr == nullptr) {
        return POSIX_ENOMEM;
    }
    memcpy(pattr, &PthreadMutexattrDefault, sizeof(PthreadMutexAttr));
    *attr = pattr;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_setkind_np(PthreadMutexAttrT* attr,
                                                    PthreadMutexType kind) {
    if (attr == nullptr || *attr == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    (*attr)->m_type = kind;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_getkind_np(PthreadMutexAttrT attr) {
    if (attr == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return static_cast<int>(attr->m_type);
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_setprioceiling(PthreadMutexAttrT* attr, int prioceiling) {
    if (attr == nullptr || *attr == nullptr || (*attr)->m_protocol != PthreadMutexProt::Protect ||
        prioceiling > ORBIS_KERNEL_PRIO_FIFO_HIGHEST ||
        prioceiling < ORBIS_KERNEL_PRIO_FIFO_LOWEST) {
        return POSIX_EINVAL;
    }
    (*attr)->m_ceiling = prioceiling;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_getprioceiling(PthreadMutexAttrT* attr, int* prioceiling) {
    if (attr == nullptr || *attr == nullptr || (*attr)->m_protocol != PthreadMutexProt::Protect) {
        return POSIX_EINVAL;
    }
    *prioceiling = (*attr)->m_ceiling;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_setprotocol(PthreadMutexAttrT* mattr,
                                                     PthreadMutexProt protocol) {
    if (mattr == nullptr || *mattr == nullptr || (protocol < PthreadMutexProt::None) ||
        (protocol > PthreadMutexProt::Protect)) {
        return POSIX_EINVAL;
    }
    (*mattr)->m_protocol = protocol;
    (*mattr)->m_ceiling = ORBIS_KERNEL_PRIO_RR_HIGHEST;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_getprotocol(PthreadMutexAttrT* mattr,
                                                     PthreadMutexProt* protocol) {
    if (mattr == nullptr || *mattr == nullptr) {
        return POSIX_EINVAL;
    }
    *protocol = (*mattr)->m_protocol;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_setpshared(PthreadMutexAttrT* attr, s32 pshared) {
    constexpr s32 POSIX_PTHREAD_PROCESS_PRIVATE = 0;
    constexpr s32 POSIX_PTHREAD_PROCESS_SHARED = 1;
    if (!attr || !*attr || pshared != POSIX_PTHREAD_PROCESS_PRIVATE) {
        return POSIX_EINVAL;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_getpshared(PthreadMutexAttrT* attr, s32* pshared) {
    if (!attr || !*attr) {
        return POSIX_EINVAL;
    }
    *pshared = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_settype(PthreadMutexAttrT* attr, PthreadMutexType type) {
    if (attr == nullptr || *attr == nullptr || type < PthreadMutexType::ErrorCheck ||
        type >= PthreadMutexType::Max) {
        return POSIX_EINVAL;
    }
    (*attr)->m_type = type;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_gettype(PthreadMutexAttrT* attr, PthreadMutexType* type) {
    if (attr == nullptr || *attr == nullptr || (*attr)->m_type >= PthreadMutexType::Max) {
        return POSIX_EINVAL;
    }
    *type = (*attr)->m_type;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_mutexattr_destroy(PthreadMutexAttrT* attr) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    delete *attr;
    *attr = nullptr;
    return 0;
}

void RegisterMutex(HleModuleDefinition& module) {
    // Posix
    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_pthread_mutex_init>("ttHNfU+qDBU");
    lib_posix.Export<&posix_pthread_mutex_isowned_np>("gKqzW-zWhvY");
    lib_posix.Export<&posix_pthread_mutex_lock>("7H0iTOciTLo");
    lib_posix.Export<&posix_pthread_mutex_timedlock>("Io9+nTKXZtA");
    lib_posix.Export<&posix_pthread_mutex_trylock>("K-jXhbt2gn4");
    lib_posix.Export<&posix_pthread_mutex_unlock>("2Z+PpY6CaJg");
    lib_posix.Export<&posix_pthread_mutex_getspinloops_np>("x4vQj3JKKmc");
    lib_posix.Export<&posix_pthread_mutex_getyieldloops_np>("OxEIUqkByy4");
    lib_posix.Export<&posix_pthread_mutex_setspinloops_np>("5-ncLMtL5+g");
    lib_posix.Export<&posix_pthread_mutex_setyieldloops_np>("frFuGprJmPc");
    lib_posix.Export<&posix_pthread_mutex_destroy>("ltCfaGr2JGE");
    lib_posix.Export<&posix_pthread_mutexattr_init>("dQHWEsJtoE4");
    lib_posix.Export<&posix_pthread_mutexattr_getkind_np>("U6SNV+RnyLQ");
    lib_posix.Export<&posix_pthread_mutexattr_getprioceiling>("+m8+quqOwhM");
    lib_posix.Export<&posix_pthread_mutexattr_getprotocol>("yDaWxUE50s0");
    lib_posix.Export<&posix_pthread_mutexattr_getpshared>("PmL-TwKUzXI");
    lib_posix.Export<&posix_pthread_mutexattr_gettype>("GZFlI7RhuQo");
    lib_posix.Export<&posix_pthread_mutexattr_setkind_np>("J9rlRuQ8H5s");
    lib_posix.Export<&posix_pthread_mutexattr_setprioceiling>("ZLvf6lVAc4M");
    lib_posix.Export<&posix_pthread_mutexattr_setprotocol>("5txKfcMUAok");
    lib_posix.Export<&posix_pthread_mutexattr_setpshared>("EXv3ztGqtDM");
    lib_posix.Export<&posix_pthread_mutexattr_settype>("mDmgMOGVUqg");
    lib_posix.Export<&posix_pthread_mutexattr_destroy>("HF7lK46xzjY");

    // Posix-Kernel
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_pthread_mutex_init>("ttHNfU+qDBU");
    lib.Export<&posix_pthread_mutex_isowned_np>("gKqzW-zWhvY");
    lib.Export<&posix_pthread_mutex_lock>("7H0iTOciTLo");
    lib.Export<&posix_pthread_mutex_timedlock>("Io9+nTKXZtA");
    lib.Export<&posix_pthread_mutex_trylock>("K-jXhbt2gn4");
    lib.Export<&posix_pthread_mutex_unlock>("2Z+PpY6CaJg");
    lib.Export<&posix_pthread_mutex_getspinloops_np>("x4vQj3JKKmc");
    lib.Export<&posix_pthread_mutex_getyieldloops_np>("OxEIUqkByy4");
    lib.Export<&posix_pthread_mutex_setspinloops_np>("5-ncLMtL5+g");
    lib.Export<&posix_pthread_mutex_setyieldloops_np>("frFuGprJmPc");
    lib.Export<&posix_pthread_mutex_destroy>("ltCfaGr2JGE");
    lib.Export<&posix_pthread_mutexattr_init>("dQHWEsJtoE4");
    lib.Export<&posix_pthread_mutexattr_getkind_np>("U6SNV+RnyLQ");
    lib.Export<&posix_pthread_mutexattr_getprioceiling>("+m8+quqOwhM");
    lib.Export<&posix_pthread_mutexattr_getprotocol>("yDaWxUE50s0");
    lib.Export<&posix_pthread_mutexattr_getpshared>("PmL-TwKUzXI");
    lib.Export<&posix_pthread_mutexattr_gettype>("GZFlI7RhuQo");
    lib.Export<&posix_pthread_mutexattr_setkind_np>("J9rlRuQ8H5s");
    lib.Export<&posix_pthread_mutexattr_setprioceiling>("ZLvf6lVAc4M");
    lib.Export<&posix_pthread_mutexattr_setprotocol>("5txKfcMUAok");
    lib.Export<&posix_pthread_mutexattr_setpshared>("EXv3ztGqtDM");
    lib.Export<&posix_pthread_mutexattr_settype>("mDmgMOGVUqg");
    lib.Export<&posix_pthread_mutexattr_destroy>("HF7lK46xzjY");
    lib.Export<&posix_pthread_mutex_setname_np>("nTxZBp8YNGc");
    lib.Export<&posix_pthread_mutex_reltimedlock_np>("nbQ0bXMRlhk");

    auto& lib_psmkit = module.AddLibrary("libkernel_psmkit", 1, "libkernel");
    lib_psmkit.Export<&posix_pthread_mutex_setname_np>("nTxZBp8YNGc");
    lib_psmkit.Export<&posix_pthread_mutex_reltimedlock_np>("nbQ0bXMRlhk");

    // Orbis
    lib.ExportOrbis<&scePthreadMutexInit>("cmo1RIYva9o");
    lib.ExportOrbis<&posix_pthread_mutex_init>("qH1gXoq71RY");
    lib.ExportOrbis<&posix_pthread_mutex_isowned_np>("W6OrTBO95UY");
    lib.ExportOrbis<&posix_pthread_mutex_lock>("9UK1vLZQft4");
    lib.ExportOrbis<&posix_pthread_mutex_reltimedlock_np>("IafI2PxcPnQ");
    lib.ExportOrbis<&posix_pthread_mutex_trylock>("upoVrzMHFeE");
    lib.ExportOrbis<&posix_pthread_mutex_unlock>("tn3VlD0hG60");
    lib.ExportOrbis<&posix_pthread_mutex_getspinloops_np>("pOmNmyRKlIE");
    lib.ExportOrbis<&posix_pthread_mutex_getyieldloops_np>("AWS3NyViL9o");
    lib.ExportOrbis<&posix_pthread_mutex_setspinloops_np>("42YkUouoMI0");
    lib.ExportOrbis<&posix_pthread_mutex_setyieldloops_np>("bP+cqFmBW+A");
    lib.ExportOrbis<&posix_pthread_mutex_destroy>("2Of0f+3mhhE");
    lib.ExportOrbis<&posix_pthread_mutexattr_init>("n2MMpvU8igI");
    lib.ExportOrbis<&posix_pthread_mutexattr_init>("F8bUHwAG284");
    lib.ExportOrbis<&posix_pthread_mutexattr_getkind_np>("rH2mWEndluc");
    lib.ExportOrbis<&posix_pthread_mutexattr_getprioceiling>("SgjMpyH9Z9I");
    lib.ExportOrbis<&posix_pthread_mutexattr_getprotocol>("GoTmFeui+hQ");
    lib.ExportOrbis<&posix_pthread_mutexattr_getpshared>("losEubHc64c");
    lib.ExportOrbis<&posix_pthread_mutexattr_gettype>("gquEhBrS2iw");
    lib.ExportOrbis<&posix_pthread_mutexattr_setkind_np>("UWZbVSFze24");
    lib.ExportOrbis<&posix_pthread_mutexattr_setprioceiling>("532IaQguwMg");
    lib.ExportOrbis<&posix_pthread_mutexattr_setprotocol>("1FGvU0i9saQ");
    lib.ExportOrbis<&posix_pthread_mutexattr_setpshared>("mxKx9bxXF2I");
    lib.ExportOrbis<&posix_pthread_mutexattr_settype>("iMp8QpE+XO4");
    lib.ExportOrbis<&posix_pthread_mutexattr_destroy>("smWEktiyyG0");
}

} // namespace Libraries::Kernel
