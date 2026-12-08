// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>
#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Kernel {

struct IpmiDataInfo {
    const void* data;
    u64 size;
};

struct IpmiBufferInfo {
    void* data;
    u64 capacity;
    u64 out_size;
};

using IpmiSyncMethodHandler =
    std::function<s32(u32 method_id, std::span<const IpmiDataInfo> in_data,
                      std::span<IpmiBufferInfo> out_buf, s32* out_op_ret)>;

void RegisterIpmiServiceHandler(std::string service_name, IpmiSyncMethodHandler handler);

bool WaitForIpmiService(std::string_view service_name, std::chrono::milliseconds timeout);

s32 PS4_SYSV_ABI ipmimgr_call(u32 op, u32 kid, s32* out_ret, void* args, u64 args_size,
                              u64 sentinel);

void WakeProcessIpmi(s32 pid);
void CleanupProcessIpmi(s32 pid);

void RegisterIpmi(HleModuleDefinition& module);

} // namespace Libraries::Kernel
