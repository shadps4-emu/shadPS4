// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/fs.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/memory/dynlib.h"

namespace Libraries::Kernel {

namespace {

constexpr u64 IpmiMagicSentinel = 0xdeadbadecafebeafULL;
constexpr size_t IpmiMaxNameLen = 32;

s32 SetPosixErr(s32 posix_err) {
    *__Error() = posix_err;
    return -1;
}

struct IpmiCreateArgs {
    void* user_impl;
    const char* service_name;
    const void* config;
};

struct IpmiSessionCreateArgs {
    void* user_impl;
    const u64* config;
};

struct IpmiConnectArgs {
    const void* user_data;
    u64 user_data_size;
    s32* out_status;
    s32* out_flags;
};

struct IpmiInvokeSyncArgs {
    u32 method_id;
    u32 num_in;
    u32 num_out;
    u32 pad;
    const IpmiDataInfo* in_data;
    IpmiBufferInfo* out_buf;
    s32* out_op_ret;
    u32 flags;
};

struct IpmiEventFlagWaitArgs {
    u32 index;
    u64 bits;
    u32 mode;
    u64* out_bits;
    u32* timeout_us;
};

struct IpmiEventFlagPollArgs {
    u32 index;
    u64 bits;
    u32 mode;
    u64* out_bits;
};

struct IpmiEventFlagSetArgs {
    u32 index;
    u64 bits;
};

struct IpmiMsg {
    u32 queue_index;
    std::vector<u8> payload;
};

struct IpmiMsgGetArgs {
    u32 index;
    u32 pad;
    void* buf;
    u64* out_size;
    u64 max_size;
    u32* timeout_us;
};

struct IpmiMsgTryGetArgs {
    u32 index;
    u32 pad;
    void* buf;
    u64* out_size;
    u64 max_size;
};

struct IpmiMsgSendArgs {
    u32 index;
    u32 pad;
    const void* data;
    u64 size;
    u32* timeout_us;
};

struct IpmiMsgTrySendArgs {
    u32 index;
    u32 pad;
    const void* data;
    u64 size;
};

struct IpmiPendingRequest {
    u32 type;
    u32 client_kid;
    u32 method_id;
    std::vector<std::vector<u8>> in_buffers;
    std::vector<u64> out_capacities;
    std::vector<std::vector<u8>> reply_buffers;
    s32 status{0};
    s32 op_ret{0};
    bool completed{false};
};

struct IpmiServer {
    u32 kid{};
    s32 owner_pid{};
    std::string name;
    void* user_impl{};
    void* user_data{};
    std::mutex mutex;
    std::condition_variable cv;
    bool shutdown{false};
    std::deque<std::shared_ptr<IpmiPendingRequest>> pending_packets;
};

struct IpmiSession;

struct IpmiClient {
    u32 kid{};
    s32 owner_pid{};
    std::string service_name;
    void* user_impl{};
    void* user_data{};
    std::shared_ptr<IpmiServer> server;
    std::shared_ptr<IpmiSession> session;
    IpmiSyncMethodHandler hle_handler;
    bool connected{false};
    std::mutex mutex;
    std::condition_variable ev_cv;
    u64 event_flags[8]{};
    std::deque<IpmiMsg> msg_queue;
};

struct IpmiSession {
    u32 kid{};
    void* user_impl{};
    void* user_data{};
    s32 client_pid{};
    std::weak_ptr<IpmiServer> server;
    std::weak_ptr<IpmiClient> client;
};

std::mutex g_ipmi_mutex;
u32 g_next_kid = 1;
std::unordered_map<std::string, std::shared_ptr<IpmiServer>> g_servers_by_name;
std::unordered_map<std::string, IpmiSyncMethodHandler> g_hle_handlers;
std::unordered_map<u32, std::shared_ptr<IpmiServer>> g_servers;
std::unordered_map<u32, std::shared_ptr<IpmiClient>> g_clients;
std::unordered_map<u32, std::shared_ptr<IpmiSession>> g_sessions;

u32 AllocKidLocked() {
    while (g_next_kid == 0 || g_servers.contains(g_next_kid) || g_clients.contains(g_next_kid) ||
           g_sessions.contains(g_next_kid)) {
        ++g_next_kid;
        if (g_next_kid >= 0x40000000U) {
            g_next_kid = 1;
        }
    }
    return g_next_kid++;
}

s32 WriteName32(void* dst, u64 dst_size, const std::string& name) {
    if (dst == nullptr || dst_size < 1) {
        return SetPosixErr(POSIX_EFAULT);
    }
    char* buf = static_cast<char*>(dst);
    const size_t copy_len = std::min<size_t>(name.size(), IpmiMaxNameLen - 1);
    std::memcpy(buf, name.data(), copy_len);
    buf[copy_len] = '\0';
    return 0;
}

} // namespace

void RegisterIpmiServiceHandler(std::string service_name, IpmiSyncMethodHandler handler) {
    std::scoped_lock lk{g_ipmi_mutex};
    g_hle_handlers.insert_or_assign(std::move(service_name), std::move(handler));
}

s32 PS4_SYSV_ABI ipmimgr_call(u32 op, u32 kid, s32* out_ret, void* args, u64 args_size,
                              u64 sentinel) {
    if (out_ret == nullptr) {
        return SetPosixErr(POSIX_EFAULT);
    }
    (void)sentinel;

    switch (op) {
    case 0x000: { // Create server
        if (args == nullptr || args_size < sizeof(IpmiCreateArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiCreateArgs*>(args);
        if (req->service_name == nullptr || req->service_name[0] == '\0') {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        if (g_servers_by_name.contains(req->service_name)) {
            return SetPosixErr(POSIX_EEXIST);
        }
        auto srv = std::make_shared<IpmiServer>();
        srv->kid = AllocKidLocked();
        srv->owner_pid = Core::CurProc().pid;
        srv->name = req->service_name;
        srv->user_impl = req->user_impl;
        if (req->config != nullptr) {
            // user_data sits at +0x28 in libSceIpmi's 0x38-byte ServerKernelConfig.
            std::memcpy(&srv->user_data, static_cast<const u8*>(req->config) + 0x28, sizeof(void*));
        }
        g_servers.emplace(srv->kid, srv);
        g_servers_by_name.emplace(srv->name, srv);
        *out_ret = static_cast<s32>(srv->kid);
        LOG_INFO(Lib_Kernel, "IPMI server created: '{}' (kid={:#x})", srv->name, srv->kid);
        return 0;
    }
    case 0x001: { // Destroy server
        std::shared_ptr<IpmiServer> srv;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_servers.find(kid);
            if (it == g_servers.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            srv = it->second;
            g_servers_by_name.erase(srv->name);
            g_servers.erase(it);
        }
        {
            std::scoped_lock slk{srv->mutex};
            srv->shutdown = true;
        }
        srv->cv.notify_all();
        *out_ret = 0;
        return 0;
    }
    case 0x002: { // Create client
        if (args == nullptr || args_size < sizeof(IpmiCreateArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiCreateArgs*>(args);
        if (req->service_name == nullptr || req->service_name[0] == '\0') {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        auto cli = std::make_shared<IpmiClient>();
        cli->kid = AllocKidLocked();
        cli->owner_pid = Core::CurProc().pid;
        cli->service_name = req->service_name;
        cli->user_impl = req->user_impl;
        if (req->config != nullptr) {
            // user_data sits at +0x148 in libSceIpmi's 0x150-byte ClientKernelConfig.
            std::memcpy(&cli->user_data, static_cast<const u8*>(req->config) + 0x148,
                        sizeof(void*));
        }
        g_clients.emplace(cli->kid, cli);
        *out_ret = static_cast<s32>(cli->kid);
        LOG_INFO(Lib_Kernel, "IPMI client created: '{}' (kid={:#x})", cli->service_name, cli->kid);
        return 0;
    }
    case 0x003: { // Destroy client
        std::scoped_lock lk{g_ipmi_mutex};
        if (g_clients.erase(kid) == 0) {
            return SetPosixErr(POSIX_ESRCH);
        }
        *out_ret = 0;
        return 0;
    }
    case 0x004: { // Create session
        if (args == nullptr || args_size < sizeof(IpmiSessionCreateArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiSessionCreateArgs*>(args);
        std::scoped_lock lk{g_ipmi_mutex};
        auto sess = std::make_shared<IpmiSession>();
        sess->kid = AllocKidLocked();
        sess->client_pid = Core::CurProc().pid;
        sess->user_impl = req->user_impl;
        if (req->config != nullptr) {
            sess->user_data = reinterpret_cast<void*>(req->config[1]);
        }
        g_sessions.emplace(sess->kid, sess);
        *out_ret = static_cast<s32>(sess->kid);
        return 0;
    }
    case 0x005: { // Destroy session
        std::scoped_lock lk{g_ipmi_mutex};
        if (g_sessions.erase(kid) == 0) {
            return SetPosixErr(POSIX_ESRCH);
        }
        *out_ret = 0;
        return 0;
    }
    case 0x010: { // Diagnostics / trace point
        *out_ret = 0;
        return 0;
    }
    case 0x400: { // Client connect
        if (args == nullptr || args_size < sizeof(IpmiConnectArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiConnectArgs*>(args);
        std::shared_ptr<IpmiClient> cli;
        std::shared_ptr<IpmiServer> srv;
        IpmiSyncMethodHandler hle;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto cit = g_clients.find(kid);
            if (cit == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = cit->second;
            if (const auto sit = g_servers_by_name.find(cli->service_name);
                sit != g_servers_by_name.end()) {
                srv = sit->second;
            } else if (const auto hit = g_hle_handlers.find(cli->service_name);
                       hit != g_hle_handlers.end()) {
                hle = hit->second;
            }
        }
        if (!srv && !hle) {
            LOG_WARNING(Lib_Kernel, "IPMI connect failed: service '{}' not registered",
                        cli->service_name);
            return SetPosixErr(POSIX_ENOENT);
        }
        {
            std::scoped_lock clk{cli->mutex};
            cli->server = srv;
            cli->hle_handler = std::move(hle);
            cli->connected = true;
        }
        if (req->out_status != nullptr) {
            *req->out_status = 0;
        }
        *out_ret = 0;
        return 0;
    }
    case 0x310: { // Client disconnect
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        if (args != nullptr && args_size >= sizeof(s32*)) {
            s32* out_status = *static_cast<s32**>(args);
            if (out_status != nullptr) {
                *out_status = 0;
            }
        }
        {
            std::scoped_lock clk{cli->mutex};
            cli->connected = false;
            cli->server.reset();
            cli->hle_handler = nullptr;
        }
        *out_ret = 0;
        return 0;
    }
    case 0x520: { // Client terminateConnection
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        {
            std::scoped_lock clk{cli->mutex};
            cli->connected = false;
        }
        cli->ev_cv.notify_all();
        *out_ret = 0;
        return 0;
    }
    case 0x320: { // Client invokeSyncMethod
        if (args == nullptr || args_size < sizeof(IpmiInvokeSyncArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiInvokeSyncArgs*>(args);
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        if (!cli->connected) {
            return SetPosixErr(POSIX_ENOTCONN);
        }
        if (cli->hle_handler) {
            std::span<const IpmiDataInfo> in_span{req->in_data, req->in_data ? req->num_in : 0};
            std::span<IpmiBufferInfo> out_span{req->out_buf, req->out_buf ? req->num_out : 0};
            *out_ret = cli->hle_handler(req->method_id, in_span, out_span, req->out_op_ret);
            return 0;
        }
        LOG_WARNING(Lib_Kernel, "IPMI invokeSyncMethod({}, {:#x}) has no handler",
                    cli->service_name, req->method_id);
        return SetPosixErr(POSIX_ENOSYS);
    }
    case 0x466: { // Server getUserData
        if (args == nullptr || args_size < sizeof(void**)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        const auto it = g_servers.find(kid);
        if (it == g_servers.end()) {
            return SetPosixErr(POSIX_ESRCH);
        }
        **static_cast<void***>(args) = it->second->user_data;
        *out_ret = 0;
        return 0;
    }
    case 0x467: { // Client getUserData
        if (args == nullptr || args_size < sizeof(void**)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        const auto it = g_clients.find(kid);
        if (it == g_clients.end()) {
            return SetPosixErr(POSIX_ESRCH);
        }
        **static_cast<void***>(args) = it->second->user_data;
        *out_ret = 0;
        return 0;
    }
    case 0x468: { // Session getUserData
        if (args == nullptr || args_size < sizeof(void**)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        const auto it = g_sessions.find(kid);
        if (it == g_sessions.end()) {
            return SetPosixErr(POSIX_ESRCH);
        }
        **static_cast<void***>(args) = it->second->user_data;
        *out_ret = 0;
        return 0;
    }
    case 0x46a: { // Get server name
        std::string name;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_servers.find(kid);
            if (it == g_servers.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            name = it->second->name;
        }
        void* out_name =
            args != nullptr && args_size >= sizeof(void*) ? *static_cast<void**>(args) : nullptr;
        if (WriteName32(out_name, IpmiMaxNameLen, name) != 0) {
            return -1;
        }
        *out_ret = 0;
        return 0;
    }
    case 0x46b: { // Get client service name
        std::string name;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            name = it->second->service_name;
        }
        void* out_name =
            args != nullptr && args_size >= sizeof(void*) ? *static_cast<void**>(args) : nullptr;
        if (WriteName32(out_name, IpmiMaxNameLen, name) != 0) {
            return -1;
        }
        *out_ret = 0;
        return 0;
    }
    case 0x464: { // Session isPeerPrivileged
        if (args == nullptr || args_size < sizeof(bool*)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        **static_cast<bool**>(args) = true;
        *out_ret = 0;
        return 0;
    }
    case 0x465: { // Session getServer
        if (args == nullptr || args_size < sizeof(void**)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        const auto it = g_sessions.find(kid);
        if (it == g_sessions.end()) {
            return SetPosixErr(POSIX_ESRCH);
        }
        auto srv = it->second->server.lock();
        **static_cast<void***>(args) = srv ? srv->user_impl : nullptr;
        *out_ret = 0;
        return 0;
    }
    case 0x302: { // Session getClientPid
        if (args == nullptr || args_size < sizeof(s32*)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::scoped_lock lk{g_ipmi_mutex};
        const auto it = g_sessions.find(kid);
        if (it == g_sessions.end()) {
            return SetPosixErr(POSIX_ESRCH);
        }
        **static_cast<s32**>(args) = it->second->client_pid;
        *out_ret = 0;
        return 0;
    }
    case 0x493: { // Session setEventFlag
        if (args == nullptr || args_size < sizeof(IpmiEventFlagSetArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiEventFlagSetArgs*>(args);
        if (req->index >= 8) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_sessions.find(kid);
            if (it == g_sessions.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second->client.lock();
        }
        if (cli) {
            {
                std::scoped_lock clk{cli->mutex};
                cli->event_flags[req->index] |= req->bits;
            }
            cli->ev_cv.notify_all();
        }
        *out_ret = 0;
        return 0;
    }
    case 0x491: { // Client pollEventFlag
        if (args == nullptr || args_size < sizeof(IpmiEventFlagPollArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiEventFlagPollArgs*>(args);
        if (req->index >= 8) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        std::scoped_lock clk{cli->mutex};
        const u64 cur = cli->event_flags[req->index];
        if (req->out_bits != nullptr) {
            *req->out_bits = cur;
        }
        const bool matched =
            (req->mode & 2u) != 0 ? ((cur & req->bits) == req->bits) : ((cur & req->bits) != 0);
        if (!matched) {
            return SetPosixErr(POSIX_EBUSY);
        }
        *out_ret = 0;
        return 0;
    }
    case 0x490: { // Client waitEventFlag
        if (args == nullptr || args_size < sizeof(IpmiEventFlagWaitArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiEventFlagWaitArgs*>(args);
        if (req->index >= 8) {
            return SetPosixErr(POSIX_EINVAL);
        }
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        auto evf_matched = [&](u64 cur) {
            return (req->mode & 2u) != 0 ? ((cur & req->bits) == req->bits)
                                         : ((cur & req->bits) != 0);
        };
        std::unique_lock clk{cli->mutex};
        auto ready = [&] { return !cli->connected || evf_matched(cli->event_flags[req->index]); };
        if (req->timeout_us != nullptr) {
            cli->ev_cv.wait_for(clk, std::chrono::microseconds(*req->timeout_us), ready);
        } else {
            cli->ev_cv.wait(clk, ready);
        }
        const u64 cur = cli->event_flags[req->index];
        if (req->out_bits != nullptr) {
            *req->out_bits = cur;
        }
        if (evf_matched(cur)) {
            if ((req->mode & 0x10u) != 0) {
                cli->event_flags[req->index] = 0;
            } else if ((req->mode & 0x20u) != 0) {
                cli->event_flags[req->index] &= ~req->bits;
            }
            *out_ret = 0;
            return 0;
        }
        return SetPosixErr(cli->connected ? POSIX_EAGAIN : POSIX_ENOENT);
    }
    case 0x251:   // Client getMsg
    case 0x252: { // Client tryGetMsg
        const bool blocking = (op == 0x251);
        const size_t min_size = blocking ? sizeof(IpmiMsgGetArgs) : sizeof(IpmiMsgTryGetArgs);
        if (args == nullptr || args_size < min_size) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiMsgTryGetArgs*>(args);
        const u32* timeout_us =
            blocking ? static_cast<const IpmiMsgGetArgs*>(args)->timeout_us : nullptr;
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        std::unique_lock clk{cli->mutex};
        auto find_msg = [&] {
            return std::find_if(cli->msg_queue.begin(), cli->msg_queue.end(),
                                [&](const IpmiMsg& m) { return m.queue_index == req->index; });
        };
        if (blocking) {
            auto has_msg_or_disconnected = [&] {
                return !cli->connected || find_msg() != cli->msg_queue.end();
            };
            if (timeout_us != nullptr) {
                cli->ev_cv.wait_for(clk, std::chrono::microseconds(*timeout_us),
                                    has_msg_or_disconnected);
            } else {
                cli->ev_cv.wait(clk, has_msg_or_disconnected);
            }
        }
        const auto it = find_msg();
        if (it == cli->msg_queue.end()) {
            return SetPosixErr((!blocking || cli->connected) ? POSIX_EAGAIN : POSIX_ENOENT);
        }
        if (it->payload.size() > req->max_size) {
            return SetPosixErr(POSIX_ENOMEM);
        }
        if (!it->payload.empty()) {
            if (req->buf == nullptr) {
                return SetPosixErr(POSIX_EFAULT);
            }
            std::memcpy(req->buf, it->payload.data(), it->payload.size());
        }
        if (req->out_size != nullptr) {
            *req->out_size = it->payload.size();
        }
        cli->msg_queue.erase(it);
        *out_ret = 0;
        return 0;
    }
    case 0x253:   // Session sendMsg
    case 0x254: { // Session trySendMsg
        const size_t min_size =
            (op == 0x253) ? sizeof(IpmiMsgSendArgs) : sizeof(IpmiMsgTrySendArgs);
        if (args == nullptr || args_size < min_size) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiMsgTrySendArgs*>(args);
        if (req->size > 0 && req->data == nullptr) {
            return SetPosixErr(POSIX_EFAULT);
        }
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_sessions.find(kid);
            if (it == g_sessions.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second->client.lock();
        }
        if (!cli) {
            return SetPosixErr(POSIX_ENOENT);
        }
        IpmiMsg msg{req->index, {}};
        if (req->size > 0) {
            const auto* bytes = static_cast<const u8*>(req->data);
            msg.payload.assign(bytes, bytes + req->size);
        }
        {
            std::scoped_lock clk{cli->mutex};
            cli->msg_queue.push_back(std::move(msg));
        }
        cli->ev_cv.notify_all();
        *out_ret = 0;
        return 0;
    }
    case 0x255: { // Session emptyMsgQueue
        if (args == nullptr || args_size < sizeof(u32)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const u32 queue_index = *static_cast<const u32*>(args);
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_sessions.find(kid);
            if (it == g_sessions.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second->client.lock();
        }
        if (cli) {
            std::scoped_lock clk{cli->mutex};
            std::erase_if(cli->msg_queue,
                          [&](const IpmiMsg& m) { return m.queue_index == queue_index; });
        }
        *out_ret = 0;
        return 0;
    }
    default:
        LOG_WARNING(Lib_Kernel, "ipmimgr_call unsupported op={:#x}, kid={:#x}, args_size={:#x}", op,
                    kid, args_size);
        return SetPosixErr(POSIX_ENOSYS);
    }
}

namespace {

std::mutex g_syscore_canvas_mutex;
std::unordered_map<u64, u32> g_syscore_canvas_handles;
std::mutex g_mbus_mutex;
std::unordered_map<s32, bool> g_mbus_event_observers;

constexpr u64 CanvasKey(s32 pid, u16 index) {
    return (static_cast<u64>(static_cast<u32>(pid)) << 16) | index;
}

s32 SetOpRet(s32* out_op_ret, s32 ret) {
    if (out_op_ret != nullptr) {
        *out_op_ret = ret;
    }
    return 0;
}

template <typename T>
bool ReadIn(std::span<const IpmiDataInfo> in_data, size_t idx, T& out) {
    if (idx >= in_data.size() || in_data[idx].data == nullptr || in_data[idx].size < sizeof(T)) {
        return false;
    }
    std::memcpy(&out, in_data[idx].data, sizeof(T));
    return true;
}

template <typename T>
bool WriteOut(std::span<IpmiBufferInfo> out_buf, size_t idx, const T& val) {
    if (idx >= out_buf.size() || out_buf[idx].data == nullptr ||
        out_buf[idx].capacity < sizeof(T)) {
        return false;
    }
    std::memcpy(out_buf[idx].data, &val, sizeof(T));
    out_buf[idx].out_size = sizeof(T);
    return true;
}

std::string ReadInString(std::span<const IpmiDataInfo> in_data, size_t idx) {
    if (idx >= in_data.size() || in_data[idx].data == nullptr || in_data[idx].size == 0) {
        return {};
    }
    const char* str = static_cast<const char*>(in_data[idx].data);
    const size_t len = strnlen(str, in_data[idx].size);
    return std::string(str, len);
}

std::vector<std::string> UnpackNulStrings(const void* data, u64 size) {
    std::vector<std::string> out;
    if (data == nullptr || size == 0) {
        return out;
    }
    const char* bytes = static_cast<const char*>(data);
    u64 offset = 0;
    while (offset < size) {
        const size_t len = strnlen(bytes + offset, size - offset);
        if (len > 0) {
            out.emplace_back(bytes + offset, len);
        }
        offset += len + 1;
    }
    return out;
}

s32 LookupCanvasByPid(s32 pid, u16 index, std::span<IpmiBufferInfo> out_buf) {
    std::scoped_lock lk{g_syscore_canvas_mutex};
    const auto it = g_syscore_canvas_handles.find(CanvasKey(pid, index));
    if (it == g_syscore_canvas_handles.end()) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    return WriteOut(out_buf, 0, it->second) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}

} // namespace

void CleanupProcessIpmi(s32 pid) {
    std::vector<std::shared_ptr<IpmiServer>> closed_servers;
    std::vector<std::shared_ptr<IpmiClient>> closed_clients;
    {
        std::scoped_lock lk{g_ipmi_mutex};
        for (auto it = g_servers.begin(); it != g_servers.end();) {
            if (it->second->owner_pid == pid) {
                g_servers_by_name.erase(it->second->name);
                closed_servers.push_back(it->second);
                it = g_servers.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_clients.begin(); it != g_clients.end();) {
            if (it->second->owner_pid == pid) {
                closed_clients.push_back(it->second);
                it = g_clients.erase(it);
            } else {
                ++it;
            }
        }
        for (auto it = g_sessions.begin(); it != g_sessions.end();) {
            if (it->second->client_pid == pid) {
                it = g_sessions.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& srv : closed_servers) {
        {
            std::scoped_lock slk{srv->mutex};
            srv->shutdown = true;
        }
        srv->cv.notify_all();
    }
    for (auto& cli : closed_clients) {
        {
            std::scoped_lock clk{cli->mutex};
            cli->connected = false;
            cli->server.reset();
            cli->hle_handler = nullptr;
        }
        cli->ev_cv.notify_all();
    }
    {
        std::scoped_lock lk{g_syscore_canvas_mutex};
        std::erase_if(g_syscore_canvas_handles,
                      [&](const auto& kv) { return static_cast<s32>(kv.first >> 16) == pid; });
    }
    {
        std::scoped_lock lk{g_mbus_mutex};
        g_mbus_event_observers.erase(pid);
    }
}

void RegisterIpmi(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("Hk7iHmGxB18", "libkernel", 1, "libkernel", ipmimgr_call);

    RegisterIpmiServiceHandler(
        "SceSysCoreApp",
        [](u32 method_id, std::span<const IpmiDataInfo> in_data, std::span<IpmiBufferInfo> out_buf,
           s32* out_op_ret) -> s32 {
            switch (method_id) {
            case 0xaa110001: { // sceApplicationGetCompiledSdkVersionByAppId
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                const u32 sdk =
                    proc->compiled_sdk_version != 0
                        ? proc->compiled_sdk_version
                        : static_cast<u32>(Common::ElfInfo::Instance().CompiledSdkVer());
                return SetOpRet(out_op_ret,
                                WriteOut(out_buf, 0, sdk) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa110002: { // sceApplicationGetAppInfoByAppId
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id) || out_buf.empty() || out_buf[0].data == nullptr ||
                    out_buf[0].capacity < sizeof(OrbisKernelAppInfo)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                auto* info = static_cast<OrbisKernelAppInfo*>(out_buf[0].data);
                const s32 ret = sceKernelGetAppInfo(proc->pid, info);
                if (ret == ORBIS_OK) {
                    out_buf[0].out_size = sizeof(OrbisKernelAppInfo);
                }
                return SetOpRet(out_op_ret, ret);
            }
            case 0xaa110003: { // sceApplicationAddProcess2
                struct AddProcessHeader {
                    s32 app_id;
                    s32 args_len;
                } hdr{};
                if (!ReadIn(in_data, 0, hdr)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const std::string path = ReadInString(in_data, 1);
                if (path.empty()) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                std::vector<std::string> args;
                if (in_data.size() > 2) {
                    const u64 argv_bytes = std::min<u64>(
                        in_data[2].size, hdr.args_len > 0 ? static_cast<u64>(hdr.args_len) : 0);
                    args = UnpackNulStrings(in_data[2].data, argv_bytes);
                }
                s32 child_pid = 0;
                const s32 spawn_ret = SpawnGuestProcess(
                    path, args, hdr.app_id, ORBIS_KERNEL_PROCESS_TYPE_MINI_APP, &child_pid);
                if (spawn_ret != ORBIS_OK) {
                    return SetOpRet(out_op_ret, spawn_ret);
                }
                WriteOut(out_buf, 0, child_pid);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110005:   // sceApplicationLocalProcessKill
            case 0xaa110006: { // sceApplicationLocalProcessKill2
                struct KillLocalHeader {
                    s32 app_id;
                    s32 pid;
                } hdr{};
                if (!ReadIn(in_data, 0, hdr)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProc(hdr.pid);
                if (!proc || proc->app_id != hdr.app_id) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                if (proc->pid != Core::PrimaryProc().pid) {
                    Core::MarkProcExited(proc->pid, -9);
                    CleanupProcessIpmi(proc->pid);
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110009: { // sceApplicationSetCanvasHandle
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 8) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                u16 index = 0;
                u32 handle = 0;
                std::memcpy(&index, in_data[0].data, sizeof(index));
                std::memcpy(&handle, static_cast<const u8*>(in_data[0].data) + 4, sizeof(handle));
                {
                    std::scoped_lock lk{g_syscore_canvas_mutex};
                    g_syscore_canvas_handles[CanvasKey(Core::CurProc().pid, index)] = handle;
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa11000a: { // sceApplicationGetCanvasHandleByPid
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 6) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                s32 pid = 0;
                u16 index = 0;
                std::memcpy(&pid, in_data[0].data, sizeof(pid));
                std::memcpy(&index, static_cast<const u8*>(in_data[0].data) + 4, sizeof(index));
                return SetOpRet(out_op_ret, LookupCanvasByPid(pid, index, out_buf));
            }
            case 0xaa11000b: { // sceApplicationGetCanvasHandleByApplicationLocalPid
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 6) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                s32 local_pid = 0;
                u16 index = 0;
                std::memcpy(&local_pid, in_data[0].data, sizeof(local_pid));
                std::memcpy(&index, static_cast<const u8*>(in_data[0].data) + 4, sizeof(index));
                s32 target_pid = local_pid;
                if (local_pid == 0) {
                    const auto proc = Core::FindProcByAppId(Core::CurProc().app_id);
                    target_pid = proc ? proc->pid : Core::CurProc().pid;
                }
                return SetOpRet(out_op_ret, LookupCanvasByPid(target_pid, index, out_buf));
            }
            case 0xaa11000c: { // sceApplicationGetCanvasHandle
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 6) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                s32 app_id = 0;
                u16 index = 0;
                std::memcpy(&app_id, in_data[0].data, sizeof(app_id));
                std::memcpy(&index, static_cast<const u8*>(in_data[0].data) + 4, sizeof(index));
                const auto proc = Core::FindProcByAppId(app_id);
                const s32 target_pid = proc ? proc->pid : Core::CurProc().pid;
                return SetOpRet(out_op_ret, LookupCanvasByPid(target_pid, index, out_buf));
            }
            case 0xaa110012: { // sceApplicationIsPrimaryProcess
                s32 pid = Core::CurProc().pid;
                ReadIn(in_data, 0, pid);
                const u32 is_primary = (pid == Core::PrimaryProc().pid) ? 1U : 0U;
                WriteOut(out_buf, 0, is_primary);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110014: // sceApplicationNotifyVshReady
            case 0xaa110015: // sceApplicationNotifyVshMainOnStandby
                return SetOpRet(out_op_ret, ORBIS_OK);
            default:
                LOG_WARNING(Lib_Kernel, "IPMI SceSysCoreApp unhandled method={:#x} (in={}, out={})",
                            method_id, in_data.size(), out_buf.size());
                return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });

    RegisterIpmiServiceHandler(
        "SceSysCoreApp2",
        [](u32 method_id, std::span<const IpmiDataInfo> in_data, std::span<IpmiBufferInfo> out_buf,
           s32* out_op_ret) -> s32 {
            switch (method_id) {
            case 0xaa120000: { // sceApplicationSpawnDaemon
                struct SpawnDaemonHeader {
                    s32 mode;
                    u32 pad;
                    u64 param;
                    s32 args_len;
                } hdr{};
                if (!ReadIn(in_data, 0, hdr)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const std::string str1 = ReadInString(in_data, 1);
                const std::string str2 = ReadInString(in_data, 2);
                auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
                std::string exe_path;
                for (const auto& candidate : {str1, str2}) {
                    if (!candidate.empty() &&
                        ((candidate.front() == '/' && mnt->Exists(candidate)) ||
                         std::filesystem::exists(candidate))) {
                        exe_path = candidate;
                        break;
                    }
                }
                if (exe_path.empty()) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOENT);
                }
                std::vector<std::string> args;
                if (in_data.size() > 3) {
                    const u64 argv_bytes = std::min<u64>(
                        in_data[3].size, hdr.args_len > 0 ? static_cast<u64>(hdr.args_len) : 0);
                    args = UnpackNulStrings(in_data[3].data, argv_bytes);
                }
                static std::atomic<s32> s_next_daemon_app_id{0x60000002};
                const s32 daemon_app_id = s_next_daemon_app_id.fetch_add(1);
                s32 child_pid = 0;
                const s32 spawn_ret = SpawnGuestProcess(
                    exe_path, args, daemon_app_id, ORBIS_KERNEL_PROCESS_TYPE_SYSTEM, &child_pid);
                if (spawn_ret != ORBIS_OK) {
                    return SetOpRet(out_op_ret, spawn_ret);
                }
                WriteOut(out_buf, 0, daemon_app_id);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa120009: { // sceApplicationGetShellCoreAppId
                return SetOpRet(out_op_ret, WriteOut(out_buf, 0, Core::PrimaryProc().app_id)
                                                ? ORBIS_OK
                                                : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa12000a:   // sceApplicationSetApplicationFocus
            case 0xaa12000e:   // sceApplicationSuspend
            case 0xaa12000f: { // sceApplicationResume
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return SetOpRet(out_op_ret, Core::FindProcByAppId(app_id)
                                                ? ORBIS_OK
                                                : ORBIS_KERNEL_ERROR_ESRCH);
            }
            case 0xaa12000c: { // sceApplicationKill
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                if (proc->pid != Core::PrimaryProc().pid) {
                    Core::MarkProcExited(proc->pid, -9);
                    CleanupProcessIpmi(proc->pid);
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa120010: { // sceSysCoreGetEventCount
                const s32 count = 0;
                return SetOpRet(out_op_ret,
                                WriteOut(out_buf, 0, count) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa120012: // sceApplicationInitializeForShellCore handshake
                return SetOpRet(out_op_ret, ORBIS_OK);
            default:
                LOG_WARNING(Lib_Kernel,
                            "IPMI SceSysCoreApp2 unhandled method={:#x} (in={}, out={})", method_id,
                            in_data.size(), out_buf.size());
                return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });

    RegisterIpmiServiceHandler(
        "SceMbusIpc",
        [](u32 method_id, std::span<const IpmiDataInfo> in_data, std::span<IpmiBufferInfo> out_buf,
           s32* out_op_ret) -> s32 {
            switch (method_id) {
            case 0xce110028: { // sceMbusGetDeviceInfoByCondition_
                if (out_buf.size() < 3) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                out_buf[0].out_size = 0;
                const u32 zero = 0;
                WriteOut(out_buf, 1, zero);
                WriteOut(out_buf, 2, zero);
                return SetOpRet(out_op_ret, 0);
            }
            case 0xce110029: { // PollEvents
                if (out_buf.empty()) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                out_buf[0].out_size = 0;
                return SetOpRet(out_op_ret, 0);
            }
            case 0xce11002a: { // RegisterEventObserver
                s32 pid = 0;
                if (!ReadIn(in_data, 0, pid)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_event_observers[pid] = true;
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            default:
                LOG_WARNING(Lib_Kernel, "IPMI SceMbusIpc unhandled method={:#x} (in={}, out={})",
                            method_id, in_data.size(), out_buf.size());
                return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });

    RegisterIpmiServiceHandler(
        "SceSystemLoggerService",
        [](u32 method_id, std::span<const IpmiDataInfo> in_data, std::span<IpmiBufferInfo> out_buf,
           s32* out_op_ret) -> s32 {
            switch (method_id) {
            case 0x03299000: { // sceSystemLoggerSetLogData
                if (in_data.size() < 3 || out_buf.empty()) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const u32 result = 0;
                WriteOut(out_buf, 0, result);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            default:
                LOG_WARNING(Lib_Kernel,
                            "IPMI SceSystemLoggerService unhandled method={:#x} (in={}, out={})",
                            method_id, in_data.size(), out_buf.size());
                return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });
}

} // namespace Libraries::Kernel
