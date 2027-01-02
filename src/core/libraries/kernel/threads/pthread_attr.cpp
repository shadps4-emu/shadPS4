// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <mutex>
#include <unordered_set>

#include "core/kernel/process.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

static constexpr u32 PthreadStackMin = 16_KB;

struct PthreadPrio {
    s32 pri_min;
    s32 pri_max;
    s32 pri_default;
};

static constexpr std::array<PthreadPrio, 3> ThrPriorities = {{
    {0x100, 0x2FF, 0x2BC}, // Fifo
    {0x300, 0x3BF, 0x384}, // Other
    {0x100, 0x2FF, 0x2BC}, // Round-Robin
}};

PthreadAttr PthreadAttrDefault = {
    .sched_policy = SchedPolicy::Fifo,
    .sched_inherit = PthreadInheritSched,
    .prio = ORBIS_KERNEL_PRIO_FIFO_DEFAULT,
    .suspend = false,
    .flags = PthreadAttrFlags::ScopeSystem,
    .stackaddr_attr = nullptr,
    .stacksize_attr = ThrStackDefault,
    .guardsize_attr = ThrGuardDefault,
    .cpuset = nullptr,
    .cpusetsize = 0,
};

PthreadAttr DefaultPthreadAttr() {
    PthreadAttr attr = PthreadAttrDefault;
    const auto* proc = Core::TryCurProc();
    if (proc != nullptr &&
        (proc->process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM || proc->p_dynlib.is_system_proc)) {
        attr.stacksize_attr = ThrStackDefaultSystem;
    }
    return attr;
}

std::mutex g_attr_mutex;
std::unordered_set<PthreadAttr*> g_valid_attrs;

