// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <cstring>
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

inline s32 IpmiSetOpRet(s32* out_op_ret, s32 ret) {
    if (out_op_ret != nullptr) {
        *out_op_ret = ret;
    }
    return 0;
}

template <typename T>
inline bool IpmiReadIn(std::span<const IpmiDataInfo> in_data, size_t idx, T& out) {
    if (idx >= in_data.size() || in_data[idx].data == nullptr || in_data[idx].size < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, in_data[idx].data, sizeof(T));
    return true;
}

template <typename T>
inline bool IpmiWriteOut(std::span<IpmiBufferInfo> out_buf, size_t idx, const T& val) {
    if (idx >= out_buf.size() || out_buf[idx].data == nullptr ||
        out_buf[idx].capacity < sizeof(T)) {
        return false;
    }
    std::memcpy(out_buf[idx].data, &val, sizeof(T));
    out_buf[idx].out_size = sizeof(T);
    return true;
}

inline std::string IpmiReadInString(std::span<const IpmiDataInfo> in_data, size_t idx) {
    if (idx >= in_data.size() || in_data[idx].data == nullptr || in_data[idx].size == 0) {
        return {};
    }
    const char* str = static_cast<const char*>(in_data[idx].data);
    const size_t len = strnlen(str, in_data[idx].size);
    return std::string(str, len);
}

void RegisterIpmiServiceHandler(std::string service_name, IpmiSyncMethodHandler handler);

void BroadcastIpmiServiceMessage(std::string_view service_name, u32 msg_type,
                                 std::span<const u8> payload);

bool WaitForIpmiService(std::string_view service_name, std::chrono::milliseconds timeout);

s32 PS4_SYSV_ABI ipmimgr_call(u32 op, u32 kid, s32* out_ret, void* args, u64 args_size,
                              u64 sentinel);

void WakeProcessIpmi(s32 pid);
void CleanupProcessIpmi(s32 pid);

void RegisterIpmi(HleModuleDefinition& module);

} // namespace Libraries::Kernel
