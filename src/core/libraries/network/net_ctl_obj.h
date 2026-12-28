// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <mutex>
#include <optional>
#include "common/types.h"

namespace Libraries::NetCtl {

using OrbisNetCtlCallback = PS4_SYSV_ABI void (*)(int eventType, void* arg);
using OrbisNetCtlCallbackForNpToolkit = PS4_SYSV_ABI void (*)(int eventType, void* arg);

struct NetCtlCallback {
    OrbisNetCtlCallback func{nullptr};
    void* arg{nullptr};
    s32 last_event{-1};
};

struct NetCtlCallbackForNpToolkit {
    OrbisNetCtlCallbackForNpToolkit func{nullptr};
    void* arg{nullptr};
    s32 last_event{-1};
};

class NetCtlInternal {
public:
    explicit NetCtlInternal();
    ~NetCtlInternal();

    s32 RegisterCallback(OrbisNetCtlCallback func, void* arg);
    s32 UnregisterCallback(int cid);
    s32 RegisterIpcCallback(OrbisNetCtlCallback func, void* arg);
    s32 UnregisterIpcCallback(int cid);
    s32 RegisterNpToolkitCallback(OrbisNetCtlCallbackForNpToolkit func, void* arg);
    s32 UnregisterNpToolkitCallback(int cid);
    void CheckCallback();
    void CheckNpToolkitCallback();
    void ClearIpcEvent(int event_type);
    void Connect();
    void Disconnect();
    int GetState();
    int GetResult(int event_type);

public:
    std::array<NetCtlCallbackForNpToolkit, 8> nptool_callbacks{};
    std::array<NetCtlCallback, 8> callbacks{};
    std::array<NetCtlCallback, 8> ipc_callbacks{};
    std::optional<int> state_override;
    u32 pending_ipc_events{0};
    int last_connect_error{0};
    int last_error{0};
    std::mutex m_mutex;
};
} // namespace Libraries::NetCtl