int PS4_SYSV_ABI posix_pthread_attr_destroy(PthreadAttrT* attr) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    PthreadAttr* pattr = *attr;
    {
        std::scoped_lock lk{g_attr_mutex};
        if (g_valid_attrs.erase(pattr) == 0) {
            *attr = nullptr;
            return POSIX_EINVAL;
        }
    }
    if (pattr->cpuset != nullptr) {
        free(pattr->cpuset);
    }
    delete pattr;
    *attr = nullptr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getdetachstate(const PthreadAttrT* attr, int* detachstate) {
    if (attr == nullptr || *attr == nullptr || detachstate == nullptr) {
        return POSIX_EINVAL;
    }
    *detachstate = True((*attr)->flags & PthreadAttrFlags::Detached);
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getguardsize(const PthreadAttrT* attr, size_t* guardsize) {
    if (attr == nullptr || *attr == nullptr || guardsize == nullptr) {
        return POSIX_EINVAL;
    }
    *guardsize = (*attr)->guardsize_attr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getinheritsched(const PthreadAttrT* attr, int* sched_inherit) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    *sched_inherit = (*attr)->sched_inherit;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getschedparam(const PthreadAttrT* attr, SchedParam* param) {
    if (attr == nullptr || *attr == nullptr || param == nullptr) {
        return POSIX_EINVAL;
    }
    param->sched_priority = (*attr)->prio;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getschedpolicy(const PthreadAttrT* attr, SchedPolicy* policy) {
    if (attr == nullptr || *attr == nullptr || policy == nullptr) {
        return POSIX_EINVAL;
    }
    *policy = (*attr)->sched_policy;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getscope(const PthreadAttrT* attr,
                                             PthreadAttrFlags* contentionscope) {
    if (attr == nullptr || *attr == nullptr || contentionscope == nullptr) {
        return POSIX_EINVAL;
    }
    *contentionscope = True((*attr)->flags & PthreadAttrFlags::ScopeSystem)
                           ? PthreadAttrFlags::ScopeSystem
                           : PthreadAttrFlags::ScopeProcess;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getstack(const PthreadAttrT* attr, void** stackaddr,
                                             size_t* stacksize) {
    if (attr == nullptr || *attr == nullptr || stackaddr == nullptr || stacksize == nullptr) {
        return POSIX_EINVAL;
    }
    *stackaddr = (*attr)->stackaddr_attr;
    *stacksize = (*attr)->stacksize_attr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getstackaddr(const PthreadAttrT* attr, void** stackaddr) {
    if (attr == nullptr || *attr == nullptr || stackaddr == nullptr) {
        return POSIX_EINVAL;
    }
    *stackaddr = (*attr)->stackaddr_attr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getstacksize(const PthreadAttrT* attr, size_t* stacksize) {
    if (attr == nullptr || *attr == nullptr || stacksize == nullptr) {
        return POSIX_EINVAL;
    }
    *stacksize = (*attr)->stacksize_attr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_init(PthreadAttrT* attr) {
    auto pattr = new (std::nothrow) PthreadAttr{};
    if (pattr == nullptr) {
        return POSIX_ENOMEM;
    }
    *pattr = DefaultPthreadAttr();
    {
        std::scoped_lock lk{g_attr_mutex};
        g_valid_attrs.insert(pattr);
    }
    *attr = pattr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setcreatesuspend_np(PthreadAttrT* attr) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    (*attr)->suspend = 1;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setschedpolicy(PthreadAttrT* attr, SchedPolicy policy) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    } else if ((policy < SchedPolicy::Fifo) || (policy > SchedPolicy::RoundRobin)) {
        return POSIX_ENOTSUP;
    }
    (*attr)->sched_policy = policy;
    (*attr)->prio = ThrPriorities[u32(policy) - 1].pri_default;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setscope(PthreadAttrT* attr, PthreadAttrFlags contentionscope) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    if (contentionscope != PthreadAttrFlags::ScopeProcess &&
        contentionscope != PthreadAttrFlags::ScopeSystem) {
        return POSIX_EINVAL;
    }
    if (contentionscope == PthreadAttrFlags::ScopeSystem) {
        (*attr)->flags |= contentionscope;
    } else {
        (*attr)->flags &= ~PthreadAttrFlags::ScopeSystem;
    }
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setstack(PthreadAttrT* attr, void* stackaddr,
                                             size_t stacksize) {
    if (attr == nullptr || *attr == nullptr || stackaddr == nullptr ||
        stacksize < PthreadStackMin) {
        return POSIX_EINVAL;
    }
    (*attr)->stackaddr_attr = stackaddr;
    (*attr)->stacksize_attr = stacksize;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setstackaddr(PthreadAttrT* attr, void* stackaddr) {
    if (attr == nullptr || *attr == nullptr || stackaddr == nullptr) {
        return POSIX_EINVAL;
    }
    (*attr)->stackaddr_attr = stackaddr;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setstacksize(PthreadAttrT* attr, size_t stacksize) {
    if (attr == nullptr || *attr == nullptr || stacksize < PthreadStackMin) {
        return POSIX_EINVAL;
    }
    (*attr)->stacksize_attr = stacksize;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setdetachstate(PthreadAttrT* attr, int detachstate) {
    if (attr == nullptr || *attr == nullptr || (detachstate != 1 && detachstate != 0)) {
        return POSIX_EINVAL;
    }
    if (detachstate) {
        (*attr)->flags |= PthreadAttrFlags::Detached;
    } else {
        (*attr)->flags &= ~PthreadAttrFlags::Detached;
    }
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setschedparam(PthreadAttrT* attr, SchedParam* param) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    if (param == nullptr) {
        return POSIX_ENOTSUP;
    }

    const auto policy = (*attr)->sched_policy;
    if (policy == SchedPolicy::Fifo || policy == SchedPolicy::RoundRobin) {
        if (param->sched_priority < ThrPriorities[u32(policy) - 1].pri_min ||
            param->sched_priority > ThrPriorities[u32(policy) - 1].pri_max) {
            return POSIX_ENOTSUP;
        }
    }
    (*attr)->prio = param->sched_priority;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setinheritsched(PthreadAttrT* attr, int sched_inherit) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    if (sched_inherit != 4 && sched_inherit != 0) {
        return POSIX_ENOTSUP;
    }

    (*attr)->sched_inherit = sched_inherit;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setguardsize(PthreadAttrT* attr, size_t guardsize) {
    if (attr == nullptr || *attr == nullptr) {
        return POSIX_EINVAL;
    }
    (*attr)->guardsize_attr = guardsize;
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_get_np(PthreadT pthread, PthreadAttrT* dstattr) {
    PthreadAttr* dst;
    if (pthread == nullptr || dstattr == nullptr || (dst = *dstattr) == nullptr) {
        return POSIX_EINVAL;
    }
    if (dst->cpuset == nullptr) {
        dst->cpuset = static_cast<Cpuset*>(calloc(1, KernCpusetSize));
        if (dst->cpuset == nullptr) {
            return POSIX_ENOMEM;
        }
        dst->cpusetsize = KernCpusetSize;
    }
    auto* thread_state = ThrState::Instance();
    const int ret = thread_state->FindThread(pthread, /*include dead*/ false);
    if (ret != 0) {
        return ret;
    }
    PthreadAttr attr = pthread->attr;
    if (True(pthread->flags & ThreadFlags::Detached)) {
        attr.flags |= PthreadAttrFlags::Detached;
    }
    const auto* host_ctx = pthread->GetHostContext();
    const u64 mask = (host_ctx != nullptr && host_ctx->affinity_mask != 0) ? host_ctx->affinity_mask
                                                                           : GetProcessCpuMask();
    pthread->GetLock().unlock();

    Cpuset* saved_cpuset = dst->cpuset;
    const size_t saved_cpusetsize = dst->cpusetsize;
    memcpy(dst, &attr, sizeof(PthreadAttr));
    dst->cpuset = saved_cpuset;
    dst->cpusetsize = saved_cpusetsize;
    memcpy(dst->cpuset, &mask, std::min(dst->cpusetsize, KernCpusetSize));
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_getaffinity_np(const PthreadAttrT* pattr, size_t cpusetsize,
                                                   Cpuset* cpusetp) {
    if (pattr == nullptr) {
        return POSIX_EINVAL;
    }
    PthreadAttrT attr = *pattr;
    if (attr == nullptr) {
        return POSIX_EINVAL;
    }
    if (cpusetsize < KernCpusetSize) {
        return POSIX_ERANGE;
    }
    if (cpusetp == nullptr) {
        return POSIX_EFAULT;
    }
    if (attr->cpuset != nullptr) {
        memcpy(cpusetp, attr->cpuset, std::min(cpusetsize, attr->cpusetsize));
    } else {
        memset(cpusetp, -1, KernCpusetSize);
    }
    if (cpusetsize > KernCpusetSize) {
        memset(reinterpret_cast<u8*>(cpusetp) + KernCpusetSize, 0, cpusetsize - KernCpusetSize);
    }
    return 0;
}

int PS4_SYSV_ABI posix_pthread_attr_setaffinity_np(PthreadAttrT* pattr, size_t cpusetsize,
                                                   const Cpuset* cpusetp) {
    if (pattr == nullptr) {
        return POSIX_EINVAL;
    }
    PthreadAttrT attr = *pattr;
    if (attr == nullptr) {
        return POSIX_EINVAL;
    }
    if (cpusetsize == 0 || cpusetp == nullptr) {
        if (attr->cpuset != nullptr) {
            free(attr->cpuset);
            attr->cpuset = nullptr;
            attr->cpusetsize = 0;
        }
        return 0;
    }
    if (cpusetsize < KernCpusetSize) {
        return POSIX_ERANGE;
    }
    const auto* bytes = reinterpret_cast<const u8*>(cpusetp);
    for (size_t i = KernCpusetSize; i < cpusetsize; ++i) {
        if (bytes[i] != 0) {
            return POSIX_EINVAL;
        }
    }
    if (attr->cpuset == nullptr) {
        attr->cpuset = static_cast<Cpuset*>(calloc(1, KernCpusetSize));
        if (attr->cpuset == nullptr) {
            return POSIX_ENOMEM;
        }
        attr->cpusetsize = KernCpusetSize;
    }
    memcpy(attr->cpuset, cpusetp, KernCpusetSize);
    return 0;
}

int PS4_SYSV_ABI scePthreadAttrGetaffinity(PthreadAttrT* attr, u64* mask) {
    Cpuset cpuset;
    const int ret = posix_pthread_attr_getaffinity_np(attr, sizeof(Cpuset), &cpuset);
    if (ret == 0) {
        *mask = cpuset.bits;
    }
    return ret;
}

int PS4_SYSV_ABI scePthreadAttrSetaffinity(PthreadAttrT* attr, const u64 mask) {
    const Cpuset cpuset = {.bits = mask};
    return posix_pthread_attr_setaffinity_np(attr, sizeof(Cpuset), &cpuset);
}

void RegisterThreadAttr(HleModuleDefinition& module) {
    // Posix
    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_pthread_attr_init>("wtkt-teR1so");
    lib_posix.Export<&posix_pthread_attr_init>("wtkt-teR1so");
    lib_posix.Export<&posix_pthread_attr_get_np>("Ucsu-OK+els");
    lib_posix.Export<&posix_pthread_attr_getaffinity_np>("-wzZ7dvA7UU");
    lib_posix.Export<&posix_pthread_attr_getdetachstate>("VUT1ZSrHT0I");
    lib_posix.Export<&posix_pthread_attr_getguardsize>("JNkVVsVDmOk");
    lib_posix.Export<&posix_pthread_attr_getinheritsched>("oLjPqUKhzes");
    lib_posix.Export<&posix_pthread_attr_getschedparam>("qlk9pSLsUmM");
    lib_posix.Export<&posix_pthread_attr_getschedpolicy>("RtLRV-pBTTY");
    lib_posix.Export<&posix_pthread_attr_getscope>("e2G+cdEkOmU");
    lib_posix.Export<&posix_pthread_attr_getstack>("vQm4fDEsWi8");
    lib_posix.Export<&posix_pthread_attr_getstackaddr>("DxmIMUQ-wXY");
    lib_posix.Export<&posix_pthread_attr_getstacksize>("0qOtCR-ZHck");
    lib_posix.Export<&posix_pthread_attr_setaffinity_np>("o8pd4juNbgc");
    lib_posix.Export<&posix_pthread_attr_setcreatesuspend_np>("Q2y5IqSDZGs");
    lib_posix.Export<&posix_pthread_attr_setdetachstate>("E+tyo3lp5Lw");
    lib_posix.Export<&posix_pthread_attr_setguardsize>("JKyG3SWyA10");
    lib_posix.Export<&posix_pthread_attr_setinheritsched>("7ZlAakEf0Qg");
    lib_posix.Export<&posix_pthread_attr_setschedparam>("euKRgm0Vn2M");
    lib_posix.Export<&posix_pthread_attr_setschedpolicy>("JarMIy8kKEY");
    lib_posix.Export<&posix_pthread_attr_setscope>("xesmlSI-KCI");
    lib_posix.Export<&posix_pthread_attr_setstack>("-SrbXpGR1f0");
    lib_posix.Export<&posix_pthread_attr_setstackaddr>("suCrEbr0xIQ");
    lib_posix.Export<&posix_pthread_attr_setstacksize>("2Q0z6rnBrTE");
    lib_posix.Export<&posix_pthread_attr_destroy>("zHchY8ft5pk");

    // Posix-Kernel
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_pthread_attr_init>("wtkt-teR1so");
    lib.Export<&posix_pthread_attr_get_np>("Ucsu-OK+els");
    lib.Export<&posix_pthread_attr_getaffinity_np>("-wzZ7dvA7UU");
    lib.Export<&posix_pthread_attr_getdetachstate>("VUT1ZSrHT0I");
    lib.Export<&posix_pthread_attr_getguardsize>("JNkVVsVDmOk");
    lib.Export<&posix_pthread_attr_getinheritsched>("oLjPqUKhzes");
    lib.Export<&posix_pthread_attr_getschedparam>("qlk9pSLsUmM");
    lib.Export<&posix_pthread_attr_getschedpolicy>("RtLRV-pBTTY");
    lib.Export<&posix_pthread_attr_getscope>("e2G+cdEkOmU");
    lib.Export<&posix_pthread_attr_getstack>("vQm4fDEsWi8");
    lib.Export<&posix_pthread_attr_getstackaddr>("DxmIMUQ-wXY");
    lib.Export<&posix_pthread_attr_getstacksize>("0qOtCR-ZHck");
    lib.Export<&posix_pthread_attr_setaffinity_np>("o8pd4juNbgc");
    lib.Export<&posix_pthread_attr_setcreatesuspend_np>("Q2y5IqSDZGs");
    lib.Export<&posix_pthread_attr_setdetachstate>("E+tyo3lp5Lw");
    lib.Export<&posix_pthread_attr_setguardsize>("JKyG3SWyA10");
    lib.Export<&posix_pthread_attr_setinheritsched>("7ZlAakEf0Qg");
    lib.Export<&posix_pthread_attr_setschedparam>("euKRgm0Vn2M");
    lib.Export<&posix_pthread_attr_setschedpolicy>("JarMIy8kKEY");
    lib.Export<&posix_pthread_attr_setscope>("xesmlSI-KCI");
    lib.Export<&posix_pthread_attr_setstack>("-SrbXpGR1f0");
    lib.Export<&posix_pthread_attr_setstackaddr>("suCrEbr0xIQ");
    lib.Export<&posix_pthread_attr_setstacksize>("2Q0z6rnBrTE");
    lib.Export<&posix_pthread_attr_destroy>("zHchY8ft5pk");

    // Orbis
    lib.ExportOrbis<&posix_pthread_attr_init>("nsYoNRywwNg");
    lib.ExportOrbis<&posix_pthread_attr_get_np>("x1X76arYMxU");
    lib.ExportOrbis<&scePthreadAttrGetaffinity>("8+s5BzZjxSg");
    lib.ExportOrbis<&posix_pthread_attr_getdetachstate>("JaRMy+QcpeU");
    lib.ExportOrbis<&posix_pthread_attr_getguardsize>("txHtngJ+eyc");
    lib.ExportOrbis<&posix_pthread_attr_getinheritsched>("lpMP8HhkBbg");
    lib.ExportOrbis<&posix_pthread_attr_getschedparam>("FXPWHNk8Of0");
    lib.ExportOrbis<&posix_pthread_attr_getschedpolicy>("NMyIQ9WgWbU");
    lib.ExportOrbis<&posix_pthread_attr_getscope>("+7B2AEKKns8");
    lib.ExportOrbis<&posix_pthread_attr_getstack>("-quPa4SEJUw");
    lib.ExportOrbis<&posix_pthread_attr_getstackaddr>("Ru36fiTtJzA");
    lib.ExportOrbis<&posix_pthread_attr_getstacksize>("-fA+7ZlGDQs");
    lib.ExportOrbis<&scePthreadAttrSetaffinity>("3qxgM4ezETA");
    lib.ExportOrbis<&posix_pthread_attr_setcreatesuspend_np>("GZSR0Ooae9Q");
    lib.ExportOrbis<&posix_pthread_attr_setdetachstate>("-Wreprtu0Qs");
    lib.ExportOrbis<&posix_pthread_attr_setguardsize>("El+cQ20DynU");
    lib.ExportOrbis<&posix_pthread_attr_setinheritsched>("eXbUSpEaTsA");
    lib.ExportOrbis<&posix_pthread_attr_setschedparam>("DzES9hQF4f4");
    lib.ExportOrbis<&posix_pthread_attr_setschedpolicy>("4+h9EzwKF4I");
    lib.ExportOrbis<&posix_pthread_attr_setscope>("YdZfEZfRnPk");
    lib.ExportOrbis<&posix_pthread_attr_setstack>("Bvn74vj6oLo");
    lib.ExportOrbis<&posix_pthread_attr_setstackaddr>("F+yfmduIBB8");
    lib.ExportOrbis<&posix_pthread_attr_setstacksize>("UTXzJbWhhTE");
    lib.ExportOrbis<&posix_pthread_attr_destroy>("62KCwEMmzcM");
}

} // namespace Libraries::Kernel
