// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <condition_variable>
#include <mutex>
#include "core/libraries/libc_internal/libkernel_imports.h"

#include "core/libraries/kernel/threads.h"
#include "core/libraries/libc_internal/libc_internal_threads.h"
#include "core/libraries/libs.h"

namespace Libraries::LibcInternal {

void getMutexName(char* buf, u64 size, const char* name) {
    if (name != nullptr) {
        std::snprintf(buf, size, "SceLibcI_%s", name);
    } else {
        std::snprintf(buf, size, "SceLibcI");
    }
}

s32 PS4_SYSV_ABI internal__Mtxinit(Libraries::Kernel::PthreadMutexT* mtx, const char* name) {
    char mtx_name[0x20];
    getMutexName(mtx_name, sizeof(mtx_name), name);

    Libraries::Kernel::PthreadMutexAttrT attr{};
    s32 result = g_libkernel->posix_pthread_mutexattr_init(&attr);
    if (result != 0) {
        return 1;
    }

    result = g_libkernel->posix_pthread_mutexattr_settype(
        &attr, Libraries::Kernel::PthreadMutexType::Recursive);
    if (result == 0) {
        s32 mtx_init_result = g_libkernel->scePthreadMutexInit(mtx, &attr, mtx_name);
        result = g_libkernel->posix_pthread_mutexattr_destroy(&attr);
        if (mtx_init_result == 0 && result == 0) {
            return 0;
        }
    } else {
        g_libkernel->posix_pthread_mutexattr_destroy(&attr);
    }

    return 1;
}

s32 PS4_SYSV_ABI internal__Mtxlock(Libraries::Kernel::PthreadMutexT* mtx) {
    s32 result = g_libkernel->posix_pthread_mutex_lock(mtx);
    return result != 0;
}

s32 PS4_SYSV_ABI internal__Mtxunlock(Libraries::Kernel::PthreadMutexT* mtx) {
    s32 result = g_libkernel->posix_pthread_mutex_unlock(mtx);
    return result != 0;
}

s32 PS4_SYSV_ABI internal__Mtxdst(Libraries::Kernel::PthreadMutexT* mtx) {
    s32 result = g_libkernel->posix_pthread_mutex_destroy(mtx);
    return result != 0;
}

static std::mutex g_cxa_guard_mutex;
static std::condition_variable g_cxa_guard_cv;

s32 PS4_SYSV_ABI internal__cxa_guard_acquire(u64* guard) {
    std::unique_lock lk{g_cxa_guard_mutex};
    auto* bytes = reinterpret_cast<volatile u8*>(guard);
    while (bytes[0] == 0 && bytes[1] != 0) {
        g_cxa_guard_cv.wait(lk);
    }
    if (bytes[0] != 0) {
        return 0;
    }
    *guard = 0x100;
    return 1;
}

void PS4_SYSV_ABI internal__cxa_guard_release(u64* guard) {
    {
        std::scoped_lock lk{g_cxa_guard_mutex};
        *guard = 1;
    }
    g_cxa_guard_cv.notify_all();
}

void PS4_SYSV_ABI internal__cxa_guard_abort(u64* guard) {
    {
        std::scoped_lock lk{g_cxa_guard_mutex};
        *guard = 0;
    }
    g_cxa_guard_cv.notify_all();
}

void RegisterlibSceLibcInternalThreads(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceLibcInternal", 1, "libSceLibcInternal");
    lib.Export<&internal__Mtxinit>("z7STeF6abuU");
    lib.Export<&internal__Mtxlock>("pE4Ot3CffW0");
    lib.Export<&internal__Mtxunlock>("cMwgSSmpE5o");
    lib.Export<&internal__Mtxdst>("LaPaA6mYA38");
    lib.Export<&internal__cxa_guard_acquire>("3GPpjQdAMTw");
    lib.Export<&internal__cxa_guard_release>("9rAeANT2tyE");
    lib.Export<&internal__cxa_guard_abort>("2emaaluWzUw");
}

} // namespace Libraries::LibcInternal