// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <mutex>
#include <optional>
#include <random>
#include <source_location>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>

#include "common/logging/log.h"
#include "core/kernel/process.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"
#include "core/libraries/net/net.h"
#include "core/libraries/net/net_error.h"
#include "core/libraries/net/net_log.h"
#include "core/libraries/net/net_p2p.h"
#include "core/libraries/net/net_p2p_ioctl.h"
#include "core/libraries/net/net_resolver.h"
#include "core/libraries/net/net_translate.h"
#include "core/net/guest_net.h"
#include "core/net/p2p_codec.h"
#include "core/net/p2p_tcp.h"

namespace Libraries::Net {

struct LibkernelImports {
    Symbol<&Kernel::posix_pthread_create_name_np, "Jmi+9w9u0E4"> posix_pthread_create_name_np;
    Symbol<&Kernel::posix_pthread_exit, "FJrT5LuUBAU"> posix_pthread_exit;
    Symbol<&Kernel::posix_pthread_join, "h9CcP3J0oVM"> posix_pthread_join;
    Symbol<&Kernel::sceKernelUsleep, "1jfXLRVzisc"> sceKernelUsleep;
};

static const LibkernelImports* g_libkernel{};

namespace {

using Host::Error;

thread_local s32 g_net_errno = 0;

constexpr s32 FirstPoolId = 3000;
constexpr size_t MaxPoolsPerProc = 31;
constexpr size_t MaxTotalPools = 256;
constexpr s32 MinPoolSize = 4 * 1024;
struct Pool {
    bool in_use = false;
    s32 size = 0;
    s32 users = 0; // ENOTEMPTY on destroy
    s32 owner_pid = 0;
};
std::mutex g_pools_mutex;
std::array<Pool, MaxTotalPools> g_pools{};
std::unordered_map<OrbisNetId, s32> g_resolver_pools; // resolver id -> memory id

// Caller holds g_pools_mutex.
Pool* FindPool(s32 memid) {
    const auto index = static_cast<size_t>(memid - FirstPoolId);
    if (memid < FirstPoolId || index >= g_pools.size() || !g_pools[index].in_use) {
        return nullptr;
    }
    return &g_pools[index];
}

s32 CheckPoolId(s32 memid, const std::source_location where = std::source_location::current()) {
    if (memid == 0) {
        return ORBIS_NET_EINVAL;
    }
    std::scoped_lock lock{g_pools_mutex};
    if (FindPool(memid) == nullptr) {
        LOG_ERROR(Lib_Net, "{}: unknown memory pool id {}", where.function_name(), memid);
        return ORBIS_NET_EBADF;
    }
    return 0;
}

bool IsEpoll(OrbisNetId id) {
    return Core::Net::GetObjectKind(id) == Core::Net::NetObjectKind::Epoll;
}

std::atomic<void (*)(int)> g_kernel_errno_hook{nullptr};

void AbortIfTerminating() {
    if (Kernel::IsCurrentProcessTerminating() && Kernel::g_curthread != nullptr) {
        Kernel::PthreadTestCancel();
    }
}

s32 SetErrno(int orbis_errno, const std::source_location where = std::source_location::current()) {
    g_net_errno = orbis_errno;
    if (const auto hook = g_kernel_errno_hook.load(std::memory_order_relaxed)) {
        hook(orbis_errno);
    }
    LogFailure(orbis_errno, where);
    return ORBIS_NET_ERROR_BASE | orbis_errno;
}

s32 Return(const Core::Net::NetResult& result,
           const std::source_location where = std::source_location::current()) {
    if (result.error == Error::Ok) {
        return static_cast<s32>(result.value);
    }
    return SetErrno(ToOrbisErrno(result.error), where);
}

OrbisNetSockaddrIn AsP2PSockaddr(const OrbisNetSockaddr& addr) {
    OrbisNetSockaddrIn in;
    std::memcpy(&in, &addr, sizeof(in)); // caller checked length
    return in;
}

int CheckP2PBindAddress(const OrbisNetSockaddr& addr, P2PKind kind) {
    const OrbisNetSockaddrIn in = AsP2PSockaddr(addr);
    if ((ntohl(in.sin_addr) & 0xf0000000u) == 0xe0000000u) {
        return ORBIS_NET_EADDRNOTAVAIL;
    }
    if (kind == P2PKind::Datagram) {
        return in.sin_port == 0 ? ORBIS_NET_EADDRNOTAVAIL : 0;
    }
    // TODO: the PS4 only accepts 3658. The configured port is accepted too, for tests and setups
    // that change it.
    const u16 udp_port = ntohs(in.sin_vport);
    const bool ok = udp_port == 0 || udp_port == DefaultP2PUdpPort ||
                    udp_port == GetP2PBoundPort() || udp_port == GetP2PConfiguredPort();
    return ok ? 0 : ORBIS_NET_EINVAL;
}

bool IsCompleteP2PAddress(const OrbisNetSockaddr& addr, P2PKind kind) {
    const OrbisNetSockaddrIn in = AsP2PSockaddr(addr);
    return in.sin_addr != 0 && in.sin_port != 0 && (kind == P2PKind::Stream || in.sin_vport != 0);
}

bool IsP2PBound(OrbisNetId s) {
    u16 udp_port = 0;
    u16 vport = 0;
    return Core::Net::P2PSocketGetName(s, &udp_port, &vport).error == Error::Ok && vport != 0;
}

// Socket options

enum KindBits : u8 {
    KindTcp = 1u << 0,
    KindUdp = 1u << 1,
    KindRaw = 1u << 2,
    KindUdpP2P = 1u << 3,
    KindTcpP2P = 1u << 4,
};
constexpr u8 AllKinds = KindTcp | KindUdp | KindRaw | KindUdpP2P | KindTcpP2P;
constexpr u8 Streams = KindTcp | KindTcpP2P;
constexpr u8 Datagrams = KindUdp | KindUdpP2P;

u8 KindBit(const Core::Net::SocketInfo& info) {
    if (info.p2p) {
        return info.type == SOCK_STREAM ? KindTcpP2P : KindUdpP2P;
    }
    switch (info.type) {
    case SOCK_STREAM:
        return KindTcp;
    case SOCK_DGRAM:
        return KindUdp;
    default:
        return KindRaw;
    }
}

constexpr s32 BsdNoSigPipe = 0x0800;
constexpr s32 BsdSndTimeo = 0x1005;
constexpr s32 BsdRcvTimeo = 0x1006;
constexpr s32 IpDontFrag = ORBIS_NET_IP_DONTFRAG;
constexpr s32 OrbisSolSocketOpt04000000 = 0x4000000;
constexpr s32 OrbisSolSocketOpt08000000 = 0x8000000;
constexpr s32 MaxSocketBuffer = 512 * 1024;

struct OptionRule {
    s32 level;
    s32 name;
    bool get;
    bool set;
    u8 valid_for;
    bool others_ignored; // ignored on other kinds
    bool stored;         // no host equivalent
    bool byte_or_int;    // u8 or int
};

// clang-format off
constexpr OptionRule OptionRules[] = {
    // level                  name                            get    set    valid_for             ignored stored byte
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_ACCEPTTIMEO,       true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_BROADCAST,         true,  true,  Datagrams,           true,  false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_CONNECTTIMEO,      true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_ERROR,             true,  false, AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_ERROR_EX,          true,  false, AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_KEEPALIVE,         true,  true,  Streams,             false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_LINGER,            true,  true,  Streams,             false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_NAME,              false, true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_NBIO,              true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  BsdNoSigPipe,                   true,  true,  AllKinds,            false, true,  false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_ONESBCAST,         true,  true,  AllKinds,            false, true,  false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_POLICY,            true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_PRIORITY,          true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_RCVBUF,            true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_RCVTIMEO,          true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  BsdRcvTimeo,                   true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_REUSEADDR,         true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_REUSEPORT,         true,  true,  AllKinds,            false, true,  false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_SNDBUF,            true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_SNDTIMEO,          true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  BsdSndTimeo,                   true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_TYPE,              true,  false, AllKinds,            false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_USECRYPTO,         true,  true,  KindUdpP2P | KindTcpP2P, false, false, false},
    {ORBIS_NET_SOL_SOCKET,  ORBIS_NET_SO_USESIGNATURE,      true,  true,  KindUdpP2P | KindTcpP2P, false, false, false},
    {ORBIS_NET_SOL_SOCKET,  OrbisSolSocketOpt04000000,      true,  true,  AllKinds,            false, true,  false},
    {ORBIS_NET_SOL_SOCKET,  OrbisSolSocketOpt08000000,      true,  true,  AllKinds,            false, true,  false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_ADD_MEMBERSHIP,    false, true,  KindUdp | KindRaw,  false, false, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_DROP_MEMBERSHIP,   false, true,  KindUdp | KindRaw,  false, false, false},
    {ORBIS_NET_IPPROTO_IP,  IpDontFrag,                    true,  true,  Datagrams | KindRaw, false, true, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_HDRINCL,           true,  true,  KindRaw,             false, false, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_MAXTTL,            true,  false, AllKinds & ~KindRaw, false, true, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_MULTICAST_IF,      true,  true,  KindUdp,             false, false, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_MULTICAST_LOOP,    true,  true,  KindUdp | KindRaw,  false, false, true},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_MULTICAST_TTL,     true,  true,  KindUdp | KindRaw,  false, false, true},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_TOS,               true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_TTL,               true,  true,  AllKinds,            false, false, false},
    {ORBIS_NET_IPPROTO_IP,  ORBIS_NET_IP_TTLCHK,            true,  true,  AllKinds & ~KindRaw, false, true, false},
    {ORBIS_NET_IPPROTO_TCP, ORBIS_NET_TCP_MAXSEG,           true,  true,  Streams,             false, false, false},
    {ORBIS_NET_IPPROTO_TCP, ORBIS_NET_TCP_MSS_TO_ADVERTISE, true,  true,  Streams,             false, true,  false},
    {ORBIS_NET_IPPROTO_TCP, ORBIS_NET_TCP_NODELAY,          true,  true,  Streams,             false, false, false},
    {ORBIS_NET_IPPROTO_TCP, ORBIS_NET_TCP_KEEPLISTEN,       true,  true,  KindTcp,             false, true,  false},
    {ORBIS_NET_IPPROTO_UDP, ORBIS_NET_UDP_SND_ON_SUSPEND,   true,  true,  KindUdp,             false, true,  false},
};
// clang-format on

const OptionRule* FindOptionRule(s32 level, s32 name) {
    for (const auto& rule : OptionRules) {
        if (rule.level == level && rule.name == name) {
            return &rule;
        }
    }
    return nullptr;
}

s32 StoredOption(OrbisNetId s, s32 level, s32 name, const Core::Net::SocketInfo& info) {
    Core::Net::SocketAttributes attributes;
    Core::Net::SocketGetAttributes(s, &attributes);
    if (const auto it = attributes.stored_options.find({level, name});
        it != attributes.stored_options.end()) {
        return it->second;
    }
    if (level == ORBIS_NET_IPPROTO_TCP && name == ORBIS_NET_TCP_NODELAY) {
        return info.p2p ? 1 : 0; // on for STREAM_P2P
    }
    if (level == ORBIS_NET_IPPROTO_TCP && name == ORBIS_NET_TCP_MAXSEG && info.p2p) {
        return Core::Net::P2P::TcpConfig{}.mss;
    }
    if (level == ORBIS_NET_IPPROTO_IP && name == ORBIS_NET_IP_TTL) {
        return 64; // TODO: FreeBSD default
    }
    if (level == ORBIS_NET_IPPROTO_IP &&
        (name == ORBIS_NET_IP_MULTICAST_TTL || name == ORBIS_NET_IP_MULTICAST_LOOP)) {
        return 1;
    }
    return 0;
}

// FreeBSD timeval on the PS4: two 8-byte fields.
struct OrbisTimeval {
    s64 tv_sec;
    s64 tv_usec;
};

std::optional<std::chrono::microseconds> ReadTimeval(const void* optval, u32 optlen) {
    if (optval == nullptr || optlen < sizeof(OrbisTimeval)) {
        return std::nullopt;
    }
    OrbisTimeval tv;
    std::memcpy(&tv, optval, sizeof(tv));
    if (tv.tv_sec < 0 || tv.tv_usec < 0 || tv.tv_usec > 999'999) {
        return std::nullopt;
    }
    return std::chrono::seconds{tv.tv_sec} + std::chrono::microseconds{tv.tv_usec};
}

s32 WriteTimeval(s64 microseconds, void* optval, u32* optlen) {
    if (*optlen < sizeof(OrbisTimeval)) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    const OrbisTimeval tv{microseconds / 1'000'000, microseconds % 1'000'000};
    std::memcpy(optval, &tv, sizeof(tv));
    *optlen = sizeof(tv);
    return ORBIS_OK;
}

// Each host OS spells IP_DONTFRAG differently. Returns 0 or the guest errno.
int SetHostDontFragment(OrbisNetId s, bool enable) {
#if defined(_WIN32)
    const DWORD value = enable ? 1 : 0;
    const auto r =
        Core::Net::SocketSetHostOption(s, IPPROTO_IP, IP_DONTFRAGMENT, &value, sizeof(value));
#elif defined(IP_MTU_DISCOVER)
    const int value = enable ? IP_PMTUDISC_DO : IP_PMTUDISC_DONT;
    const auto r =
        Core::Net::SocketSetHostOption(s, IPPROTO_IP, IP_MTU_DISCOVER, &value, sizeof(value));
#elif defined(IP_DONTFRAG)
    const int value = enable ? 1 : 0;
    const auto r =
        Core::Net::SocketSetHostOption(s, IPPROTO_IP, IP_DONTFRAG, &value, sizeof(value));
#else
    (void)s;
    (void)enable;
    const Core::Net::NetResult r = Core::Net::NetResult::Ok();
#endif
    return r.error == Error::Ok ? 0 : ToOrbisErrno(r.error);
}

// P2P SO_LINGER: on/off is stored under the option, seconds under this key.
constexpr s32 LingerSecondsKey = -ORBIS_NET_SO_LINGER;

bool IsBound(OrbisNetId s) {
    sockaddr_storage local{};
    socklen_t len = sizeof(local);
    if (Core::Net::SocketGetName(s, reinterpret_cast<sockaddr*>(&local), &len).error != Error::Ok) {
        return false; // Windows: unbound sockets have no name
    }
    if (local.ss_family == AF_INET) {
        return reinterpret_cast<const sockaddr_in*>(&local)->sin_port != 0;
    }
    if (local.ss_family == AF_INET6) {
        return reinterpret_cast<const sockaddr_in6*>(&local)->sin6_port != 0;
    }
    return true;
}

s32 SetMembership(OrbisNetId s, bool add, const HostOption& option, const void* optval,
                  u32 optlen) {
    std::array<u8, 8> request{};
    if (optval == nullptr || optlen < request.size()) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::memcpy(request.data(), optval, request.size());
    bool was_pending = false;
    if (!add) {
        Core::Net::SocketUpdateAttributes(s, [&](Core::Net::SocketAttributes& a) {
            was_pending = std::erase(a.pending_memberships, request) > 0;
        });
        if (was_pending) {
            return ORBIS_OK;
        }
    }
    const auto r =
        Core::Net::SocketSetHostOption(s, option.level, option.name, optval, request.size());
    if (add && r.error == Error::Inval && !IsBound(s)) {
        return Return(Core::Net::SocketUpdateAttributes(
            s, [&](Core::Net::SocketAttributes& a) { a.pending_memberships.push_back(request); }));
    }
    return Return(r);
}

