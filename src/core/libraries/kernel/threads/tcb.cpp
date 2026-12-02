// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdlib>
#include <cstring>
#include "common/assert.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/memory/dynlib.h"
#include "core/tls.h"

namespace Libraries::Kernel {

static std::shared_mutex RtldLock;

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

Core::Tcb* TcbCtor(Pthread* thread, int initial) {
    std::scoped_lock lk{RtldLock};

    std::shared_ptr<Core::Proc> keeper;
    auto& dl = ActiveTlsDynlib(keeper);
    if (thread != nullptr) {
        if (auto* host_ctx = thread->GetHostContext()) {
            host_ctx->tls_dl = &dl;
        }
    }
    auto* addr_out = dl.AllocateTls(initial);
    ASSERT_MSG(addr_out, "Unable to allocate guest TCB");

    const auto static_tls_size = dl.tls_static_space;
    auto* tcb = reinterpret_cast<Core::Tcb*>(static_cast<u8*>(addr_out) + static_tls_size);
    std::memset(addr_out, 0, static_tls_size);
    std::memset(tcb, 0, sizeof(Core::Tcb));
    tcb->tcb_self = tcb;
    tcb->tcb_canary = 0xDEADBEEF54321ABC;
    dl.AllocateDtv(*tcb);

    if (tcb) {
        tcb->tcb_thread = thread;
        tcb->tcb_fiber = nullptr;
    }
    return tcb;
}

void TcbDtor(Core::Tcb* oldtls) {
    std::scoped_lock lk{RtldLock};
    auto* dtv_table = oldtls->tcb_dtv;

    std::shared_ptr<Core::Proc> keeper;
    auto* dl_ptr = g_curhostthread != nullptr ? g_curhostthread->tls_dl : nullptr;
    auto& dl = dl_ptr != nullptr ? *dl_ptr : ActiveTlsDynlib(keeper);
    const u32 num_dtvs = dtv_table[1].counter;

    const u32 static_tls_size = dl.tls_static_space;
    u8* tls_base = (u8*)oldtls - static_tls_size;

    for (u32 i = 1; i <= num_dtvs; i++) {
        u8* dtv_ptr = dtv_table[i + 1].pointer;
        if (dtv_ptr && (dtv_ptr < tls_base || (const u8*)oldtls < dtv_ptr)) {
            dl.FreeTls(dtv_ptr);
        }
    }
    delete[] dtv_table;

    dl.FreeTls(tls_base);
}

struct TlsIndex {
    u64 ti_module;
    u64 ti_offset;
};

void* PS4_SYSV_ABI TlsGetAddr(TlsIndex* index) {
    std::shared_ptr<Core::Proc> keeper;
    auto* dl_ptr = g_curhostthread != nullptr ? g_curhostthread->tls_dl : nullptr;
    auto& dl = dl_ptr != nullptr ? *dl_ptr : ActiveTlsDynlib(keeper);
    return dl.TlsGetAddr(index->ti_module, index->ti_offset);
}

void RegisterRtld(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("vNe1w4diLCs", "libkernel", 1, "libkernel", TlsGetAddr);
}

} // namespace Libraries::Kernel
