// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries::Kernel {
struct PthreadAttr;
} // namespace Libraries::Kernel

namespace Core {
#ifdef WIN32
using ThreadFunc = DWORD (*)(void*);
#else
using ThreadFunc = void* (*)(void*);
#endif

struct NativeStack {
    void* stack_pointer;
    void* stack_limit;
    void* stack_base;
};

using HostSyscallFunc = void(PS4_SYSV_ABI*)(void*);

void* RunOnGuestStack(void* arg, void* func, const NativeStack& stack);
void RunOnHostSyscallStack(void* arg, HostSyscallFunc func);

class NativeThread {
public:
    NativeThread();
    ~NativeThread();

    int Create(ThreadFunc func, void* arg, const NativeStack* stack = nullptr);
    [[noreturn]] static void Exit();
    void Join();

    void Initialize();

    uintptr_t GetHandle() {
        return reinterpret_cast<uintptr_t>(native_handle);
    }

    u64 GetTid() {
        return tid;
    }

private:
#ifdef _WIN64
    void* native_handle;
#else
    uintptr_t native_handle;
#endif
    u64 tid;
};

} // namespace Core