void ApplyPendingMemberships(OrbisNetId s) {
    std::vector<std::array<u8, 8>> pending;
    Core::Net::SocketUpdateAttributes(
        s, [&](Core::Net::SocketAttributes& a) { pending.swap(a.pending_memberships); });
    for (const auto& request : pending) {
        const auto r = Core::Net::SocketSetHostOption(s, IPPROTO_IP, IP_ADD_MEMBERSHIP,
                                                      request.data(), request.size());
        if (r.error != Error::Ok) {
            LOG_WARNING(Lib_Net, "multicast join after bind failed: {}", static_cast<int>(r.error));
        }
    }
}

constexpr s32 MaxRawSend = 8192;
constexpr u64 MaxPeekLen = 512 * 1024;

s32 SetSendOnSuspend(OrbisNetId s, const Core::Net::SocketInfo& info, const void* optval,
                     u32 optlen) {
    if (optval == nullptr || optlen < sizeof(OrbisNetUdpSndOnSuspend)) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    OrbisNetUdpSndOnSuspend value;
    std::memcpy(&value, optval, sizeof(value));
    if (value.onoff != 0) {
        if (value.addr == nullptr || value.data == nullptr || value.datalen == 0 ||
            value.datalen > ORBIS_NET_UDP_SND_ON_SUSPEND_DATALEN_MAX) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        if (info.connected) {
            return SetErrno(ORBIS_NET_EPROCUNAVAIL); // not allowed after connect
        }
    }
    return Return(Core::Net::SocketUpdateAttributes(s, [&](Core::Net::SocketAttributes& a) {
        a.stored_options[{ORBIS_NET_IPPROTO_UDP, ORBIS_NET_UDP_SND_ON_SUSPEND}] =
            value.onoff != 0 ? 1 : 0;
    }));
}

constexpr int ReservedPortErrno = ORBIS_NET_EACCES;

P2PKind KindOf(const Core::Net::SocketInfo& info) {
    return info.type == SOCK_STREAM ? P2PKind::Stream : P2PKind::Datagram;
}

std::mutex g_hooks_mutex;
SystemHooks g_hooks;

s32 ResolverReturn(s32 code) {
    if (code < 0) {
        g_net_errno = static_cast<s32>(static_cast<u32>(code) & 0xff);
    }
    return code;
}

int GatherSize(const OrbisNetMsghdr& msg, std::vector<u8>* buffer) {
    if (msg.msg_iovlen > 1024) {
        return ORBIS_NET_EMSGSIZE; // more than 1024 iovecs
    }
    if (msg.msg_iovlen < 0 || (msg.msg_iovlen > 0 && msg.msg_iov == nullptr)) {
        return ORBIS_NET_EINVAL;
    }
    size_t total = 0;
    for (s32 i = 0; i < msg.msg_iovlen; ++i) {
        if (msg.msg_iov[i].iov_base == nullptr && msg.msg_iov[i].iov_len != 0) {
            return ORBIS_NET_EFAULT;
        }
        total += msg.msg_iov[i].iov_len;
        if (total > static_cast<size_t>(INT32_MAX)) {
            return ORBIS_NET_EINVAL;
        }
    }
    buffer->resize(total);
    return 0;
}

bool FillSockInfo(OrbisNetId id, OrbisNetSockInfo* out) {
    Core::Net::SocketInfo info{};
    if (Core::Net::SocketGetInfo(id, &info).error != Error::Ok) {
        return false;
    }
    Core::Net::SocketAttributes attributes;
    Core::Net::SocketGetAttributes(id, &attributes);
    OrbisNetSockInfo record{};
    std::memcpy(record.name, attributes.name.data(),
                std::min<size_t>(sizeof(record.name) - 1, attributes.name.size()));
    record.s = id;
    record.socket_type = static_cast<s8>(ToOrbisSocketType(info.type, info.p2p));
    record.policy = static_cast<s8>(attributes.policy);
    record.priority = static_cast<s8>(attributes.priority);
    record.flags =
        ORBIS_NET_SOCKINFO_F_SELF | (info.nonblocking ? ORBIS_NET_SOCKINFO_F_NONBLOCK : 0);
    record.send_buffer_size =
        attributes.snd_buf != 0 ? attributes.snd_buf : DefaultSendBuffer(info.type);
    record.recv_buffer_size =
        attributes.rcv_buf != 0 ? attributes.rcv_buf : DefaultReceiveBuffer(info.type);
    // TODO: TCP state, queues and bandwidth aren't tracked. Reports OPENED, or ESTABLISHED
    // once there is a peer.
    record.state = ORBIS_NET_SOCKINFO_STATE_OPENED;
    if (info.p2p) {
        u16 udp_port = 0;
        u16 vport = 0;
        if (Core::Net::P2PSocketGetName(id, &udp_port, &vport).error == Error::Ok) {
            record.local_port = htons(udp_port);
            record.local_vport = htons(vport);
        }
        P2P::Endpoint peer;
        u16 peer_vport = 0;
        if (Core::Net::P2PSocketGetPeerName(id, &peer, &peer_vport).error == Error::Ok) {
            OrbisNetSockaddrIn in{};
            u32 len = sizeof(in);
            ToOrbisP2PAddress(peer, peer_vport, KindOf(info),
                              reinterpret_cast<OrbisNetSockaddr*>(&in), &len);
            record.remote_adr.inaddr_addr = in.sin_addr;
            record.remote_port = in.sin_port;
            record.remote_vport = in.sin_vport;
            record.state = ORBIS_NET_SOCKINFO_STATE_ESTABLISHED;
        }
    } else {
        sockaddr_storage host{};
        socklen_t len = sizeof(host);
        if (Core::Net::SocketGetName(id, reinterpret_cast<sockaddr*>(&host), &len).error ==
                Error::Ok &&
            host.ss_family == AF_INET) {
            const auto* in = reinterpret_cast<const sockaddr_in*>(&host);
            record.local_adr.inaddr_addr = in->sin_addr.s_addr;
            record.local_port = in->sin_port;
        }
        len = sizeof(host);
        if (Core::Net::SocketGetPeerName(id, reinterpret_cast<sockaddr*>(&host), &len).error ==
                Error::Ok &&
            host.ss_family == AF_INET) {
            const auto* in = reinterpret_cast<const sockaddr_in*>(&host);
            record.remote_adr.inaddr_addr = in->sin_addr.s_addr;
            record.remote_port = in->sin_port;
            record.state = ORBIS_NET_SOCKINFO_STATE_ESTABLISHED;
        }
        if (const auto r = Core::Net::SocketBytesReadable(id); r.error == Error::Ok) {
            record.recv_queue_length = static_cast<s32>(r.value);
        }
    }
    std::memcpy(out, &record, sizeof(record));
    return true;
}

template <typename T>
constexpr T ToBigEndian(T value) {
    if constexpr (std::endian::native == std::endian::little) {
        return std::byteswap(value);
    } else {
        return value;
    }
}

} // namespace

