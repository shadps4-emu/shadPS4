// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <chrono>

#include "common/elf_info.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

static std::mutex RwlockStaticLock;
static s32 sdk_version;

#define THR_RWLOCK_INITIALIZER ((PthreadRwlock*)NULL)
#define THR_RWLOCK_DESTROYED ((PthreadRwlock*)1)

#define CHECK_AND_INIT_RWLOCK                                                                      \
    if (prwlock = (*rwlock); prwlock <= THR_RWLOCK_DESTROYED) [[unlikely]] {                       \
        if (prwlock == THR_RWLOCK_INITIALIZER) {                                                   \
            int ret;                                                                               \
            ret = InitStatic(g_curthread, rwlock);                                                 \
            if (ret)                                                                               \
                return (ret);                                                                      \
        } else if (prwlock == THR_RWLOCK_DESTROYED) {                                              \
            return POSIX_EINVAL;                                                                   \
        }                                                                                          \
        prwlock = *rwlock;                                                                         \
    }

static int RwlockInit(PthreadRwlockT* rwlock, const PthreadRwlockAttrT* attr) {
    auto* prwlock = new (std::nothrow) PthreadRwlock{};
    if (prwlock == nullptr) {
        return POSIX_ENOMEM;
    }
    if (attr != nullptr && sdk_version >= Common::ElfInfo::FW_450) {
        if ((*attr)->type > 2) {
            delete prwlock;
            return POSIX_EINVAL;
        }
    }
    *rwlock = prwlock;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlock_destroy(PthreadRwlockT* rwlock) {
    PthreadRwlockT prwlock = *rwlock;
    if (prwlock == THR_RWLOCK_INITIALIZER) {
        return 0;
    }
    if (prwlock == THR_RWLOCK_DESTROYED) {
        return POSIX_EINVAL;
    }
    *rwlock = THR_RWLOCK_DESTROYED;
    delete prwlock;
    return 0;
}

static int InitStatic(Pthread* thread, PthreadRwlockT* rwlock) {
    std::scoped_lock lk{RwlockStaticLock};
    if (*rwlock == THR_RWLOCK_INITIALIZER) {
        auto* prwlock = new (std::nothrow) PthreadRwlock{};
        if (prwlock == nullptr) {
            return POSIX_ENOMEM;
        }
        *rwlock = prwlock;
    }
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlock_init(PthreadRwlockT* rwlock, const PthreadRwlockAttrT* attr) {
    *rwlock = nullptr;
    return RwlockInit(rwlock, attr);
}

int PS4_SYSV_ABI posix_pthread_rwlock_setname_np(PthreadRwlockT* rwlock, const char* name) {
    if (!name) {
        return POSIX_EINVAL;
    }
    if (*rwlock) {
        (*rwlock)->name = name;
    }
    return 0;
}

int PthreadRwlock::Rdlock(const OrbisKernelTimespec* abstime) {
    Pthread* curthread = g_curthread;

    /*
     * POSIX said the validity of the abstimeout parameter need
     * not be checked if the lock can be immediately acquired.
     */
    if (lock.try_lock_shared()) {
        curthread->rdlock_count++;
        return 0;
    }
    if (abstime && (abstime->tv_nsec >= 1000000000 || abstime->tv_nsec < 0)) [[unlikely]] {
        return POSIX_EINVAL;
    }

    // Note: On interruption an attempt to relock the mutex is made.
    if (abstime != nullptr) {
        if (!lock.try_lock_shared_until(abstime->TimePoint())) {
            return POSIX_ETIMEDOUT;
        }
    } else {
        ScopedSafeSuspend safe_suspend;
        while (!lock.try_lock_shared_until(std::chrono::steady_clock::now() +
                                           std::chrono::milliseconds(1))) {
            if (IsCurrentProcessTerminating()) {
                posix_pthread_exit(reinterpret_cast<void*>(1));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    curthread->rdlock_count++;
    return 0;
}

int PthreadRwlock::Wrlock(const OrbisKernelTimespec* abstime) {
    Pthread* curthread = g_curthread;

    /*
     * POSIX said the validity of the abstimeout parameter need
     * not be checked if the lock can be immediately acquired.
     */
    if (lock.try_lock()) {
        owner = curthread;
        return 0;
    }

    if (abstime && (abstime->tv_nsec >= 1000000000 || abstime->tv_nsec < 0)) {
        return POSIX_EINVAL;
    }

    // Note: On interruption an attempt to relock the mutex is made.
    if (abstime != nullptr) {
        if (!lock.try_lock_until(abstime->TimePoint())) {
            return POSIX_ETIMEDOUT;
        }
    } else {
        ScopedSafeSuspend safe_suspend;
        while (
            !lock.try_lock_until(std::chrono::steady_clock::now() + std::chrono::milliseconds(1))) {
            if (IsCurrentProcessTerminating()) {
                posix_pthread_exit(reinterpret_cast<void*>(1));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    owner = curthread;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlock_rdlock(PthreadRwlockT* rwlock) {
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK
    return prwlock->Rdlock(nullptr);
}

int PS4_SYSV_ABI posix_pthread_rwlock_timedrdlock(PthreadRwlockT* rwlock,
                                                  const OrbisKernelTimespec* abstime) {
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK
    return prwlock->Rdlock(abstime);
}

static OrbisKernelTimespec AbsTimeAfter(u32 usec) {
    using namespace std::chrono;
    const auto ns =
        duration_cast<nanoseconds>((system_clock::now() + microseconds{usec}).time_since_epoch())
            .count();
    return OrbisKernelTimespec{ns / 1000000000, ns % 1000000000};
}

int PS4_SYSV_ABI posix_pthread_rwlock_reltimedrdlock_np(PthreadRwlockT* rwlock, u32 usec) {
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK
    const auto abstime = AbsTimeAfter(usec);
    return prwlock->Rdlock(&abstime);
}

int PS4_SYSV_ABI posix_pthread_rwlock_reltimedwrlock_np(PthreadRwlockT* rwlock, u32 usec) {
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK
    const auto abstime = AbsTimeAfter(usec);
    return prwlock->Wrlock(&abstime);
}

int PS4_SYSV_ABI posix_pthread_rwlock_tryrdlock(PthreadRwlockT* rwlock) {
    Pthread* curthread = g_curthread;
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK

    if (!prwlock->lock.try_lock_shared()) {
        return POSIX_EBUSY;
    }

    curthread->rdlock_count++;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlock_trywrlock(PthreadRwlockT* rwlock) {
    Pthread* curthread = g_curthread;
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK

    if (!prwlock->lock.try_lock()) {
        return POSIX_EBUSY;
    }
    prwlock->owner = curthread;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlock_wrlock(PthreadRwlockT* rwlock) {
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK
    return prwlock->Wrlock(nullptr);
}

int PS4_SYSV_ABI posix_pthread_rwlock_timedwrlock(PthreadRwlockT* rwlock,
                                                  const OrbisKernelTimespec* abstime) {
    PthreadRwlockT prwlock{};
    CHECK_AND_INIT_RWLOCK
    return prwlock->Wrlock(abstime);
}

int PS4_SYSV_ABI posix_pthread_rwlock_unlock(PthreadRwlockT* rwlock) {
    Pthread* curthread = g_curthread;
    PthreadRwlockT prwlock = *rwlock;
    if (prwlock <= THR_RWLOCK_DESTROYED) [[unlikely]] {
        return POSIX_EINVAL;
    }

    if (prwlock->owner == curthread) {
        prwlock->owner = nullptr;
        prwlock->lock.unlock();
    } else {
        if (prwlock->owner == nullptr) {
            curthread->rdlock_count--;
        }
        prwlock->lock.unlock_shared();
    }

    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlockattr_destroy(PthreadRwlockAttrT* rwlockattr) {
    if (rwlockattr == nullptr) {
        return POSIX_EINVAL;
    }
    PthreadRwlockAttrT prwlockattr = *rwlockattr;
    if (prwlockattr == nullptr) {
        return POSIX_EINVAL;
    }

    delete prwlockattr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlockattr_getpshared(const PthreadRwlockAttrT* rwlockattr,
                                                     int* pshared) {
    *pshared = (*rwlockattr)->pshared;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlockattr_gettype_np(const PthreadRwlockAttrT* rwlockattr,
                                                     int* type) {
    if (rwlockattr == nullptr || *rwlockattr == nullptr || (*rwlockattr)->type > 2) {
        return POSIX_EINVAL;
    }
    *type = (*rwlockattr)->type;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlockattr_init(PthreadRwlockAttrT* rwlockattr) {
    if (rwlockattr == nullptr) {
        return POSIX_EINVAL;
    }

    auto prwlockattr = new (std::nothrow) PthreadRwlockAttr{};
    if (prwlockattr == nullptr) {
        return POSIX_ENOMEM;
    }

    prwlockattr->pshared = 0;
    *rwlockattr = prwlockattr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlockattr_settype_np(const PthreadRwlockAttrT* rwlockattr,
                                                     int type) {
    if (rwlockattr == nullptr || *rwlockattr == nullptr || (*rwlockattr)->type > 2) {
        return POSIX_EINVAL;
    }
    (*rwlockattr)->type = type;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_rwlockattr_setpshared(PthreadRwlockAttrT* rwlockattr, int pshared) {
    /* Only PTHREAD_PROCESS_PRIVATE is supported. */
    if (pshared != 0) {
        return POSIX_EINVAL;
    }

    (*rwlockattr)->pshared = pshared;
    return 0;
}

void RegisterRwlock(HleModuleDefinition& module) {
    module.AddLibrary("libkernel", 1, "libkernel");
    module.AddLibrary("libScePosix", 1, "libkernel");
    ASSERT_MSG(sceKernelGetCompiledSdkVersion(&sdk_version) == 0, "Failed to get SDK version");

    // Posix-Kernel
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_pthread_rwlock_destroy>("1471ajPzxh0");
    lib.Export<&posix_pthread_rwlock_init>("ytQULN-nhL4");
    lib.Export<&posix_pthread_rwlock_rdlock>("iGjsr1WAtI0");
    lib.Export<&posix_pthread_rwlock_timedrdlock>("lb8lnYo-o7k");
    lib.Export<&posix_pthread_rwlock_timedwrlock>("9zklzAl9CGM");
    lib.Export<&posix_pthread_rwlock_tryrdlock>("SFxTMOfuCkE");
    lib.Export<&posix_pthread_rwlock_trywrlock>("XhWHn6P5R7U");
    lib.Export<&posix_pthread_rwlock_unlock>("EgmLo6EWgso");
    lib.Export<&posix_pthread_rwlock_wrlock>("sIlRvQqsN2Y");
    lib.Export<&posix_pthread_rwlockattr_destroy>("qsdmgXjqSgk");
    lib.Export<&posix_pthread_rwlockattr_getpshared>("VqEMuCv-qHY");
    lib.Export<&posix_pthread_rwlockattr_gettype_np>("l+bG5fsYkhg");
    lib.Export<&posix_pthread_rwlockattr_init>("xFebsA4YsFI");
    lib.Export<&posix_pthread_rwlockattr_setpshared>("OuKg+kRDD7U");
    lib.Export<&posix_pthread_rwlockattr_settype_np>("8NuOHiTr1Vw");
    lib.Export<&posix_pthread_rwlock_reltimedrdlock_np>("dYv-+If2GPk");
    lib.Export<&posix_pthread_rwlock_reltimedwrlock_np>("RRnSj8h8VR4");
    lib.Export<&posix_pthread_rwlock_setname_np>("Uwxgnsi3xeM");

    // Posix
    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_pthread_rwlock_destroy>("1471ajPzxh0");
    lib_posix.Export<&posix_pthread_rwlock_init>("ytQULN-nhL4");
    lib_posix.Export<&posix_pthread_rwlock_rdlock>("iGjsr1WAtI0");
    lib_posix.Export<&posix_pthread_rwlock_timedrdlock>("lb8lnYo-o7k");
    lib_posix.Export<&posix_pthread_rwlock_timedwrlock>("9zklzAl9CGM");
    lib_posix.Export<&posix_pthread_rwlock_tryrdlock>("SFxTMOfuCkE");
    lib_posix.Export<&posix_pthread_rwlock_trywrlock>("XhWHn6P5R7U");
    lib_posix.Export<&posix_pthread_rwlock_unlock>("EgmLo6EWgso");
    lib_posix.Export<&posix_pthread_rwlock_wrlock>("sIlRvQqsN2Y");
    lib_posix.Export<&posix_pthread_rwlockattr_destroy>("qsdmgXjqSgk");
    lib_posix.Export<&posix_pthread_rwlockattr_getpshared>("VqEMuCv-qHY");
    lib_posix.Export<&posix_pthread_rwlockattr_gettype_np>("l+bG5fsYkhg");
    lib_posix.Export<&posix_pthread_rwlockattr_init>("xFebsA4YsFI");
    lib_posix.Export<&posix_pthread_rwlockattr_setpshared>("OuKg+kRDD7U");
    lib_posix.Export<&posix_pthread_rwlockattr_settype_np>("8NuOHiTr1Vw");
    lib_posix.Export<&posix_pthread_rwlock_reltimedrdlock_np>("dYv-+If2GPk");
    lib_posix.Export<&posix_pthread_rwlock_reltimedwrlock_np>("RRnSj8h8VR4");
    lib_posix.Export<&posix_pthread_rwlock_setname_np>("Uwxgnsi3xeM");

    // Orbis
    lib.ExportOrbis<&posix_pthread_rwlockattr_destroy>("i2ifZ3fS2fo");
    lib.ExportOrbis<&posix_pthread_rwlockattr_getpshared>("LcOZBHGqbFk");
    lib.ExportOrbis<&posix_pthread_rwlockattr_gettype_np>("Kyls1ChFyrc");
    lib.ExportOrbis<&posix_pthread_rwlockattr_init>("yOfGg-I1ZII");
    lib.ExportOrbis<&posix_pthread_rwlockattr_setpshared>("-ZvQH18j10c");
    lib.ExportOrbis<&posix_pthread_rwlockattr_settype_np>("h-OifiouBd8");
    lib.ExportOrbis<&posix_pthread_rwlock_destroy>("BB+kb08Tl9A");
    lib.ExportOrbis<&posix_pthread_rwlock_init>("6ULAa0fq4jA");
    lib.ExportOrbis<&posix_pthread_rwlock_rdlock>("Ox9i0c7L5w0");
    lib.ExportOrbis<&posix_pthread_rwlock_reltimedrdlock_np>("iPtZRWICjrM");
    lib.ExportOrbis<&posix_pthread_rwlock_reltimedwrlock_np>("adh--6nIqTk");
    lib.ExportOrbis<&posix_pthread_rwlock_tryrdlock>("XD3mDeybCnk");
    lib.ExportOrbis<&posix_pthread_rwlock_trywrlock>("bIHoZCTomsI");
    lib.ExportOrbis<&posix_pthread_rwlock_unlock>("+L98PIbGttk");
    lib.ExportOrbis<&posix_pthread_rwlock_wrlock>("mqdNorrB+gI");
}

} // namespace Libraries::Kernel
