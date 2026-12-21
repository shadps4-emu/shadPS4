// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <deque>
#include <filesystem>
#include <memory>
#include <mutex>
#include <unordered_map>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/system/userservice.h"
#include "input/controller.h"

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
    u32* timeout_us;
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

struct IpmiInvokeAsyncArgs {
    u32 method_id;
    u32 evf_index;
    u64 evf_bits;
    u32 num_in;
    u32 pad;
    const IpmiDataInfo* in_data;
    u32* out_handle;
    u32 mode;
    u32 pad2;
};
static_assert(sizeof(IpmiInvokeAsyncArgs) == 0x30);

struct IpmiAsyncRespondArgs {
    u32 method_id;
    u32 handle;
    s32 op_ret;
    u32 num_out;
    const IpmiDataInfo* out_data;
    u32 mode;
    u32 pad;
};
static_assert(sizeof(IpmiAsyncRespondArgs) == 0x20);

struct IpmiTryGetResultArgs {
    u32 method_id;
    u32 handle;
    s32* out_op_ret;
    u32 num_out;
    u32 pad;
    IpmiBufferInfo* out_buf;
    u32 mode;
    u32 pad2;
};
static_assert(sizeof(IpmiTryGetResultArgs) == 0x28);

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

struct IpmiReceivePacketArgs {
    void* buf;
    u64 buf_size;
    void* out_info;
    u64 try_flag;
};

struct IpmiPacketInfo {
    u64 reserved;
    u32 packet_type;
    u32 session_kid;
    void* event_handler;
};

struct IpmiShutdownArgs {
    u32 flags;
    u32 pad;
    u64 arg1;
    u64 arg2;
};

struct IpmiSyncRespondArgs {
    s32 op_ret;
    u32 num_out;
    const IpmiBufferInfo* out_buf;
    u32 mode;
};

struct IpmiPendingRequest {
    u32 type{};
    u32 session_kid{};
    s32 client_pid{};
    std::vector<u8> packet_bytes;
    std::vector<IpmiBufferInfo> client_out_bufs;
    std::shared_ptr<struct IpmiServer> server;
    std::shared_ptr<struct IpmiClient> client;
    std::shared_ptr<struct IpmiSession> session;
    std::mutex mutex;
    std::condition_variable cv;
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
    void* event_handler{};
    bool copy_out_in{false};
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
    std::array<u8, 0x150> kernel_config{};
    bool has_config{false};
    std::shared_ptr<IpmiServer> server;
    std::shared_ptr<IpmiSession> session;
    IpmiSyncMethodHandler hle_handler;
    bool connected{false};
    std::mutex mutex;
    std::condition_variable ev_cv;
    u64 event_flags[8]{};
    std::deque<IpmiMsg> msg_queue;
};

struct IpmiAsyncResult {
    u32 handle{};
    u32 evf_index{0xffffffffU};
    u64 evf_bits{0};
    bool completed{false};
    s32 op_ret{0};
    std::vector<std::vector<u8>> out_data;
};

struct IpmiSession {
    u32 kid{};
    void* user_impl{};
    void* user_data{};
    s32 client_pid{};
    std::weak_ptr<IpmiServer> server;
    std::weak_ptr<IpmiClient> client;
    std::deque<std::shared_ptr<IpmiPendingRequest>> pending_syncs;
    u32 next_async_handle{1};
    std::unordered_map<u32, IpmiAsyncResult> async_results;
};

std::mutex g_ipmi_mutex;
std::condition_variable g_ipmi_server_reg_cv;
u32 g_next_kid = 1;
std::unordered_map<std::string, std::shared_ptr<IpmiServer>> g_servers_by_name;
std::unordered_map<std::string, IpmiSyncMethodHandler> g_hle_handlers;
std::unordered_map<u32, std::shared_ptr<IpmiServer>> g_servers;
std::unordered_map<u32, std::shared_ptr<IpmiClient>> g_clients;
std::unordered_map<u32, std::shared_ptr<IpmiSession>> g_sessions;
std::unordered_map<u32, std::shared_ptr<IpmiPendingRequest>> g_pending_connects;
thread_local std::weak_ptr<IpmiPendingRequest> t_dispatch_connect;
thread_local std::weak_ptr<IpmiSession> t_last_created_session;

u32 AllocKidLocked() {
    while (g_next_kid == 0 || g_servers.contains(g_next_kid) || g_clients.contains(g_next_kid) ||
           g_sessions.contains(g_next_kid) || g_pending_connects.contains(g_next_kid)) {
        ++g_next_kid;
        if (g_next_kid >= 0x40000000U) {
            g_next_kid = 1;
        }
    }
    return g_next_kid++;
}

void CancelPendingRequest(const std::shared_ptr<IpmiPendingRequest>& req, s32 err) {
    if (!req) {
        return;
    }
    {
        std::scoped_lock lk{req->mutex};
        req->status = err;
        req->op_ret = err;
        req->completed = true;
    }
    req->cv.notify_all();
}

void ShutdownServer(const std::shared_ptr<IpmiServer>& srv) {
    std::deque<std::shared_ptr<IpmiPendingRequest>> cancelled;
    {
        std::scoped_lock slk{srv->mutex};
        srv->shutdown = true;
        cancelled.swap(srv->pending_packets);
    }
    srv->cv.notify_all();
    for (const auto& req : cancelled) {
        CancelPendingRequest(req, ORBIS_KERNEL_ERROR_ESRCH);
    }
}

void BuildSyncPacket(const IpmiServer& srv, const IpmiSession& sess, s32 client_pid,
                     const IpmiInvokeSyncArgs& req, std::shared_ptr<IpmiPendingRequest>& pkt) {
    const bool legacy_void = (req.flags == 0 && req.num_in == 1 && req.num_out == 1);
    const u32 base_type = legacy_void ? 0x51U : 0x41U;
    pkt->type = srv.copy_out_in ? (base_type | 0x8000U) : base_type;
    pkt->session_kid = sess.kid;

    auto append_pod = [&](const auto& val) {
        const auto* p = reinterpret_cast<const u8*>(&val);
        pkt->packet_bytes.insert(pkt->packet_bytes.end(), p, p + sizeof(val));
    };

    const u64 sess_ptr = reinterpret_cast<u64>(sess.user_impl);
    append_pod(sess_ptr);
    append_pod(static_cast<u32>(client_pid));
    append_pod(req.method_id);
    append_pod(req.num_in);
    append_pod(req.num_out);

    for (u32 i = 0; i < req.num_in; ++i) {
        const u32 sz = (req.in_data != nullptr && req.in_data[i].data != nullptr)
                           ? static_cast<u32>(req.in_data[i].size)
                           : 0U;
        append_pod(sz);
        if (sz > 0) {
            const auto* src = static_cast<const u8*>(req.in_data[i].data);
            pkt->packet_bytes.insert(pkt->packet_bytes.end(), src, src + sz);
        }
    }

    for (u32 i = 0; i < req.num_out; ++i) {
        const IpmiBufferInfo info = req.out_buf != nullptr ? req.out_buf[i] : IpmiBufferInfo{};
        pkt->client_out_bufs.push_back(info);
        const u32 cap = static_cast<u32>(info.capacity);
        append_pod(cap);
    }
    if (srv.copy_out_in) {
        for (const auto& info : pkt->client_out_bufs) {
            const size_t cap = static_cast<size_t>(info.capacity);
            if (cap == 0) {
                continue;
            }
            if (info.data != nullptr) {
                const auto* src = static_cast<const u8*>(info.data);
                pkt->packet_bytes.insert(pkt->packet_bytes.end(), src, src + cap);
            } else {
                pkt->packet_bytes.resize(pkt->packet_bytes.size() + cap, 0);
            }
        }
    }
}