namespace {
using In6Addr = std::array<u8, 16>;
constexpr In6Addr In6Any{};
constexpr In6Addr In6Loopback{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
constexpr In6Addr In6NodeLocalAllNodes{0xff, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
constexpr In6Addr In6LinkLocalAllNodes{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
constexpr In6Addr In6LinkLocalAllRouters{0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2};
// Guests may hold non-const pointers, so give each export its own writable copy.
In6Addr g_in6addr_any = In6Any;
In6Addr g_in6addr_loopback = In6Loopback;
In6Addr g_sce_net_in6addr_any = In6Any;
In6Addr g_sce_net_in6addr_loopback = In6Loopback;
In6Addr g_sce_net_in6addr_nodelocal_allnodes = In6NodeLocalAllNodes;
In6Addr g_sce_net_in6addr_linklocal_allnodes = In6LinkLocalAllNodes;
In6Addr g_sce_net_in6addr_linklocal_allrouters = In6LinkLocalAllRouters;
u32 g_sce_net_dummy = 0;
} // namespace

static OrbisNetId sceNetAcceptImpl(OrbisNetId s, OrbisNetSockaddr* addr, u32* paddrlen) {
    if (addr != nullptr && paddrlen == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.p2p) {
        P2P::Endpoint peer;
        u16 peer_vport = 0;
        const auto r = Core::Net::P2PSocketAccept(s, &peer, &peer_vport);
        if (r.error == Error::Ok && addr != nullptr) {
            ToOrbisP2PAddress(peer, peer_vport, P2PKind::Stream, addr, paddrlen);
        }
        return Return(r);
    }
    sockaddr_storage host{};
    socklen_t host_len = sizeof(host);
    const auto r = Core::Net::SocketAccept(s, reinterpret_cast<sockaddr*>(&host), &host_len);
    if (r.error == Error::Ok && addr != nullptr) {
        ToOrbisSockaddr(reinterpret_cast<sockaddr*>(&host), host_len, addr, paddrlen);
    }
    return Return(r);
}

OrbisNetId PS4_SYSV_ABI sceNetAccept(OrbisNetId s, OrbisNetSockaddr* addr, u32* paddrlen) {
    AbortIfTerminating();
    const OrbisNetId r = sceNetAcceptImpl(s, addr, paddrlen);
    AbortIfTerminating();
    if (r >= 0) {
        LOG_DEBUG(Lib_Net, "s = {} -> new socket {}{}", s, r,
                  addr != nullptr && paddrlen != nullptr
                      ? " from " + FormatSockaddr(addr, *paddrlen)
                      : std::string{});
    }
    return r;
}

s32 PS4_SYSV_ABI sceNetAddrConfig6GetInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetAddrConfig6Start() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetAddrConfig6Stop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetAllocateAllRouteInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlGetDataTraffic() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlGetDefaultParam() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlGetIfParam() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlGetPolicy() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlSetDefaultParam() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlSetIfParam() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBandwidthControlSetPolicy() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetBind(OrbisNetId s, const OrbisNetSockaddr* addr, u32 addrlen) {
    LOG_INFO(Lib_Net, "s = {}, addr = {}", s, FormatSockaddr(addr, addrlen));
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    const auto* proc = Core::TryCurProc();
    const bool allow_reserved_port =
        proc != nullptr && proc->process_type == Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM;
    if (info.p2p) {
        const P2PKind kind = KindOf(info);
        P2P::Endpoint udp;
        u16 port = 0;
        if (const int e = ToP2PAddress(addr, addrlen, kind, &udp, &port); e != 0) {
            return SetErrno(e);
        }
        // sa_len is not checked, games leave it 0 (seen binding DGRAM_P2P during boot).
        if (const int e = CheckP2PBindAddress(*addr, kind); e != 0) {
            return SetErrno(e);
        }
        // P2P sockets share the transport, so no UDP port is bound here.
        const bool reserved =
            kind == P2PKind::Stream ? IsReservedPort(port) : IsReservedP2PVport(port);
        if (port != 0 && reserved && !allow_reserved_port) {
            return SetErrno(ReservedPortErrno);
        }
        const auto r = Core::Net::P2PSocketBind(s, port);
        if (r.error == Error::Ok && kind == P2PKind::Stream && port != 0) {
            // Listener port. Connecting from it is EPROTO.
            Core::Net::SocketUpdateAttributes(
                s, [](Core::Net::SocketAttributes& a) { a.p2p_tcp_port_bound = true; });
        }
        return Return(r);
    }
    sockaddr_storage host{};
    socklen_t host_len = 0;
    if (const int e = ToHostSockaddr(addr, addrlen, &host, &host_len); e != 0) {
        return SetErrno(e);
    }
    u16 port = 0;
    if (host.ss_family == AF_INET) {
        port = ntohs(reinterpret_cast<const sockaddr_in*>(&host)->sin_port);
    } else if (host.ss_family == AF_INET6) {
        port = ntohs(reinterpret_cast<const sockaddr_in6*>(&host)->sin6_port);
    }
    if (port != 0 && IsReservedPort(port) && !allow_reserved_port) {
        return SetErrno(ReservedPortErrno);
    }
    const auto r = Core::Net::SocketBind(s, reinterpret_cast<sockaddr*>(&host), host_len);
    if (r.error == Error::Ok) {
        ApplyPendingMemberships(s);
    }
    return Return(r);
}

s32 PS4_SYSV_ABI sceNetClearDnsCache() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddArp() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddArpWithInterface() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddIfaddr() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddMRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddRoute6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigAddRouteWithInterface() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigCleanUpAllInterfaces() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelArp() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelArpWithInterface() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelDefaultRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelDefaultRoute6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelIfaddr() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelIfaddr6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelMRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDelRoute6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigDownInterface() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigEtherGetLinkMode(u32 index, u32* mode) {
    const std::string_view interface_name = sceNetGetIfName(index);
    if (interface_name.empty() || mode == nullptr) {
        return ORBIS_NET_CONFIG_ERROR_EFAULT;
    }

    const auto hooks = GetSystemHooks();
    const bool connected = interface_name == "eth0" && hooks.is_online && hooks.is_online();
    constexpr u32 EtherLinkUp = 1;
    *mode = connected ? EtherLinkUp : 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigEtherPostPlugInOutEvent() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigEtherSetLinkMode() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigFlushRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigGetDefaultRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigGetDefaultRoute6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigGetIfaddr() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigGetIfaddr6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigRoutingShowRoutingConfig() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigRoutingShowtCtlVar() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigRoutingStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigRoutingStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetDefaultRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetDefaultRoute6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetDefaultScope() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetIfaddr() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetIfaddr6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetIfaddr6WithFlags() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetIfFlags() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetIfLinkLocalAddr6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigSetIfmtu() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigUnsetIfFlags() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigUpInterface() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigUpInterfaceWithFlags() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocClearWakeOnWlan() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocCreate() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocGetWakeOnWlanInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocJoin() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocLeave() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocPspEmuClearWakeOnWlan() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocPspEmuGetWakeOnWlanInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocPspEmuSetWakeOnWlan() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocScanJoin() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocSetExtInfoElement() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanAdhocSetWakeOnWlan() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanApStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanApStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanBackgroundScanQuery() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanBackgroundScanStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanBackgroundScanStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanDiagGetDeviceInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanDiagSetAntenna() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanDiagSetTxFixedRate() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanGetDeviceConfig() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanInfraGetRssiInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanInfraLeave() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanInfraScanJoin() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanScan() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConfigWlanSetDeviceConfig() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetConnect(OrbisNetId s, const OrbisNetSockaddr* addr, u32 addrlen) {
    AbortIfTerminating();
    LOG_DEBUG(Lib_Net, "s = {}, addr = {}", s, FormatSockaddr(addr, addrlen));
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.p2p) {
        const P2PKind kind = KindOf(info);
        const bool bound = IsP2PBound(s);
        if (!bound && kind == P2PKind::Datagram) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        P2P::Endpoint peer;
        u16 port = 0;
        if (const int e = ToP2PAddress(addr, addrlen, kind, &peer, &port); e != 0) {
            return SetErrno(e);
        }
        if (!IsCompleteP2PAddress(*addr, kind)) {
            return SetErrno(ORBIS_NET_EADDRNOTAVAIL);
        }
        if (info.listening) {
            return SetErrno(ORBIS_NET_EOPNOTSUPP);
        }
        if (kind == P2PKind::Stream) {
            Core::Net::SocketAttributes attributes;
            Core::Net::SocketGetAttributes(s, &attributes);
            if (attributes.p2p_tcp_port_bound) {
                return SetErrno(ORBIS_NET_EPROTO);
            }
            if (!bound) {
                if (const auto r = Core::Net::P2PSocketBind(s, 0); r.error != Error::Ok) {
                    return Return(r);
                }
                LOG_DEBUG(Lib_Net, "s = {}: connect on an unbound P2P stream, bound implicitly", s);
            }
        }
        if (kind == P2PKind::Datagram) {
            P2P::Endpoint current;
            u16 current_vport = 0;
            if (Core::Net::P2PSocketGetPeerName(s, &current, &current_vport).error == Error::Ok) {
                return SetErrno(ORBIS_NET_EISCONN);
            }
        }
        return Return(Core::Net::P2PSocketConnect(s, peer, port));
    }
    sockaddr_storage host{};
    socklen_t host_len = 0;
    if (const int e = ToHostSockaddr(addr, addrlen, &host, &host_len); e != 0) {
        return SetErrno(e);
    }
    if (info.type == SOCK_DGRAM &&
        StoredOption(s, ORBIS_NET_IPPROTO_UDP, ORBIS_NET_UDP_SND_ON_SUSPEND, info) != 0) {
        return SetErrno(ORBIS_NET_EPROCUNAVAIL);
    }
    if (info.type == SOCK_STREAM && host.ss_family == AF_INET &&
        reinterpret_cast<const sockaddr_in*>(&host)->sin_addr.s_addr ==
            ORBIS_NET_INADDR_BROADCAST) {
        return SetErrno(ORBIS_NET_EACCES);
    }
    return Return(Core::Net::SocketConnect(s, reinterpret_cast<sockaddr*>(&host), host_len));
}

s32 PS4_SYSV_ABI sceNetControl() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpdStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpdStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpGetAutoipInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpGetInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpGetInfoEx() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDhcpStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDumpAbort() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDumpCreate() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDumpDestroy() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDumpRead() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDuplicateIpStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetDuplicateIpStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetEpollAbort(OrbisNetId eid, s32 flags) {
    LOG_DEBUG(Lib_Net, "eid = {}, flags = {:#x}", eid, flags);
    if (!IsEpoll(eid)) {
        return SetErrno(ORBIS_NET_EBADF);
    }
    if ((static_cast<u32>(flags) & ~Core::Net::kEpollAbortPreserve) != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    return Return(Core::Net::EpollAbort(eid, static_cast<u32>(flags)));
}

s32 PS4_SYSV_ABI sceNetEpollControl(OrbisNetId eid, s32 op, OrbisNetId id,
                                    OrbisNetEpollEvent* event) {
    LOG_DEBUG(Lib_Net, "eid = {}, op = {}, id = {}, events = {}", eid,
              op == ORBIS_NET_EPOLL_CTL_ADD   ? "ADD"
              : op == ORBIS_NET_EPOLL_CTL_MOD ? "MOD"
              : op == ORBIS_NET_EPOLL_CTL_DEL ? "DEL"
                                              : "invalid",
              id, event != nullptr ? EpollEventsName(event->events) : "none");
    Core::Net::EpollOp guest_op;
    switch (op) {
    case ORBIS_NET_EPOLL_CTL_ADD:
        guest_op = Core::Net::EpollOp::Add;
        break;
    case ORBIS_NET_EPOLL_CTL_MOD:
        guest_op = Core::Net::EpollOp::Modify;
        break;
    case ORBIS_NET_EPOLL_CTL_DEL:
        guest_op = Core::Net::EpollOp::Delete;
        break;
    default:
        return SetErrno(ORBIS_NET_EINVAL);
    }
    if ((guest_op == Core::Net::EpollOp::Delete) != (event == nullptr)) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    // Epolls can't be added (EPERM). Unknown ids are EBADF.
    const auto kind = Core::Net::GetObjectKind(id);
    if (!IsEpoll(eid) || !kind) {
        return SetErrno(ORBIS_NET_EBADF);
    }
    if (*kind == Core::Net::NetObjectKind::Epoll) {
        return SetErrno(ORBIS_NET_EPERM);
    }
    if (event != nullptr && event->events == 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    const u32 events =
        event != nullptr
            ? ToHostEpollEvents(event->events & (ORBIS_NET_EPOLLIN | ORBIS_NET_EPOLLOUT))
            : 0;
    const u64 data = event != nullptr ? event->data.data_u64 : 0;
    auto r = Core::Net::EpollControl(eid, guest_op, id, events, 0, data);
    if (r.error == Error::NoEnt && guest_op == Core::Net::EpollOp::Modify) {
        r = Core::Net::EpollControl(eid, Core::Net::EpollOp::Add, id, events, 0, data);
    }
    if (r.error == Error::NoEnt) {
        // DEL of an unregistered id: EBADF, not ENOENT.
        return SetErrno(ORBIS_NET_EBADF);
    }
    return Return(r);
}

OrbisNetId PS4_SYSV_ABI sceNetEpollCreate(const char* name, s32 flags) {
    LOG_DEBUG(Lib_Net, "name = {}, flags = {:#x}", name != nullptr ? name : "", flags);
    if (flags != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    if (name != nullptr &&
        strnlen(name, ORBIS_NET_DEBUG_NAME_LEN_MAX + 1) > ORBIS_NET_DEBUG_NAME_LEN_MAX) {
        return SetErrno(ORBIS_NET_ENAMETOOLONG);
    }
    return Return(Core::Net::EpollCreate());
}

s32 PS4_SYSV_ABI sceNetEpollDestroy(OrbisNetId eid) {
    LOG_DEBUG(Lib_Net, "eid = {}", eid);
    const auto kind = Core::Net::GetObjectKind(eid);
    if (kind && *kind != Core::Net::NetObjectKind::Epoll) {
        return SetErrno(ORBIS_NET_EPERM);
    }
    return Return(Core::Net::EpollDestroy(eid));
}

static s32 sceNetEpollWaitImpl(OrbisNetId eid, OrbisNetEpollEvent* events, s32 maxevents,
                               s32 timeout_us) {
    if (!IsEpoll(eid)) {
        return SetErrno(ORBIS_NET_EBADF);
    }
    if (events == nullptr || maxevents <= 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::vector<Core::Net::GuestEpollEvent> ready(std::min(maxevents, 256));
    const auto r = Core::Net::EpollWait(eid, ready, timeout_us < 0 ? -1 : timeout_us);
    if (r.error != Error::Ok) {
        return Return(r);
    }
    for (s64 i = 0; i < r.value; ++i) {
        events[i] = {};
        events[i].events = ToOrbisEpollEvents(ready[i].events);
        events[i].ident = static_cast<u64>(ready[i].ident);
        events[i].data.data_u64 = ready[i].data;
    }
    return static_cast<s32>(r.value);
}

s32 PS4_SYSV_ABI sceNetEpollWait(OrbisNetId eid, OrbisNetEpollEvent* events, s32 maxevents,
                                 s32 timeout_us) {
    AbortIfTerminating();
    const s32 r = sceNetEpollWaitImpl(eid, events, maxevents, timeout_us);
    AbortIfTerminating();
    if (r > 0) {
        LOG_TRACE(Lib_Net, "eid = {}, timeout = {} us -> {} (first: id {} {})", eid, timeout_us, r,
                  events[0].ident, EpollEventsName(events[0].events));
    } else {
        LOG_TRACE(Lib_Net, "eid = {}, timeout = {} us -> {}", eid, timeout_us,
                  r == 0 ? "timed out" : ErrorCodeName(r));
    }
    return r;
}

s32* PS4_SYSV_ABI sceNetErrnoLoc() {
    return &g_net_errno;
}

s32 PS4_SYSV_ABI sceNetEtherNtostr(const OrbisNetEtherAddr* n, char* str, u64 len) {
    if (n == nullptr || str == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    if (len < static_cast<u64>(ORBIS_NET_ETHER_ADDRSTRLEN)) {
        return SetErrno(ORBIS_NET_ENOSPC);
    }
    std::snprintf(str, static_cast<size_t>(len), "%02x:%02x:%02x:%02x:%02x:%02x", n->data[0],
                  n->data[1], n->data[2], n->data[3], n->data[4], n->data[5]);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetEtherStrton(const char* str, OrbisNetEtherAddr* n) {
    if (str == nullptr || n == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    OrbisNetEtherAddr out{};
    const char* p = str;
    for (int i = 0; i < 6; ++i) {
        int value = 0;
        int digits = 0;
        for (; digits < 2 && std::isxdigit(static_cast<unsigned char>(*p)); ++digits, ++p) {
            const char c = static_cast<char>(std::tolower(static_cast<unsigned char>(*p)));
            value = value * 16 + (c <= '9' ? c - '0' : c - 'a' + 10);
        }
        if (digits == 0 || (i < 5 && *p != ':' && *p != '-') || (i == 5 && *p != '\0')) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        out.data[i] = static_cast<u8>(value);
        if (i < 5) {
            ++p;
        }
    }
    *n = out;
    return ORBIS_OK;
}

namespace {
struct NetEventCallback {
    std::thread::id owner;
    s32 id;
    void* cb;
    void* arg;
};

std::mutex g_net_event_cb_mutex;
std::condition_variable g_net_event_cb_cv;
std::vector<NetEventCallback> g_net_event_cbs;
} // namespace

s32 PS4_SYSV_ABI sceNetEventCallbackCreate(s32 id, void* cb, void* arg, u32 flags) {
    if (cb == nullptr || flags != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    const auto self = std::this_thread::get_id();
    std::scoped_lock lock{g_net_event_cb_mutex};
    s32 same_id_count = 0;
    for (const auto& e : g_net_event_cbs) {
        if (e.id != id) {
            continue;
        }
        if (e.owner == self || same_id_count >= 3) {
            return SetErrno(ORBIS_NET_EEXIST);
        }
        ++same_id_count;
    }
    g_net_event_cbs.push_back(NetEventCallback{
        .owner = self,
        .id = id,
        .cb = cb,
        .arg = arg,
    });
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetEventCallbackDestroy(s32 id, u32 flags) {
    if (flags != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    const auto self = std::this_thread::get_id();
    {
        std::scoped_lock lock{g_net_event_cb_mutex};
        const auto it = std::find_if(
            g_net_event_cbs.begin(), g_net_event_cbs.end(),
            [id, self](const NetEventCallback& e) { return e.id == id && e.owner == self; });
        if (it == g_net_event_cbs.end()) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        g_net_event_cbs.erase(it);
    }
    g_net_event_cb_cv.notify_all();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetEventCallbackGetError() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetEventCallbackWaitCB(s32 timeout_us, void* arg, u32 flags) {
    if (flags != 0 || timeout_us < 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    const auto self = std::this_thread::get_id();
    const auto has_cb = [self]() {
        return std::any_of(g_net_event_cbs.begin(), g_net_event_cbs.end(),
                           [self](const NetEventCallback& e) { return e.owner == self; });
    };

    std::unique_lock lock{g_net_event_cb_mutex};
    if (!has_cb()) {
        return SetErrno(ORBIS_NET_ENOENT);
    }
    if (timeout_us == 0) {
        return ORBIS_OK;
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(timeout_us);
    constexpr auto kExitPollSlice = std::chrono::milliseconds(50);
    while (true) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline || !has_cb()) {
            break;
        }
        if (const auto* proc = Core::TryCurProc(); proc && proc->exited) {
            break;
        }
        const auto remaining = deadline - now;
        const auto slice = remaining < kExitPollSlice
                               ? remaining
                               : std::chrono::steady_clock::duration(kExitPollSlice);
        g_net_event_cb_cv.wait_for(lock, slice, [&]() { return !has_cb(); });
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetFreeAllRouteInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetArpInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

namespace {
std::mutex g_dns_mutex;
std::array<u32, 2> g_dns_override{};
std::array<u8, 32> g_dns6_override{};

bool IsZero(std::span<const u8> bytes) {
    return std::all_of(bytes.begin(), bytes.end(), [](u8 b) { return b == 0; });
}
} // namespace

// Returns the number of servers, 0 to 2.
s32 PS4_SYSV_ABI sceNetGetDnsInfo(u32* info, s32 flags) {
    if (info == nullptr || flags != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::array<u32, 2> servers{};
    {
        std::scoped_lock lock{g_dns_mutex};
        servers = g_dns_override;
    }
    if (servers[0] == 0) {
        const auto hooks = GetSystemHooks();
        if (hooks.dns_servers && (!hooks.is_online || hooks.is_online())) {
            servers = hooks.dns_servers();
        }
    }
    info[0] = servers[0];
    info[1] = servers[1];
    return servers[0] == 0 ? 0 : servers[1] == 0 ? 1 : 2;
}

s32 PS4_SYSV_ABI sceNetGetDns6Info(u8* info, s32 flags) {
    if (info == nullptr || flags != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::array<u8, 32> servers{};
    {
        std::scoped_lock lock{g_dns_mutex};
        servers = g_dns6_override; // no IPv6 servers otherwise
    }
    std::memcpy(info, servers.data(), servers.size());
    const std::span<const u8> view{servers};
    return IsZero(view.first(16)) ? 0 : IsZero(view.last(16)) ? 1 : 2;
}

// A null info clears the override.
s32 PS4_SYSV_ABI sceNetSetDnsInfo(const u32* info, s32 flags) {
    if (flags != 0 || (info != nullptr && info[0] == 0)) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::scoped_lock lock{g_dns_mutex};
    g_dns_override = info != nullptr ? std::array<u32, 2>{info[0], info[1]} : std::array<u32, 2>{};
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSetDns6Info(const u8* info, s32 flags) {
    if (flags != 0 || (info != nullptr && IsZero({info, 16}))) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::scoped_lock lock{g_dns_mutex};
    g_dns6_override = {};
    if (info != nullptr) {
        std::memcpy(g_dns6_override.data(), info, g_dns6_override.size());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetIfList() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetIfListOnce() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

const char* PS4_SYSV_ABI sceNetGetIfName(u32 index) {
    static constexpr std::array<const char*, 10> Names = {
        "lo0", "eth0", "eth1", "dbg0", "wlan0", "wlan1", "gbe0", "bt0", "phone0", "pppoe0"};
    if (index >= Names.size()) {
        g_net_errno = ORBIS_NET_EINVAL;
        return "";
    }
    return Names[index];
}

s32 PS4_SYSV_ABI sceNetGetIfnameNumList() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetMacAddress(OrbisNetEtherAddr* addr, s32 flags) {
    LOG_DEBUG(Lib_Net, "flags = {:#x}", flags);
    if (addr == nullptr) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::array<u8, 6> mac{};
    const auto hooks = GetSystemHooks();
    if (hooks.mac_address && !hooks.mac_address(&mac)) {
        LOG_WARNING(Lib_Net, "host MAC address not available");
    }
    std::memcpy(addr->data, mac.data(), mac.size());
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetMemoryPoolStats(s32 memid, OrbisNetMemoryPoolStats* stat) {
    std::scoped_lock lock{g_pools_mutex};
    const Pool* pool = FindPool(memid);
    if (pool == nullptr) {
        return SetErrno(ORBIS_NET_EBADF);
    }
    if (stat == nullptr) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    *stat = {};
    stat->pool_size = static_cast<u64>(pool->size);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetNameToIndex() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetpeername(OrbisNetId s, OrbisNetSockaddr* addr, u32* paddrlen) {
    if (addr == nullptr || paddrlen == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.p2p) {
        P2P::Endpoint peer;
        u16 vport = 0;
        const auto r = Core::Net::P2PSocketGetPeerName(s, &peer, &vport);
        if (r.error == Error::Ok) {
            ToOrbisP2PAddress(peer, vport, KindOf(info), addr, paddrlen);
        }
        return Return(r);
    }
    sockaddr_storage host{};
    socklen_t host_len = sizeof(host);
    const auto r = Core::Net::SocketGetPeerName(s, reinterpret_cast<sockaddr*>(&host), &host_len);
    if (r.error == Error::Ok) {
        ToOrbisSockaddr(reinterpret_cast<sockaddr*>(&host), host_len, addr, paddrlen);
    }
    return Return(r);
}

s32 PS4_SYSV_ABI sceNetGetRandom(u32* out) {
    if (out == nullptr) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    static std::mutex mutex;
    static std::mt19937 rng{std::random_device{}()};
    std::scoped_lock lock{mutex};
    *out = static_cast<u32>(rng());
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetRouteInfo() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetSockInfo(OrbisNetId s, OrbisNetSockInfo* info, s32 n, s32 flags) {
    LOG_DEBUG(Lib_Net, "s = {}, n = {}, flags = {:#x}", s, n, flags);
    if (info == nullptr) {
        // No buffer and s < 0: return the socket count.
        return s < 0 ? static_cast<s32>(Core::Net::ListSockets().size())
                     : SetErrno(ORBIS_NET_EINVAL);
    }
    if (n <= 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    if (s >= 0) {
        if (!FillSockInfo(s, info)) {
            return SetErrno(ORBIS_NET_EBADF);
        }
        return 1;
    }
    s32 written = 0;
    for (const s32 id : Core::Net::ListSockets()) {
        if (written == n) {
            break;
        }
        written += FillSockInfo(id, &info[written]) ? 1 : 0; // closed meanwhile
    }
    return written;
}

s32 PS4_SYSV_ABI sceNetGetSockInfo6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetsockname(OrbisNetId s, OrbisNetSockaddr* addr, u32* paddrlen) {
    if (addr == nullptr || paddrlen == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.p2p) {
        u16 udp_port = 0;
        u16 vport = 0;
        const auto r = Core::Net::P2PSocketGetName(s, &udp_port, &vport);
        if (r.error == Error::Ok) {
            // TODO: reports INADDR_ANY. maybe need to  report the advertised (NAT) address.
            ToOrbisP2PAddress(P2P::Endpoint::IPv4("0.0.0.0", udp_port), vport, KindOf(info), addr,
                              paddrlen);
        }
        return Return(r);
    }
    sockaddr_storage host{};
    socklen_t host_len = sizeof(host);
    const auto r = Core::Net::SocketGetName(s, reinterpret_cast<sockaddr*>(&host), &host_len);
    if (r.error == Error::Ok) {
        ToOrbisSockaddr(reinterpret_cast<sockaddr*>(&host), host_len, addr, paddrlen);
    }
    return Return(r);
}

static s32 sceNetGetsockoptImpl(OrbisNetId s, s32 level, s32 optname, void* optval, u32* optlen) {
    if (optval == nullptr || optlen == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    const auto write_int = [&](s64 value) -> s32 {
        if (*optlen < sizeof(s32)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        const s32 v = static_cast<s32>(std::clamp<s64>(value, INT32_MIN, INT32_MAX));
        std::memcpy(optval, &v, sizeof(v));
        *optlen = sizeof(v);
        return ORBIS_OK;
    };

    const OptionRule* rule = FindOptionRule(level, optname);
    if (rule == nullptr || !rule->get) {
        return SetErrno(ORBIS_NET_ENOPROTOOPT);
    }
    if (!(rule->valid_for & KindBit(info))) {
        if (!rule->others_ignored) {
            return SetErrno(ORBIS_NET_EPROCUNAVAIL);
        }
        return write_int(StoredOption(s, level, optname, info));
    }
    Core::Net::SocketAttributes attributes;
    Core::Net::SocketGetAttributes(s, &attributes);

    if (level == ORBIS_NET_SOL_SOCKET) {
        switch (optname) {
        case ORBIS_NET_SO_NBIO:
            return write_int(info.nonblocking ? 1 : 0);
        case ORBIS_NET_SO_RCVTIMEO:
            return write_int(info.rcv_timeout_us);
        case ORBIS_NET_SO_SNDTIMEO:
            return write_int(info.snd_timeout_us);
        case ORBIS_NET_SO_CONNECTTIMEO:
            return write_int(info.connect_timeout_us);
        case ORBIS_NET_SO_ACCEPTTIMEO:
            return write_int(info.accept_timeout_us);
        case BsdRcvTimeo:
        case BsdSndTimeo:
            return WriteTimeval(optname == BsdRcvTimeo ? info.rcv_timeout_us : info.snd_timeout_us,
                                optval, optlen);
        case ORBIS_NET_SO_REUSEADDR:
            return write_int(info.reuse_addr ? 1 : 0);
        case ORBIS_NET_SO_TYPE:
            return write_int(ToOrbisSocketType(info.type, info.p2p));
        case ORBIS_NET_SO_ERROR:
            return write_int(info.pending_error == Error::Ok ? 0
                                                             : ToOrbisErrno(info.pending_error));
        case ORBIS_NET_SO_ERROR_EX:
            // Full SCE error code. Reading either option clears the error.
            return write_int(info.pending_error == Error::Ok
                                 ? 0
                                 : ORBIS_NET_ERROR_BASE | ToOrbisErrno(info.pending_error));
        case ORBIS_NET_SO_SNDBUF:
            // PS4 value. Linux reports double what was set.
            return write_int(attributes.snd_buf != 0 ? attributes.snd_buf
                                                     : DefaultSendBuffer(info.type));
        case ORBIS_NET_SO_RCVBUF:
            return write_int(attributes.rcv_buf != 0 ? attributes.rcv_buf
                                                     : DefaultReceiveBuffer(info.type));
        case ORBIS_NET_SO_POLICY:
            return write_int(attributes.policy);
        case ORBIS_NET_SO_PRIORITY:
            return write_int(attributes.priority);
        case ORBIS_NET_SO_USECRYPTO:
        case ORBIS_NET_SO_USESIGNATURE: {
            bool crypto = false;
            bool signature = false;
            Core::Net::P2PSocketGetProtection(s, &crypto, &signature);
            return write_int((optname == ORBIS_NET_SO_USECRYPTO ? crypto : signature) ? 1 : 0);
        }
        default:
            break;
        }
    }

    if (level == ORBIS_NET_IPPROTO_UDP && optname == ORBIS_NET_UDP_SND_ON_SUSPEND) {
        // Only onoff is stored.
        if (*optlen < sizeof(OrbisNetUdpSndOnSuspend)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        OrbisNetUdpSndOnSuspend value{};
        value.onoff = StoredOption(s, level, optname, info);
        std::memcpy(optval, &value, sizeof(value));
        *optlen = sizeof(value);
        return ORBIS_OK;
    }
    const auto option = ToHostOption(level, optname);
    if (level == ORBIS_NET_SOL_SOCKET && optname == ORBIS_NET_SO_LINGER && info.p2p) {
        if (*optlen < sizeof(OrbisNetLinger)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        const OrbisNetLinger guest{StoredOption(s, level, optname, info),
                                   StoredOption(s, level, LingerSecondsKey, info)};
        std::memcpy(optval, &guest, sizeof(guest));
        *optlen = sizeof(guest);
        return ORBIS_OK;
    }
#ifdef _WIN32
    if (level == ORBIS_NET_IPPROTO_TCP && optname == ORBIS_NET_TCP_MAXSEG && !info.p2p &&
        attributes.stored_options.contains({level, optname})) {
        return write_int(attributes.stored_options.at({level, optname}));
    }
#endif
    if (info.p2p || !option || rule->stored) {
        const s32 value = StoredOption(s, level, optname, info);
        if (rule->byte_or_int && *optlen == 1) {
            *static_cast<u8*>(optval) = static_cast<u8>(value);
            return ORBIS_OK;
        }
        return write_int(value);
    }
    switch (option->value) {
    case OptionValue::Int: {
        int value = 0;
        socklen_t len = sizeof(value);
        const auto r = Core::Net::SocketGetHostOption(s, option->level, option->name, &value, &len);
        if (r.error != Error::Ok) {
            return Return(r);
        }
        if (rule->byte_or_int && *optlen == 1) {
            *static_cast<u8*>(optval) = static_cast<u8>(value);
            return ORBIS_OK;
        }
        return write_int(value);
    }
    case OptionValue::Linger: {
        if (*optlen < sizeof(OrbisNetLinger)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        linger host{};
        socklen_t len = sizeof(host);
        const auto r = Core::Net::SocketGetHostOption(s, option->level, option->name, &host, &len);
        if (r.error != Error::Ok) {
            return Return(r);
        }
        const OrbisNetLinger guest{host.l_onoff, host.l_linger};
        std::memcpy(optval, &guest, sizeof(guest));
        *optlen = sizeof(guest);
        return ORBIS_OK;
    }
    case OptionValue::Raw: {
        socklen_t len = static_cast<socklen_t>(*optlen);
        const auto r = Core::Net::SocketGetHostOption(s, option->level, option->name, optval, &len);
        if (r.error == Error::Ok) {
            *optlen = static_cast<u32>(len);
        }
        return Return(r);
    }
    }
    return SetErrno(ORBIS_NET_ENOPROTOOPT);
}

s32 PS4_SYSV_ABI sceNetGetsockopt(OrbisNetId s, s32 level, s32 optname, void* optval, u32* optlen) {
    const s32 r = sceNetGetsockoptImpl(s, level, optname, optval, optlen);
    if (r == ORBIS_OK && optval != nullptr && optlen != nullptr && *optlen >= sizeof(s32)) {
        s32 value;
        std::memcpy(&value, optval, sizeof(value));
        LOG_DEBUG(Lib_Net, "s = {}, {} -> {}", s, OptionName(level, optname), value);
    } else {
        LOG_DEBUG(Lib_Net, "s = {}, {} -> {}", s, OptionName(level, optname),
                  r == ORBIS_OK ? "ok" : ErrorCodeName(r));
    }
    return r;
}

s32 PS4_SYSV_ABI sceNetGetStatisticsInfo(OrbisNetStatisticsInfo* info, s32 flags) {
    LOG_DEBUG(Lib_Net, "flags = {:#x}", flags);
    if (info == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    // TODO: no host equivalent. Report plenty free and nothing queued so games don't throttle.
    constexpr s32 PlentyFree = 16 * 1024 * 1024;
    *info = {PlentyFree, PlentyFree, 0, 0, PlentyFree, PlentyFree};
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetGetStatisticsInfoInternal() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

// Process time in microseconds. No return value, a null pointer is ignored.
void PS4_SYSV_ABI sceNetGetSystemTime(u64* out) {
    if (out != nullptr) {
        *out = Core::GetGuestProcessTime();
    }
}

u32 PS4_SYSV_ABI sceNetHtonl(u32 host32) {
    return ToBigEndian(host32);
}

u64 PS4_SYSV_ABI sceNetHtonll(u64 host64) {
    return ToBigEndian(host64);
}

u16 PS4_SYSV_ABI sceNetHtons(u16 host16) {
    return ToBigEndian(host16);
}

const char* PS4_SYSV_ABI sceNetInetNtop(s32 af, const void* src, char* dst, u32 size) {
    if (src == nullptr || dst == nullptr) {
        g_net_errno = ORBIS_NET_EFAULT;
        return nullptr;
    }
    const auto family = ToHostFamily(af);
    if (!family || (*family != AF_INET && *family != AF_INET6)) {
        g_net_errno = ORBIS_NET_EAFNOSUPPORT;
        return nullptr;
    }
    // TODO: uses host inet_ntop. glibc matches FreeBSD, Windows may format some IPv6
    // addresses differently.
    if (inet_ntop(*family, const_cast<void*>(src), dst, size) == nullptr) {
        g_net_errno = ORBIS_NET_ENOSPC;
        return nullptr;
    }
    return dst;
}

s32 PS4_SYSV_ABI sceNetInetNtopWithScopeId() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetInetPton(s32 af, const char* src, void* dst) {
    if (src == nullptr || dst == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    const auto family = ToHostFamily(af);
    if (!family || (*family != AF_INET && *family != AF_INET6)) {
        return SetErrno(ORBIS_NET_EAFNOSUPPORT);
    }
    return inet_pton(*family, src, dst); // 1 on success, 0 for malformed text
}

s32 PS4_SYSV_ABI sceNetInetPtonEx(s32 af, const char* src, void* dst, s32 flags) {
    // TODO: flags unknown (IPv6 scope?). IPv4 needs none.
    if (flags != 0) {
        LOG_WARNING(Lib_Net, "ignoring flags {:#x}", flags);
    }
    return sceNetInetPton(af, src, dst);
}

s32 PS4_SYSV_ABI sceNetInetPtonWithScopeId() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetInfoDumpStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetInfoDumpStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetInit() {
    LOG_INFO(Lib_Net, "called");
    static const bool host_ready = Host::Initialize();
    if (!host_ready) {
        LOG_ERROR(Lib_Net, "host networking could not be initialized");
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetInitParam() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetIoctl(OrbisNetId s, u64 cmd, void* data) {
    LOG_DEBUG(Lib_Net, "s = {}, cmd = {:#x}", s, cmd);
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (!info.p2p) {
        constexpr u32 Fionbio = 0x8004667e;
        constexpr u32 Fionread = 0x4004667f;
        switch (static_cast<u32>(cmd)) {
        case Fionbio:
            if (data == nullptr) {
                return SetErrno(ORBIS_NET_EFAULT);
            }
            return Return(Core::Net::SocketSetNonBlocking(s, *static_cast<const s32*>(data) != 0));
        case Fionread: {
            if (data == nullptr) {
                return SetErrno(ORBIS_NET_EFAULT);
            }
            const auto r = Core::Net::SocketBytesReadable(s);
            if (r.error != Error::Ok) {
                return Return(r);
            }
            *static_cast<s32*>(data) = static_cast<s32>(r.value);
            return ORBIS_OK;
        }
        default:
            LOG_WARNING(Lib_Net, "unsupported ioctl {:#x} on a non-P2P socket", cmd);
            return SetErrno(ORBIS_NET_EINVAL);
        }
    }
    const u16 np_port = sceNetHtons(GetP2PBoundPort());
    if (const int e = P2PKeyIoctl(*GetP2PKeyring(), np_port, cmd, data); e != 0) {
        LOG_WARNING(Lib_Net, "P2P ioctl {:#x} failed: {}", cmd, e);
        return SetErrno(e);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetListen(OrbisNetId s, s32 backlog) {
    LOG_INFO(Lib_Net, "s = {}, backlog = {}", s, backlog);
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.p2p && !IsP2PBound(s)) {
        return SetErrno(ORBIS_NET_EINVAL); // P2P listeners must be bound
    }
    return Return(Core::Net::SocketListen(s, backlog));
}

void* PS4_SYSV_ABI sceNetMemoryAllocate(s64 size, s32 flags) {
    if (size <= 0) {
        return nullptr;
    }
    constexpr s32 ZeroFill = 2;
    return (flags & ZeroFill) != 0 ? std::calloc(1, static_cast<size_t>(size))
                                   : std::malloc(static_cast<size_t>(size));
}

void PS4_SYSV_ABI sceNetMemoryFree(void* ptr) {
    std::free(ptr);
}

u32 PS4_SYSV_ABI sceNetNtohl(u32 net32) {
    return ToBigEndian(net32);
}

u64 PS4_SYSV_ABI sceNetNtohll(u64 net64) {
    return ToBigEndian(net64);
}

u16 PS4_SYSV_ABI sceNetNtohs(u16 net16) {
    return ToBigEndian(net16);
}

s32 PS4_SYSV_ABI sceNetPoolCreate(const char* name, s32 size, s32 flags) {
    LOG_INFO(Lib_Net, "name = {}, size = {}, flags = {:#x}", name != nullptr ? name : "", size,
             flags);
    if (name != nullptr &&
        strnlen(name, ORBIS_NET_DEBUG_NAME_LEN_MAX + 1) > ORBIS_NET_DEBUG_NAME_LEN_MAX) {
        return ORBIS_NET_ERROR_ENAMETOOLONG;
    }
    if (flags != 0 || size < MinPoolSize) {
        return ORBIS_NET_ERROR_EINVAL;
    }
    const auto* cur_proc = Core::TryCurProc();
    const s32 owner_pid = cur_proc ? cur_proc->pid : 0;
    std::scoped_lock lock{g_pools_mutex};
    const size_t proc_pools = std::ranges::count_if(g_pools, [owner_pid](const Pool& pool) {
        return pool.in_use && pool.owner_pid == owner_pid;
    });
    if (proc_pools >= MaxPoolsPerProc) {
        return ORBIS_NET_ERROR_ENFILE;
    }
    for (size_t i = 0; i < g_pools.size(); ++i) {
        if (!g_pools[i].in_use) {
            g_pools[i] = {true, size, 0, owner_pid};
            return FirstPoolId + static_cast<s32>(i);
        }
    }
    return ORBIS_NET_ERROR_ENFILE;
}

s32 PS4_SYSV_ABI sceNetPoolDestroy(s32 pool_id) {
    LOG_INFO(Lib_Net, "pool_id = {}", pool_id);
    std::scoped_lock lock{g_pools_mutex};
    Pool* pool = FindPool(pool_id);
    if (pool == nullptr) {
        return ORBIS_NET_ERROR_EBADF;
    }
    if (pool->users > 0) {
        return ORBIS_NET_ERROR_ENOTEMPTY;
    }
    *pool = {};
    return ORBIS_OK;
}

void CleanupProcessNet(s32 pid) {
    std::scoped_lock lock{g_pools_mutex};
    for (size_t i = 0; i < g_pools.size(); ++i) {
        if (!g_pools[i].in_use || g_pools[i].owner_pid != pid) {
            continue;
        }
        const s32 pool_id = FirstPoolId + static_cast<s32>(i);
        std::erase_if(g_resolver_pools,
                      [pool_id](const auto& entry) { return entry.second == pool_id; });
        g_pools[i] = {};
    }
}

s32 PS4_SYSV_ABI sceNetPppoeStart() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetPppoeStop() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetRecv(OrbisNetId s, void* buf, u64 len, s32 flags) {
    return sceNetRecvfrom(s, buf, len, flags, nullptr, nullptr);
}

static s32 sceNetRecvfromImpl(OrbisNetId s, void* buf, u64 len, s32 flags, OrbisNetSockaddr* addr,
                              u32* paddrlen, std::vector<s32>* recv_fds = nullptr) {
    const auto msg = ToHostMsgFlags(flags);
    if (msg.peeklen && buf == nullptr) {
        // MSG_PEEKLEN with no buffer: peek into our own and return the size waiting.
        std::vector<u8> scratch(static_cast<size_t>(std::min<u64>(len, MaxPeekLen)));
        return sceNetRecvfrom(s, scratch.data(), scratch.size(),
                              (flags & ~ORBIS_NET_MSG_PEEKLEN) | ORBIS_NET_MSG_PEEK, addr,
                              paddrlen);
    }
    if (buf == nullptr && len != 0) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    if (paddrlen == nullptr) {
        addr = nullptr; // FreeBSD: no length, no address, not an error
    }
    if (msg.unsupported != 0) {
        LOG_WARNING(Lib_Net, "ignoring flags {:#x}", msg.unsupported);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.p2p) {
        P2P::Endpoint from;
        u16 from_vport = 0;
        const auto r = Core::Net::P2PSocketRecvFrom(s, buf, static_cast<size_t>(len), msg.peek,
                                                    msg.dontwait, addr ? &from : nullptr,
                                                    addr ? &from_vport : nullptr, msg.waitall);
        if (r.error == Error::Ok && addr != nullptr) {
            ToOrbisP2PAddress(from, from_vport, KindOf(info), addr, paddrlen);
        }
        return Return(r);
    }
    sockaddr_storage host{};
    socklen_t host_len = sizeof(host);
    const auto r = Core::Net::SocketRecvFrom(
        s, buf, static_cast<size_t>(len), msg.host, msg.dontwait,
        addr ? reinterpret_cast<sockaddr*>(&host) : nullptr, addr ? &host_len : nullptr, recv_fds);
    if (r.error == Error::Ok && addr != nullptr) {
        ToOrbisSockaddr(reinterpret_cast<sockaddr*>(&host), host_len, addr, paddrlen);
    }
    return Return(r);
}

s32 PS4_SYSV_ABI sceNetRecvfrom(OrbisNetId s, void* buf, u64 len, s32 flags, OrbisNetSockaddr* addr,
                                u32* paddrlen) {
    AbortIfTerminating();
    const s32 r = sceNetRecvfromImpl(s, buf, len, flags, addr, paddrlen);
    AbortIfTerminating();
    if (r > 0) {
        CountTraffic(s, false, r);
        if (addr != nullptr && paddrlen != nullptr) {
            NoteP2PPeer(s, false, addr, *paddrlen);
        }
    }
    LOG_TRACE(Lib_Net, "s = {}, len = {}, flags = {:#x} -> {}{}", s, len, flags,
              r >= 0 ? std::to_string(r) : ErrorCodeName(r),
              r >= 0 && addr != nullptr && paddrlen != nullptr
                  ? " from " + FormatSockaddr(addr, *paddrlen)
                  : std::string{});
    return r;
}

constexpr u32 OrbisCmsgAlign(u32 len) {
    return (len + 7u) & ~7u;
}
constexpr u32 OrbisCmsgHeaderSpace = OrbisCmsgAlign(sizeof(OrbisNetCmsghdr));

static s32 sceNetRecvmsgImpl(OrbisNetId s, OrbisNetMsghdr* msg, s32 flags) {
    if (msg == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    if ((flags & ORBIS_NET_MSG_PEEKLEN) == ORBIS_NET_MSG_PEEKLEN) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    std::vector<u8> buffer;
    if (const int e = GatherSize(*msg, &buffer); e != 0) {
        return SetErrno(e);
    }
    u32 namelen = msg->msg_name != nullptr ? msg->msg_namelen : 0;
    const u32 control_cap = msg->msg_control != nullptr ? msg->msg_controllen : 0;
    std::vector<s32> recv_fds;
    const s32 r = sceNetRecvfromImpl(s, buffer.data(), buffer.size(), flags,
                                     static_cast<OrbisNetSockaddr*>(msg->msg_name),
                                     msg->msg_name != nullptr ? &namelen : nullptr, &recv_fds);
    if (r < 0) {
        return r;
    }
    size_t offset = 0;
    for (s32 i = 0; i < msg->msg_iovlen && offset < static_cast<size_t>(r); ++i) {
        const size_t chunk =
            std::min<size_t>(msg->msg_iov[i].iov_len, static_cast<size_t>(r) - offset);
        std::memcpy(msg->msg_iov[i].iov_base, buffer.data() + offset, chunk);
        offset += chunk;
    }
    msg->msg_namelen = namelen;
    msg->msg_flags = 0;
    if (msg->msg_control != nullptr) {
        msg->msg_controllen = 0;
    }
    if (!recv_fds.empty()) {
        for (s32& fd : recv_fds) {
            if (const s32 local_fd = Kernel::posix_dup(fd); local_fd >= 0) {
                Kernel::posix_close(fd);
                fd = local_fd;
            }
        }
        const u32 data_len = static_cast<u32>(recv_fds.size() * sizeof(s32));
        const u32 cmsg_len = OrbisCmsgHeaderSpace + data_len;
        const u32 cmsg_space = OrbisCmsgHeaderSpace + OrbisCmsgAlign(data_len);
        if (msg->msg_control != nullptr && control_cap >= cmsg_len) {
            const u32 out_len = std::min(control_cap, cmsg_space);
            auto* dst = static_cast<u8*>(msg->msg_control);
            std::memset(dst, 0, out_len);
            const OrbisNetCmsghdr hdr{cmsg_len, ORBIS_NET_SOL_SOCKET, ORBIS_NET_SCM_RIGHTS};
            std::memcpy(dst, &hdr, sizeof(hdr));
            std::memcpy(dst + OrbisCmsgHeaderSpace, recv_fds.data(), data_len);
            msg->msg_controllen = out_len;
        } else {
            if (msg->msg_control != nullptr) {
                msg->msg_flags |= ORBIS_NET_MSG_CTRUNC;
            }
            for (const s32 fd : recv_fds) {
                Kernel::posix_close(fd);
            }
        }
    }
    return r;
}

s32 PS4_SYSV_ABI sceNetRecvmsg(OrbisNetId s, OrbisNetMsghdr* msg, s32 flags) {
    AbortIfTerminating();
    const s32 r = sceNetRecvmsgImpl(s, msg, flags);
    AbortIfTerminating();
    if (r > 0) {
        CountTraffic(s, false, r);
    }
    LOG_TRACE(Lib_Net, "s = {}, flags = {:#x} -> {}", s, flags,
              r >= 0 ? std::to_string(r) : ErrorCodeName(r));
    return r;
}

s32 PS4_SYSV_ABI sceNetResolverAbort(OrbisNetId rid, s32 flags) {
    LOG_DEBUG(Lib_Net, "rid = {}, flags = {:#x}", rid, flags);
    const int e = AbortResolver(rid, static_cast<u32>(flags));
    return e == 0 ? ORBIS_OK : SetErrno(e);
}

// Not implemented. Fail rather than report success with nothing written.
s32 PS4_SYSV_ABI sceNetResolverConnect() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENOSUPPORT);
}

// Not implemented. Fail rather than report success with nothing written.
s32 PS4_SYSV_ABI sceNetResolverConnectAbort() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENOSUPPORT);
}

// Not implemented. Fail rather than report success with nothing written.
s32 PS4_SYSV_ABI sceNetResolverConnectCreate() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENOSUPPORT);
}

// Not implemented. Fail rather than report success with nothing written.
s32 PS4_SYSV_ABI sceNetResolverConnectDestroy() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENOSUPPORT);
}

void ReleaseResolverPool(OrbisNetId rid) {
    std::scoped_lock lock{g_pools_mutex};
    if (const auto it = g_resolver_pools.find(rid); it != g_resolver_pools.end()) {
        if (Pool* pool = FindPool(it->second)) {
            --pool->users;
        }
        g_resolver_pools.erase(it);
    }
}

OrbisNetId PS4_SYSV_ABI sceNetResolverCreate(const char* name, s32 poolid, s32 flags) {
    LOG_INFO(Lib_Net, "name = {}, poolid = {}, flags = {:#x}", name != nullptr ? name : "", poolid,
             flags);
    if (flags != 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    if (name != nullptr &&
        strnlen(name, ORBIS_NET_DEBUG_NAME_LEN_MAX + 1) > ORBIS_NET_DEBUG_NAME_LEN_MAX) {
        return SetErrno(ORBIS_NET_ENAMETOOLONG);
    }
    std::scoped_lock lock{g_pools_mutex};
    Pool* pool = FindPool(poolid);
    if (pool == nullptr) {
        LOG_ERROR(Lib_Net, "unknown memory pool id {}", poolid);
        return SetErrno(ORBIS_NET_EBADF);
    }
    const s32 id = CreateResolver(name != nullptr ? name : "");
    if (id < 0) {
        return SetErrno(-id);
    }
    // The resolver holds its pool until destroyed.
    ++pool->users;
    g_resolver_pools[id] = poolid;
    return id;
}

s32 PS4_SYSV_ABI sceNetResolverDestroy(OrbisNetId rid) {
    LOG_DEBUG(Lib_Net, "rid = {}", rid);
    const int e = DestroyResolver(rid);
    if (e != 0) {
        return SetErrno(e);
    }
    ReleaseResolverPool(rid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetResolverGetError(OrbisNetId rid, s32* status) {
    if (status == nullptr) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    const int e = ResolverGetError(rid, status);
    LOG_DEBUG(Lib_Net, "rid = {}, status = {:#x}", rid, static_cast<u32>(e == 0 ? *status : 0));
    return e == 0 ? ORBIS_OK : SetErrno(e);
}

s32 PS4_SYSV_ABI sceNetResolverStartAton(OrbisNetId rid, const OrbisNetInAddr* addr, char* hostname,
                                         s32 len, s32 timeout, s32 retry, s32 flags) {
    LOG_INFO(Lib_Net, "rid = {}, timeout = {}, retry = {}, flags = {:#x}", rid, timeout, retry,
             flags);
    return ResolverReturn(
        ResolverStartAton(rid, addr, hostname, len, (flags & ORBIS_NET_RESOLVER_ASYNC) != 0));
}

// Not implemented. Fail rather than report success with nothing written.
s32 PS4_SYSV_ABI sceNetResolverStartAton6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENOSUPPORT);
}

s32 PS4_SYSV_ABI sceNetResolverStartNtoa(OrbisNetId rid, const char* hostname, OrbisNetInAddr* addr,
                                         s32 timeout, s32 retry, s32 flags) {
    LOG_INFO(Lib_Net, "rid = {}, hostname = {}, timeout = {}, retry = {}, flags = {:#x}", rid,
             hostname != nullptr ? hostname : "", timeout, retry, flags);
    return ResolverReturn(
        ResolverStartNtoa(rid, hostname, {addr, nullptr}, (flags & ORBIS_NET_RESOLVER_ASYNC) != 0,
                          (flags & ORBIS_NET_RESOLVER_START_NTOA_DISABLE_IPADDRESS) != 0));
}

// Not implemented. Fail rather than report success with nothing written.
s32 PS4_SYSV_ABI sceNetResolverStartNtoa6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENOSUPPORT);
}

s32 PS4_SYSV_ABI sceNetResolverStartNtoaMultipleRecords(OrbisNetId rid, const char* hostname,
                                                        OrbisNetResolverInfo* info, s32 timeout,
                                                        s32 retry, s32 flags) {
    LOG_INFO(Lib_Net, "rid = {}, hostname = {}, timeout = {}, retry = {}, flags = {:#x}", rid,
             hostname != nullptr ? hostname : "", timeout, retry, flags);
    return ResolverReturn(
        ResolverStartNtoa(rid, hostname, {nullptr, info}, (flags & ORBIS_NET_RESOLVER_ASYNC) != 0,
                          (flags & ORBIS_NET_RESOLVER_START_NTOA_DISABLE_IPADDRESS) != 0));
}

// Flags 0x1000000 ask for AAAA records and 0x2000000 for A and AAAA. Only IPv4 is looked up,
// so AAAA-only has no records and A+AAAA returns the A records.
s32 PS4_SYSV_ABI sceNetResolverStartNtoaMultipleRecordsEx(OrbisNetId rid, const char* hostname,
                                                          OrbisNetResolverInfo* info, s32 timeout,
                                                          s32 retry, s32 flags) {
    LOG_INFO(Lib_Net, "rid = {}, hostname = {}, timeout = {}, retry = {}, flags = {:#x}", rid,
             hostname != nullptr ? hostname : "", timeout, retry, flags);
    constexpr u32 Aaaa = 0x1000000;
    constexpr u32 AAndAaaa = 0x2000000;
    if ((static_cast<u32>(flags) & 0xfccefffeu) != 0) {
        return ResolverReturn(ORBIS_NET_ERROR_EINVAL);
    }
    if ((flags & Aaaa) != 0 && (flags & AAndAaaa) == 0) {
        LOG_WARNING(Lib_Net, "AAAA lookup of {} not supported",
                    hostname != nullptr ? hostname : "");
        return ResolverReturn(ORBIS_NET_ERROR_RESOLVER_ENORECORD);
    }
    return ResolverReturn(
        ResolverStartNtoa(rid, hostname, {nullptr, info}, (flags & ORBIS_NET_RESOLVER_ASYNC) != 0,
                          (flags & ORBIS_NET_RESOLVER_START_NTOA_DISABLE_IPADDRESS) != 0));
}

s32 PS4_SYSV_ABI sceNetSend(OrbisNetId s, const void* buf, u64 len, s32 flags) {
    return sceNetSendto(s, buf, len, flags, nullptr, 0);
}

static s32 sceNetSendtoImpl(OrbisNetId s, const void* buf, u64 len, s32 flags,
                            const OrbisNetSockaddr* addr, u32 addrlen,
                            std::span<const s32> send_fds = {});

static s32 sceNetSendmsgImpl(OrbisNetId s, const OrbisNetMsghdr* msg, s32 flags) {
    if (msg == nullptr) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    std::vector<s32> dup_fds;
    const auto close_dups = [&]() {
        for (const s32 fd : dup_fds) {
            Kernel::posix_close(fd);
        }
        dup_fds.clear();
    };
    if (msg->msg_control != nullptr && msg->msg_controllen != 0) {
        if (msg->msg_controllen < sizeof(OrbisNetCmsghdr)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        const auto* base = static_cast<const u8*>(msg->msg_control);
        u32 offset = 0;
        while (offset + sizeof(OrbisNetCmsghdr) <= msg->msg_controllen) {
            OrbisNetCmsghdr hdr{};
            std::memcpy(&hdr, base + offset, sizeof(hdr));
            if (hdr.cmsg_len < sizeof(OrbisNetCmsghdr) ||
                hdr.cmsg_len > msg->msg_controllen - offset) {
                close_dups();
                return SetErrno(ORBIS_NET_EINVAL);
            }
            if (hdr.cmsg_level == ORBIS_NET_SOL_SOCKET && hdr.cmsg_type == ORBIS_NET_SCM_RIGHTS) {
                if (hdr.cmsg_len >= OrbisCmsgHeaderSpace) {
                    const u32 data_len = hdr.cmsg_len - OrbisCmsgHeaderSpace;
                    const u32 count = data_len / sizeof(s32);
                    for (u32 i = 0; i < count; ++i) {
                        s32 src_fd = -1;
                        std::memcpy(&src_fd, base + offset + OrbisCmsgHeaderSpace + i * sizeof(s32),
                                    sizeof(src_fd));
                        const s32 dup_fd = Kernel::posix_dup(src_fd);
                        if (dup_fd < 0) {
                            close_dups();
                            return SetErrno(ORBIS_NET_EBADF);
                        }
                        dup_fds.push_back(dup_fd);
                    }
                }
            } else {
                LOG_WARNING(Lib_Net, "ancillary data ignored (level={:#x}, type={:#x}, len={})",
                            hdr.cmsg_level, hdr.cmsg_type, hdr.cmsg_len);
            }
            const u32 step = OrbisCmsgAlign(hdr.cmsg_len);
            if (step == 0 || step > msg->msg_controllen - offset) {
                break;
            }
            offset += step;
        }
    }
    // Gather into one buffer so a datagram goes out whole.
    std::vector<u8> buffer;
    if (const int e = GatherSize(*msg, &buffer); e != 0) {
        close_dups();
        return SetErrno(e);
    }
    size_t offset = 0;
    for (s32 i = 0; i < msg->msg_iovlen; ++i) {
        std::memcpy(buffer.data() + offset, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len);
        offset += msg->msg_iov[i].iov_len;
    }
    const s32 r = sceNetSendtoImpl(s, buffer.data(), buffer.size(), flags,
                                   static_cast<const OrbisNetSockaddr*>(msg->msg_name),
                                   msg->msg_namelen, dup_fds);
    if (r <= 0) {
        close_dups();
    }
    return r;
}

s32 PS4_SYSV_ABI sceNetSendmsg(OrbisNetId s, const OrbisNetMsghdr* msg, s32 flags) {
    AbortIfTerminating();
    const s32 r = sceNetSendmsgImpl(s, msg, flags);
    AbortIfTerminating();
    if (r > 0) {
        CountTraffic(s, true, r);
    }
    LOG_TRACE(Lib_Net, "s = {}, flags = {:#x} -> {}", s, flags,
              r >= 0 ? std::to_string(r) : ErrorCodeName(r));
    return r;
}

static s32 sceNetSendtoImpl(OrbisNetId s, const void* buf, u64 len, s32 flags,
                            const OrbisNetSockaddr* addr, u32 addrlen,
                            std::span<const s32> send_fds) {
    if (buf == nullptr && len != 0) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    const auto msg = ToHostMsgFlags(flags);
    if (msg.unsupported != 0) {
        LOG_WARNING(Lib_Net, "ignoring flags {:#x}", msg.unsupported);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }
    if (info.type != SOCK_STREAM) {
        Core::Net::SocketAttributes attributes;
        Core::Net::SocketGetAttributes(s, &attributes);
        const s32 limit = info.type == SOCK_RAW     ? MaxRawSend
                          : attributes.snd_buf != 0 ? attributes.snd_buf
                                                    : DefaultSendBuffer(info.type);
        if (len > static_cast<u64>(limit)) {
            return SetErrno(ORBIS_NET_EMSGSIZE);
        }
    }
    if (addr != nullptr && info.connected) {
        if (info.type != SOCK_STREAM) {
            return SetErrno(ORBIS_NET_EISCONN);
        }
        addr = nullptr;
        addrlen = 0;
    }
    if (info.p2p) {
        P2P::Endpoint to;
        u16 to_vport = 0;
        if (addr != nullptr) {
            if (const int e = ToP2PAddress(addr, addrlen, KindOf(info), &to, &to_vport); e != 0) {
                return SetErrno(e);
            }
            if (info.type == SOCK_DGRAM && !IsCompleteP2PAddress(*addr, P2PKind::Datagram)) {
                return SetErrno(ORBIS_NET_EADDRNOTAVAIL);
            }
        }
        if ((msg.crypto || msg.signature) && info.type == SOCK_STREAM) {
            LOG_WARNING(Lib_Net,
                        "per-message protection ignored on a stream (fixed per connection)");
        }
        return Return(Core::Net::P2PSocketSendTo(s, buf, static_cast<size_t>(len), msg.dontwait,
                                                 addr ? &to : nullptr, to_vport,
                                                 {msg.crypto, msg.signature}));
    }
    sockaddr_storage host{};
    socklen_t host_len = 0;
    if (addr != nullptr) {
        if (const int e = ToHostSockaddr(addr, addrlen, &host, &host_len); e != 0) {
            return SetErrno(e);
        }
    }
    return Return(Core::Net::SocketSendTo(s, buf, static_cast<size_t>(len), msg.host, msg.dontwait,
                                          addr ? reinterpret_cast<sockaddr*>(&host) : nullptr,
                                          host_len, send_fds));
}

s32 PS4_SYSV_ABI sceNetSendto(OrbisNetId s, const void* buf, u64 len, s32 flags,
                              const OrbisNetSockaddr* addr, u32 addrlen) {
    AbortIfTerminating();
    const s32 r = sceNetSendtoImpl(s, buf, len, flags, addr, addrlen);
    AbortIfTerminating();
    if (r > 0) {
        CountTraffic(s, true, r);
        NoteP2PPeer(s, true, addr, addrlen);
    }
    LOG_TRACE(Lib_Net, "s = {}, len = {}, flags = {:#x}, to = {} -> {}", s, len, flags,
              addr != nullptr ? FormatSockaddr(addr, addrlen) : "connected peer",
              r >= 0 ? std::to_string(r) : ErrorCodeName(r));
    return r;
}

s32 PS4_SYSV_ABI sceNetSetDns6InfoToKernel() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSetDnsInfoToKernel() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSetsockopt(OrbisNetId s, s32 level, s32 optname, const void* optval,
                                  u32 optlen) {
    if (optval != nullptr && optlen >= sizeof(s32)) {
        s32 logged;
        std::memcpy(&logged, optval, sizeof(logged));
        LOG_DEBUG(Lib_Net, "s = {}, {} = {} (optlen {})", s, OptionName(level, optname), logged,
                  optlen);
    } else {
        LOG_DEBUG(Lib_Net, "s = {}, {} (optlen {})", s, OptionName(level, optname), optlen);
    }
    if (optval == nullptr && optlen != 0) {
        return SetErrno(ORBIS_NET_EFAULT);
    }
    Core::Net::SocketInfo info{};
    if (const auto r = Core::Net::SocketGetInfo(s, &info); r.error != Error::Ok) {
        return Return(r);
    }

    const OptionRule* rule = FindOptionRule(level, optname);
    if (rule == nullptr || !rule->set) {
        return SetErrno(ORBIS_NET_ENOPROTOOPT);
    }

    // Multicast TTL/loop also accept a single byte.
    s32 value = 0;
    bool has_int = false;
    if (optval != nullptr && optlen >= sizeof(s32)) {
        std::memcpy(&value, optval, sizeof(value));
        has_int = true;
    } else if (optval != nullptr && optlen == 1 && rule->byte_or_int) {
        value = *static_cast<const u8*>(optval);
        has_int = true;
    }
    const auto store = [&](s32 v) {
        return Return(Core::Net::SocketUpdateAttributes(
            s, [&](Core::Net::SocketAttributes& a) { a.stored_options[{level, optname}] = v; }));
    };

    if (!(rule->valid_for & KindBit(info))) {
        if (!rule->others_ignored) {
            return SetErrno(ORBIS_NET_EPROCUNAVAIL);
        }
        return has_int ? store(value) : ORBIS_OK;
    }

    if (level == ORBIS_NET_SOL_SOCKET) {
        switch (optname) {
        case ORBIS_NET_SO_NBIO:
            return has_int ? Return(Core::Net::SocketSetNonBlocking(s, value != 0))
                           : SetErrno(ORBIS_NET_EINVAL);
        case ORBIS_NET_SO_RCVTIMEO:
        case ORBIS_NET_SO_SNDTIMEO:
        case ORBIS_NET_SO_CONNECTTIMEO:
        case ORBIS_NET_SO_ACCEPTTIMEO: {
            if (!has_int) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            // Microseconds, <= 0 means no timeout.
            const std::chrono::microseconds timeout{std::max(value, 0)};
            switch (optname) {
            case ORBIS_NET_SO_RCVTIMEO:
                return Return(Core::Net::SocketSetRecvTimeout(s, timeout));
            case ORBIS_NET_SO_SNDTIMEO:
                return Return(Core::Net::SocketSetSendTimeout(s, timeout));
            case ORBIS_NET_SO_CONNECTTIMEO:
                return Return(Core::Net::SocketSetConnectTimeout(s, timeout));
            default:
                return Return(Core::Net::SocketSetAcceptTimeout(s, timeout));
            }
        }
        case BsdRcvTimeo:
        case BsdSndTimeo: {
            const auto timeout = ReadTimeval(optval, optlen);
            if (!timeout) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            return Return(optname == BsdRcvTimeo ? Core::Net::SocketSetRecvTimeout(s, *timeout)
                                                 : Core::Net::SocketSetSendTimeout(s, *timeout));
        }
        case ORBIS_NET_SO_REUSEADDR:
            return has_int ? Return(Core::Net::SocketSetReuseAddr(s, value != 0))
                           : SetErrno(ORBIS_NET_EINVAL);
        case ORBIS_NET_SO_REUSEPORT:
            if (!has_int) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            if (!info.p2p) {
                Core::Net::SocketSetReusePort(s, value != 0);
            }
            return store(value);
        case ORBIS_NET_SO_USECRYPTO:
        case ORBIS_NET_SO_USESIGNATURE: {
            if (!has_int) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            bool crypto = false;
            bool signature = false;
            Core::Net::P2PSocketGetProtection(s, &crypto, &signature);
            (optname == ORBIS_NET_SO_USECRYPTO ? crypto : signature) = value != 0;
            return Return(Core::Net::P2PSocketSetProtection(s, crypto, signature));
        }
        case ORBIS_NET_SO_SNDBUF:
        case ORBIS_NET_SO_RCVBUF: {
            if (!has_int || value <= 0) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            value = std::min(value, MaxSocketBuffer);
            Core::Net::SocketUpdateAttributes(s, [&](Core::Net::SocketAttributes& a) {
                (optname == ORBIS_NET_SO_SNDBUF ? a.snd_buf : a.rcv_buf) = value;
            });
            if (info.p2p || KindBit(info) == KindRaw) {
                return ORBIS_OK; // meaningless for RAW
            }
            break;
        }
        case ORBIS_NET_SO_POLICY:
            if (!has_int ||
                (value != ORBIS_NET_SOCK_POLICY_NA && (value < ORBIS_NET_SOCK_POLICY_NUM_MIN ||
                                                       value > ORBIS_NET_SOCK_POLICY_NUM_MAX))) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            return Return(Core::Net::SocketUpdateAttributes(
                s, [&](Core::Net::SocketAttributes& a) { a.policy = value; }));
        case ORBIS_NET_SO_PRIORITY:
            if (!has_int || value < ORBIS_NET_SOCK_PRIORITY_NUM_USER_MIN ||
                value > ORBIS_NET_SOCK_PRIORITY_NUM_USER_MAX) {
                return SetErrno(ORBIS_NET_EINVAL);
            }
            return Return(Core::Net::SocketUpdateAttributes(
                s, [&](Core::Net::SocketAttributes& a) { a.priority = value; }));
        case ORBIS_NET_SO_NAME: {
            const auto* text = static_cast<const char*>(optval);
            const size_t length = text ? strnlen(text, optlen) : 0;
            if (length > static_cast<size_t>(ORBIS_NET_DEBUG_NAME_LEN_MAX)) {
                return SetErrno(ORBIS_NET_ENAMETOOLONG);
            }
            return Return(Core::Net::SocketUpdateAttributes(s, [&](Core::Net::SocketAttributes& a) {
                a.name = {};
                std::memcpy(a.name.data(), text, length);
            }));
        }
        case ORBIS_NET_SO_ONESBCAST:
            // TODO: 255.255.255.255 isn't converted to the interface broadcast address. Hosts
            // deliver it on the LAN anyway.
            return has_int ? store(value) : SetErrno(ORBIS_NET_EINVAL);
        default:
            break;
        }
    }
    if (level == ORBIS_NET_IPPROTO_UDP && optname == ORBIS_NET_UDP_SND_ON_SUSPEND) {
        return SetSendOnSuspend(s, info, optval, optlen);
    }
    if (level == ORBIS_NET_IPPROTO_TCP && optname == ORBIS_NET_TCP_MSS_TO_ADVERTISE) {
        // 0 means the interface MSS.
        if (!has_int || (value != 0 && value < 216)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
    }

    const auto option = ToHostOption(level, optname);
    if (level == ORBIS_NET_SOL_SOCKET && optname == ORBIS_NET_SO_LINGER && info.p2p) {
        // Stored whole so getsockopt can return it.
        // TODO: not applied on P2P TCP close.
        if (optlen < sizeof(OrbisNetLinger)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        OrbisNetLinger guest;
        std::memcpy(&guest, optval, sizeof(guest));
        return Return(Core::Net::SocketUpdateAttributes(s, [&](Core::Net::SocketAttributes& a) {
            a.stored_options[{level, optname}] = guest.l_onoff;
            a.stored_options[{level, LingerSecondsKey}] = guest.l_linger;
        }));
    }
#ifdef _WIN32
    if (level == ORBIS_NET_IPPROTO_TCP && optname == ORBIS_NET_TCP_MAXSEG && !info.p2p) {
        // Windows can read TCP_MAXSEG but not set it, so just store it.
        if (!has_int) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        return store(value);
    }
#endif
    if (info.p2p || !option || rule->stored) {
        if (!has_int) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        if (!info.p2p && level == ORBIS_NET_IPPROTO_IP && optname == IpDontFrag) {
            if (const int e = SetHostDontFragment(s, value != 0); e != 0) {
                return SetErrno(e);
            }
        }
        return store(value);
    }
    switch (option->value) {
    case OptionValue::Int: {
        if (!has_int) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        const int host_value = value;
        return Return(Core::Net::SocketSetHostOption(s, option->level, option->name, &host_value,
                                                     sizeof(host_value)));
    }
    case OptionValue::Linger: {
        if (optlen < sizeof(OrbisNetLinger)) {
            return SetErrno(ORBIS_NET_EINVAL);
        }
        OrbisNetLinger guest;
        std::memcpy(&guest, optval, sizeof(guest));
        linger host{};
        host.l_onoff = static_cast<decltype(host.l_onoff)>(guest.l_onoff);
        host.l_linger = static_cast<decltype(host.l_linger)>(guest.l_linger);
        return Return(
            Core::Net::SocketSetHostOption(s, option->level, option->name, &host, sizeof(host)));
    }
    case OptionValue::Raw:
        if (level == ORBIS_NET_IPPROTO_IP &&
            (optname == ORBIS_NET_IP_ADD_MEMBERSHIP || optname == ORBIS_NET_IP_DROP_MEMBERSHIP)) {
            return SetMembership(s, optname == ORBIS_NET_IP_ADD_MEMBERSHIP, *option, optval,
                                 optlen);
        }
        return Return(Core::Net::SocketSetHostOption(s, option->level, option->name, optval,
                                                     static_cast<socklen_t>(optlen)));
    }
    return SetErrno(ORBIS_NET_ENOPROTOOPT);
}

s32 PS4_SYSV_ABI sceNetShowIfconfig() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowIfconfigForBuffer() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowIfconfigWithMemory(s32 memid) {
    if (const s32 e = CheckPoolId(memid); e != 0) {
        return SetErrno(e);
    }
    LOG_ERROR(Lib_Net, "(STUBBED) called, memid = {}", memid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowNetstat() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowNetstatEx() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowNetstatExForBuffer() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowNetstatForBuffer() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowNetstatWithMemory(s32 memid) {
    if (const s32 e = CheckPoolId(memid); e != 0) {
        return SetErrno(e);
    }
    LOG_ERROR(Lib_Net, "(STUBBED) called, memid = {}", memid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowPolicy() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowPolicyWithMemory(s32 memid) {
    if (const s32 e = CheckPoolId(memid); e != 0) {
        return SetErrno(e);
    }
    LOG_ERROR(Lib_Net, "(STUBBED) called, memid = {}", memid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowRoute() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowRoute6() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowRoute6ForBuffer() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowRoute6WithMemory(s32 memid) {
    if (const s32 e = CheckPoolId(memid); e != 0) {
        return SetErrno(e);
    }
    LOG_ERROR(Lib_Net, "(STUBBED) called, memid = {}", memid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowRouteForBuffer() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShowRouteWithMemory(s32 memid) {
    if (const s32 e = CheckPoolId(memid); e != 0) {
        return SetErrno(e);
    }
    LOG_ERROR(Lib_Net, "(STUBBED) called, memid = {}", memid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetShutdown(OrbisNetId s, s32 how) {
    LOG_DEBUG(Lib_Net, "s = {}, how = {}", s, how);
    if (how < ORBIS_NET_SHUT_RD || how > ORBIS_NET_SHUT_RDWR) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    return Return(Core::Net::SocketShutdown(s, how));
}

static OrbisNetId sceNetSocketImpl(const char* name, s32 family, s32 type, s32 protocol) {
    int error = 0;
    const auto kind = ToHostSocketKind(family, type, protocol, &error);
    if (!kind) {
        return SetErrno(error);
    }
    // Names over 31 chars are ENAMETOOLONG, not truncated.
    if (name != nullptr &&
        strnlen(name, ORBIS_NET_DEBUG_NAME_LEN_MAX + 1) > ORBIS_NET_DEBUG_NAME_LEN_MAX) {
        return SetErrno(ORBIS_NET_ENAMETOOLONG);
    }
    if (kind->p2p && !EnsureP2PTransport()) {
        return SetErrno(ORBIS_NET_EADDRINUSE); // P2P port taken
    }
    const auto r = kind->p2p ? Core::Net::P2PSocketCreate(kind->family, kind->type == SOCK_STREAM)
                             : Core::Net::SocketCreate(kind->family, kind->type, kind->protocol);
    if (r.error == Error::Ok && name != nullptr) {
        Core::Net::SocketUpdateAttributes(static_cast<s32>(r.value),
                                          [&](Core::Net::SocketAttributes& a) {
                                              std::strncpy(a.name.data(), name, a.name.size() - 1);
                                          });
    }
    return Return(r);
}

OrbisNetId PS4_SYSV_ABI sceNetSocket(const char* name, s32 family, s32 type, s32 protocol) {
    const OrbisNetId r = sceNetSocketImpl(name, family, type, protocol);
    LOG_INFO(Lib_Net, "'{}' family {} {} protocol {} -> {}", name != nullptr ? name : "", family,
             SocketTypeName(type), protocol, r >= 0 ? std::to_string(r) : ErrorCodeName(r));
    return r;
}

s32 PS4_SYSV_ABI sceNetSocketAbort(OrbisNetId s, s32 flags) {
    LOG_DEBUG(Lib_Net, "s = {}, flags = {:#x}", s, flags);
    return Return(Core::Net::SocketAbort(s, static_cast<u32>(flags)));
}

s32 PS4_SYSV_ABI sceNetSocketClose(OrbisNetId s) {
    const auto r = Core::Net::SocketClose(s);
    if (r.error == Error::Ok) {
        LogSocketClosed(s);
    }
    return Return(r);
}

s32 PS4_SYSV_ABI sceNetSyncCreate() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSyncDestroy() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSyncGet() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSyncSignal() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSyncWait() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetSysctl() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetTerm() {
    LOG_INFO(Lib_Net, "called");
    return ORBIS_OK;
}

namespace {
struct OrbisNetThreadParam {
    void(PS4_SYSV_ABI* entry)(void* arg);
    void* arg;
    u64 reserved;
    u32 flags;
};

void* PS4_SYSV_ABI NetThreadEntry(void* p) {
    const auto* param = static_cast<const OrbisNetThreadParam*>(p);
    param->entry(param->arg);
    if ((param->flags & 1) != 0) {
        g_libkernel->posix_pthread_exit(nullptr);
    }
    return nullptr;
}

s32 ThreadReturn(s32 code) {
    if (code < 0) {
        g_net_errno = (static_cast<u32>(code) & 0xff00) == 0x100
                          ? static_cast<s32>(static_cast<u32>(code) & 0xff)
                          : 0xcd;
    }
    return code;
}
} // namespace

s32 PS4_SYSV_ABI sceNetThreadCreate(Kernel::PthreadT* thread, void* param, const char* name) {
    if (param == nullptr) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    Kernel::PthreadT created = nullptr;
    const int e =
        g_libkernel->posix_pthread_create_name_np(&created, nullptr, NetThreadEntry, param, name);
    if (e != 0) {
        LOG_ERROR(Lib_Net, "thread '{}' not created: {}", name != nullptr ? name : "", e);
        return ThreadReturn(ORBIS_KERNEL_ERROR_UNKNOWN + e);
    }
    if (thread != nullptr) {
        *thread = created;
    }
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceNetThreadExit() {
    g_libkernel->posix_pthread_exit(nullptr);
}

s32 PS4_SYSV_ABI sceNetThreadJoin(Kernel::PthreadT thread) {
    const int e = g_libkernel->posix_pthread_join(thread, nullptr);
    return e == 0 ? ORBIS_OK : ThreadReturn(ORBIS_KERNEL_ERROR_UNKNOWN + e);
}

s32 PS4_SYSV_ABI sceNetUsleep(s32 microseconds) {
    if (microseconds < 0) {
        return SetErrno(ORBIS_NET_EINVAL);
    }
    return g_libkernel->sceKernelUsleep(static_cast<u32>(microseconds));
}

s32 PS4_SYSV_ABI Func_0E707A589F751C68() {
    LOG_ERROR(Lib_Net, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNetEmulationGet() {
    LOG_WARNING(Lib_Net, "network emulation is not available on retail units");
    return SetErrno(ORBIS_NET_EOPNOTSUPP);
}

s32 PS4_SYSV_ABI sceNetEmulationSet() {
    LOG_WARNING(Lib_Net, "network emulation is not available on retail units");
    return SetErrno(ORBIS_NET_EOPNOTSUPP);
}

void SetKernelErrnoHook(void (*hook)(int orbis_errno)) {
    g_kernel_errno_hook.store(hook);
}

SystemHooks GetSystemHooks() {
    std::scoped_lock lock{g_hooks_mutex};
    return g_hooks;
}

void SetSystemHooks(SystemHooks hooks) {
    SetResolverOnlineCheck(hooks.is_online);
    std::scoped_lock lock{g_hooks_mutex};
    g_hooks = std::move(hooks);
}

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);

    auto& lib = module.AddLibrary("libSceNet", 1, "libSceNet");
    lib.Export<&g_in6addr_any>("ZRAJo-A-ukc");
    lib.Export<&g_in6addr_loopback>("XCuA-GqjA-k");
    lib.Export<&g_sce_net_dummy>("VZgoeBxPXUQ");
    lib.Export<&g_sce_net_in6addr_any>("GAtITrgxKDE");
    lib.Export<&g_sce_net_in6addr_linklocal_allnodes>("84MgU4MMTLQ");
    lib.Export<&g_sce_net_in6addr_linklocal_allrouters>("2uSWyOKYc1M");
    lib.Export<&g_sce_net_in6addr_loopback>("P3AeWBvPrkg");
    lib.Export<&g_sce_net_in6addr_nodelocal_allnodes>("PgNI+j4zxzM");
    lib.Export<&sceNetAccept>("PIWqhn9oSxc");
    lib.Export<&sceNetAddrConfig6GetInfo>("BTUvkWzrP68");
    lib.Export<&sceNetAddrConfig6Start>("3qG7UJy2Fq8");
    lib.Export<&sceNetAddrConfig6Stop>("P+0ePpDfUAQ");
    lib.Export<&sceNetAllocateAllRouteInfo>("PcdLABhYga4");
    lib.Export<&sceNetBandwidthControlGetDataTraffic>("xHq87H78dho");
    lib.Export<&sceNetBandwidthControlGetDefaultParam>("c8IRpl4L74I");
    lib.Export<&sceNetBandwidthControlGetIfParam>("b9Ft65tqvLk");
    lib.Export<&sceNetBandwidthControlGetPolicy>("PDkapOwggRw");
    lib.Export<&sceNetBandwidthControlSetDefaultParam>("P4zZXE7bpsA");
    lib.Export<&sceNetBandwidthControlSetIfParam>("g4DKkzV2qC4");
    lib.Export<&sceNetBandwidthControlSetPolicy>("7Z1hhsEmkQU");
    lib.Export<&sceNetBind>("bErx49PgxyY");
    lib.Export<&sceNetClearDnsCache>("eyLyLJrdEOU");
    lib.Export<&sceNetConfigAddArp>("Ea2NaVMQNO8");
    lib.Export<&sceNetConfigAddArpWithInterface>("0g0qIuPN3ZQ");
    lib.Export<&sceNetConfigAddIfaddr>("ge7g15Sqhks");
    lib.Export<&sceNetConfigAddMRoute>("FDHr4Iz7dQU");
    lib.Export<&sceNetConfigAddRoute>("Cyjl1yzi1qY");
    lib.Export<&sceNetConfigAddRoute6>("Bu+L5r1lKRg");
    lib.Export<&sceNetConfigAddRouteWithInterface>("wIGold7Lro0");
    lib.Export<&sceNetConfigCleanUpAllInterfaces>("MzA1YrRE6rA");
    lib.Export<&sceNetConfigDelArp>("HJt+4x-CnY0");
    lib.Export<&sceNetConfigDelArpWithInterface>("xTcttXJ3Utg");
    lib.Export<&sceNetConfigDelDefaultRoute>("RuVwHEW6dM4");
    lib.Export<&sceNetConfigDelDefaultRoute6>("UMlVCy7RX1s");
    lib.Export<&sceNetConfigDelIfaddr>("0239JNsI6PE");
    lib.Export<&sceNetConfigDelIfaddr6>("hvCXMwd45oc");
    lib.Export<&sceNetConfigDelMRoute>("5Yl1uuh5i-A");
    lib.Export<&sceNetConfigDelRoute>("QO7+2E3cD-U");
    lib.Export<&sceNetConfigDelRoute6>("4wDGvfhmkmk");
    lib.Export<&sceNetConfigDownInterface>("3WzWV86AJ3w");
    lib.Export<&sceNetConfigEtherGetLinkMode>("mOUkgTaSkJU");
    lib.Export<&sceNetConfigEtherPostPlugInOutEvent>("pF3Vy1iZ5bs");
    lib.Export<&sceNetConfigEtherSetLinkMode>("QltDK6wWqF0");
    lib.Export<&sceNetConfigFlushRoute>("18KNgSvYx+Y");
    lib.Export<&sceNetConfigGetDefaultRoute>("lFJb+BlPK1c");
    lib.Export<&sceNetConfigGetDefaultRoute6>("mCLdiNIKtW0");
    lib.Export<&sceNetConfigGetIfaddr>("ejwa0hWWhDs");
    lib.Export<&sceNetConfigGetIfaddr6>("FU6NK4RHQVE");
    lib.Export<&sceNetConfigRoutingShowRoutingConfig>("vbZLomImmEE");
    lib.Export<&sceNetConfigRoutingShowtCtlVar>("a6sS6iSE0IA");
    lib.Export<&sceNetConfigRoutingStart>("eszLdtIMfQE");
    lib.Export<&sceNetConfigRoutingStop>("toi8xxcSfJ0");
    lib.Export<&sceNetConfigSetDefaultRoute>("EAl7xvi7nXg");
    lib.Export<&sceNetConfigSetDefaultRoute6>("4zLOHbt3UFk");
    lib.Export<&sceNetConfigSetDefaultScope>("yaVAdLDxUj0");
    lib.Export<&sceNetConfigSetIfaddr>("8Kh+1eidI3c");
    lib.Export<&sceNetConfigSetIfaddr6>("QJbV3vfBQ8Q");
    lib.Export<&sceNetConfigSetIfaddr6WithFlags>("POrSEl8zySw");
    lib.Export<&sceNetConfigSetIfFlags>("0sesmAYH3Lk");
    lib.Export<&sceNetConfigSetIfLinkLocalAddr6>("uNTluLfYgS8");
    lib.Export<&sceNetConfigSetIfmtu>("s31rYkpIMMQ");
    lib.Export<&sceNetConfigUnsetIfFlags>("tvdzQkm+UaY");
    lib.Export<&sceNetConfigUpInterface>("oGEBX0eXGFs");
    lib.Export<&sceNetConfigUpInterfaceWithFlags>("6HNbayHPL7c");

    lib.Export<&sceNetConfigWlanAdhocClearWakeOnWlan>("6A6EweB3Dto");
    lib.Export<&sceNetConfigWlanAdhocCreate>("ZLdJyQJUMkM");
    lib.Export<&sceNetConfigWlanAdhocGetWakeOnWlanInfo>("Yr3UeApLWTY");
    lib.Export<&sceNetConfigWlanAdhocJoin>("Xma8yHmV+TQ");
    lib.Export<&sceNetConfigWlanAdhocLeave>("K4o48GTNbSc");
    lib.Export<&sceNetConfigWlanAdhocPspEmuClearWakeOnWlan>("ZvKgNrrLCCQ");
    lib.Export<&sceNetConfigWlanAdhocPspEmuGetWakeOnWlanInfo>("1j4DZ5dXbeQ");
    lib.Export<&sceNetConfigWlanAdhocPspEmuSetWakeOnWlan>("C-+JPjaEhdA");
    lib.Export<&sceNetConfigWlanAdhocScanJoin>("7xYdUWg1WdY");
    lib.Export<&sceNetConfigWlanAdhocSetExtInfoElement>("Q7ee2Uav5f8");
    lib.Export<&sceNetConfigWlanAdhocSetWakeOnWlan>("xaOTiuxIQNY");
    lib.Export<&sceNetConfigWlanApStart>("QlRJWya+dtE");
    lib.Export<&sceNetConfigWlanApStop>("6uYcvVjH7Ms");
    lib.Export<&sceNetConfigWlanBackgroundScanQuery>("MDbg-oAj8Aw");
    lib.Export<&sceNetConfigWlanBackgroundScanStart>("cMA8f6jI6s0");
    lib.Export<&sceNetConfigWlanBackgroundScanStop>("3T5aIe-7L84");
    lib.Export<&sceNetConfigWlanDiagGetDeviceInfo>("+3KMyS93TOs");
    lib.Export<&sceNetConfigWlanDiagSetAntenna>("9oiOWQ5FMws");
    lib.Export<&sceNetConfigWlanDiagSetTxFixedRate>("fHr45B97n0U");
    lib.Export<&sceNetConfigWlanGetDeviceConfig>("PNDDxnqqtk4");
    lib.Export<&sceNetConfigWlanInfraGetRssiInfo>("Pkx0lwWVzmQ");
    lib.Export<&sceNetConfigWlanInfraLeave>("IkBCxG+o4Nk");
    lib.Export<&sceNetConfigWlanInfraScanJoin>("273-I-zD8+8");
    lib.Export<&sceNetConfigWlanScan>("-Mi5hNiWC4c");
    lib.Export<&sceNetConfigWlanSetDeviceConfig>("U1q6DrPbY6k");
    lib.Export<&sceNetConnect>("OXXX4mUk3uk");
    lib.Export<&sceNetControl>("lDTIbqNs0ps");
    lib.Export<&sceNetDhcpdStart>("Q6T-zIblNqk");
    lib.Export<&sceNetDhcpdStop>("xwWm8jzrpeM");
    lib.Export<&sceNetDhcpGetAutoipInfo>("KhQxhlEslo0");
    lib.Export<&sceNetDhcpGetInfo>("ix4LWXd12F0");
    lib.Export<&sceNetDhcpGetInfoEx>("DrZuCQDnm3w");
    lib.Export<&sceNetDhcpStart>("Wzv6dngR-DQ");
    lib.Export<&sceNetDhcpStop>("6AN7OlSMWk0");
    lib.Export<&sceNetDumpAbort>("+ezgWao0wo8");
    lib.Export<&sceNetDumpCreate>("bghgkeLKq1Q");
    lib.Export<&sceNetDumpDestroy>("xZ54Il-u1vs");
    lib.Export<&sceNetDumpRead>("YWTpt45PxbI");
    lib.Export<&sceNetDuplicateIpStart>("TwjkDIPdZ1Q");
    lib.Export<&sceNetDuplicateIpStop>("QCbvCx9HL30");
    lib.Export<&sceNetEpollAbort>("w21YgGGNtBk");
    lib.Export<&sceNetEpollControl>("ZVw46bsasAk");
    lib.Export<&sceNetEpollCreate>("SF47kB2MNTo");
    lib.Export<&sceNetEpollDestroy>("Inp1lfL+Jdw");
    lib.Export<&sceNetEpollWait>("drjIbDbA7UQ");
    lib.Export<&sceNetErrnoLoc>("HQOwnfMGipQ");
    lib.Export<&sceNetEtherNtostr>("v6M4txecCuo");
    lib.Export<&sceNetEtherStrton>("b-bFZvNV59I");
    lib.Export<&sceNetEventCallbackCreate>("cWGGXoeZUzA");
    lib.Export<&sceNetEventCallbackDestroy>("jzP0MoZpYnI");
    lib.Export<&sceNetEventCallbackGetError>("tB3BB8AsrjU");
    lib.Export<&sceNetEventCallbackWaitCB>("5isaotjMWlA");
    lib.Export<&sceNetFreeAllRouteInfo>("2ee14ktE1lw");
    lib.Export<&sceNetGetArpInfo>("q8j9OSdnN1Y");
    lib.Export<&sceNetGetDns6Info>("wmoIm94hqik");
    lib.Export<&sceNetGetDnsInfo>("nCL0NyZsd5A");
    lib.Export<&sceNetGetIfList>("HoV-GJyx7YY");
    lib.Export<&sceNetGetIfListOnce>("ahiOMqoYYMc");
    lib.Export<&sceNetGetIfName>("0MT2l3uIX7c");
    lib.Export<&sceNetGetIfnameNumList>("5lrSEHdqyos");
    lib.Export<&sceNetGetMacAddress>("6Oc0bLsIYe0");
    lib.Export<&sceNetGetMemoryPoolStats>("rMyh97BU5pY");
    lib.Export<&sceNetGetNameToIndex>("+S-2-jlpaBo");
    lib.Export<&sceNetGetpeername>("TCkRD0DWNLg");

    lib.Export<&sceNetGetRandom>("G3O2j9f5z00");
    lib.Export<&sceNetGetRouteInfo>("6Nx1hIQL9h8");
    lib.Export<&sceNetGetSockInfo>("hLuXdjHnhiI");
    lib.Export<&sceNetGetSockInfo6>("Cidi9Y65mP8");
    lib.Export<&sceNetGetsockname>("hoOAofhhRvE");
    lib.Export<&sceNetGetsockopt>("xphrZusl78E");
    lib.Export<&sceNetGetStatisticsInfo>("GA5ZDaLtUBE");
    lib.Export<&sceNetGetStatisticsInfoInternal>("9mIcUExH34w");
    lib.Export<&sceNetGetSystemTime>("p2vxsE2U3RQ");
    lib.Export<&sceNetHtonl>("9T2pDF2Ryqg");
    lib.Export<&sceNetHtonll>("3CHi1K1wsCQ");
    lib.Export<&sceNetHtons>("iWQWrwiSt8A");
    lib.Export<&sceNetInetNtop>("9vA2aW+CHuA");
    lib.Export<&sceNetInetNtopWithScopeId>("Eh+Vqkrrc00");
    lib.Export<&sceNetInetPton>("8Kcp5d-q1Uo");
    lib.Export<&sceNetInetPtonEx>("Xn2TA2QhxHc");
    lib.Export<&sceNetInetPtonWithScopeId>("b+LixqREH6A");
    lib.Export<&sceNetInfoDumpStart>("cYW1ISGlOmo");
    lib.Export<&sceNetInfoDumpStop>("XfV-XBCuhDo");
    lib.Export<&sceNetInit>("Nlev7Lg8k3A");
    lib.Export<&sceNetInitParam>("6MojQ8uFHEI");
    lib.Export<&sceNetIoctl>("ghqRRVQxqKo");
    lib.Export<&sceNetListen>("kOj1HiAGE54");
    lib.Export<&sceNetMemoryAllocate>("HKIa-WH0AZ4");
    lib.Export<&sceNetMemoryFree>("221fvqVs+sQ");
    lib.Export<&sceNetNtohl>("pQGpHYopAIY");
    lib.Export<&sceNetNtohll>("tOrRi-v3AOM");
    lib.Export<&sceNetNtohs>("Rbvt+5Y2iEw");
    lib.Export<&sceNetPoolCreate>("dgJBaeJnGpo");
    lib.Export<&sceNetPoolDestroy>("K7RlrTkI-mw");
    lib.Export<&sceNetPppoeStart>("QGOqGPnk5a4");
    lib.Export<&sceNetPppoeStop>("FIV95WE1EuE");
    lib.Export<&sceNetRecv>("9wO9XrMsNhc");
    lib.Export<&sceNetRecvfrom>("304ooNZxWDY");
    lib.Export<&sceNetRecvmsg>("wvuUDv0jrMI");
    lib.Export<&sceNetResolverAbort>("AzqoBha7js4");
    lib.Export<&sceNetResolverConnect>("JQk8ck8vnPY");
    lib.Export<&sceNetResolverConnectAbort>("bonnMiDoOZg");
    lib.Export<&sceNetResolverConnectCreate>("V5q6gvEJpw4");
    lib.Export<&sceNetResolverConnectDestroy>("QFPjG6rqeZg");
    lib.Export<&sceNetResolverCreate>("C4UgDHHPvdw");
    lib.Export<&sceNetResolverDestroy>("kJlYH5uMAWI");
    lib.Export<&sceNetResolverGetError>("J5i3hiLJMPk");
    lib.Export<&sceNetResolverStartAton>("Apb4YDxKsRI");
    lib.Export<&sceNetResolverStartAton6>("zvzWA5IZMsg");
    lib.Export<&sceNetResolverStartNtoa>("Nd91WaWmG2w");
    lib.Export<&sceNetResolverStartNtoa6>("zl35YNs9jnI");
    lib.Export<&sceNetResolverStartNtoaMultipleRecords>("RCCY01Xd+58");
    lib.Export<&sceNetResolverStartNtoaMultipleRecordsEx>("sT4nBQKUPqM");
    lib.Export<&sceNetSend>("beRjXBn-z+o");
    lib.Export<&sceNetSendmsg>("2eKbgcboJso");
    lib.Export<&sceNetSendto>("gvD1greCu0A");
    lib.Export<&sceNetSetDns6Info>("15Ywg-ZsSl0");
    lib.Export<&sceNetSetDns6InfoToKernel>("E3oH1qsdqCA");
    lib.Export<&sceNetSetDnsInfo>("B-M6KjO8-+w");
    lib.Export<&sceNetSetDnsInfoToKernel>("8s+T0bJeyLQ");
    lib.Export<&sceNetSetsockopt>("2mKX2Spso7I");
    lib.Export<&sceNetShowIfconfig>("k1V1djYpk7k");
    lib.Export<&sceNetShowIfconfigForBuffer>("j6pkkO2zJtg");
    lib.Export<&sceNetShowIfconfigWithMemory>("E8dTcvQw3hg");
    lib.Export<&sceNetShowNetstat>("WxislcDAW5I");
    lib.Export<&sceNetShowNetstatEx>("rX30iWQqqzg");
    lib.Export<&sceNetShowNetstatExForBuffer>("vjwKTGa21f0");
    lib.Export<&sceNetShowNetstatForBuffer>("mqoB+LN0pW8");

    lib.Export<&sceNetShowNetstatWithMemory>("H5WHYRfDkR0");
    lib.Export<&sceNetShowPolicy>("tk0p0JmiBkM");
    lib.Export<&sceNetShowPolicyWithMemory>("dbrSNEuZfXI");
    lib.Export<&sceNetShowRoute>("cEMX1VcPpQ8");
    lib.Export<&sceNetShowRoute6>("fCa7-ihdRdc");
    lib.Export<&sceNetShowRoute6ForBuffer>("nTJqXsbSS1I");
    lib.Export<&sceNetShowRoute6WithMemory>("TCZyE2YI1uM");
    lib.Export<&sceNetShowRouteForBuffer>("n-IAZb7QB1Y");
    lib.Export<&sceNetShowRouteWithMemory>("0-XSSp1kEFM");
    lib.Export<&sceNetShutdown>("TSM6whtekok");
    lib.Export<&sceNetSocket>("Q4qBuN-c0ZM");
    lib.Export<&sceNetSocketAbort>("zJGf8xjFnQE");
    lib.Export<&sceNetSocketClose>("45ggEzakPJQ");
    lib.Export<&sceNetSyncCreate>("6AJE2jKg-c0");
    lib.Export<&sceNetSyncDestroy>("atGfzCaXMak");
    lib.Export<&sceNetSyncGet>("sAleh-BoxLA");
    lib.Export<&sceNetSyncSignal>("Z-8Jda650Vk");
    lib.Export<&sceNetSyncWait>("NP5gxDeYhIM");
    lib.Export<&sceNetSysctl>("3zRdT3O2Kxo");
    lib.Export<&sceNetTerm>("cTGkc6-TBlI");
    lib.Export<&sceNetThreadCreate>("j-Op3ibRJaQ");
    lib.Export<&sceNetThreadExit>("KirVfZbqniw");
    lib.Export<&sceNetThreadJoin>("pRbEzaV30qI");
    lib.Export<&sceNetUsleep>("bjrzRLFali0");
    lib.Export<&Func_0E707A589F751C68>("DnB6WJ91HGg");

    auto& lib_debug = module.AddLibrary("libSceNetDebug", 1, "libSceNet");
    lib_debug.Export<&sceNetEmulationGet>("JK1oZe4UysY");
    lib_debug.Export<&sceNetEmulationSet>("pfn3Fha1ydc");
};

} // namespace Libraries::Net
