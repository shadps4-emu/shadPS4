// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <memory>
#include <utility>

#include "common/alignment.h"
#include "common/arch.h"
#include "common/assert.h"
#include "common/scope_exit.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "thread.h"
#ifdef _WIN64
#include <windows.h>
#include "common/ntapi.h"
#else
#include <csignal>
#include <pthread.h>
#include <unistd.h>
#ifdef ARCH_X86_64
#include <xmmintrin.h>
#endif
#endif

namespace Core {

#if defined(ARCH_X86_64) || defined(__arm64__) || defined(__aarch64__)
extern "C" void* PS4_SYSV_ABI _getStackPointer() asm("_getStackPointer");
extern "C" void* PS4_SYSV_ABI _runOnAnotherStack(void* arg, void* func, void* stack_pointer,
                                                 void* stack_limit,
                                                 void* stack_base) asm("_runOnAnotherStack");
#endif

namespace {

thread_local NativeStack t_host_syscall_stack{};

struct NativeStackStart {
    NativeThread* thread;
    ThreadFunc func;
    void* arg;
    NativeStack stack;
};

void PS4_SYSV_ABI CallOnGuestStack(void* arg) {
    auto start = std::unique_ptr<NativeStackStart>{static_cast<NativeStackStart*>(arg)};
    const auto func = start->func;
    void* const thread_arg = start->arg;
    start.reset();
    func(thread_arg);
}

#ifdef WIN32
DWORD StartOnGuestStack(void* arg) {
#else
void* StartOnGuestStack(void* arg) {
#endif
    auto* start = static_cast<NativeStackStart*>(arg);
    NativeThread* const thread = start->thread;
    const NativeStack stack = start->stack;
    thread->Initialize();
    RunOnGuestStack(start, reinterpret_cast<void*>(CallOnGuestStack), stack);
#ifdef WIN32
    return 0;
#else
    return nullptr;
#endif
}

} // namespace

static constexpr u32 ORBIS_MXCSR = 0x9fc0;
static constexpr u32 ORBIS_FPUCW = 0x037f;

void* RunOnGuestStack(void* arg, void* func, const NativeStack& stack) {
#if defined(ARCH_X86_64) || defined(__arm64__) || defined(__aarch64__)
    const NativeStack prev = t_host_syscall_stack;
    const uintptr_t sp = reinterpret_cast<uintptr_t>(_getStackPointer());
    NativeStack host{};
    host.stack_pointer = reinterpret_cast<void*>((sp - 256) & ~15ULL);
#ifdef _WIN64
    const auto* tib = reinterpret_cast<const NT_TIB*>(NtCurrentTeb());
    host.stack_base = tib->StackBase;
    host.stack_limit = tib->StackLimit;
#endif
    t_host_syscall_stack = host;
    SCOPE_EXIT {
        t_host_syscall_stack = prev;
    };
    return _runOnAnotherStack(arg, func, stack.stack_pointer, stack.stack_limit, stack.stack_base);
#else
    UNREACHABLE_MSG("RunOnGuestStack not implemented on target architecture.");
#endif
}

void RunOnHostSyscallStack(void* arg, HostSyscallFunc func) {
#if defined(ARCH_X86_64) || defined(__arm64__) || defined(__aarch64__)
    if (t_host_syscall_stack.stack_pointer == nullptr) {
        func(arg);
        return;
    }
    const NativeStack host = std::exchange(t_host_syscall_stack, NativeStack{});
    SCOPE_EXIT {
        t_host_syscall_stack = host;
    };
    _runOnAnotherStack(arg, reinterpret_cast<void*>(func), host.stack_pointer, host.stack_limit,
                       host.stack_base);
#else
    func(arg);
#endif
}

NativeThread::NativeThread() : native_handle{0} {}

NativeThread::~NativeThread() {}

int NativeThread::Create(ThreadFunc func, void* arg, const NativeStack* stack) {
    if (stack != nullptr) {
        auto* start = new NativeStackStart{this, func, arg, *stack};
#ifndef _WIN64
        pthread_t* pthr = reinterpret_cast<pthread_t*>(&native_handle);
        const int ret = pthread_create(pthr, nullptr, StartOnGuestStack, start);
        if (ret != 0) {
            delete start;
        }
        return ret;
#else
        native_handle =
            CreateThread(nullptr, 0, StartOnGuestStack, start, CREATE_SUSPENDED, nullptr);
        if (native_handle == nullptr) {
            const int ret = GetLastError();
            delete start;
            return ret;
        }
        ResumeThread(native_handle);
        return 0;
#endif
    }
#ifndef _WIN64
    pthread_t* pthr = reinterpret_cast<pthread_t*>(&native_handle);
    return pthread_create(pthr, nullptr, func, arg);
#else
    native_handle = CreateThread(nullptr, 0, func, arg, CREATE_SUSPENDED, nullptr);
    if (native_handle == nullptr) {
        return GetLastError();
    }
    ResumeThread(native_handle);
    return 0;
#endif
}

void NativeThread::Exit() {
#ifdef _WIN64
    ExitThread(0);
#else
    constexpr stack_t disabled_stack = {
        .ss_flags = SS_DISABLE,
    };
    stack_t previous_stack{};
    if (sigaltstack(&disabled_stack, &previous_stack) == 0 &&
        (previous_stack.ss_flags & SS_DISABLE) == 0) {
        free(previous_stack.ss_sp);
    }
    pthread_exit(nullptr);
#endif
}

void NativeThread::Join() {
    if (!native_handle) {
        return;
    }
#ifdef _WIN64
    if (GetCurrentThreadId() != tid) {
        WaitForSingleObject(native_handle, INFINITE);
    }
    CloseHandle(native_handle);
    native_handle = nullptr;
#else
    const pthread_t handle = reinterpret_cast<pthread_t>(native_handle);
    native_handle = 0;
    if (pthread_equal(pthread_self(), handle) == 0) {
        pthread_join(handle, nullptr);
    }
#endif
}

void NativeThread::Initialize() {
#ifdef ARCH_X86_64
    // Set MXCSR and FPUCW registers to the values used by Orbis.
    _mm_setcsr(ORBIS_MXCSR);
    asm volatile("fldcw %0" : : "m"(ORBIS_FPUCW));
#endif
#if _WIN64
    tid = GetCurrentThreadId();
#else
    tid = (u64)pthread_self();

    // Set up an alternate signal handler stack to avoid overflowing small thread stacks.
    const size_t page_size = getpagesize();
    const size_t sig_stack_size = Common::AlignUp(std::max<size_t>(64_KB, MINSIGSTKSZ), page_size);
    void* sig_stack_ptr = nullptr;
    ASSERT_MSG(posix_memalign(&sig_stack_ptr, page_size, sig_stack_size) == 0,
               "Failed to allocate signal stack: {}", errno);

    stack_t sig_stack;
    sig_stack.ss_sp = sig_stack_ptr;
    sig_stack.ss_size = sig_stack_size;
    sig_stack.ss_flags = 0;
    ASSERT_MSG(sigaltstack(&sig_stack, nullptr) == 0, "Failed to set signal stack: {}", errno);
#endif
}

} // namespace Core