void BuildAsyncPacket(const IpmiSession& sess, const IpmiInvokeAsyncArgs& req, u32 handle,
                      std::shared_ptr<IpmiPendingRequest>& pkt) {
    pkt->type = (req.mode == 0 && req.num_in == 1) ? 0x53U : 0x43U;
    pkt->session_kid = sess.kid;

    auto append_pod = [&](const auto& val) {
        const auto* p = reinterpret_cast<const u8*>(&val);
        pkt->packet_bytes.insert(pkt->packet_bytes.end(), p, p + sizeof(val));
    };

    const u64 sess_ptr = reinterpret_cast<u64>(sess.user_impl);
    append_pod(sess_ptr);
    append_pod(req.method_id);
    append_pod(handle);
    append_pod(req.num_in);

    for (u32 i = 0; i < req.num_in; ++i) {
        const u32 sz = (req.in_data != nullptr && req.in_data[i].data != nullptr)
                           ? static_cast<u32>(req.in_data[i].size)
                           : 0U;
        append_pod(sz);
        if (sz > 0) {
            const auto* src = static_cast<const u8*>(req.in_data[i].data);
            pkt->packet_bytes.insert(pkt->packet_bytes.end(), src, src + sz);
        }
    }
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
            u64 cfg_size = 0;
            std::memcpy(&cfg_size, req->config, sizeof(cfg_size));
            // ServerKernelConfig: +0x18 multi_thread, +0x1c copy_out_in, +0x28 user_data, +0x30
            // event_handler.
            const auto* cfg_bytes = static_cast<const u8*>(req->config);
            if (cfg_size >= 0x38) {
                u32 copy_flag = 0;
                std::memcpy(&copy_flag, cfg_bytes + 0x1c, sizeof(copy_flag));
                srv->copy_out_in = (copy_flag != 0);
                std::memcpy(&srv->user_data, cfg_bytes + 0x28, sizeof(void*));
                std::memcpy(&srv->event_handler, cfg_bytes + 0x30, sizeof(void*));
            }
        }
        g_servers.emplace(srv->kid, srv);
        g_servers_by_name.emplace(srv->name, srv);
        g_ipmi_server_reg_cv.notify_all();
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
        ShutdownServer(srv);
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
            u64 cfg_size = 0;
            std::memcpy(&cfg_size, req->config, sizeof(cfg_size));
            if (cfg_size >= cli->kernel_config.size()) {
                std::memcpy(cli->kernel_config.data(), req->config, cli->kernel_config.size());
                cli->has_config = true;
            }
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
        if (const auto pending = t_dispatch_connect.lock()) {
            sess->server = pending->server;
            sess->client = pending->client;
            sess->client_pid = pending->client_pid;
        } else {
            sess->client_pid = Core::CurProc().pid;
        }
        sess->user_impl = req->user_impl;
        if (req->config != nullptr) {
            sess->user_data = reinterpret_cast<void*>(req->config[1]);
        }
        g_sessions.emplace(sess->kid, sess);
        t_last_created_session = sess;
        *out_ret = static_cast<s32>(sess->kid);
        return 0;
    }
    case 0x005: { // Destroy session
        std::shared_ptr<IpmiSession> sess;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_sessions.find(kid);
            if (it == g_sessions.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            sess = std::move(it->second);
            g_sessions.erase(it);
        }
        for (const auto& sync : sess->pending_syncs) {
            CancelPendingRequest(sync, ORBIS_KERNEL_ERROR_ESRCH);
        }
        *out_ret = 0;
        return 0;
    }
    case 0x201: { // Server receivePacket
        if (args == nullptr || args_size < sizeof(IpmiReceivePacketArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiReceivePacketArgs*>(args);
        if (req->out_info == nullptr) {
            return SetPosixErr(POSIX_EFAULT);
        }
        std::shared_ptr<IpmiServer> srv;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_servers.find(kid);
            if (it == g_servers.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            srv = it->second;
        }
        std::shared_ptr<IpmiPendingRequest> pkt;
        {
            std::unique_lock slk{srv->mutex};
            if (req->try_flag != 0) {
                if (srv->shutdown) {
                    *out_ret = ORBIS_KERNEL_ERROR_EINTR;
                    return 0;
                }
                if (srv->pending_packets.empty()) {
                    return SetPosixErr(POSIX_EAGAIN);
                }
            } else {
                ScopedSafeSuspend safe_suspend;
                srv->cv.wait(slk, [&] { return srv->shutdown || !srv->pending_packets.empty(); });
                if (srv->shutdown && srv->pending_packets.empty()) {
                    *out_ret = ORBIS_KERNEL_ERROR_EINTR;
                    return 0;
                }
            }
            pkt = std::move(srv->pending_packets.front());
            srv->pending_packets.pop_front();
        }
        if (pkt->type == 1) {
            t_dispatch_connect = pkt;
        }
        if (pkt->packet_bytes.size() > req->buf_size ||
            (!pkt->packet_bytes.empty() && req->buf == nullptr)) {
            CancelPendingRequest(pkt, ORBIS_KERNEL_ERROR_ENOMEM);
            return SetPosixErr(POSIX_ENOMEM);
        }
        if (!pkt->packet_bytes.empty()) {
            std::memcpy(req->buf, pkt->packet_bytes.data(), pkt->packet_bytes.size());
        }
        IpmiPacketInfo info{};
        info.reserved = pkt->packet_bytes.size();
        info.packet_type = pkt->type;
        info.session_kid = pkt->session_kid;
        info.event_handler = srv->event_handler;
        std::memcpy(req->out_info, &info, sizeof(info));
        *out_ret = 0;
        return 0;
    }
    case 0x202: { // Server shutdownDispatcher
        std::shared_ptr<IpmiServer> srv;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_servers.find(kid);
            if (it == g_servers.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            srv = it->second;
        }
        ShutdownServer(srv);
        *out_ret = 0;
        return 0;
    }
    case 0x212: { // Server finish CreateSession
        if (args == nullptr || args_size < sizeof(s32)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const s32 status = *static_cast<const s32*>(args);
        std::shared_ptr<IpmiPendingRequest> pending;
        std::shared_ptr<IpmiSession> sess;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_pending_connects.find(kid);
            if (it == g_pending_connects.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            pending = std::move(it->second);
            g_pending_connects.erase(it);
            if (status == 0) {
                sess = t_last_created_session.lock();
                if (sess) {
                    sess->server = pending->server;
                    sess->client = pending->client;
                    sess->client_pid = pending->client_pid;
                }
            }
            t_last_created_session.reset();
            t_dispatch_connect.reset();
        }
        {
            std::scoped_lock plk{pending->mutex};
            pending->session = std::move(sess);
            pending->status = status;
            pending->completed = true;
        }
        pending->cv.notify_all();
        *out_ret = 0;
        return 0;
    }
    case 0x222:   // Server ack SessionKilled
    case 0x444: { // Server finish sync method dispatch
        *out_ret = 0;
        return 0;
    }
    case 0x232: { // Session respondToSyncMethodRequest
        if (args == nullptr || args_size < sizeof(IpmiSyncRespondArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiSyncRespondArgs*>(args);
        std::shared_ptr<IpmiPendingRequest> sync;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_sessions.find(kid);
            if (it == g_sessions.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            if (!it->second->pending_syncs.empty()) {
                sync = std::move(it->second->pending_syncs.front());
                it->second->pending_syncs.pop_front();
            }
        }
        if (sync) {
            for (u32 i = 0; i < req->num_out && i < sync->client_out_bufs.size(); ++i) {
                auto& dst = sync->client_out_bufs[i];
                const auto& src = req->out_buf[i];
                const u64 copy_size = std::min<u64>(src.out_size, dst.capacity);
                if (copy_size > 0 && dst.data != nullptr && src.data != nullptr) {
                    std::memcpy(dst.data, src.data, copy_size);
                }
                dst.out_size = copy_size;
            }
            {
                std::scoped_lock slk{sync->mutex};
                sync->op_ret = req->op_ret;
                sync->completed = true;
            }
            sync->cv.notify_all();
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
        bool timed_out = false;
        {
            std::unique_lock lk{g_ipmi_mutex};
            const auto cit = g_clients.find(kid);
            if (cit == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = cit->second;
            auto find_target = [&]() -> bool {
                if (const auto* cur_proc = Core::TryCurProc();
                    cur_proc != nullptr && cur_proc->terminating.load(std::memory_order_acquire)) {
                    return true;
                }
                if (const auto sit = g_servers_by_name.find(cli->service_name);
                    sit != g_servers_by_name.end()) {
                    srv = sit->second;
                    return true;
                }
                if (const auto hit = g_hle_handlers.find(cli->service_name);
                    hit != g_hle_handlers.end()) {
                    hle = hit->second;
                    return true;
                }
                return false;
            };
            if (!find_target()) {
                ScopedSafeSuspend safe_suspend;
                if (req->timeout_us == nullptr) {
                    g_ipmi_server_reg_cv.wait(lk, find_target);
                } else if (*req->timeout_us > 0) {
                    const auto wait_dur = std::chrono::microseconds(*req->timeout_us);
                    const auto start = std::chrono::steady_clock::now();
                    if (!g_ipmi_server_reg_cv.wait_for(lk, wait_dur, find_target)) {
                        *req->timeout_us = 0;
                        timed_out = true;
                    } else {
                        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - start);
                        const auto rem = (elapsed < wait_dur) ? (wait_dur - elapsed).count() : 0;
                        *req->timeout_us = static_cast<u32>(rem);
                    }
                }
            }
        }
        if (timed_out) {
            LOG_WARNING(Lib_Kernel, "IPMI connect timed out waiting for service '{}'",
                        cli->service_name);
            return SetPosixErr(POSIX_ETIMEDOUT);
        }
        if (!srv && !hle) {
            LOG_WARNING(Lib_Kernel, "IPMI connect failed: service '{}' not registered",
                        cli->service_name);
            return SetPosixErr(POSIX_ENOENT);
        }
        std::shared_ptr<IpmiSession> sess;
        if (srv) {
            auto pending = std::make_shared<IpmiPendingRequest>();
            const u32 ud_size = (req->user_data != nullptr && req->user_data_size > 0)
                                    ? static_cast<u32>(req->user_data_size)
                                    : 0U;
            pending->type = 1;
            pending->client_pid = Core::CurProc().pid;
            pending->server = srv;
            pending->client = cli;
            pending->packet_bytes.assign(0x154 + ud_size, 0);
            // SessionImpl::Config expected by libSceIpmi ServerImpl for packet type 1.
            std::memcpy(pending->packet_bytes.data(), &pending->client_pid, sizeof(s32));
            if (cli->has_config) {
                std::memcpy(pending->packet_bytes.data() + 0x08, cli->kernel_config.data() + 0x08,
                            0x38);
                u32 num_msg_queue = 0;
                std::memcpy(&num_msg_queue, cli->kernel_config.data() + 0x140,
                            sizeof(num_msg_queue));
                const u32 capped_nq = std::min<u32>(num_msg_queue, 31U);
                std::memcpy(pending->packet_bytes.data() + 0x40, &capped_nq, sizeof(capped_nq));
                if (capped_nq > 0) {
                    std::memcpy(pending->packet_bytes.data() + 0x48,
                                cli->kernel_config.data() + 0x40,
                                static_cast<u64>(capped_nq) * sizeof(u64));
                }
            }
            std::memcpy(pending->packet_bytes.data() + 0x150, &ud_size, sizeof(ud_size));
            if (ud_size > 0) {
                std::memcpy(pending->packet_bytes.data() + 0x154, req->user_data, ud_size);
            }
            {
                std::scoped_lock lk{g_ipmi_mutex};
                pending->session_kid = AllocKidLocked();
                g_pending_connects.emplace(pending->session_kid, pending);
            }
            {
                std::scoped_lock slk{srv->mutex};
                if (srv->shutdown) {
                    std::scoped_lock lk{g_ipmi_mutex};
                    g_pending_connects.erase(pending->session_kid);
                    return SetPosixErr(POSIX_ENOENT);
                }
                srv->pending_packets.push_back(pending);
            }
            srv->cv.notify_one();
            {
                std::unique_lock plk{pending->mutex};
                ScopedSafeSuspend safe_suspend;
                pending->cv.wait(plk, [&] { return pending->completed; });
            }
            if (pending->status != 0 || !pending->session) {
                if (req->out_status != nullptr) {
                    *req->out_status = pending->status;
                }
                *out_ret = pending->status != 0 ? pending->status : ORBIS_KERNEL_ERROR_ECONNREFUSED;
                return 0;
            }
            sess = std::move(pending->session);
        }
        {
            std::scoped_lock clk{cli->mutex};
            cli->server = srv;
            cli->session = std::move(sess);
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
        std::shared_ptr<IpmiServer> srv;
        std::shared_ptr<IpmiSession> sess;
        {
            std::scoped_lock clk{cli->mutex};
            srv = std::move(cli->server);
            sess = std::move(cli->session);
            cli->connected = false;
            cli->hle_handler = nullptr;
        }
        if (srv && sess) {
            auto pkt = std::make_shared<IpmiPendingRequest>();
            pkt->type = 3;
            pkt->session_kid = sess->kid;
            const u64 sess_ptr = reinterpret_cast<u64>(sess->user_impl);
            pkt->packet_bytes.resize(sizeof(sess_ptr));
            std::memcpy(pkt->packet_bytes.data(), &sess_ptr, sizeof(sess_ptr));
            {
                std::scoped_lock slk{srv->mutex};
                if (!srv->shutdown) {
                    srv->pending_packets.push_back(std::move(pkt));
                    srv->cv.notify_one();
                }
            }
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
        std::shared_ptr<IpmiServer> srv;
        std::shared_ptr<IpmiSession> sess;
        {
            std::scoped_lock clk{cli->mutex};
            srv = cli->server;
            sess = cli->session;
        }
        if (srv && sess) {
            auto sync = std::make_shared<IpmiPendingRequest>();
            BuildSyncPacket(*srv, *sess, Core::CurProc().pid, *req, sync);
            {
                std::scoped_lock lk{g_ipmi_mutex};
                sess->pending_syncs.push_back(sync);
            }
            {
                std::scoped_lock slk{srv->mutex};
                if (srv->shutdown) {
                    std::scoped_lock lk{g_ipmi_mutex};
                    std::erase(sess->pending_syncs, sync);
                    return SetPosixErr(POSIX_ESRCH);
                }
                srv->pending_packets.push_back(sync);
            }
            srv->cv.notify_one();
            {
                std::unique_lock slk{sync->mutex};
                ScopedSafeSuspend safe_suspend;
                sync->cv.wait(slk,
                              [&] { return sync->completed || IsCurrentProcessTerminating(); });
            }
            if (IsCurrentProcessTerminating()) {
                cli.reset();
                srv.reset();
                sess.reset();
                sync.reset();
                PthreadTestCancel();
            }
            if (req->out_buf != nullptr) {
                for (u32 i = 0; i < req->num_out && i < sync->client_out_bufs.size(); ++i) {
                    req->out_buf[i].out_size = sync->client_out_bufs[i].out_size;
                }
            }
            if (req->out_op_ret != nullptr) {
                *req->out_op_ret = sync->op_ret;
            }
            *out_ret = 0;
            return 0;
        }
        LOG_WARNING(Lib_Kernel, "IPMI invokeSyncMethod({}, {:#x}) has no handler",
                    cli->service_name, req->method_id);
        return SetPosixErr(POSIX_ENOSYS);
    }
    case 0x241: { // Client invokeAsyncMethod
        if (args == nullptr || args_size < sizeof(IpmiInvokeAsyncArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiInvokeAsyncArgs*>(args);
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
        std::shared_ptr<IpmiServer> srv;
        std::shared_ptr<IpmiSession> sess;
        {
            std::scoped_lock clk{cli->mutex};
            srv = cli->server;
            sess = cli->session;
        }
        if (srv && sess) {
            u32 handle = 0;
            {
                std::scoped_lock lk{g_ipmi_mutex};
                handle = sess->next_async_handle++;
                sess->async_results.emplace(handle,
                                            IpmiAsyncResult{handle, req->evf_index, req->evf_bits});
            }
            auto pkt = std::make_shared<IpmiPendingRequest>();
            BuildAsyncPacket(*sess, *req, handle, pkt);
            {
                std::scoped_lock slk{srv->mutex};
                if (srv->shutdown) {
                    std::scoped_lock lk{g_ipmi_mutex};
                    sess->async_results.erase(handle);
                    return SetPosixErr(POSIX_ESRCH);
                }
                srv->pending_packets.push_back(pkt);
            }
            srv->cv.notify_one();
            if (req->out_handle != nullptr) {
                *req->out_handle = handle;
            }
            *out_ret = 0;
            return 0;
        }
        LOG_WARNING(Lib_Kernel, "IPMI invokeAsyncMethod({}, {:#x}) has no guest server",
                    cli->service_name, req->method_id);
        return SetPosixErr(POSIX_ENOSYS);
    }
    case 0x242: { // Session respondToAsyncMethodRequest
        if (args == nullptr || args_size < sizeof(IpmiAsyncRespondArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiAsyncRespondArgs*>(args);
        std::shared_ptr<IpmiClient> cli;
        u32 evf_index = 0xffffffffU;
        u64 evf_bits = 0;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto sit = g_sessions.find(kid);
            if (sit == g_sessions.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            auto& sess = *sit->second;
            const auto ait = sess.async_results.find(req->handle);
            if (ait == sess.async_results.end()) {
                return SetPosixErr(POSIX_EINVAL);
            }
            auto& res = ait->second;
            res.op_ret = req->op_ret;
            res.out_data.resize(req->num_out);
            for (u32 i = 0; i < req->num_out; ++i) {
                if (req->out_data != nullptr && req->out_data[i].data != nullptr &&
                    req->out_data[i].size > 0) {
                    const auto* bytes = static_cast<const u8*>(req->out_data[i].data);
                    res.out_data[i].assign(bytes, bytes + req->out_data[i].size);
                }
            }
            res.completed = true;
            evf_index = res.evf_index;
            evf_bits = res.evf_bits;
            cli = sess.client.lock();
        }
        if (cli && evf_index < 8 && evf_bits != 0) {
            {
                std::scoped_lock clk{cli->mutex};
                cli->event_flags[evf_index] |= evf_bits;
            }
            cli->ev_cv.notify_all();
        }
        *out_ret = 0;
        return 0;
    }
    case 0x243: { // Client tryGetResult
        if (args == nullptr || args_size < sizeof(IpmiTryGetResultArgs)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        const auto* req = static_cast<const IpmiTryGetResultArgs*>(args);
        std::shared_ptr<IpmiClient> cli;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto it = g_clients.find(kid);
            if (it == g_clients.end()) {
                return SetPosixErr(POSIX_ESRCH);
            }
            cli = it->second;
        }
        std::shared_ptr<IpmiSession> sess;
        {
            std::scoped_lock clk{cli->mutex};
            if (!cli->connected || !cli->session) {
                return SetPosixErr(POSIX_ENOTCONN);
            }
            sess = cli->session;
        }
        IpmiAsyncResult res;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            const auto ait = sess->async_results.find(req->handle);
            if (ait == sess->async_results.end()) {
                return SetPosixErr(POSIX_EINVAL);
            }
            if (!ait->second.completed) {
                return SetPosixErr(POSIX_EAGAIN);
            }
            res = std::move(ait->second);
            sess->async_results.erase(ait);
        }
        if (req->out_op_ret != nullptr) {
            *req->out_op_ret = res.op_ret;
        }
        if (req->out_buf != nullptr) {
            for (u32 i = 0; i < req->num_out; ++i) {
                auto& dst = req->out_buf[i];
                if (i < res.out_data.size()) {
                    const u64 copy_size = std::min<u64>(res.out_data[i].size(), dst.capacity);
                    if (copy_size > 0 && dst.data != nullptr) {
                        std::memcpy(dst.data, res.out_data[i].data(), copy_size);
                    }
                    dst.out_size = copy_size;
                } else {
                    dst.out_size = 0;
                }
            }
        }
        *out_ret = 0;
        return 0;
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
        if (args == nullptr || args_size < sizeof(s32*)) {
            return SetPosixErr(POSIX_EINVAL);
        }
        **static_cast<s32**>(args) = 1;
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
        // WaitMode bits match ORBIS_KERNEL_EVF_WAITMODE_* (AND = 0x01, OR = 0x02).
        const bool matched =
            (req->mode & 2u) != 0 ? ((cur & req->bits) != 0) : ((cur & req->bits) == req->bits);
        if (!matched) {
            return SetPosixErr(POSIX_EBUSY);
        }
        if ((req->mode & 0x10u) != 0) {
            cli->event_flags[req->index] = 0;
        } else if ((req->mode & 0x20u) != 0) {
            cli->event_flags[req->index] &= ~req->bits;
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
            return (req->mode & 2u) != 0 ? ((cur & req->bits) != 0)
                                         : ((cur & req->bits) == req->bits);
        };
        std::unique_lock clk{cli->mutex};
        auto ready = [&] {
            return !cli->connected || IsCurrentProcessTerminating() ||
                   evf_matched(cli->event_flags[req->index]);
        };
        {
            ScopedSafeSuspend safe_suspend;
            if (req->timeout_us != nullptr) {
                cli->ev_cv.wait_for(clk, std::chrono::microseconds(*req->timeout_us), ready);
            } else {
                cli->ev_cv.wait(clk, ready);
            }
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
        if (IsCurrentProcessTerminating()) {
            clk.unlock();
            cli.reset();
            PthreadTestCancel();
            return SetPosixErr(POSIX_EINTR);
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
                return !cli->connected || IsCurrentProcessTerminating() ||
                       find_msg() != cli->msg_queue.end();
            };
            ScopedSafeSuspend safe_suspend;
            if (timeout_us != nullptr) {
                cli->ev_cv.wait_for(clk, std::chrono::microseconds(*timeout_us),
                                    has_msg_or_disconnected);
            } else {
                cli->ev_cv.wait(clk, has_msg_or_disconnected);
            }
        }
        const auto it = find_msg();
        if (it == cli->msg_queue.end()) {
            if (blocking && IsCurrentProcessTerminating()) {
                clk.unlock();
                cli.reset();
                PthreadTestCancel();
                return SetPosixErr(POSIX_EINTR);
            }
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
std::unordered_map<s32, u32> g_mbus_scratch_event_masks;
std::unordered_map<u64, s32> g_mbus_device_users;
std::unordered_map<u64, u32> g_mbus_device_scratch;
u32 g_mbus_auto_login_mode = 0;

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

void BroadcastMbusEvent(u32 event_id, u64 device_id, s32 bus_type, s32 device_type, s32 user_id) {
    std::array<u8, 0x30> ev{};
    std::memcpy(ev.data() + 0x00, &event_id, sizeof(event_id));
    std::memcpy(ev.data() + 0x08, &device_id, sizeof(device_id));
    std::memcpy(ev.data() + 0x10, &bus_type, sizeof(bus_type));
    std::memcpy(ev.data() + 0x14, &device_type, sizeof(device_type));
    std::memcpy(ev.data() + 0x1c, &user_id, sizeof(user_id));

    std::vector<std::shared_ptr<IpmiClient>> targets;
    {
        std::scoped_lock lk{g_ipmi_mutex};
        for (const auto& [_, cli] : g_clients) {
            if (cli && cli->connected && cli->service_name == "SceMbusIpc") {
                targets.push_back(cli);
            }
        }
    }
    for (const auto& cli : targets) {
        {
            std::scoped_lock clk{cli->mutex};
            cli->msg_queue.push_back(IpmiMsg{1U, {ev.begin(), ev.end()}});
        }
        cli->ev_cv.notify_all();
    }
}

s32 LookupCanvasByPid(s32 pid, u16 index, std::span<IpmiBufferInfo> out_buf) {
    std::scoped_lock lk{g_syscore_canvas_mutex};
    const auto it = g_syscore_canvas_handles.find(CanvasKey(pid, index));
    if (it == g_syscore_canvas_handles.end()) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    return WriteOut(out_buf, 0, it->second) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}

void TeardownProcessIpmi(s32 pid, bool remove_entries) {
    std::vector<std::shared_ptr<IpmiServer>> closed_servers;
    std::vector<std::shared_ptr<IpmiClient>> closed_clients;
    std::vector<std::shared_ptr<IpmiSession>> closed_sessions;
    std::vector<std::shared_ptr<IpmiPendingRequest>> cancelled_connects;
    {
        std::scoped_lock lk{g_ipmi_mutex};
        for (auto it = g_servers.begin(); it != g_servers.end();) {
            if (it->second->owner_pid == pid) {
                closed_servers.push_back(it->second);
                if (remove_entries) {
                    g_servers_by_name.erase(it->second->name);
                    it = g_servers.erase(it);
                    continue;
                }
            }
            ++it;
        }
        for (auto it = g_clients.begin(); it != g_clients.end();) {
            if (it->second->owner_pid == pid) {
                closed_clients.push_back(it->second);
                if (remove_entries) {
                    it = g_clients.erase(it);
                    continue;
                }
            }
            ++it;
        }
        for (auto it = g_sessions.begin(); it != g_sessions.end();) {
            auto srv = it->second->server.lock();
            if (it->second->client_pid == pid || (srv && srv->owner_pid == pid)) {
                closed_sessions.push_back(it->second);
                if (remove_entries) {
                    it = g_sessions.erase(it);
                    continue;
                }
            }
            ++it;
        }
        for (auto it = g_pending_connects.begin(); it != g_pending_connects.end();) {
            if (it->second->client_pid == pid ||
                (it->second->server && it->second->server->owner_pid == pid)) {
                cancelled_connects.push_back(it->second);
                if (remove_entries) {
                    it = g_pending_connects.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
    for (auto& srv : closed_servers) {
        ShutdownServer(srv);
    }
    const s32 cancel_err = remove_entries ? ORBIS_KERNEL_ERROR_ESRCH : ORBIS_KERNEL_ERROR_EINTR;
    for (auto& sess : closed_sessions) {
        std::vector<std::shared_ptr<IpmiPendingRequest>> syncs;
        {
            std::scoped_lock lk{g_ipmi_mutex};
            syncs.assign(sess->pending_syncs.begin(), sess->pending_syncs.end());
        }
        for (const auto& sync : syncs) {
            CancelPendingRequest(sync, cancel_err);
        }
    }
    for (auto& pending : cancelled_connects) {
        CancelPendingRequest(pending, cancel_err);
    }
    for (auto& cli : closed_clients) {
        if (remove_entries) {
            std::scoped_lock clk{cli->mutex};
            cli->connected = false;
            cli->server.reset();
            cli->hle_handler = nullptr;
        }
        cli->ev_cv.notify_all();
    }
    if (remove_entries) {
        {
            std::scoped_lock lk{g_syscore_canvas_mutex};
            std::erase_if(g_syscore_canvas_handles,
                          [&](const auto& kv) { return static_cast<s32>(kv.first >> 16) == pid; });
        }
        {
            std::scoped_lock lk{g_mbus_mutex};
            g_mbus_event_observers.erase(pid);
            g_mbus_scratch_event_masks.erase(pid);
        }
    }
    g_ipmi_server_reg_cv.notify_all();
}

} // namespace

void WakeProcessIpmi(s32 pid) {
    TeardownProcessIpmi(pid, /*remove_entries=*/false);
}

void CleanupProcessIpmi(s32 pid) {
    TeardownProcessIpmi(pid, /*remove_entries=*/true);
}

void RegisterIpmi(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&ipmimgr_call>("Hk7iHmGxB18");

    static std::once_flag syscore_sema_once;
    std::call_once(syscore_sema_once, [] {
        u64 syscore_sema = 0;
        sceKernelCreateSema(&syscore_sema, "SceSysCoreEventSemaphore", 0x100, 0, 1024, nullptr);
    });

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
                const auto app_proc = Core::FindProcByAppId(hdr.app_id);
                const std::string_view sandbox_root =
                    app_proc ? std::string_view{app_proc->sandbox_root} : std::string_view{};
                // libSceSysCore.sprx @ 0xff0/0x1d40 passes an 8-byte pair defaulting to {-1, -1}.
                std::array<s32, 2> socket_info{-1, -1};
                if (in_data.size() > 3) {
                    ReadIn(in_data, 3, socket_info);
                }
                s32 child_socket_fd = -1;
                if (socket_info[1] >= 0) {
                    child_socket_fd = posix_dup(socket_info[1]);
                }
                const s32 process_type =
                    app_proc ? app_proc->process_type : ORBIS_KERNEL_PROCESS_TYPE_MINI_APP;
                const s32 spawn_ret = SpawnGuestProcess(path, args, hdr.app_id, process_type,
                                                        /*is_primary_process=*/false, &child_pid,
                                                        sandbox_root, child_socket_fd);
                if (spawn_ret != ORBIS_OK) {
                    if (child_socket_fd >= 0) {
                        posix_close(child_socket_fd);
                    }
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
                    TerminateChildProcess(*proc, -9);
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
                const auto proc = Core::FindProc(pid);
                if (!proc || proc->exited) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                const u32 is_primary = proc->is_primary_process ? 1U : 0U;
                WriteOut(out_buf, 0, is_primary);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110014: // sceApplicationNotifyVshReady
            case 0xaa110015: // sceApplicationNotifyVshMainOnStandby
            case 0xaa110023: // sceApplicationNotifyPhase
                return SetOpRet(out_op_ret, ORBIS_OK);
            case 0xaa11001c: { // sceApplicationGetProcs
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                struct SysCoreProcEntry {
                    s32 local_pid;
                    s32 pid;
                };
                struct SysCoreProcs {
                    u32 count;
                    std::array<SysCoreProcEntry, 16> entries;
                } procs{};
                static_assert(sizeof(procs) == 0x84);
                bool found_app = false;
                for (const auto& proc : Core::ListProcs()) {
                    if (!proc || proc->exited || proc->app_id != app_id) {
                        continue;
                    }
                    found_app = true;
                    if (procs.count < procs.entries.size()) {
                        procs.entries[procs.count++] = SysCoreProcEntry{proc->pid, proc->pid};
                    }
                }
                if (!found_app) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                return SetOpRet(out_op_ret,
                                WriteOut(out_buf, 0, procs) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa11001f: { // sceApplicationSwitchToBaseMode
                SetApplicationNeoMode(false);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110020: { // sceApplicationSwitchToNeoMode / sceApplicationSwitchToNeoMode2
                u32 flags = 0;
                ReadIn(in_data, 0, flags);
                return SetOpRet(out_op_ret, sceKernelSwitchToNeoMode(flags));
            }
            case 0xaa110022: { // sceApplicationSetMemoryPstate
                s32 pstate = 0;
                if (!ReadIn(in_data, 0, pstate)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110024: { // sceApplicationOnAllResourceReleased
                struct ReleaseHeader {
                    s32 app_id;
                    s32 reason;
                } header{};
                if (!ReadIn(in_data, 0, header)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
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
            case 0xaa120000: { // sceApplicationSpawnAndSetAllFocus / SpawnDaemon /
                               // SpawnCommonDialog
                struct SpawnHeader {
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
                const std::string str4 = ReadInString(in_data, 4);
                std::vector<std::string> args;
                if (in_data.size() > 3) {
                    const u64 argv_bytes = std::min<u64>(
                        in_data[3].size, hdr.args_len > 0 ? static_cast<u64>(hdr.args_len) : 0);
                    args = UnpackNulStrings(in_data[3].data, argv_bytes);
                }
                auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
                const auto is_regular_file = [&](const std::string& p) {
                    if (p.empty()) {
                        return false;
                    }
                    std::error_code ec;
                    if (p.front() == '/' && mnt->Exists(p)) {
                        return !mnt->IsDirectory(p);
                    }
                    return std::filesystem::is_regular_file(p, ec);
                };
                const auto is_dir = [&](const std::string& p) {
                    if (p.empty()) {
                        return false;
                    }
                    std::error_code ec;
                    if (p.front() == '/' && mnt->IsDirectory(p)) {
                        return true;
                    }
                    return std::filesystem::is_directory(p, ec);
                };

                std::string sandbox_root;
                std::string exe_path;
                const std::string arg0 = args.empty() ? std::string{} : args.front();
                const auto find_in_sandbox = [&](const std::string& root,
                                                 std::initializer_list<std::string_view> rels) {
                    sandbox_root = root;
                    while (sandbox_root.size() > 1 && sandbox_root.ends_with('/')) {
                        sandbox_root.pop_back();
                    }
                    for (const std::string_view candidate : rels) {
                        if (candidate.empty()) {
                            continue;
                        }
                        const std::string in_sandbox = candidate.front() == '/'
                                                           ? std::string(candidate)
                                                           : ("/" + std::string(candidate));
                        if (is_regular_file(sandbox_root + in_sandbox)) {
                            exe_path = in_sandbox;
                            return true;
                        }
                    }
                    return false;
                };
                if (is_dir(str2)) {
                    find_in_sandbox(str2, {str1, arg0, str4});
                } else if (is_dir(str1)) {
                    find_in_sandbox(str1, {str2, str4, arg0});
                }
                if (exe_path.empty()) {
                    for (const auto& candidate : {str1, str2, str4, arg0}) {
                        if (is_regular_file(candidate)) {
                            exe_path = candidate;
                            break;
                        }
                    }
                }
                if (exe_path.empty()) {
                    LOG_ERROR(Lib_Kernel,
                              "IPMI 0xaa120000 ENOENT: mode={}, str1='{}', str2='{}', str4='{}', "
                              "arg0='{}', argc={}",
                              hdr.mode, str1, str2, str4, arg0, args.size());
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOENT);
                }
                LOG_INFO(Lib_Kernel,
                         "IPMI 0xaa120000 spawn: mode={}, exe='{}', sandbox='{}', str2='{}', "
                         "str4='{}', argc={}",
                         hdr.mode, exe_path, sandbox_root, str2, str4, args.size());
                // libSceSysCore spawn modes: 0=BigApp, 1=MiniApp, 2/3=Daemon, 4/6/7=Dialog,
                // 5=ShellUI.
                const s32 process_type = (hdr.mode == 2 || hdr.mode == 3 || hdr.mode == 5)
                                             ? ORBIS_KERNEL_PROCESS_TYPE_SYSTEM
                                             : (hdr.mode == 0 ? ORBIS_KERNEL_PROCESS_TYPE_BIG_APP
                                                              : ORBIS_KERNEL_PROCESS_TYPE_MINI_APP);
                static std::atomic<s32> s_next_spawn_app_id{0x60000002};
                const s32 spawn_app_id = s_next_spawn_app_id.fetch_add(1);
                s32 child_pid = 0;
                const s32 spawn_ret =
                    SpawnGuestProcess(exe_path, args, spawn_app_id, process_type,
                                      /*is_primary_process=*/true, &child_pid, sandbox_root);
                if (spawn_ret != ORBIS_OK) {
                    return SetOpRet(out_op_ret, spawn_ret);
                }
                if (hdr.mode == 0 || hdr.mode == 1 || hdr.mode == 5) {
                    SetApplicationFocusAppId(spawn_app_id);
                    SetControllerFocusAppId(spawn_app_id);
                }
                WriteOut(out_buf, 0, spawn_app_id);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa120009: { // sceApplicationGetShellCoreAppId
                s32 shellcore_app_id = Core::PrimaryProc().app_id;
                for (const auto& proc : Core::ListProcs()) {
                    if (proc && !proc->exited && proc->process_name.ends_with("SceShellCore.elf")) {
                        shellcore_app_id = proc->app_id;
                        break;
                    }
                }
                return SetOpRet(out_op_ret, WriteOut(out_buf, 0, shellcore_app_id)
                                                ? ORBIS_OK
                                                : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa12000a: { // sceApplicationSetApplicationFocus
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc || proc->exited) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                SetApplicationFocusAppId(app_id);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa12000b: { // sceApplicationSetControllerFocus
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                // ShellCore clears controller focus before handing it to the next app.
                if (app_id == -1) {
                    SetControllerFocusAppId(app_id);
                    return SetOpRet(out_op_ret, ORBIS_OK);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc || proc->exited) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                SetControllerFocusAppId(app_id);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa12000e:   // sceApplicationSuspend
            case 0xaa12000f: { // sceApplicationResume
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                return SetOpRet(out_op_ret,
                                (proc && !proc->exited) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH);
            }
            case 0xaa12000c:   // sceApplicationKill
            case 0xaa12000d: { // sceApplicationBlockingKill2 / sceApplicationBlockingKill3
                s32 app_id = 0;
                if (!ReadIn(in_data, 0, app_id)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                bool found = false;
                for (const auto& proc : Core::ListProcs()) {
                    if (!proc || proc->app_id != app_id) {
                        continue;
                    }
                    const bool was_exited = proc->exited;
                    if (!was_exited) {
                        found = true;
                    }
                    if (proc->pid != Core::PrimaryProc().pid &&
                        (!was_exited || !proc->resources_cleaned.load(std::memory_order_acquire))) {
                        TerminateChildProcess(*proc, -9);
                    }
                }
                return SetOpRet(out_op_ret, found ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH);
            }
            case 0xaa120010: // sceSysCoreGetEventCount
                // The client reads the count from the operation result.
                return SetOpRet(out_op_ret, 0);
            case 0xaa120012: // sceApplicationInitializeForShellCore handshake
            case 0xaa120013: // sceApplicationSignalShellCoreHeartBeat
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
            constexpr u32 kDeviceInfoSize = 0x100;
            // Bus type 4/5 are RemotePlay/SharePlay in libScePsm; 1 is local USB.
            constexpr s32 kBusTypeUsb = 1;
            constexpr s32 kDeviceTypePad = 2;
            constexpr u16 kSonyVid = 0x054c;
            constexpr u16 kDs4Pid = 0x09cc;
            constexpr s32 kMbusErrNotFound = static_cast<s32>(0x809b0082);

            const auto resolve_device_user = [](u64 device_id, s32 ctrl_user_id) -> s32 {
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    if (const auto it = g_mbus_device_users.find(device_id);
                        it != g_mbus_device_users.end()) {
                        return it->second;
                    }
                }
                const bool system_user_service_lle =
                    Core::PrimaryProc().process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
                    std::filesystem::exists(EmulatorSettings.GetSysModulesDir() /
                                            "libSceUserService.sprx");
                if (system_user_service_lle) {
                    return Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
                }
                // Valid user IDs require top nibble 0x1..0x3; otherwise report unassigned (-1).
                const u32 uid_prefix = static_cast<u32>(ctrl_user_id) & 0xf0000000U;
                return (uid_prefix == 0x10000000U || uid_prefix == 0x20000000U ||
                        uid_prefix == 0x30000000U)
                           ? ctrl_user_id
                           : Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
            };

            const auto fill_device_info = [&](u64 device_id, s32 user_id,
                                              const Input::GameController* ctrl, u8* dst) {
                u32 scratch = 0;
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    if (const auto it = g_mbus_device_scratch.find(device_id);
                        it != g_mbus_device_scratch.end()) {
                        scratch = it->second;
                    }
                }
                u32 charge_status = 2;
                u32 battery_level = 100;
                if (ctrl != nullptr) {
                    const SDL_PowerState power =
                        ctrl->m_power_state.load(std::memory_order_relaxed);
                    const int percent = ctrl->m_battery_percent.load(std::memory_order_relaxed);
                    switch (power) {
                    case SDL_POWERSTATE_ON_BATTERY:
                        if (percent >= 0) {
                            charge_status = 0;
                            battery_level = static_cast<u32>(std::clamp(percent, 0, 100));
                        } else {
                            charge_status = 4;
                            battery_level = 0;
                        }
                        break;
                    case SDL_POWERSTATE_CHARGING:
                        charge_status = 1;
                        battery_level =
                            percent >= 0 ? static_cast<u32>(std::clamp(percent, 0, 100)) : 0;
                        break;
                    case SDL_POWERSTATE_CHARGED:
                    case SDL_POWERSTATE_NO_BATTERY:
                        charge_status = 2;
                        battery_level = 100;
                        break;
                    default:
                        charge_status = 4;
                        battery_level = 0;
                        break;
                    }
                }
                std::array<u8, kDeviceInfoSize> info{};
                constexpr u32 kNumFunctions = 1;
                std::memcpy(info.data() + 0x00, &device_id, sizeof(device_id));
                std::memcpy(info.data() + 0x08, &kBusTypeUsb, sizeof(kBusTypeUsb));
                std::memcpy(info.data() + 0x0c, &kDeviceTypePad, sizeof(kDeviceTypePad));
                // Function entry 0 at +0x18 (16 bytes): type=0 (Pad), sub_type=0, state=0 (active).
                std::memcpy(info.data() + 0x14, &kNumFunctions, sizeof(kNumFunctions));
                std::memcpy(info.data() + 0xc8, &user_id, sizeof(user_id));
                std::memcpy(info.data() + 0xd8, &charge_status, sizeof(charge_status));
                std::memcpy(info.data() + 0xdc, &battery_level, sizeof(battery_level));
                std::memcpy(info.data() + 0xe0, &scratch, sizeof(scratch));
                std::memcpy(info.data() + 0xe4, &kSonyVid, sizeof(kSonyVid));
                std::memcpy(info.data() + 0xe6, &kDs4Pid, sizeof(kDs4Pid));
                std::memcpy(dst, info.data(), kDeviceInfoSize);
            };

            switch (method_id) {
            case 0xce110004: { // sceMbusBindDeviceWithUserId
                struct BindRequest {
                    u64 device_id;
                    s32 user_id;
                    s32 pid;
                } req{};
                if (!ReadIn(in_data, 0, req)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_device_users[req.device_id] = req.user_id;
                }
                if (req.device_id >= Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE &&
                    req.device_id < Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + 4) {
                    const size_t slot = static_cast<size_t>(
                        req.device_id - Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE);
                    auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                    if (auto* ctrl = controllers[slot]; ctrl != nullptr) {
                        ctrl->user_id = req.user_id;
                    }
                }
                constexpr u32 kMbusEventDeviceOwnerChanged = 0x10;
                BroadcastMbusEvent(kMbusEventDeviceOwnerChanged, req.device_id, kBusTypeUsb,
                                   kDeviceTypePad, req.user_id);
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce11001d: { // sceMbusGetDeviceInfo_
                struct GetDeviceInfoRequest {
                    u64 device_id;
                    s32 pid;
                    u32 pad;
                } req{};
                if (out_buf.empty() || out_buf[0].data == nullptr ||
                    out_buf[0].capacity < kDeviceInfoSize || !ReadIn(in_data, 0, req)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                if (req.device_id < Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE ||
                    req.device_id >= Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + 4) {
                    return SetOpRet(out_op_ret, kMbusErrNotFound);
                }
                const size_t slot =
                    static_cast<size_t>(req.device_id - Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE);
                auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                auto* ctrl = controllers[slot];
                if (ctrl == nullptr || !ctrl->ReadState().connected) {
                    return SetOpRet(out_op_ret, kMbusErrNotFound);
                }
                const s32 user_id = resolve_device_user(req.device_id, ctrl->user_id);
                fill_device_info(req.device_id, user_id, ctrl, static_cast<u8*>(out_buf[0].data));
                out_buf[0].out_size = kDeviceInfoSize;
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110020: { // sceMbusUserLogin
                struct UserEventRequest {
                    s32 user_id;
                    s32 pid;
                } req{};
                if (!ReadIn(in_data, 0, req)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110021: { // sceMbusUserLogout
                struct UserEventRequest {
                    s32 user_id;
                    s32 pid;
                } req{};
                if (!ReadIn(in_data, 0, req)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                std::vector<u64> unbound_devices;
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    for (auto& [dev_id, uid] : g_mbus_device_users) {
                        if (uid == req.user_id) {
                            uid = Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
                            unbound_devices.push_back(dev_id);
                            if (dev_id >= Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE &&
                                dev_id < Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + 4) {
                                const size_t slot = static_cast<size_t>(
                                    dev_id - Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE);
                                if (auto* ctrl = controllers[slot]; ctrl != nullptr) {
                                    ctrl->user_id =
                                        Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
                                }
                            }
                        }
                    }
                }
                constexpr u32 kMbusEventDeviceOwnerChanged = 0x10;
                for (const u64 dev_id : unbound_devices) {
                    BroadcastMbusEvent(kMbusEventDeviceOwnerChanged, dev_id, kBusTypeUsb,
                                       kDeviceTypePad,
                                       Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID);
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce110028: { // sceMbusGetDeviceInfoByCondition_
                struct MbusConditionRequest {
                    u64 device_id;
                    s32 bus_type;
                    s32 device_type;
                    std::array<u8, 0xb8> pad0;
                    s32 user_id;
                    std::array<u8, 0x34> pad1;
                    u32 flags;
                    u32 max_count;
                };
                static_assert(offsetof(MbusConditionRequest, user_id) == 0xc8);
                static_assert(offsetof(MbusConditionRequest, max_count) == 0x104);
                MbusConditionRequest req{};
                if (out_buf.size() < 3 || out_buf[0].data == nullptr || !ReadIn(in_data, 0, req)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const u32 max_count = std::min(
                    req.max_count, static_cast<u32>(out_buf[0].capacity / kDeviceInfoSize));
                auto& controllers = *Common::Singleton<Input::GameControllers>::Instance();
                auto* dst = static_cast<u8*>(out_buf[0].data);
                u32 count = 0;
                for (u32 i = 0; i < 4 && count < max_count; ++i) {
                    auto* ctrl = controllers[i];
                    if (ctrl == nullptr || !ctrl->ReadState().connected) {
                        continue;
                    }
                    const u64 device_id = Libraries::Pad::ORBIS_PAD_DEVICE_ID_BASE + i;
                    const s32 user_id = resolve_device_user(device_id, ctrl->user_id);
                    if ((req.device_id != ~0ULL && req.device_id != device_id) ||
                        (req.bus_type != -1 && req.bus_type != kBusTypeUsb) ||
                        (req.device_type != -1 && req.device_type != kDeviceTypePad) ||
                        (req.user_id != -1 && req.user_id != user_id)) {
                        continue;
                    }
                    fill_device_info(device_id, user_id, ctrl,
                                     dst + static_cast<size_t>(count) * kDeviceInfoSize);
                    ++count;
                }
                out_buf[0].out_size = count * kDeviceInfoSize;
                const u32 zero = 0;
                WriteOut(out_buf, 1, count);
                WriteOut(out_buf, 2, zero);
                return SetOpRet(out_op_ret, static_cast<s32>(count));
            }
            case 0xce11002e: { // sceMbusSetScratchData
                struct ScratchDataRequest {
                    u64 device_id;
                    u32 data;
                    u32 flags;
                    s32 pid;
                    u32 pad;
                } req{};
                if (!ReadIn(in_data, 0, req)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_device_scratch[req.device_id] = req.data;
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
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
            case 0xce11002f: { // sceMbusSetScratchDataUpdatedEventMask
                struct ScratchMaskArgs {
                    u32 mask;
                    s32 pid;
                } args{};
                if (!ReadIn(in_data, 0, args)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                {
                    std::scoped_lock lk{g_mbus_mutex};
                    g_mbus_scratch_event_masks[args.pid] = args.mask;
                }
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xce11003c: { // sceMbusSetAutoLoginMode
                u32 mode = 0;
                if (!ReadIn(in_data, 0, mode)) {
                    return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                // SceSysCore maps raw mode 0 -> 2, non-zero -> 1 and rejects conflicting resets.
                const u32 mapped_mode = (mode == 0) ? 2U : 1U;
                std::scoped_lock lk{g_mbus_mutex};
                if (g_mbus_auto_login_mode != 0 && g_mbus_auto_login_mode != mapped_mode) {
                    return SetOpRet(out_op_ret, static_cast<s32>(0x809b00ff));
                }
                g_mbus_auto_login_mode = mapped_mode;
                return SetOpRet(out_op_ret, ORBIS_OK);
            }
            default:
                LOG_WARNING(Lib_Kernel, "IPMI SceMbusIpc unhandled method={:#x} (in={}, out={})",
                            method_id, in_data.size(), out_buf.size());
                return SetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });
}

bool WaitForIpmiService(std::string_view service_name, std::chrono::milliseconds timeout) {
    std::unique_lock lk{g_ipmi_mutex};
    const std::string key{service_name};
    return g_ipmi_server_reg_cv.wait_for(lk, timeout,
                                         [&] { return g_servers_by_name.contains(key); });
}

} // namespace Libraries::Kernel
