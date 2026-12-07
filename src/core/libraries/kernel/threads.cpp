// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/kernel/threads/pthread.h"

namespace Libraries::Kernel {

void RegisterThreads(HleModuleDefinition& module) {
    RegisterBarrier(module);
    RegisterMutex(module);
    RegisterCond(module);
    RegisterRwlock(module);
    RegisterSemaphore(module);
    RegisterSpec(module);
    RegisterThreadAttr(module);
    RegisterThread(module);
    RegisterRtld(module);
    RegisterPthreadClean(module);
}

} // namespace Libraries::Kernel
