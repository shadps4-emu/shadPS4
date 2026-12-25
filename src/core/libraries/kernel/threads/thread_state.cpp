// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <boost/container/small_vector.hpp>
#include "common/alignment.h"
#include "common/scope_exit.h"
#include "core/kernel/kernel.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/sleepq.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/tls.h"

namespace Libraries::Kernel {

thread_local Pthread* g_curthread{};
thread_local HostThreadContext* g_curhostthread{};

HostThreadContext* GetHostThreadContext(Pthread* thread) {
    if (thread == nullptr) {
        return nullptr;
    }
    if (thread == g_curthread && g_curhostthread != nullptr) [[likely]] {
        return g_curhostthread;
    }
    return ThrState::Instance()->GetHostContext(thread);
}

std::shared_ptr<HostThreadContext> GetHostThreadContextShared(Pthread* thread) {
    if (thread == nullptr) {
        return nullptr;
    }
    return ThrState::Instance()->GetHostContextShared(thread);
}

Core::Tcb* TcbCtor(Pthread* thread, int initial);
void TcbDtor(Core::Tcb* oldtls);

ThreadState::ThreadState() {
    // Reserve memory for maximum amount of threads allowed.
    auto* memory = Core::Memory::Instance();
    auto& impl = memory->GetAddressSpace();
    static constexpr u32 ThrHeapSize = Common::AlignUp(sizeof(Pthread) * MaxThreads, 16_KB);
    VAddr heap_addr = impl.SystemReservedVirtualBase();
    const auto ret = memory->MapMemory(&heap_addr, ThrHeapSize, Core::MemoryProt::NoAccess,
                                       Core::MemoryMapFlags::Void, -1, 0, "ThrHeap");
    ASSERT_MSG(ret == Core::KernelError::Ok, "Unable to reserve thread heap memory {}", ret);
    impl.Map(heap_addr, ThrHeapSize);
    thread_heap.Initialize(reinterpret_cast<void*>(heap_addr), ThrHeapSize);
}

void ThreadState::Collect(Pthread* curthread) {
    boost::container::small_vector<Pthread*, 8> work_list;
    {
        std::scoped_lock lk{thread_list_lock};
        for (auto it = gc_list.begin(); it != gc_list.end();) {
            Pthread* td = *it;
            if (td->tid.load(std::memory_order_acquire) != TidTerminated) {
                ++it;
                continue;
            }
            work_list.push_back(td);
            it = gc_list.erase(it);
        }
    }
    for (Pthread* td : work_list) {
        if (auto td_ctx = GetHostContextShared(td)) {
            {
                std::scoped_lock wait_lock{td_ctx->join_wait_mutex};
            }
            if (td_ctx->native_thr) {
                td_ctx->native_thr->Join();
            }
        }
        {
            std::scoped_lock lk{thread_list_lock};
            FreeStack(&td->attr);
        }
        Free(curthread, td);
    }
}

void ThreadState::TryCollect(Pthread* thread) {
    SCOPE_EXIT {
        thread->GetLock().unlock();
    };
    if (!thread->ShouldCollect() || True(thread->tlflags & ThreadListFlags::InGcList)) {
        return;
    }

    thread->refcount++;
    thread->GetLock().unlock();
    std::scoped_lock lk{thread_list_lock};
    thread->GetLock().lock();
    thread->refcount--;
    if (thread->ShouldCollect() && False(thread->tlflags & ThreadListFlags::InGcList)) {
        thread->tlflags &= ~ThreadListFlags::InTdList;
        thread->tlflags |= ThreadListFlags::InGcList;
        threads.erase(thread);
        gc_list.push_back(thread);
    }
}

Pthread* ThreadState::Alloc(Pthread* curthread) {
    Pthread* thread = nullptr;
    if (curthread != nullptr) {
        if (GcNeeded()) {
            Collect(curthread);
        }
        if (!free_threads.empty()) {
            std::scoped_lock lk{free_thread_lock};
            if (!free_threads.empty()) {
                thread = free_threads.back();
                free_threads.pop_back();
            }
        }
    }
    if (thread == nullptr) {
        if (total_threads > MaxThreads) {
            return nullptr;
        }
        total_threads.fetch_add(1);
        thread = thread_heap.Allocate();
        if (thread == nullptr) {
            total_threads.fetch_sub(1);
            return nullptr;
        }
    }
    Core::Tcb* tcb = nullptr;
    if (curthread != nullptr) {
        std::scoped_lock lk{tcb_lock};
        tcb = TcbCtor(thread, 0 /* not initial tls */);
    }
    if (tcb != nullptr || curthread == nullptr) {
        // Initialize thread struct memory to 0. This is safe since it will be constructed
        // immediately after.
        std::memset(static_cast<void*>(thread), 0, sizeof(Pthread));
        std::construct_at(thread);
        // The primary thread's TLS is built by libkernel startup after
        // _malloc_init, rather than during host thread allocation.
        thread->tcb = tcb;
        auto ctx = std::make_shared<HostThreadContext>();
        ctx->sleepqueue = new SleepQueue{};
        {
            std::scoped_lock lk{host_ctx_lock};
            host_contexts[thread] = std::move(ctx);
        }
    } else {
        thread_heap.Free(thread);
        total_threads.fetch_sub(1);
        thread = nullptr;
    }
    return thread;
}

void ThreadState::Free(Pthread* curthread, Pthread* thread) {
    if (thread->tcb && curthread != nullptr) {
        std::scoped_lock lk{tcb_lock};
        TcbDtor(thread->tcb);
    } else if (thread->tcb) {
        TcbDtor(thread->tcb);
    }
    thread->tcb = nullptr;
    SleepQueue* sleepqueue = nullptr;
    {
        std::scoped_lock lk{host_ctx_lock};
        auto it = host_contexts.find(thread);
        if (it != host_contexts.end()) {
            sleepqueue = it->second->sleepqueue;
            it->second->sleepqueue = nullptr;
            host_contexts.erase(it);
        }
    }
    bool should_free;
    {
        std::scoped_lock lk{free_thread_lock};
        if (free_threads.size() >= MaxCachedThreads) {
            should_free = true;
        } else {
            should_free = false;
            free_threads.push_back(thread);
        }
    }
    if (should_free) {
        delete sleepqueue;
        thread_heap.Free(thread);
        total_threads.fetch_sub(1);
    } else {
        delete sleepqueue;
    }
}

int ThreadState::FindThread(Pthread* thread, const bool include_dead) {
    if (thread == nullptr) {
        return POSIX_EINVAL;
    }
    std::scoped_lock lk{thread_list_lock};
    const auto it = threads.find(thread);
    if (it == threads.end()) {
        return POSIX_ESRCH;
    }
    thread->GetLock().lock();
    if (!include_dead && thread->state == PthreadState::Dead) {
        thread->GetLock().unlock();
        return POSIX_ESRCH;
    }
    return 0;
}

int ThreadState::RefAdd(Pthread* thread, bool include_dead) {
    if (thread == nullptr) {
        /* Invalid thread: */
        return POSIX_EINVAL;
    }

    if (int ret = FindThread(thread, include_dead); ret != 0) {
        return ret;
    }

    thread->refcount++;
    thread->GetLock().unlock();
    return 0;
}

void ThreadState::RefDelete(Pthread* thread) {
    thread->GetLock().lock();
    thread->refcount--;
    TryCollect(thread);
}

} // namespace Libraries::Kernel
