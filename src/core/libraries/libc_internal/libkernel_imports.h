// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/libs.h"

namespace Libraries::LibcInternal {

struct LibkernelImports {
    Symbol<&Kernel::__Error, "9BcDykPmo1I"> __Error;
    Symbol<&Kernel::posix_close, "bY-PO6JhzhQ"> posix_close;
    Symbol<&Kernel::posix_lseek, "Oy6IpwgtYOk"> posix_lseek;
    Symbol<&Kernel::posix_open, "wuCroIGjt2g"> posix_open;
    Symbol<&Kernel::posix_pthread_mutex_destroy, "ltCfaGr2JGE"> posix_pthread_mutex_destroy;
    Symbol<&Kernel::posix_pthread_mutex_lock, "7H0iTOciTLo"> posix_pthread_mutex_lock;
    Symbol<&Kernel::posix_pthread_mutex_unlock, "2Z+PpY6CaJg"> posix_pthread_mutex_unlock;
    Symbol<&Kernel::posix_pthread_mutexattr_destroy, "HF7lK46xzjY"> posix_pthread_mutexattr_destroy;
    Symbol<&Kernel::posix_pthread_mutexattr_init, "dQHWEsJtoE4"> posix_pthread_mutexattr_init;
    Symbol<&Kernel::posix_pthread_mutexattr_settype, "mDmgMOGVUqg"> posix_pthread_mutexattr_settype;
    Symbol<&Kernel::sceKernelMapNamedFlexibleMemory, "mL8NDH86iQI"> sceKernelMapNamedFlexibleMemory;
    Symbol<&Kernel::sceKernelMunmap, "cQke9UuBQOk"> sceKernelMunmap;
    Symbol<&Kernel::sceKernelRead, "Cg4srZ6TKbU"> sceKernelRead;
    Symbol<&Kernel::sceKernelWrite, "4wSze92BhLI"> sceKernelWrite;
    Symbol<&Kernel::scePthreadMutexInit, "cmo1RIYva9o"> scePthreadMutexInit;
};

extern const LibkernelImports* g_libkernel;

} // namespace Libraries::LibcInternal
