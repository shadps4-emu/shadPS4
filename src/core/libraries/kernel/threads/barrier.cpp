// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <new>

#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

static s32 BarrierInit(PthreadBarrierT* barrier, u32 count) {
    if (barrier == nullptr || count == 0) {
        return POSIX_EINVAL;
    }
    auto* value = new (std::nothrow) PthreadBarrier{};
    if (value == nullptr) {
        return POSIX_ENOMEM;
    }
    try {
        value->state = std::make_shared<PthreadBarrier::State>();
    } catch (const std::bad_alloc&) {
        delete value;
        return POSIX_ENOMEM;
    }
    value->state->count = count;
    *barrier = value;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_barrier_init(PthreadBarrierT* barrier, const PthreadBarrierAttrT*,
                                            u32 count) {
    return BarrierInit(barrier, count);
}

s32 PS4_SYSV_ABI scePthreadBarrierInit(PthreadBarrierT* barrier, const PthreadBarrierAttrT*,
                                       u32 count, const char*) {
    return BarrierInit(barrier, count);
}

s32 PS4_SYSV_ABI posix_pthread_barrier_wait(PthreadBarrierT* barrier) {
    if (barrier == nullptr || *barrier == nullptr) {
        return POSIX_EINVAL;
    }
    const auto value = (*barrier)->state;
    std::unique_lock lock{value->mutex};
    if (++value->arrived == value->count) {
        value->arrived = 0;
        ++value->generation;
        value->cv.notify_all();
        return PthreadBarrierSerialThread;
    }
    const u64 generation = value->generation;
    {
        ScopedSafeSuspend safe_suspend;
        while (!value->cv.wait_for(lock, std::chrono::milliseconds(50),
                                   [&] { return value->generation != generation; })) {
            if (IsCurrentProcessTerminating()) {
                lock.unlock();
                posix_pthread_exit(reinterpret_cast<void*>(1));
            }
        }
    }
    return 0;
}

s32 PS4_SYSV_ABI scePthreadBarrierWait(PthreadBarrierT* barrier) {
    const s32 ret = posix_pthread_barrier_wait(barrier);
    return ret > 0 ? ErrnoToSceKernelError(ret) : ret;
}

s32 PS4_SYSV_ABI posix_pthread_barrier_destroy(PthreadBarrierT* barrier) {
    if (barrier == nullptr || *barrier == nullptr) {
        return POSIX_EINVAL;
    }
    auto* handle = *barrier;
    const auto value = handle->state;
    std::unique_lock lock{value->mutex};
    if (value->arrived != 0) {
        return POSIX_EBUSY;
    }
    *barrier = nullptr;
    delete handle;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_barrierattr_init(PthreadBarrierAttrT* attr) {
    if (attr == nullptr) {
        return POSIX_EINVAL;
    }
    auto* value = new (std::nothrow) PthreadBarrierAttr{};
    if (value == nullptr) {
        return POSIX_ENOMEM;
    }
    *attr = value;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_barrierattr_destroy(PthreadBarrierAttrT* attr) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    delete *attr;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_barrierattr_getpshared(const PthreadBarrierAttrT* attr,
                                                      s32* pshared) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    *pshared = (*attr)->pshared;
    return 0;
}

s32 PS4_SYSV_ABI posix_pthread_barrierattr_setpshared(PthreadBarrierAttrT* attr, s32 pshared) {
    if (attr == nullptr || *attr == nullptr || pshared != 0) {
        return POSIX_EINVAL;
    }
    (*attr)->pshared = pshared;
    return 0;
}

void RegisterBarrier(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_pthread_barrier_init>("ZsXLFtd2jqQ");
    lib.Export<&posix_pthread_barrier_wait>("CawZgCYqXWk");
    lib.Export<&posix_pthread_barrier_destroy>("+Pqub9HZCPo");
    lib.Export<&posix_pthread_barrierattr_init>("4nqCnLJSvck");
    lib.Export<&posix_pthread_barrierattr_destroy>("AsCQCYTbe80");
    lib.Export<&posix_pthread_barrierattr_getpshared>("a5JZMyjFV68");
    lib.Export<&posix_pthread_barrierattr_setpshared>("jqrGJJxFhmU");
    lib.ExportOrbis<&scePthreadBarrierInit>("5dgOEPsEGqw");
    lib.Export<&scePthreadBarrierWait>("t9vVyTglqHQ");
    lib.ExportOrbis<&posix_pthread_barrier_destroy>("HudB2Jv2MPY");
    lib.ExportOrbis<&posix_pthread_barrierattr_init>("SDkV9xhINKI");
    lib.ExportOrbis<&posix_pthread_barrierattr_destroy>("oT-j4DqJHY8");
    lib.ExportOrbis<&posix_pthread_barrierattr_getpshared>("SkutDtgqJ9g");
    lib.ExportOrbis<&posix_pthread_barrierattr_setpshared>("NpfpcLf5PYM");

    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_pthread_barrier_init>("ZsXLFtd2jqQ");
    lib_posix.Export<&posix_pthread_barrier_wait>("CawZgCYqXWk");
    lib_posix.Export<&posix_pthread_barrier_destroy>("+Pqub9HZCPo");
    lib_posix.Export<&posix_pthread_barrierattr_init>("4nqCnLJSvck");
    lib_posix.Export<&posix_pthread_barrierattr_destroy>("AsCQCYTbe80");
    lib_posix.Export<&posix_pthread_barrierattr_getpshared>("a5JZMyjFV68");
    lib_posix.Export<&posix_pthread_barrierattr_setpshared>("jqrGJJxFhmU");
}

} // namespace Libraries::Kernel
