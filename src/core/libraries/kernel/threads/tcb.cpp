// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/assert.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/memory/dynlib.h"
#include "core/memory/kernel.h"
#include "core/tls.h"

namespace Libraries::Kernel {

static constexpr size_t TlsTcbSize = 0x40;
static constexpr size_t TlsTcbAlign = 0x20;

static std::shared_mutex RtldLock;

Core::Tcb* TcbCtor(Pthread* thread, int initial) {
    std::scoped_lock lk{RtldLock};

    auto& dynlib = Core::Memory::Instance()->GetDynlib();
    auto* addr_out = dynlib.AllocateTlsForThread(initial);
    ASSERT_MSG(addr_out, "Unable to allocate guest TCB");

    // Initialize allocated memory and allocate DTV table.
    const u32 num_dtvs = dynlib.MaxTlsIndex();
    const auto static_tls_size = dynlib.StaticTlsSize();
    auto* dtv_table = new Core::DtvEntry[num_dtvs + 2]{};

    // Initialize thread control block
    u8* addr = reinterpret_cast<u8*>(addr_out);
    auto* tcb = reinterpret_cast<Core::Tcb*>(addr + static_tls_size);
    memset(addr_out, 0, static_tls_size);
    memset(tcb, 0, sizeof(Core::Tcb));
    tcb->tcb_self = tcb;
    tcb->tcb_dtv = dtv_table;
    tcb->tcb_canary = 0xDEADBEEF54321ABC;

    // Dtv[0] is the generation counter. libkernel puts their number into dtv[1]
    dtv_table[0].counter = dynlib.GenerationCounter();
    dtv_table[1].counter = num_dtvs;

    // Copy init image of main module.
    auto* module = dynlib.GetModule(0);
    u8* dest = reinterpret_cast<u8*>(addr + static_tls_size - module->tls.offset);

    if (module->tls.image_size != 0) {
        if (module->tls.image_virtual_addr != 0) {
            const u8* src = reinterpret_cast<const u8*>(module->tls.image_virtual_addr);
            memcpy(dest, src, module->tls.init_image_size);
        }
        ASSERT_MSG(module->tls.modid > 0 && module->tls.modid <= num_dtvs);
        tcb->tcb_dtv[module->tls.modid + 1].pointer = dest;
    }

    if (tcb) {
        tcb->tcb_thread = thread;
        tcb->tcb_fiber = nullptr;
    }
    return tcb;
}

void TcbDtor(Core::Tcb* oldtls) {
    std::scoped_lock lk{RtldLock};
    auto* dtv_table = oldtls->tcb_dtv;

    auto& dynlib = Core::Memory::Instance()->GetDynlib();
    const u32 max_tls_index = dynlib.MaxTlsIndex();
    const u32 num_dtvs = dtv_table[1].counter;
    ASSERT_MSG(num_dtvs <= max_tls_index, "Out of bounds DTV access");

    const u32 static_tls_size = dynlib.StaticTlsSize();
    u8* tls_base = (u8*)oldtls - static_tls_size;

    for (u32 i = 1; i <= num_dtvs; i++) {
        u8* dtv_ptr = dtv_table[i + 1].pointer;
        if (dtv_ptr && (dtv_ptr < tls_base || (const u8*)oldtls < dtv_ptr)) {
            dynlib.FreeTlsForNonPrimaryThread(dtv_ptr);
        }
    }
    delete[] dtv_table;

    dynlib.FreeTlsForNonPrimaryThread(tls_base);
}

struct TlsIndex {
    u64 ti_module;
    u64 ti_offset;
};

void* PS4_SYSV_ABI __tls_get_addr(TlsIndex* index) {
    return Core::Memory::Instance()->GetDynlib().TlsGetAddr(index->ti_module, index->ti_offset);
}

void RegisterRtld(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("vNe1w4diLCs", "libkernel", 1, "libkernel", __tls_get_addr);
}

} // namespace Libraries::Kernel
