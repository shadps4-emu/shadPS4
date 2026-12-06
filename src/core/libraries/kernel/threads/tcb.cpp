// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>
#include "common/alignment.h"
#include "common/assert.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/tls.h"

namespace Libraries::Kernel {

extern thread_local Pthread* g_curthread;

static constexpr size_t TlsTcbSize = 0x40;
static constexpr size_t TlsTcbAlign = 0x20;

static std::shared_mutex RtldLock;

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
    } else if (dl.heap_api && dl.heap_api->heap_malloc) {
        addr_out = dl.heap_api->heap_malloc(total_tls_size);
    } else {
        addr_out = std::malloc(total_tls_size);
    }
    return addr_out;
}

static void FreeTls(Core::DynlibsInfo& dl, void* pointer) {
    if (dl.heap_api && dl.heap_api->heap_free) {
        dl.heap_api->heap_free(pointer);
    } else {
        std::free(pointer);
    }
}

static void AllocateDtv(Core::DynlibsInfo& dl, Core::Tcb& tcb) {
    std::scoped_lock lk{dl.sx_bind};
    auto* dtv = new Core::DtvEntry[dl.tls_max + 2]{};
    dtv[0].counter = dl.tls_generation;
    dtv[1].counter = dl.tls_max;
    auto* tls_end = reinterpret_cast<u8*>(&tcb);
    for (const auto& entry : dl.list_main) {
        const auto& tls = entry.obj->tls;
        if (tls.offset != 0) {
            auto* dest = tls_end - tls.offset;
            std::memcpy(dest, reinterpret_cast<const void*>(tls.image_virtual_addr),
                        tls.init_image_size);
            dtv[tls.modid + 1].pointer = dest;
        }
    }
    tcb.tcb_dtv = dtv;
}

Core::Tcb* TcbCtor(Pthread* thread, int initial) {
    std::scoped_lock lk{RtldLock};

    auto& dl = Core::CurProc().p_dynlib;
    auto* addr_out = AllocateTls(dl, initial);
    ASSERT_MSG(addr_out, "Unable to allocate guest TCB");

    const auto static_tls_size = dl.tls_static_size;
    auto* tcb = reinterpret_cast<Core::Tcb*>(static_cast<u8*>(addr_out) + static_tls_size);
    memset(addr_out, 0, static_tls_size);
    memset(tcb, 0, sizeof(Core::Tcb));
    tcb->tcb_self = tcb;
    tcb->tcb_canary = 0xDEADBEEF54321ABC;
    AllocateDtv(dl, *tcb);

    if (tcb) {
        tcb->tcb_thread = thread;
        tcb->tcb_fiber = nullptr;
    }
    return tcb;
}

void InitializePrimaryThreadTls() {
    auto* thread = g_curthread;
    ASSERT_MSG(thread && !thread->tcb, "Primary thread TLS is already initialized");
    thread->tcb = TcbCtor(thread, 1 /* primary thread TLS */);
    ASSERT_MSG(thread->tcb, "Unable to initialize primary thread TLS");
    Core::InitializeTLS();
}

void TcbDtor(Core::Tcb* oldtls) {
    if (!oldtls) {
        return;
    }
    std::scoped_lock lk{RtldLock};
    auto* dtv_table = oldtls->tcb_dtv;

    auto& dl = Core::CurProc().p_dynlib;
    const u32 num_dtvs = dtv_table[1].counter;

    const u32 static_tls_size = dl.tls_static_size;
    u8* tls_base = (u8*)oldtls - static_tls_size;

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
    auto& dl = Core::CurProc().p_dynlib;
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
    if (dtv_table[0].counter != dl.tls_generation) {
        // Generation counter changed, a dynamic module was either loaded or unloaded.
        const u32 old_num_dtvs = dtv_table[1].counter;
        ASSERT_MSG(dl.tls_max > old_num_dtvs, "Module unloading unsupported");
        // LibraryInfo was loaded, increase DTV table size.
        auto* new_dtv_table = new Core::DtvEntry[dl.tls_max + 2]{};
        std::memcpy(new_dtv_table + 2, dtv_table + 2, old_num_dtvs * sizeof(Core::DtvEntry));
        new_dtv_table[0].counter = dl.tls_generation;
        new_dtv_table[1].counter = dl.tls_max;
        delete[] dtv_table;

        // Update TCB pointer.
        tcb->tcb_dtv = new_dtv_table;
        dtv_table = new_dtv_table;
    }

    u8* addr = dtv_table[module_index + 1].pointer;
    if (!addr) {
        // LibraryInfo was just loaded by above code. Allocate TLS block for it.
        const u32 init_image_size = module->tls.init_image_size;
        u8* dest{};
        if (dl.heap_api && dl.heap_api->heap_malloc) {
            dest = reinterpret_cast<u8*>(dl.heap_api->heap_malloc(module->tls.image_size));
        } else {
            dest = reinterpret_cast<u8*>(std::malloc(module->tls.image_size));
        }
        const u8* src = reinterpret_cast<const u8*>(module->tls.image_virtual_addr);
        std::memcpy(dest, src, init_image_size);
        std::memset(dest + init_image_size, 0, module->tls.image_size - init_image_size);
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
