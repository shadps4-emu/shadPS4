// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>
#include "common/alignment.h"
#include "common/assert.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/libs.h"
#include "core/tls.h"

namespace Libraries::Kernel {

extern thread_local Pthread* g_curthread;
extern thread_local HostThreadContext* g_curhostthread;

static constexpr size_t TlsTcbSize = 0x40;
static constexpr size_t TlsTcbAlign = 0x20;
static std::shared_mutex RtldLock;
void IncrementTlsGeneration() {
    if (auto* proc = Core::TryCurProc()) {
        proc->p_dynlib.IncrementTlsGeneration();
    }
}

static void* AllocateTls(Core::DynlibsInfo& dl, bool is_primary) {
    static constexpr size_t TcbSize = 0x40;
    static constexpr size_t TlsAllocAlign = 0x20;
    const size_t total_tls_size = Common::AlignUp(dl.tls_static_size, TlsAllocAlign) + TcbSize;

    static constexpr VAddr KernelAllocBase = 0x881000000ULL;

    void* addr_out{reinterpret_cast<void*>(KernelAllocBase)};
    if (is_primary) {
        const size_t tls_aligned = Common::AlignUp(total_tls_size, 16_KB);
        const int ret = sceKernelMapNamedFlexibleMemory(
            reinterpret_cast<VAddr*>(&addr_out), tls_aligned, 3, 0, "SceKernelPrimaryTcbTls");
        ASSERT_MSG(ret == 0, "Unable to allocate TLS+TCB for the primary thread");
        dl.primary_tls_base = addr_out;
    } else if (dl.heap_api && dl.heap_api->heap_malloc) {
        addr_out = dl.heap_api->heap_malloc(total_tls_size);
    } else {
        addr_out = std::malloc(total_tls_size);
        if (addr_out != nullptr) {
            dl.host_tls_allocs.insert(addr_out);
        }
    }
    return addr_out;
}

static void FreeTls(Core::DynlibsInfo& dl, void* pointer) {
    if (pointer == nullptr || pointer == dl.primary_tls_base) {
        return;
    }
    if (dl.host_tls_allocs.erase(pointer) > 0) {
        std::free(pointer);
        return;
    }
    if (dl.skip_guest_heap_free) {
        return;
    }
    if (dl.heap_api && dl.heap_api->heap_free) {
        dl.heap_api->heap_free(pointer);
    } else {
        std::free(pointer);
    }
}

static void AllocateDtv(Core::DynlibsInfo& dl, Core::Tcb& tcb) {
    std::scoped_lock lk{dl.sx_bind};
    auto* dtv = new Core::DtvEntry[dl.tls_max + 2]{};
    dtv[0].counter = dl.tls_generation.load(std::memory_order_acquire);
    dtv[1].counter = dl.tls_max;
    auto* tls_end = reinterpret_cast<u8*>(&tcb);
    for (const auto& obj : dl.objects) {
        if (False(obj.rtld_flags & Core::RtldFlags::TlsDone)) {
            continue;
        }
        const auto& tls = obj.tls;
        if (tls.offset != 0 && tls.modid > 0 && tls.modid <= dl.tls_max) {
            auto* dest = tls_end - tls.offset;
            if (tls.init_image_size > 0 && tls.image_virtual_addr != 0) {
                std::memcpy(dest, reinterpret_cast<const void*>(tls.image_virtual_addr),
                            tls.init_image_size);
            }
            dtv[tls.modid + 1].pointer = dest;
        }
    }
    tcb.tcb_dtv = dtv;
}

static Core::DynlibsInfo& ActiveTlsDynlib(std::shared_ptr<Core::Proc>& keeper) {
    auto& proc = Core::CurProc();
    if (!proc.p_dynlib.objects.empty()) {
        return proc.p_dynlib;
    }
    keeper = Core::FindProc(proc.ppid);
    if (keeper && !keeper->p_dynlib.objects.empty()) {
        return keeper->p_dynlib;
    }
    return Core::PrimaryProc().p_dynlib;
}

Core::Tcb* TcbCtor(Pthread* thread, HostThreadContext* host_ctx, int initial) {
    std::scoped_lock lk{RtldLock};

    std::shared_ptr<Core::Proc> keeper;
    auto& dl = ActiveTlsDynlib(keeper);
    auto* addr_out = AllocateTls(dl, initial != 0);
    ASSERT_MSG(addr_out, "Unable to allocate guest TCB");

    if (host_ctx != nullptr) {
        host_ctx->tls_dl = &dl;
        host_ctx->tls_alloc_base = addr_out;
    }

    const auto static_tls_size = dl.tls_static_size;
    auto* tcb = reinterpret_cast<Core::Tcb*>(static_cast<u8*>(addr_out) + static_tls_size);
    std::memset(addr_out, 0, static_tls_size);
    std::memset(tcb, 0, sizeof(Core::Tcb));
    tcb->tcb_self = tcb;
    tcb->tcb_canary = 0xDEADBEEF54321ABC;
    AllocateDtv(dl, *tcb);

    if (tcb) {
        tcb->tcb_thread = thread;
        tcb->tcb_fiber = nullptr;
    }
    return tcb;
}

void TcbDtor(Core::Tcb* oldtls, HostThreadContext* host_ctx);

void InitializePrimaryThreadTls() {
    auto* thread = g_curthread;
    ASSERT_MSG(thread, "Primary thread is not initialized");
    if (thread->tcb) {
        TcbDtor(thread->tcb, thread->GetHostContext());
        thread->tcb = nullptr;
    }
    thread->tcb = TcbCtor(thread, thread->GetHostContext(), 1 /* primary thread TLS */);
    ASSERT_MSG(thread->tcb, "Unable to initialize primary thread TLS");
    Core::InitializeTLS();
    Core::SetTcbBase(thread->tcb);
}

void TcbDtor(Core::Tcb* oldtls, HostThreadContext* host_ctx) {
    if (!oldtls) {
        return;
    }
    std::scoped_lock lk{RtldLock};
    auto* dtv_table = oldtls->tcb_dtv;

    std::shared_ptr<Core::Proc> keeper;
    auto* dl_ptr = host_ctx != nullptr ? host_ctx->tls_dl : nullptr;
    auto& dl = dl_ptr != nullptr ? *dl_ptr : ActiveTlsDynlib(keeper);
    const u32 num_dtvs = dtv_table[1].counter;

    u8* tls_base = (host_ctx != nullptr && host_ctx->tls_alloc_base != nullptr)
                       ? static_cast<u8*>(host_ctx->tls_alloc_base)
                       : (reinterpret_cast<u8*>(oldtls) - dl.tls_static_size);

    for (u32 i = 1; i <= num_dtvs; i++) {
        u8* dtv_ptr = dtv_table[i + 1].pointer;
        if (dtv_ptr && (dtv_ptr < tls_base || (const u8*)oldtls < dtv_ptr)) {
            FreeTls(dl, dtv_ptr);
        }
    }
    delete[] dtv_table;

    FreeTls(dl, tls_base);
}

struct TlsIndex {
    u64 ti_module;
    u64 ti_offset;
};

void* PS4_SYSV_ABI TlsGetAddr(TlsIndex* index) {
    std::shared_ptr<Core::Proc> keeper;
    auto* dl_ptr = g_curhostthread != nullptr ? g_curhostthread->tls_dl : nullptr;
    auto& dl = dl_ptr != nullptr ? *dl_ptr : ActiveTlsDynlib(keeper);
    const auto module_index = index->ti_module;
    const auto offset = index->ti_offset;
    std::scoped_lock lk{dl.sx_bind};

    if (module_index == 0 || module_index > dl.tls_max) {
        return nullptr;
    }

    const Core::LibraryInfo* module = nullptr;
    for (const auto& obj : dl.objects) {
        if (obj.tls.modid == module_index) {
            module = &obj;
            break;
        }
    }
    if (!module) {
        return nullptr;
    }

    auto* tcb = Core::GetTcbBase();
    auto* dtv_table = tcb->tcb_dtv;
    u8* tls_base = (g_curhostthread != nullptr && g_curhostthread->tls_alloc_base != nullptr)
                       ? static_cast<u8*>(g_curhostthread->tls_alloc_base)
                       : (reinterpret_cast<u8*>(tcb) - dl.tls_static_size);
    const u32 tls_generation = dl.tls_generation.load(std::memory_order_acquire);
    if (dtv_table[0].counter != tls_generation) {
        // Generation counter changed, a dynamic module was either loaded or unloaded.
        const u32 old_num_dtvs = dtv_table[1].counter;
        for (u32 i = 1; i <= old_num_dtvs; ++i) {
            u8* ptr = dtv_table[i + 1].pointer;
            if (!ptr) {
                continue;
            }
            const bool still_loaded = std::ranges::any_of(
                dl.objects, [i](const Core::LibraryInfo& obj) { return obj.tls.modid == i; });
            if (!still_loaded) {
                if (ptr < tls_base || reinterpret_cast<const u8*>(tcb) < ptr) {
                    FreeTls(dl, ptr);
                }
                dtv_table[i + 1].pointer = nullptr;
            }
        }
        if (dl.tls_max != old_num_dtvs) {
            auto* new_dtv_table = new Core::DtvEntry[dl.tls_max + 2]{};
            const u32 copy_count = std::min(old_num_dtvs, dl.tls_max);
            std::memcpy(new_dtv_table + 2, dtv_table + 2, copy_count * sizeof(Core::DtvEntry));
            new_dtv_table[0].counter = tls_generation;
            new_dtv_table[1].counter = dl.tls_max;
            delete[] dtv_table;

            // Update TCB pointer and LDT shadow on macOS.
            tcb->tcb_dtv = new_dtv_table;
            Core::SetTcbBase(tcb);
            dtv_table = new_dtv_table;
        } else {
            dtv_table[0].counter = tls_generation;
        }
    }

    u8* addr = dtv_table[module_index + 1].pointer;
    if (!addr) {
        // LibraryInfo was just loaded by above code. Allocate TLS block for it.
        const u32 init_image_size = module->tls.init_image_size;
        const size_t alloc_size = std::max<size_t>(1, module->tls.image_size);
        u8* dest{};
        if (dl.heap_api && dl.heap_api->heap_malloc) {
            dest = reinterpret_cast<u8*>(dl.heap_api->heap_malloc(alloc_size));
        } else {
            dest = reinterpret_cast<u8*>(std::malloc(alloc_size));
            if (dest != nullptr) {
                dl.host_tls_allocs.insert(dest);
            }
        }
        if (init_image_size > 0 && module->tls.image_virtual_addr != 0) {
            const u8* src = reinterpret_cast<const u8*>(module->tls.image_virtual_addr);
            std::memcpy(dest, src, init_image_size);
        }
        if (module->tls.image_size > init_image_size) {
            std::memset(dest + init_image_size, 0, module->tls.image_size - init_image_size);
        }
        dtv_table[module_index + 1].pointer = dest;
        addr = dest;
    }
    return addr + offset;
}

void RegisterRtld(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&TlsGetAddr>("vNe1w4diLCs");
}

} // namespace Libraries::Kernel
