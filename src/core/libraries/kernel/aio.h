// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>
#include <boost/asio/steady_timer.hpp>

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Kernel {

enum AioState {
    ORBIS_KERNEL_AIO_STATE_SUBMITTED = 1,
    ORBIS_KERNEL_AIO_STATE_PROCESSING = 2,
    ORBIS_KERNEL_AIO_STATE_COMPLETED = 3,
    ORBIS_KERNEL_AIO_STATE_ABORTED = 4
};

struct OrbisKernelAioResult {
    s64 returnValue;
    u32 state;
};

typedef s32 OrbisKernelAioSubmitId;

struct OrbisKernelAioRWRequest {
    s64 offset;
    s64 nbyte;
    void* buf;
    OrbisKernelAioResult* result;
    s32 fd;
};

struct OrbisKernelAioParamQueue {
    u32 prio_mid;
    u32 prio_high;
    u32 enable_split;
    u32 read_split_size;
    u32 write_split_size;
};

struct OrbisKernelAioParam {
    OrbisKernelAioParamQueue queues[3];
};
static_assert(sizeof(OrbisKernelAioParam) == 60);

struct OrbisKernelSigevent {
    s32 sigev_notify;
    s32 sigev_signo;
    u64 sigev_value;
    u64 spare[8];
};
static_assert(sizeof(OrbisKernelSigevent) == 80);

struct OrbisPosixAiocbPrivate {
    s64 status;
    s64 error;
    void* kernelinfo;
};
static_assert(sizeof(OrbisPosixAiocbPrivate) == 24);

struct OrbisPosixAiocb {
    s32 aio_fildes;
    s32 pad0;
    s64 aio_offset;
    volatile void* aio_buf;
    u64 aio_nbytes;
    s32 spare[2];
    void* spare2;
    s32 aio_lio_opcode;
    s32 aio_reqprio;
    OrbisPosixAiocbPrivate aiocb_private;
    OrbisKernelSigevent aio_sigevent;
};
static_assert(sizeof(OrbisPosixAiocb) == 160);

struct OrbisKernelTimespec;

s32 PS4_SYSV_ABI sceKernelAioInitializeImpl(void* p, s32 size);
s32 PS4_SYSV_ABI sceKernelAioDeleteRequests(OrbisKernelAioSubmitId id[], s32 num, s32 ret[]);
s32 PS4_SYSV_ABI sceKernelAioPollRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[]);
s32 PS4_SYSV_ABI sceKernelAioCancelRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[]);
s32 PS4_SYSV_ABI sceKernelAioWaitRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[],
                                          u32 mode, u32* usec);
s32 PS4_SYSV_ABI sceKernelAioSubmitReadCommands(OrbisKernelAioRWRequest req[], s32 size, s32 prio,
                                                OrbisKernelAioSubmitId* id);
s32 PS4_SYSV_ABI sceKernelAioSubmitReadCommandsMultiple(OrbisKernelAioRWRequest req[], s32 size,
                                                        s32 prio, OrbisKernelAioSubmitId id[]);
s32 PS4_SYSV_ABI sceKernelAioSubmitWriteCommands(OrbisKernelAioRWRequest req[], s32 size, s32 prio,
                                                 OrbisKernelAioSubmitId* id);
s32 PS4_SYSV_ABI sceKernelAioSubmitWriteCommandsMultiple(OrbisKernelAioRWRequest req[], s32 size,
                                                         s32 prio, OrbisKernelAioSubmitId id[]);

s32 PS4_SYSV_ABI posix_aio_read(OrbisPosixAiocb* iocb);
s32 PS4_SYSV_ABI posix_aio_write(OrbisPosixAiocb* iocb);
s32 PS4_SYSV_ABI posix_aio_fsync(s32 op, OrbisPosixAiocb* iocb);
s64 PS4_SYSV_ABI posix_aio_return(OrbisPosixAiocb* iocb);
s32 PS4_SYSV_ABI posix_aio_error(const OrbisPosixAiocb* iocb);
s32 PS4_SYSV_ABI posix_aio_suspend(const OrbisPosixAiocb* const list[], s32 nent,
                                   const OrbisKernelTimespec* timeout);
s32 PS4_SYSV_ABI posix_aio_cancel(s32 fd, OrbisPosixAiocb* iocb);
s64 PS4_SYSV_ABI posix_aio_waitcomplete(OrbisPosixAiocb** iocbp,
                                        const OrbisKernelTimespec* timeout);

void CleanupProcessAio(s32 pid);
void RegisterAio(HleModuleDefinition& module);
} // namespace Libraries::Kernel