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

void CleanupProcessAio(s32 pid);
void RegisterAio(HleModuleDefinition& module);
} // namespace Libraries::Kernel