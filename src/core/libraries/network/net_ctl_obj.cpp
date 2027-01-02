// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <vector>
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/net/net_util.h"
#include "core/libraries/network/net_ctl_codes.h"
#include "core/libraries/network/net_ctl_obj.h"
#include "core/tls.h"

namespace Libraries::NetCtl {

NetCtlInternal::NetCtlInternal() = default;

NetCtlInternal::~NetCtlInternal() = default;

s32 NetCtlInternal::RegisterCallback(OrbisNetCtlCallback func, void* arg) {
    std::scoped_lock lock{m_mutex};

    // Find the next available slot
    const auto it = std::ranges::find(callbacks, nullptr, &NetCtlCallback::func);
    if (it == callbacks.end()) {
        return ORBIS_NET_CTL_ERROR_CALLBACK_MAX;
    }

    const int next_id = std::distance(callbacks.begin(), it);
    callbacks[next_id].func = func;
    callbacks[next_id].arg = arg;
    callbacks[next_id].last_event = -1;
    return next_id;
}

s32 NetCtlInternal::UnregisterCallback(int cid) {
    std::scoped_lock lock{m_mutex};
    if (cid < 0 || cid >= static_cast<s32>(callbacks.size())) {
        return ORBIS_NET_CTL_ERROR_INVALID_ID;
    }
    if (callbacks[cid].func == nullptr) {
        return ORBIS_NET_CTL_ERROR_ID_NOT_FOUND;
    }
    callbacks[cid].func = nullptr;
    callbacks[cid].arg = nullptr;
    callbacks[cid].last_event = -1;
    return ORBIS_OK;
}

s32 NetCtlInternal::RegisterIpcCallback(OrbisNetCtlCallback func, void* arg) {
    std::scoped_lock lock{m_mutex};

    const auto it = std::ranges::find(ipc_callbacks, nullptr, &NetCtlCallback::func);
    if (it == ipc_callbacks.end()) {
        return ORBIS_NET_CTL_ERROR_CALLBACK_MAX;
    }

    const int next_id = std::distance(ipc_callbacks.begin(), it);
    ipc_callbacks[next_id].func = func;
    ipc_callbacks[next_id].arg = arg;
    ipc_callbacks[next_id].last_event = -1;
    return next_id;
}

s32 NetCtlInternal::UnregisterIpcCallback(int cid) {
    std::scoped_lock lock{m_mutex};
    if (cid < 0 || cid >= static_cast<s32>(ipc_callbacks.size())) {
        return ORBIS_NET_CTL_ERROR_INVALID_ID;
    }
    if (ipc_callbacks[cid].func == nullptr) {
        return ORBIS_NET_CTL_ERROR_ID_NOT_FOUND;
    }
    ipc_callbacks[cid].func = nullptr;
    ipc_callbacks[cid].arg = nullptr;
    ipc_callbacks[cid].last_event = -1;
    return ORBIS_OK;
}

s32 NetCtlInternal::RegisterNpToolkitCallback(OrbisNetCtlCallbackForNpToolkit func, void* arg) {
    std::scoped_lock lock{m_mutex};

    // Find the next available slot
    const auto it = std::ranges::find(nptool_callbacks, nullptr, &NetCtlCallbackForNpToolkit::func);
    if (it == nptool_callbacks.end()) {
        return ORBIS_NET_CTL_ERROR_CALLBACK_MAX;
    }

    const int next_id = std::distance(nptool_callbacks.begin(), it);
    nptool_callbacks[next_id].func = func;
    nptool_callbacks[next_id].arg = arg;
    nptool_callbacks[next_id].last_event = -1;
    return next_id;
}

s32 NetCtlInternal::UnregisterNpToolkitCallback(int cid) {
    std::scoped_lock lock{m_mutex};
    if (cid < 0 || cid >= static_cast<s32>(nptool_callbacks.size())) {
        return ORBIS_NET_CTL_ERROR_INVALID_ID;
    }
    if (nptool_callbacks[cid].func == nullptr) {
        return ORBIS_NET_CTL_ERROR_ID_NOT_FOUND;
    }
    nptool_callbacks[cid].func = nullptr;
    nptool_callbacks[cid].arg = nullptr;
    nptool_callbacks[cid].last_event = -1;
    return ORBIS_OK;
}

void NetCtlInternal::ClearIpcEvent(int event_type) {
    std::scoped_lock lock{m_mutex};
    if (event_type >= 1 && event_type <= 6) {
        pending_ipc_events &= ~(1U << event_type);
    }
}

void NetCtlInternal::Connect() {
    std::scoped_lock lock{m_mutex};
    const bool enabled = EmulatorSettings.IsConnectedToNetwork();
    const bool has_address =
        enabled && Common::Singleton<NetUtil::NetUtilInternal>::Instance()->RetrieveIp();
    pending_ipc_events |= (1U << ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_CONNECT_REQ_FINISHED);
    if (has_address) {
        state_override = ORBIS_NET_CTL_STATE_IPOBTAINED;
        last_error = ORBIS_OK;
        pending_ipc_events |= (1U << ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_IPOBTAINED);
    } else {
        state_override = ORBIS_NET_CTL_STATE_DISCONNECTED;
        last_error =
            enabled ? ORBIS_NET_CTL_ERROR_NOT_CONNECTED : ORBIS_NET_CTL_ERROR_NETWORK_DISABLED;
        pending_ipc_events |= (1U << ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_DISCONNECTED);
    }
    last_connect_error = last_error;
}

void NetCtlInternal::Disconnect() {
    std::scoped_lock lock{m_mutex};
    const int prev_state = state_override.value_or(EmulatorSettings.IsConnectedToNetwork()
                                                       ? ORBIS_NET_CTL_STATE_IPOBTAINED
                                                       : ORBIS_NET_CTL_STATE_DISCONNECTED);
    state_override = ORBIS_NET_CTL_STATE_DISCONNECTED;
    last_error = ORBIS_OK;
    pending_ipc_events |= (1U << ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_DISCONNECT_REQ_FINISHED);
    if (prev_state != ORBIS_NET_CTL_STATE_DISCONNECTED) {
        pending_ipc_events |= (1U << ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_DISCONNECTED);
    }
}

int NetCtlInternal::GetState() {
    std::scoped_lock lock{m_mutex};
    return state_override.value_or(EmulatorSettings.IsConnectedToNetwork()
                                       ? ORBIS_NET_CTL_STATE_IPOBTAINED
                                       : ORBIS_NET_CTL_STATE_DISCONNECTED);
}

int NetCtlInternal::GetResult(int event_type) {
    std::scoped_lock lock{m_mutex};
    if (event_type == ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_CONNECT_REQ_FINISHED) {
        return last_connect_error;
    }
    if (event_type == ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_DISCONNECTED) {
        return last_error;
    }
    return ORBIS_OK;
}

void NetCtlInternal::CheckCallback() {
    struct PendingCall {
        OrbisNetCtlCallback func;
        void* arg;
        int event;
    };
    std::vector<PendingCall> to_invoke;
    {
        std::scoped_lock lock{m_mutex};
        const u32 ipc_events = pending_ipc_events;
        pending_ipc_events = 0;
        if (ipc_events != 0) {
            constexpr std::array<int, 6> kEventOrder = {
                ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_CONNECT_REQ_FINISHED,
                ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_DISCONNECT_REQ_FINISHED,
                ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_CONNECTING,
                ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_DISCONNECTED,
                ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_IPOBTAINING,
                ORBIS_NET_CTL_EVENT_TYPE_IPC_INT_IPOBTAINED,
            };
            for (const int ev : kEventOrder) {
                if ((ipc_events & (1U << ev)) == 0) {
                    continue;
                }
                for (auto& entry : ipc_callbacks) {
                    if (entry.func != nullptr) {
                        entry.last_event = ev;
                        to_invoke.push_back({entry.func, entry.arg, ev});
                    }
                }
            }
        }
        const int state = state_override.value_or(EmulatorSettings.IsConnectedToNetwork()
                                                      ? ORBIS_NET_CTL_STATE_IPOBTAINED
                                                      : ORBIS_NET_CTL_STATE_DISCONNECTED);
        const int event = (state == ORBIS_NET_CTL_STATE_IPOBTAINED)
                              ? ORBIS_NET_CTL_EVENT_TYPE_IPOBTAINED
                              : ORBIS_NET_CTL_EVENT_TYPE_DISCONNECTED;
        for (auto& entry : callbacks) {
            if (entry.func != nullptr && entry.last_event != event) {
                entry.last_event = event;
                to_invoke.push_back({entry.func, entry.arg, event});
            }
        }
    }
    for (const auto& call : to_invoke) {
        call.func(call.event, call.arg);
    }
}

void NetCtlInternal::CheckNpToolkitCallback() {
    struct PendingCall {
        OrbisNetCtlCallbackForNpToolkit func;
        void* arg;
        int event;
    };
    std::vector<PendingCall> to_invoke;
    {
        std::scoped_lock lock{m_mutex};
        const int state = state_override.value_or(EmulatorSettings.IsConnectedToNetwork()
                                                      ? ORBIS_NET_CTL_STATE_IPOBTAINED
                                                      : ORBIS_NET_CTL_STATE_DISCONNECTED);
        const int event = (state == ORBIS_NET_CTL_STATE_IPOBTAINED)
                              ? ORBIS_NET_CTL_EVENT_TYPE_IPOBTAINED
                              : ORBIS_NET_CTL_EVENT_TYPE_DISCONNECTED;
        for (auto& entry : nptool_callbacks) {
            if (entry.func != nullptr && entry.last_event != event) {
                entry.last_event = event;
                to_invoke.push_back({entry.func, entry.arg, event});
            }
        }
    }
    for (const auto& call : to_invoke) {
        call.func(call.event, call.arg);
    }
}

} // namespace Libraries::NetCtl
