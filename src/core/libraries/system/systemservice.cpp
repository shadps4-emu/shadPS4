// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>
#include "common/elf_info.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/audio/audioout.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"
#include "core/libraries/music/music_player_service.h"
#include "core/libraries/system/systemservice.h"
#include "core/libraries/system/systemservice_error.h"
#include "emulator.h"

namespace Libraries::SystemService {

bool g_splash_status{true};
std::atomic<bool> g_impose_overlaid{false};
constexpr u64 kImposeStatusBit = 0x4000000ULL;
std::queue<OrbisSystemServiceEvent> g_event_queue;
std::mutex g_event_queue_mutex;

struct ActivationSession {
    s32 handle{};
    OrbisSystemServiceActivationType type{};
    OrbisSystemServiceActivationStatus status{OrbisSystemServiceActivationStatus::None};
};

std::mutex g_activation_mutex;
std::unordered_map<s32, ActivationSession> g_activation_sessions;
s32 g_next_activation_handle{1};

bool g_hevc_activated{true};
bool g_hevc_soft_activated{true};
bool g_mpeg2_activated{true};

static const char* ActivationTypeName(OrbisSystemServiceActivationType type) {
    switch (type) {
    case OrbisSystemServiceActivationType::Mpeg2:
        return "MPEG-2";
    case OrbisSystemServiceActivationType::Hevc:
        return "HEVC";
    case OrbisSystemServiceActivationType::HevcSoft:
        return "HEVC (Software)";
    default:
        return "Unknown";
    }
}

static bool GetCodecActivated(OrbisSystemServiceActivationType type) {
    switch (type) {
    case OrbisSystemServiceActivationType::Mpeg2:
        return g_mpeg2_activated;
    case OrbisSystemServiceActivationType::Hevc:
        return g_hevc_activated;
    case OrbisSystemServiceActivationType::HevcSoft:
        return g_hevc_soft_activated;
    default:
        return true;
    }
}

static void SetCodecActivated(OrbisSystemServiceActivationType type, bool activated) {
    switch (type) {
    case OrbisSystemServiceActivationType::Mpeg2:
        g_mpeg2_activated = activated;
        break;
    case OrbisSystemServiceActivationType::Hevc:
        g_hevc_activated = activated;
        break;
    case OrbisSystemServiceActivationType::HevcSoft:
        g_hevc_soft_activated = activated;
        break;
    default:
        break;
    }
}

bool IsSplashVisible() {
    return EmulatorSettings.IsShowSplash() && g_splash_status;
}

bool IsImposeScreenOverlaid() {
    return g_impose_overlaid.load(std::memory_order_relaxed);
}

struct AppMessagingMailbox {
    std::mutex mutex;
    std::condition_variable cv;
    std::queue<OrbisAppMessagingMessage> messages;
    u64 event_flags{0};
};

std::mutex g_app_messaging_mutex;
std::unordered_map<u32, std::unique_ptr<AppMessagingMailbox>> g_app_mailboxes;

u32 CurrentAppId() {
    if (const auto* proc = Core::TryCurProc()) {
        return static_cast<u32>(proc->app_id);
    }
    return static_cast<u32>(Core::PrimaryProc().app_id);
}

std::optional<u32> FindAppIdByAuthId(u64 auth_id) {
    for (const auto& proc : Core::ListProcs()) {
        if (proc && !proc->exited && proc->auth_id == auth_id) {
            return static_cast<u32>(proc->app_id);
        }
    }
    return std::nullopt;
}

AppMessagingMailbox& GetOrCreateMailbox(u32 app_id) {
    std::scoped_lock lk{g_app_messaging_mutex};
    auto& slot = g_app_mailboxes[app_id];
    if (!slot) {
        slot = std::make_unique<AppMessagingMailbox>();
    }
    return *slot;
}

bool HasTargetApp(u32 app_id) {
    return static_cast<bool>(Core::FindProcByAppId(static_cast<s32>(app_id)));
}

s32 SendAppMessageTo(u32 target_app_id, u32 msg_type, const void* payload, u64 payload_size,
                     u32 /*flags*/) {
    if (payload_size > ORBIS_APP_MESSAGING_MAX_PAYLOAD_SIZE) {
        return ORBIS_APP_MESSAGING_ERROR_INVALID_SIZE;
    }
    if (payload_size > 0 && payload == nullptr) {
        return ORBIS_APP_MESSAGING_ERROR_INVALID_ARGUMENT;
    }
    if (!HasTargetApp(target_app_id)) {
        return ORBIS_APP_MESSAGING_ERROR_TARGET_NOT_FOUND;
    }

    OrbisAppMessagingMessage msg{};
    msg.sender = CurrentAppId();
    msg.msg_type = msg_type;
    msg.payload_size = payload_size;
    msg.timestamp = Kernel::sceKernelGetProcessTime();
    if (payload_size > 0) {
        std::memcpy(msg.payload, payload, payload_size);
    }

    auto& mailbox = GetOrCreateMailbox(target_app_id);
    {
        std::scoped_lock lk{mailbox.mutex};
        mailbox.messages.push(msg);
    }
    mailbox.cv.notify_one();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingClearEventFlag(u32 app_id, u64 bit_pattern) {
    if (!HasTargetApp(app_id)) {
        return ORBIS_APP_MESSAGING_ERROR_TARGET_NOT_FOUND;
    }
    auto& mailbox = GetOrCreateMailbox(app_id);
    std::scoped_lock lk{mailbox.mutex};
    mailbox.event_flags &= ~bit_pattern;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingReceiveMsg(OrbisAppMessagingMessage* msg) {
    if (msg == nullptr) {
        return ORBIS_APP_MESSAGING_ERROR_INVALID_ARGUMENT;
    }
    const u32 app_id = CurrentAppId();
    auto& mailbox = GetOrCreateMailbox(app_id);
    std::unique_lock lk{mailbox.mutex};
    while (mailbox.messages.empty()) {
        const auto proc = Core::FindProcByAppId(static_cast<s32>(app_id));
        if (!proc || proc->exited || proc->terminating.load(std::memory_order_acquire)) {
            const bool terminating = proc && proc->terminating.load(std::memory_order_acquire);
            if (terminating) {
                lk.unlock();
                Kernel::PthreadTestCancel();
            }
            return ORBIS_APP_MESSAGING_ERROR_NO_MESSAGE;
        }
        mailbox.cv.wait_for(lk, std::chrono::milliseconds(10));
    }
    *msg = mailbox.messages.front();
    mailbox.messages.pop();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingSendMsg(u32 app_id, u32 msg_type, const void* payload,
                                        u64 payload_size, u32 flags) {
    return SendAppMessageTo(app_id, msg_type, payload, payload_size, flags);
}

int PS4_SYSV_ABI sceAppMessagingSendMsgToShellCore(u32 msg_type, const void* payload,
                                                   u64 payload_size, u32 flags) {
    constexpr u64 SHELLCORE_AUTH_ID = 0x3800000000000001ULL;
    const u32 target =
        FindAppIdByAuthId(SHELLCORE_AUTH_ID).value_or(static_cast<u32>(Core::PrimaryProc().app_id));
    return SendAppMessageTo(target, msg_type, payload, payload_size, flags);
}

int PS4_SYSV_ABI sceAppMessagingSendMsgToShellUI(u32 msg_type, const void* payload,
                                                 u64 payload_size, u32 flags) {
    for (const auto& proc : Core::ListProcs()) {
        if (proc && !proc->exited && proc->cusa_name == "NPXS20001") {
            return SendAppMessageTo(static_cast<u32>(proc->app_id), msg_type, payload, payload_size,
                                    flags);
        }
    }
    return ORBIS_APP_MESSAGING_ERROR_TARGET_NOT_FOUND;
}

int PS4_SYSV_ABI sceAppMessagingSetEventFlag(u32 app_id, u64 bit_pattern) {
    if (!HasTargetApp(app_id)) {
        return ORBIS_APP_MESSAGING_ERROR_TARGET_NOT_FOUND;
    }
    auto& mailbox = GetOrCreateMailbox(app_id);
    std::scoped_lock lk{mailbox.mutex};
    mailbox.event_flags |= bit_pattern;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingTryGetEventFlag(u64 bit_pattern, u64* result_pattern, bool clear) {
    if (result_pattern == nullptr) {
        return ORBIS_APP_MESSAGING_ERROR_INVALID_ARGUMENT;
    }
    auto& mailbox = GetOrCreateMailbox(CurrentAppId());
    std::scoped_lock lk{mailbox.mutex};
    const u64 matched = mailbox.event_flags & bit_pattern;
    if (matched != 0 && clear) {
        mailbox.event_flags &= ~bit_pattern;
    }
    *result_pattern = matched;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceAppMessagingTryReceiveMsg(OrbisAppMessagingMessage* msg) {
    if (msg == nullptr) {
        return ORBIS_APP_MESSAGING_ERROR_INVALID_ARGUMENT;
    }
    auto& mailbox = GetOrCreateMailbox(CurrentAppId());
    std::scoped_lock lk{mailbox.mutex};
    if (mailbox.messages.empty()) {
        return ORBIS_APP_MESSAGING_ERROR_NO_MESSAGE;
    }
    *msg = mailbox.messages.front();
    mailbox.messages.pop();
    return ORBIS_OK;
}

bool PS4_SYSV_ABI Func_C8E899ABEF7F64C4() {
    auto& mailbox = GetOrCreateMailbox(CurrentAppId());
    std::scoped_lock lk{mailbox.mutex};
    return !mailbox.messages.empty();
}

int PS4_SYSV_ABI Func_F74BA759B9C8D2A1() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

namespace {

constexpr u64 LncIpmiMagicSentinel = 0xdeadbadecafebeafULL;
constexpr u64 LncEventBufferSize = 0x1558;
constexpr u32 LncMaxRebootStatusEntries = 16;
constexpr u32 LncStatusEntrySize = 0x42c;
constexpr u32 LncAppStatusSize = 0xc;
constexpr u32 LncGpuCrashStatusSize = 0x524;
constexpr u32 LncApp0DirPathMax = 0x400;
constexpr u32 LncTitleIdSize = 0x10;
constexpr size_t LncTitleIdLen = 9;

struct LncUtilClientState {
    std::mutex call_mutex;
    u32 ref_count{0};
    u32 ipmi_client_kid{0};
    s32 self_app_id{-1};
    u64 suspend_block_count_sema{0};
    u64 suspend_block_app_sema{0};
    u64 async_call_sema{0};
    u64 keep_alive_sema{0};
    std::atomic<u32> async_seq{0};
};

std::mutex g_lnc_clients_mutex;
std::unordered_map<s32, std::shared_ptr<LncUtilClientState>> g_lnc_clients;

struct ShellCoreUtilClientState {
    std::mutex call_mutex;
    u32 ipmi_client_kid{0};
};

std::mutex g_shellcore_util_clients_mutex;
std::unordered_map<s32, std::shared_ptr<ShellCoreUtilClientState>> g_shellcore_util_clients;

s32 LncIpmiResult(s32 call_ret, s32 out_ret) {
    if (call_ret == 0) {
        return out_ret;
    }
    return Kernel::ErrnoToSceKernelError(*Kernel::__Error());
}

std::shared_ptr<LncUtilClientState> LncGetInitializedClient() {
    const s32 pid = Core::CurProc().pid;
    std::scoped_lock lk{g_lnc_clients_mutex};
    const auto it = g_lnc_clients.find(pid);
    if (it == g_lnc_clients.end() || it->second->ref_count == 0 ||
        it->second->ipmi_client_kid == 0) {
        return nullptr;
    }
    return it->second;
}

// libSceSystemService.sprx @ 0x40a0 initializes LncUtil in module_start; initialize lazily here so
// non-VSH processes without SceLncService do not stall on service lookup at startup.
void EnsureLncUtilInitialized() {
    if (!LncGetInitializedClient()) {
        sceLncUtilInitialize();
    }
}

s32 LncInvokeSync(const std::shared_ptr<LncUtilClientState>& state, u32 method_id,
                  std::span<const Kernel::IpmiDataInfo> in_data,
                  std::span<Kernel::IpmiBufferInfo> out_buf, bool lock_client = true) {
    if (!state || state->ipmi_client_kid == 0) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    struct {
        u32 method_id;
        u32 num_in;
        u32 num_out;
        u32 pad;
        const Kernel::IpmiDataInfo* in_data;
        Kernel::IpmiBufferInfo* out_buf;
        s32* out_op_ret;
        u32 flags;
    } args{};
    s32 op_ret = 0;
    s32 out_ret = 0;
    args.method_id = method_id;
    args.num_in = static_cast<u32>(in_data.size());
    args.num_out = static_cast<u32>(out_buf.size());
    args.in_data = in_data.empty() ? nullptr : in_data.data();
    args.out_buf = out_buf.empty() ? nullptr : out_buf.data();
    args.out_op_ret = &op_ret;
    // libSceIpmi ClientImpl::invokeSyncMethod sets flags=1.
    args.flags = 1;

    std::unique_lock call_lk{state->call_mutex, std::defer_lock};
    if (lock_client) {
        call_lk.lock();
    }
    const s32 rc = Kernel::ipmimgr_call(0x320, state->ipmi_client_kid, &out_ret, &args,
                                        sizeof(args), LncIpmiMagicSentinel);
    if (rc < 0) {
        return Kernel::ErrnoToSceKernelError(*Kernel::__Error());
    }
    return out_ret != 0 ? out_ret : op_ret;
}

s32 LncInvokeAsyncAndWait(const std::shared_ptr<LncUtilClientState>& state, u32 async_method,
                          u32 result_method, std::span<const Kernel::IpmiDataInfo> in_data) {
    if (!state || state->ipmi_client_kid == 0) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const u32 seq = state->async_seq.fetch_add(1, std::memory_order_relaxed);
    const u32 evf_index = (seq >> 6) & 7U;
    const u64 evf_bits = 1ULL << (seq & 63U);

    if (state->async_call_sema != 0) {
        Kernel::sceKernelWaitSema(state->async_call_sema, 1, nullptr);
    }
    const auto signal_sema = [&] {
        if (state->async_call_sema != 0) {
            Kernel::sceKernelSignalSema(state->async_call_sema, 1);
        }
    };

    u32 handle = 0;
    {
        struct {
            u32 method_id;
            u32 evf_index;
            u64 evf_bits;
            u32 num_in;
            u32 pad;
            const Kernel::IpmiDataInfo* in_data;
            u32* out_handle;
            u32 mode;
            u32 pad2;
        } async_args{async_method,
                     evf_index,
                     evf_bits,
                     static_cast<u32>(in_data.size()),
                     0,
                     in_data.empty() ? nullptr : in_data.data(),
                     &handle,
                     1,
                     0};
        s32 out_ret = 0;
        const s32 rc = Kernel::ipmimgr_call(0x241, state->ipmi_client_kid, &out_ret, &async_args,
                                            sizeof(async_args), LncIpmiMagicSentinel);
        const s32 err = LncIpmiResult(rc, out_ret);
        if (err < 0) {
            signal_sema();
            return err;
        }
    }

    for (;;) {
        {
            struct {
                u32 index;
                u64 bits;
                u32 mode;
                u64* out_bits;
                u32* timeout_us;
            } wait_args{evf_index, evf_bits, 0x21, nullptr, nullptr};
            s32 out_ret = 0;
            const s32 rc = Kernel::ipmimgr_call(0x490, state->ipmi_client_kid, &out_ret, &wait_args,
                                                sizeof(wait_args), LncIpmiMagicSentinel);
            const s32 err = LncIpmiResult(rc, out_ret);
            if (err < 0) {
                signal_sema();
                return err;
            }
        }

        s32 op_ret = 0;
        {
            struct {
                u32 method_id;
                u32 handle;
                s32* out_op_ret;
                u32 num_out;
                u32 pad;
                Kernel::IpmiBufferInfo* out_buf;
                u32 mode;
                u32 pad2;
            } res_args{result_method, handle, &op_ret, 0, 0, nullptr, 1, 0};
            s32 out_ret = 0;
            const s32 rc = Kernel::ipmimgr_call(0x243, state->ipmi_client_kid, &out_ret, &res_args,
                                                sizeof(res_args), LncIpmiMagicSentinel);
            const s32 err = LncIpmiResult(rc, out_ret);
            if (err < 0) {
                signal_sema();
                return err;
            }
            // libSceSystemService.sprx @ 0x6e80 retries on 0x80aa0011 until SceLncService settles.
            constexpr s32 LncAsyncRetryResult = static_cast<s32>(0x80aa0011);
            if (op_ret != LncAsyncRetryResult) {
                signal_sema();
                return op_ret;
            }
        }
    }
}

s32 LncSimpleSync(u32 method_id) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    return LncInvokeSync(state, method_id, {}, {});
}

s32 LncQueryByAppId(u32 method_id, s32 app_id, void* out_ptr, u64 out_size) {
    if (out_ptr == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{&app_id, sizeof(app_id)};
    Kernel::IpmiBufferInfo out_info{out_ptr, out_size, 0};
    return LncInvokeSync(state, method_id, std::span{&in_info, 1}, std::span{&out_info, 1});
}

s32 LncQuerySelfStruct(u32 method_id, void* out_ptr, u64 out_size) {
    if (out_ptr == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    Kernel::IpmiBufferInfo out_info{out_ptr, out_size, 0};
    return LncInvokeSync(state, method_id, {}, std::span{&out_info, 1});
}

s32 LncAsyncAppParam(s32 app_id, u64 param, u32 async_method, u32 result_method) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    struct {
        s32 app_id;
        u32 pad;
        u64 param;
    } payload{app_id, 0, param};
    const Kernel::IpmiDataInfo in_info{&payload, sizeof(payload)};
    return LncInvokeAsyncAndWait(state, async_method, result_method, std::span{&in_info, 1});
}

s32 LncGetDaemonEvent(void* event, bool blocking, u32* timeout_us) {
    if (event == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::array<u8, LncEventBufferSize> raw{};
    u64 out_size = 0;
    s32 out_ret = 0;
    s32 rc = 0;
    if (blocking) {
        struct {
            u32 index;
            u32 pad;
            void* buf;
            u64* out_size;
            u64 max_size;
            u32* timeout_us;
        } get_args{0, 0, raw.data(), &out_size, raw.size(), timeout_us};
        rc = Kernel::ipmimgr_call(0x251, state->ipmi_client_kid, &out_ret, &get_args,
                                  sizeof(get_args), LncIpmiMagicSentinel);
    } else {
        struct {
            u32 index;
            u32 pad;
            void* buf;
            u64* out_size;
            u64 max_size;
        } try_args{0, 0, raw.data(), &out_size, raw.size()};
        rc = Kernel::ipmimgr_call(0x252, state->ipmi_client_kid, &out_ret, &try_args,
                                  sizeof(try_args), LncIpmiMagicSentinel);
    }
    const s32 err = LncIpmiResult(rc, out_ret);
    if (err != 0) {
        return err;
    }
    auto* dst = static_cast<u8*>(event);
    std::memcpy(dst + 0x0, raw.data() + 0x0, sizeof(u32));
    std::memcpy(dst + 0x4, raw.data() + 0x14, sizeof(u32));
    std::memcpy(dst + 0x8, raw.data() + 0x18, sizeof(u32));
    std::memcpy(dst + 0xc, raw.data() + 0x102c, sizeof(u32));
    std::strncpy(reinterpret_cast<char*>(dst + 0x10),
                 reinterpret_cast<const char*>(raw.data() + 0x1550), 4);
    dst[0x13] = '\0';
    return ORBIS_OK;
}

s32 LncKillAppCommon(s32 app_id, u32 force, s32 reason) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    struct {
        s32 app_id;
        u32 force;
        s32 reason;
    } payload{app_id, force, reason};
    const Kernel::IpmiDataInfo in_info{&payload, sizeof(payload)};
    return LncInvokeAsyncAndWait(state, 0x30002, 0x30003, std::span{&in_info, 1});
}

bool LncPackArgv(const char* const* argv, std::vector<char>& out_args) {
    if (argv == nullptr) {
        return true;
    }
    for (size_t i = 0; argv[i] != nullptr; ++i) {
        const size_t len = std::strlen(argv[i]) + 1;
        if (out_args.size() + len > 0x1000) {
            return false;
        }
        out_args.insert(out_args.end(), argv[i], argv[i] + len);
    }
    return true;
}

s32 LncKillLocalProcessCommon(s32 app_id, s32 local_pid, u8 force) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    struct {
        s32 app_id;
        s32 local_pid;
        u8 force;
        u8 pad[3];
    } payload{app_id, local_pid, force, {}};
    const Kernel::IpmiDataInfo in_info{&payload, sizeof(payload)};
    return LncInvokeAsyncAndWait(state, 0x30008, 0x30009, std::span{&in_info, 1});
}

s32 LncPollAppStatusBit(s32 app_id, u64 pattern, u8* out_flag) {
    if (out_flag == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    char name[32]{};
    std::snprintf(name, sizeof(name), "SceLncUtilAppStatus%08x", app_id);
    u64 ef = 0;
    if (Kernel::sceKernelOpenEventFlag(&ef, name) != 0) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_STATE;
    }
    u64 result = 0;
    const s32 res = Kernel::sceKernelPollEventFlag(ef, pattern, 2, &result);
    Kernel::sceKernelCloseEventFlag(ef);
    *out_flag = (res == 0) ? 1 : 0;
    return ORBIS_OK;
}

} // namespace

int PS4_SYSV_ABI sceLncUtilAcquireCpuBudgetOfExtraAudioDevices() {
    return LncSimpleSync(0x30046);
}

int PS4_SYSV_ABI sceLncUtilAcquireCpuBudgetOfImeForBigApp() {
    return LncSimpleSync(0x30048);
}

int PS4_SYSV_ABI sceLncUtilAcquireCpuBudgetOfInGameStore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilActivateCdlg() {
    return LncSimpleSync(0x30033);
}

int PS4_SYSV_ABI sceLncUtilAddLocalProcess(s32 app_id, const char* path, const char* const* argv,
                                           const void* param) {
    if (path == nullptr || param == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::vector<char> packed_args;
    if (!LncPackArgv(argv, packed_args)) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    struct {
        s32 app_id;
        u32 argv_len;
    } header{app_id, static_cast<u32>(packed_args.size())};
    const Kernel::IpmiDataInfo in_data[4]{
        {&header, sizeof(header)},
        {path, std::strlen(path) + 1},
        {packed_args.empty() ? nullptr : packed_args.data(), packed_args.size()},
        {param, 0x28},
    };
    return LncInvokeAsyncAndWait(state, 0x30004, 0x30005, std::span{in_data});
}

int PS4_SYSV_ABI sceLncUtilBlockAppSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilBlockingGetEventForDaemon(void* event, u32* timeout_us) {
    return LncGetDaemonEvent(event, true, timeout_us);
}

int PS4_SYSV_ABI sceLncUtilContinueApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilCrashSyscore() {
    return LncSimpleSync(0x3003f);
}

int PS4_SYSV_ABI sceLncUtilDeactivateCdlg() {
    return LncSimpleSync(0x30034);
}

int PS4_SYSV_ABI sceLncUtilDeclareReadyForSuspend() {
    return LncSimpleSync(0x30017);
}

int PS4_SYSV_ABI sceLncUtilDisableSuspendNotification() {
    return LncSimpleSync(0x30016);
}

int PS4_SYSV_ABI sceLncUtilEnableSuspendNotification() {
    return LncSimpleSync(0x30015);
}

int PS4_SYSV_ABI sceLncUtilFinishSpecialResume() {
    return LncSimpleSync(0x30014);
}

int PS4_SYSV_ABI sceLncUtilForceKillApp(s32 app_id) {
    return LncKillAppCommon(app_id, 1, 0);
}

int PS4_SYSV_ABI sceLncUtilForceKillLocalProcess(s32 app_id, s32 local_pid) {
    return LncKillLocalProcessCommon(app_id, local_pid, 1);
}

int PS4_SYSV_ABI sceLncUtilGetApp0DirPath(s32 app_id, char* app0_dir_path) {
    return LncQueryByAppId(0x30023, app_id, app0_dir_path, LncApp0DirPathMax);
}

int PS4_SYSV_ABI sceLncUtilGetAppCategory(s32 app_id, u32* category) {
    return LncQueryByAppId(0x30024, app_id, category, sizeof(u32));
}

int PS4_SYSV_ABI sceLncUtilGetAppFocusedAppStatus(void* status) {
    return LncQuerySelfStruct(0x30020, status, LncAppStatusSize);
}

int PS4_SYSV_ABI sceLncUtilGetAppId(const char* title_id) {
    if (title_id == nullptr || std::strlen(title_id) != LncTitleIdLen) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{title_id, LncTitleIdLen + 1};
    return LncInvokeSync(state, 0x3001c, std::span{&in_info, 1}, {});
}

int PS4_SYSV_ABI sceLncUtilGetAppIdOfBigApp() {
    return LncSimpleSync(0x30021);
}

int PS4_SYSV_ABI sceLncUtilGetAppIdOfMiniApp() {
    return LncSimpleSync(0x30022);
}

int PS4_SYSV_ABI sceLncUtilGetAppLaunchedUser(s32 app_id, s32* user_id) {
    return LncQueryByAppId(0x3001e, app_id, user_id, sizeof(s32));
}

int PS4_SYSV_ABI sceLncUtilGetAppStatus(void* status) {
    return LncQuerySelfStruct(0x30013, status, LncAppStatusSize);
}

int PS4_SYSV_ABI sceLncUtilGetAppStatusListForShellUIReboot(void* out_status_list, u32 num_entries,
                                                            u32* out_entries) {
    if (out_status_list == nullptr || out_entries == nullptr ||
        num_entries > LncMaxRebootStatusEntries) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{&num_entries, sizeof(num_entries)};
    Kernel::IpmiBufferInfo out_bufs[2]{
        {out_status_list, static_cast<u64>(num_entries) * LncStatusEntrySize, 0},
        {out_entries, sizeof(u32), 0},
    };
    return LncInvokeSync(state, 0x3002f, std::span{&in_info, 1}, std::span{out_bufs});
}

int PS4_SYSV_ABI sceLncUtilGetAppTitleId(s32 app_id, char* title_id) {
    return LncQueryByAppId(0x3001b, app_id, title_id, LncTitleIdSize);
}

int PS4_SYSV_ABI sceLncUtilGetAppType(s32 app_id, s32* app_type) {
    return LncQueryByAppId(0x3001f, app_id, app_type, sizeof(s32));
}

int PS4_SYSV_ABI sceLncUtilGetCdlgExec() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetCoredumpState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetDbgExecutablePath() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetEventForDaemon(void* event) {
    return LncGetDaemonEvent(event, false, nullptr);
}

int PS4_SYSV_ABI sceLncUtilGetEventForShellUI(void* event) {
    if (event == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    if (state->keep_alive_sema != 0) {
        Kernel::sceKernelPollSema(state->keep_alive_sema, 1);
    }
    u64 out_size = 0;
    struct {
        u32 index;
        u32 pad;
        void* buf;
        u64* out_size;
        u64 max_size;
    } args{0, 0, event, &out_size, LncEventBufferSize};
    s32 out_ret = 0;
    const s32 rc = Kernel::ipmimgr_call(0x252, state->ipmi_client_kid, &out_ret, &args,
                                        sizeof(args), LncIpmiMagicSentinel);
    return LncIpmiResult(rc, out_ret);
}

int PS4_SYSV_ABI sceLncUtilGetGpuCrashFullDumpAppStatus(void* out_status) {
    return LncQuerySelfStruct(0x30030, out_status, LncGpuCrashStatusSize);
}

int PS4_SYSV_ABI sceLncUtilGetLocalProcessStatusList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilGetParentSocket() {
    return Core::CurProc().parent_socket_fd;
}

int PS4_SYSV_ABI sceLncUtilGetResultKillApp(u32 handle) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::scoped_lock lock{state->call_mutex};
    s32 op_ret = 0;
    struct {
        u32 method_id;
        u32 handle;
        s32* out_op_ret;
        u32 num_out;
        u32 pad;
        Kernel::IpmiBufferInfo* out_buf;
        u32 mode;
        u32 pad2;
    } result_args{0x30043, handle, &op_ret, 0, 0, nullptr, 0, 0};
    s32 out_ret = 0;
    const s32 call_result =
        Kernel::ipmimgr_call(0x243, state->ipmi_client_kid, &out_ret, &result_args,
                             sizeof(result_args), LncIpmiMagicSentinel);
    const s32 error = LncIpmiResult(call_result, out_ret);
    return error == 0 ? op_ret : error;
}

int PS4_SYSV_ABI sceLncUtilGetResultLaunchAppByTitleId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilInitialize() {
    const s32 pid = Core::CurProc().pid;
    std::shared_ptr<LncUtilClientState> state;
    {
        std::scoped_lock lk{g_lnc_clients_mutex};
        auto& slot = g_lnc_clients[pid];
        if (slot && slot->ref_count > 0 && slot->ipmi_client_kid != 0) {
            ++slot->ref_count;
            return ORBIS_OK;
        }
        slot = std::make_shared<LncUtilClientState>();
        slot->ref_count = 1;
        state = slot;
    }

    Kernel::WaitForIpmiService("SceLncService", std::chrono::seconds(5));

    std::array<u8, 0x150> client_cfg{};
    const u64 cfg_size = client_cfg.size();
    const u32 sync_max = 1;
    const u64 io_limit = 0x6000;
    const u32 async_max = 2;
    const u32 num_evf = 1;
    const u64 msg_q_size = 0x40ULL * (0x1558ULL + 0x10ULL);
    const u32 num_msg_q = 1;
    std::memcpy(client_cfg.data() + 0x00, &cfg_size, sizeof(cfg_size));
    std::memcpy(client_cfg.data() + 0x08, &sync_max, sizeof(sync_max));
    std::memcpy(client_cfg.data() + 0x10, &io_limit, sizeof(io_limit));
    std::memcpy(client_cfg.data() + 0x18, &io_limit, sizeof(io_limit));
    std::memcpy(client_cfg.data() + 0x20, &async_max, sizeof(async_max));
    std::memcpy(client_cfg.data() + 0x28, &io_limit, sizeof(io_limit));
    std::memcpy(client_cfg.data() + 0x30, &io_limit, sizeof(io_limit));
    std::memcpy(client_cfg.data() + 0x38, &num_evf, sizeof(num_evf));
    std::memcpy(client_cfg.data() + 0x40, &msg_q_size, sizeof(msg_q_size));
    std::memcpy(client_cfg.data() + 0x140, &num_msg_q, sizeof(num_msg_q));

    struct {
        void* user_impl;
        const char* service_name;
        const void* config;
    } create_args{nullptr, "SceLncService", client_cfg.data()};
    s32 kid = 0;
    s32 rc = Kernel::ipmimgr_call(0x002, 0, &kid, &create_args, sizeof(create_args),
                                  LncIpmiMagicSentinel);
    if (rc < 0 || kid <= 0) {
        const s32 err = LncIpmiResult(rc, ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED);
        std::scoped_lock lk{g_lnc_clients_mutex};
        g_lnc_clients.erase(pid);
        return err;
    }

    s32 out_status = 0;
    s32 out_ret = 0;
    struct {
        const void* user_data;
        u64 user_data_size;
        s32* out_status;
        s32* out_flags;
    } conn_args{nullptr, 0, &out_status, nullptr};
    rc = Kernel::ipmimgr_call(0x400, static_cast<u32>(kid), &out_ret, &conn_args, sizeof(conn_args),
                              LncIpmiMagicSentinel);
    const s32 conn_err = (rc < 0 || out_ret != 0) ? LncIpmiResult(rc, out_ret) : out_status;
    if (conn_err < 0) {
        s32 dummy = 0;
        Kernel::ipmimgr_call(0x003, static_cast<u32>(kid), &dummy, nullptr, 0,
                             LncIpmiMagicSentinel);
        std::scoped_lock lk{g_lnc_clients_mutex};
        g_lnc_clients.erase(pid);
        return conn_err;
    }

    state->ipmi_client_kid = static_cast<u32>(kid);
    Kernel::sceKernelCreateSema(&state->async_call_sema, "SceLncAsyncCallSema", 2, 2, 2, nullptr);

    s32 app_status[3]{-1, 0, 0};
    Kernel::IpmiBufferInfo status_out{app_status, LncAppStatusSize, 0};
    if (LncInvokeSync(state, 0x30013, {}, std::span{&status_out, 1}) == 0) {
        state->self_app_id = app_status[0];
    }
    if (state->self_app_id != -1) {
        Kernel::sceKernelCreateSema(&state->suspend_block_count_sema, "SceLncSuspendBlockCount", 0,
                                    0, 0x7fffffff, nullptr);
        char block_name[32]{};
        std::snprintf(block_name, sizeof(block_name), "SceLncSuspendBlock%08x", state->self_app_id);
        Kernel::sceKernelOpenSema(&state->suspend_block_app_sema, block_name);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsActiveCdlg(u8* is_active) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    return LncPollAppStatusBit(state->self_app_id, 2, is_active);
}

int PS4_SYSV_ABI sceLncUtilIsAppLaunched(const char* title_id, u8* is_launched) {
    if (title_id == nullptr || std::strlen(title_id) != LncTitleIdLen || is_launched == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{title_id, LncTitleIdLen + 1};
    Kernel::IpmiBufferInfo out_info{is_launched, sizeof(u8), 0};
    return LncInvokeSync(state, 0x3001d, std::span{&in_info, 1}, std::span{&out_info, 1});
}

int PS4_SYSV_ABI sceLncUtilIsAppSuspended(s32 app_id, u8* is_suspended) {
    return LncPollAppStatusBit(app_id, 1, is_suspended);
}

int PS4_SYSV_ABI sceLncUtilIsCpuBudgetOfExtraAudioDevicesAvailable() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilIsPs2Emu(u8* is_ps2_emu) {
    return LncQuerySelfStruct(0x30018, is_ps2_emu, sizeof(u8));
}

int PS4_SYSV_ABI sceLncUtilIsShellUiFgAndGameBgCpuMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilKickCoredumpOnlyProcMem() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilKillApp(s32 app_id) {
    return LncKillAppCommon(app_id, 0, 0);
}

int PS4_SYSV_ABI sceLncUtilKillAppWithReason(s32 app_id, s32 reason) {
    return LncKillAppCommon(app_id, 0, reason);
}

int PS4_SYSV_ABI sceLncUtilKillLocalProcess(s32 app_id, s32 local_pid) {
    return LncKillLocalProcessCommon(app_id, local_pid, 0);
}

int PS4_SYSV_ABI sceLncUtilLaunchApp(const char* title_id, const char* const* argv,
                                     const void* param) {
    if (title_id == nullptr || std::strlen(title_id) != LncTitleIdLen || param == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::vector<char> packed_args;
    if (!LncPackArgv(argv, packed_args)) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const u32 argv_len = static_cast<u32>(packed_args.size());
    const Kernel::IpmiDataInfo in_data[4]{
        {&argv_len, sizeof(argv_len)},
        {title_id, LncTitleIdLen + 1},
        {packed_args.empty() ? nullptr : packed_args.data(), packed_args.size()},
        {param, 0x18},
    };
    return LncInvokeAsyncAndWait(state, 0x30000, 0x30001, std::span{in_data});
}

int PS4_SYSV_ABI sceLncUtilLoadExec() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilNotifyCoredumpRequestEnd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilNotifyCoredumpRequestProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilNotifyVshReady(u32 arg) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{&arg, sizeof(arg)};
    return LncInvokeSync(state, 0x3003e, std::span{&in_info, 1}, {});
}

int PS4_SYSV_ABI sceLncUtilRaiseException() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRaiseExceptionLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilRegisterCdlgSharedMemoryName(const char* name) {
    if (name == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{name, std::strlen(name) + 1};
    return LncInvokeSync(state, 0x30044, std::span{&in_info, 1}, {});
}

int PS4_SYSV_ABI sceLncUtilRegisterDaemon() {
    return LncSimpleSync(0x30031);
}

int PS4_SYSV_ABI sceLncUtilRegisterShellUI() {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::scoped_lock lk{state->call_mutex};
    const s32 res = LncInvokeSync(state, 0x30019, {}, {}, false);
    if (res >= 0) {
        Kernel::sceKernelOpenSema(&state->keep_alive_sema, "SceLncUtilKeepAliveShellUI");
    }
    return res;
}

int PS4_SYSV_ABI sceLncUtilReleaseCpuBudgetOfExtraAudioDevices() {
    return LncSimpleSync(0x30047);
}

int PS4_SYSV_ABI sceLncUtilReleaseCpuBudgetOfImeForBigApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilReleaseCpuBudgetOfInGameStore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilResumeApp(s32 app_id, u64 param) {
    return LncAsyncAppParam(app_id, param, 0x3002b, 0x3002c);
}

int PS4_SYSV_ABI sceLncUtilResumeLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSetAppFocus(s32 app_id, u64 param) {
    return LncAsyncAppParam(app_id, param, 0x30025, 0x30026);
}

int PS4_SYSV_ABI sceLncUtilSetCdlgExec() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSetControllerFocus(s32 app_id) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{&app_id, sizeof(app_id)};
    return LncInvokeAsyncAndWait(state, 0x30027, 0x30028, std::span{&in_info, 1});
}

int PS4_SYSV_ABI sceLncUtilSetControllerFocusPermission() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilStartKillApp(s32 app_id, u32* out_handle) {
    if (out_handle == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::scoped_lock lock{state->call_mutex};
    const Kernel::IpmiDataInfo in_info{&app_id, sizeof(app_id)};
    struct {
        u32 method_id;
        u32 evf_index;
        u64 evf_bits;
        u32 num_in;
        u32 pad;
        const Kernel::IpmiDataInfo* in_data;
        u32* out_handle;
        u32 mode;
        u32 pad2;
    } async_args{0x30042, 0xffffffffU, 0, 1, 0, &in_info, out_handle, 1, 0};
    s32 out_ret = 0;
    const s32 call_result =
        Kernel::ipmimgr_call(0x241, state->ipmi_client_kid, &out_ret, &async_args,
                             sizeof(async_args), LncIpmiMagicSentinel);
    return LncIpmiResult(call_result, out_ret);
}

int PS4_SYSV_ABI sceLncUtilStartLaunchAppByTitleId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSuspendApp(s32 app_id, u64 param) {
    return LncAsyncAppParam(app_id, param, 0x30029, 0x3002a);
}

int PS4_SYSV_ABI sceLncUtilSuspendBackgroundApp(s32 arg0, s32 arg1) {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    struct {
        s32 arg0;
        s32 arg1;
    } payload{arg0, arg1};
    const Kernel::IpmiDataInfo in_info{&payload, sizeof(payload)};
    return LncInvokeAsyncAndWait(state, 0x3002d, 0x3002e, std::span{&in_info, 1});
}

int PS4_SYSV_ABI sceLncUtilSuspendLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilSystemSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilTerminate() {
    const s32 pid = Core::CurProc().pid;
    std::shared_ptr<LncUtilClientState> state;
    {
        std::scoped_lock lk{g_lnc_clients_mutex};
        const auto it = g_lnc_clients.find(pid);
        if (it == g_lnc_clients.end() || it->second->ref_count == 0) {
            return ORBIS_OK;
        }
        if (--it->second->ref_count > 0) {
            return ORBIS_OK;
        }
        state = std::move(it->second);
        g_lnc_clients.erase(it);
    }

    if (state->async_call_sema != 0) {
        Kernel::sceKernelDeleteSema(state->async_call_sema);
    }
    if (state->suspend_block_count_sema != 0) {
        Kernel::sceKernelDeleteSema(state->suspend_block_count_sema);
    }
    if (state->suspend_block_app_sema != 0) {
        Kernel::sceKernelCloseSema(state->suspend_block_app_sema);
    }
    if (state->keep_alive_sema != 0) {
        Kernel::sceKernelCloseSema(state->keep_alive_sema);
    }
    if (state->ipmi_client_kid != 0) {
        s32 dummy = 0;
        Kernel::ipmimgr_call(0x520, state->ipmi_client_kid, &dummy, nullptr, 0,
                             LncIpmiMagicSentinel);
        Kernel::ipmimgr_call(0x003, state->ipmi_client_kid, &dummy, nullptr, 0,
                             LncIpmiMagicSentinel);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilTryBlockAppSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilUnblockAppSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceLncUtilUnregisterCdlgSharedMemoryName(const char* name) {
    if (name == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    const Kernel::IpmiDataInfo in_info{name, std::strlen(name) + 1};
    return LncInvokeSync(state, 0x30045, std::span{&in_info, 1}, {});
}

int PS4_SYSV_ABI sceLncUtilUnregisterDaemon() {
    return LncSimpleSync(0x30032);
}

int PS4_SYSV_ABI sceLncUtilUnregisterShellUI() {
    const auto state = LncGetInitializedClient();
    if (!state) {
        return ORBIS_LNC_UTIL_ERROR_NOT_INITIALIZED;
    }
    std::scoped_lock lk{state->call_mutex};
    const s32 res = LncInvokeSync(state, 0x3001a, {}, {}, false);
    if (res >= 0 && state->keep_alive_sema != 0) {
        Kernel::sceKernelCloseSema(state->keep_alive_sema);
        state->keep_alive_sema = 0;
    }
    return res;
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoft() {
    return sceShellCoreUtilActivateRecordActivation(OrbisSystemServiceActivationType::HevcSoft);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftAbort(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateAbort(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftGetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateGetStatus(handle, status, result);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftInit(int* handle) {
    if (!handle) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType::HevcSoft, handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftIsActivated(bool* is_activated) {
    if (!is_activated) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType::HevcSoft,
                                               is_activated);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftStart(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateStartAsync(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcSoftTerm(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateTerm(handle);
}

int PS4_SYSV_ABI sceShellCoreUtilAccessibilityZoomLock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAccessibilityZoomUnlock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAcquireBgmCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAcquireRemotePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilAcquireSharePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateAbort(int handle) {
    if (handle <= 0) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    it->second.status = OrbisSystemServiceActivationStatus::Failed;
    LOG_DEBUG(Lib_SystemService, "Activation Abort: handle {}", handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateGetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        LOG_ERROR(Lib_SystemService, "invalid parameters");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    *status = static_cast<int>(it->second.status);
    *result = ORBIS_OK;
    LOG_TRACE(Lib_SystemService, "Activation GetStatus: handle {}, status {}", handle, *status);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType type, int* handle) {
    if (!handle) {
        LOG_ERROR(Lib_SystemService, "handle pointer is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    const s32 new_handle = g_next_activation_handle++;
    g_activation_sessions[new_handle] = ActivationSession{
        .handle = new_handle,
        .type = type,
        .status = OrbisSystemServiceActivationStatus::Processing,
    };
    *handle = new_handle;
    LOG_DEBUG(Lib_SystemService, "Activation Init: codec {}, handle {}", ActivationTypeName(type),
              new_handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType type,
                                                     bool* is_activated) {
    if (!is_activated) {
        LOG_ERROR(Lib_SystemService, "is_activated pointer is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    *is_activated = GetCodecActivated(type);
    LOG_TRACE(Lib_SystemService, "Activation IsActivated: codec {}, is_activated {}",
              ActivationTypeName(type), *is_activated);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateRecordActivation(OrbisSystemServiceActivationType type) {
    LOG_INFO(Lib_SystemService, "Codec {} recorded as activated", ActivationTypeName(type));
    std::scoped_lock lock{g_activation_mutex};
    SetCodecActivated(type, true);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateStart(int handle) {
    if (handle <= 0) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    it->second.status = OrbisSystemServiceActivationStatus::Activated;
    SetCodecActivated(it->second.type, true);
    LOG_INFO(Lib_SystemService, "Codec {} activated (handle {})",
             ActivationTypeName(it->second.type), handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilActivateStartAsync(int handle) {
    return sceShellCoreUtilActivateStart(handle);
}

int PS4_SYSV_ABI sceShellCoreUtilActivateTerm(int handle) {
    if (handle <= 0) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    std::scoped_lock lock{g_activation_mutex};
    auto it = g_activation_sessions.find(handle);
    if (it == g_activation_sessions.end()) {
        LOG_ERROR(Lib_SystemService, "invalid handle {}", handle);
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    g_activation_sessions.erase(it);
    LOG_DEBUG(Lib_SystemService, "Activation Term: handle {}", handle);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilChangeRunLevel(int run_level) {
    if (!Kernel::WaitForIpmiService("SceShellCoreUtil", std::chrono::milliseconds{0})) {
        LOG_WARNING(Lib_SystemService, "SceShellCoreUtil IPMI service unavailable for run_level={}",
                    run_level);
        return ORBIS_OK;
    }

    const s32 pid = Core::CurProc().pid;
    std::shared_ptr<ShellCoreUtilClientState> state;
    {
        std::scoped_lock lk{g_shellcore_util_clients_mutex};
        auto& slot = g_shellcore_util_clients[pid];
        if (!slot) {
            slot = std::make_shared<ShellCoreUtilClientState>();
        }
        state = slot;
    }

    std::scoped_lock call_lk{state->call_mutex};
    if (state->ipmi_client_kid == 0) {
        std::array<u8, 0x150> client_cfg{};
        const u64 cfg_size = client_cfg.size();
        const u32 sync_max = 1;
        const u64 io_limit = 0x0f00;
        const u32 async_max = 1;
        const u32 num_evf = 1;
        const u32 num_msg_q = 1;
        std::memcpy(client_cfg.data() + 0x00, &cfg_size, sizeof(cfg_size));
        std::memcpy(client_cfg.data() + 0x08, &sync_max, sizeof(sync_max));
        std::memcpy(client_cfg.data() + 0x10, &io_limit, sizeof(io_limit));
        std::memcpy(client_cfg.data() + 0x18, &io_limit, sizeof(io_limit));
        std::memcpy(client_cfg.data() + 0x20, &async_max, sizeof(async_max));
        std::memcpy(client_cfg.data() + 0x28, &io_limit, sizeof(io_limit));
        std::memcpy(client_cfg.data() + 0x30, &io_limit, sizeof(io_limit));
        std::memcpy(client_cfg.data() + 0x38, &num_evf, sizeof(num_evf));
        std::memcpy(client_cfg.data() + 0x140, &num_msg_q, sizeof(num_msg_q));

        struct {
            void* user_impl;
            const char* service_name;
            const void* config;
        } create_args{nullptr, "SceShellCoreUtil", client_cfg.data()};
        s32 kid = 0;
        s32 rc = Kernel::ipmimgr_call(0x002, 0, &kid, &create_args, sizeof(create_args),
                                      LncIpmiMagicSentinel);
        if (rc < 0 || kid <= 0) {
            return LncIpmiResult(rc, ORBIS_KERNEL_ERROR_ESRCH);
        }

        s32 out_status = 0;
        s32 out_ret = 0;
        struct {
            const void* user_data;
            u64 user_data_size;
            s32* out_status;
            s32* out_flags;
        } conn_args{nullptr, 0, &out_status, nullptr};
        rc = Kernel::ipmimgr_call(0x400, static_cast<u32>(kid), &out_ret, &conn_args,
                                  sizeof(conn_args), LncIpmiMagicSentinel);
        const s32 conn_err = (rc < 0 || out_ret != 0) ? LncIpmiResult(rc, out_ret) : out_status;
        if (conn_err < 0) {
            s32 dummy = 0;
            Kernel::ipmimgr_call(0x003, static_cast<u32>(kid), &dummy, nullptr, 0,
                                 LncIpmiMagicSentinel);
            return conn_err;
        }
        state->ipmi_client_kid = static_cast<u32>(kid);
    }

    const s32 level = run_level;
    const Kernel::IpmiDataInfo in_info{&level, sizeof(level)};
    u32 handle = 0;
    {
        struct {
            u32 method_id;
            u32 evf_index;
            u64 evf_bits;
            u32 num_in;
            u32 pad;
            const Kernel::IpmiDataInfo* in_data;
            u32* out_handle;
            u32 mode;
            u32 pad2;
        } async_args{0, 0, 1, 1, 0, &in_info, &handle, 1, 0};
        s32 out_ret = 0;
        const s32 rc = Kernel::ipmimgr_call(0x241, state->ipmi_client_kid, &out_ret, &async_args,
                                            sizeof(async_args), LncIpmiMagicSentinel);
        const s32 err = LncIpmiResult(rc, out_ret);
        if (err < 0) {
            return err;
        }
    }

    {
        u64 out_bits = 0;
        struct {
            u32 index;
            u64 bits;
            u32 mode;
            u64* out_bits;
            u32* timeout_us;
        } wait_args{0, 1, 0x21, &out_bits, nullptr};
        s32 out_ret = 0;
        const s32 rc = Kernel::ipmimgr_call(0x490, state->ipmi_client_kid, &out_ret, &wait_args,
                                            sizeof(wait_args), LncIpmiMagicSentinel);
        const s32 err = LncIpmiResult(rc, out_ret);
        if (err < 0) {
            return err;
        }
    }

    s32 op_ret = 0;
    {
        struct {
            u32 method_id;
            u32 handle;
            s32* out_op_ret;
            u32 num_out;
            u32 pad;
            Kernel::IpmiBufferInfo* out_buf;
            u32 mode;
            u32 pad2;
        } res_args{1, handle, &op_ret, 0, 0, nullptr, 1, 0};
        s32 out_ret = 0;
        const s32 rc = Kernel::ipmimgr_call(0x243, state->ipmi_client_kid, &out_ret, &res_args,
                                            sizeof(res_args), LncIpmiMagicSentinel);
        const s32 err = LncIpmiResult(rc, out_ret);
        return err < 0 ? err : op_ret;
    }
}

int PS4_SYSV_ABI sceShellCoreUtilChangeToStaffModeForIDU() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilCheckerAbort() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilCleanupCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilClearAppData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilClearPsnAccountInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilCrashReportRequestCancel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeclareBeginOfExternalStorageAppMove() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeclareEndOfExternalStorageAppMove() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDiscInstalledTitleWorkaroundFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDownloadedHidConfigFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDownloadedNetEvConfigFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteDownloadedTitleWorkaroundFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDeleteSmrHddDummyData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDoFsck() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDownloadHidConfigFileFromServer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDownloadNetEvConfigFileFromServer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilDownloadTitleWorkaroundFileFromServer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilEnterPowerLockSection() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExecuteCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExfatFormatExternalHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExitMiniApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilExitMiniAppWithValue() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFillUpSpaceOnSmrHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFormatExternalHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFormatHddForRestore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilFreeUpSpaceOnSmrHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppEnableTTS() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppEnterButtonAssign() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamInt() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamIntByBudgetType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchedParamStringByBudgetType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAppLaunchTypeInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetAutoPowerDownRemainingSeconds() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetBasicProductShape() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCheckerString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCheckerStringEx() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCloudClientStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportCoreFileSetSize() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportFilterInfoStart() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportInfoForBoot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportInfoForBootStart() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportInfoStart() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreutilGetCrashReportProcessInformation() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportResult() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetCrashReportUploadStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetDeviceIndexBehavior() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetDeviceIndexBehaviorWithTimeout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceShellCoreUtilGetEffectiveTotalSizeOfUserPartition(u64* total_size) {
    if (total_size == nullptr) {
        return ORBIS_SHELL_CORE_UTIL_ERROR_INVALID_ARGUMENT;
    }
    std::error_code ec;
    const auto info =
        std::filesystem::space(Common::FS::GetUserPath(Common::FS::PathType::UserDir), ec);
    *total_size = ec ? 0 : info.capacity;
    return ORBIS_OK;
}

u64 PS4_SYSV_ABI sceShellCoreUtilGetFreeSizeOfAvContentsTmp() {
    std::error_code ec;
    const auto info =
        std::filesystem::space(Common::FS::GetUserPath(Common::FS::PathType::UserDir), ec);
    return ec ? 0 : info.available;
}

s32 PS4_SYSV_ABI sceShellCoreUtilGetFreeSizeOfUserPartition(u64* free_size, u64* total_size) {
    if (free_size == nullptr || total_size == nullptr) {
        return ORBIS_SHELL_CORE_UTIL_ERROR_INVALID_ARGUMENT;
    }
    std::error_code ec;
    const auto info =
        std::filesystem::space(Common::FS::GetUserPath(Common::FS::PathType::UserDir), ec);
    *free_size = ec ? 0 : info.available;
    *total_size = ec ? 0 : info.capacity;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetFsckProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGameLiveStreamingStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGnmCompositorOnScreenProfilerFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetGpuLoadEmulationModeByAppId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigFileInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigFileString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigName() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetHidConfigNum() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetIDUMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetImposeMenuFlagForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetManifestFileStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetNeedSizeOfAppContent() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetNetEvConfigFileInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetOptimizationStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetOutOfVrPlayZoneWarning() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPapcGamePcl() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPbtcUserInfoList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPlatformPrivacyDefinitionEventData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPlatformPrivacySetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetProgressOfFormatExternalHdd() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetProgressOfFsck() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPsnAccountInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPsStoreIconLayout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetPsStoreIconState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetRegion() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetRemotePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetRunLevel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSharePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetShellUIVMStats() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSmrHddInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSocialScreenStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSplashScreenState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSupportSiteURL() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSuspendConfirmationDialogFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSystemBGState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSystemBGWaveColor() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetSystemBGWaveState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetTitleWorkaroundFileInfoString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetTitleWorkaroundFileString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetUIStatus(u64* status) {
    if (status == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *status = 0;
    u64 ef = 0;
    const int open_ret = Kernel::sceKernelOpenEventFlag(&ef, "SceShellCoreUtilUIStatus");
    if (open_ret < 0) {
        return open_ret;
    }
    const int poll_ret = Kernel::sceKernelPollEventFlag(ef, ~0ULL, 0x02, status);
    Kernel::sceKernelCloseEventFlag(ef);
    if (poll_ret == ORBIS_KERNEL_ERROR_EBUSY) {
        *status = 0;
        return ORBIS_OK;
    }
    return poll_ret < 0 ? poll_ret : ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetUserFocus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGetUserIdOfMorpheusUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return UserService::ORBIS_USER_SERVICE_USER_ID_INVALID;
}

int PS4_SYSV_ABI sceShellCoreUtilGetVersionNumberOfCameraCalibrationData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilGoBackToKratosCurrentSessionGame() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilHideBlocksFromUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIncrementVersionNumberOfCameraCalibrationData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsAccessibilityZoomLocked() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsBgmCpuBudgetAcquired() {
    LOG_DEBUG(Lib_SystemService, "called");
    return 1;
}

int PS4_SYSV_ABI sceShellCoreUtilIsBgmCpuBudgetAvailable() {
    LOG_DEBUG(Lib_SystemService, "called");
    return 1;
}

int PS4_SYSV_ABI sceShellCoreUtilIsBgmPlaying() {
    LOG_DEBUG(Lib_SystemService, "called");
    return Libraries::MusicPlayerService::IsBgmPlaying() ? 1 : 0;
}

int PS4_SYSV_ABI sceShellCoreUtilIsExternalStorageAppMoveInProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsEyeToEyeDistanceAdjusted() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsGameLiveStreamingOnAir() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsImposeScreenOverlaid() {
    u64 ef = 0;
    const int open_ret = Kernel::sceKernelOpenEventFlag(&ef, "SceShellCoreUtilUIStatus");
    if (open_ret < 0) {
        return g_impose_overlaid.load(std::memory_order_relaxed) ? 1 : 0;
    }
    u64 status = 0;
    const int poll_ret = Kernel::sceKernelPollEventFlag(ef, kImposeStatusBit, 0x02, &status);
    Kernel::sceKernelCloseEventFlag(ef);
    const bool overlaid = poll_ret == ORBIS_OK;
    g_impose_overlaid.store(overlaid, std::memory_order_relaxed);
    return overlaid ? 1 : 0;
}

int PS4_SYSV_ABI sceShellCoreUtilIsInSystemSuspendBlackList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsInternalKratosUser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsKilledOrSuspendedByLogout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsNeededCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsPowerSaveAlertRequested() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsRemotePlayCpuBudgetAcquired() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsScreenSaverOn() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsSharePlayCpuBudgetAcquired() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsShowCrashReport() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsTemperatureDanger() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsTitleWorkaroundEnabled() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilIsUsbMassStorageMounted() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilLaunchByUri() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilLeavePowerLockSection() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilLog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMakeManifestFile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountAppRight() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountDownloadDataForShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountHddForBackup() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilMountHddForRestore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNavigateToAnotherApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNavigateToGoHome() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNavigateToLaunchedApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotificationCancelForIDU() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotificationRequestedForIDU() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyBgmCoreTermination() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyFarsightUIDone() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyFsReadError() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyPsnAccountInfoReceived() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNotifyYouTubeAccountLinkStatusChanged() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPfAuthClientConsoleTokenClearCache() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostActivityForPsNow() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostErrorLog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostLaunchConfirmResult() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPostPsmEventToShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPreNotifyOfGameLiveStreaming() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPreNotifyOfRemotePlay() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilPreNotifyOfSharePlay() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReleaseBgmCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReleaseRemotePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReleaseSharePlayCpuBudget() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReportSessionErrorToGaikaiController() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilReportUnexpectedFatalErrorToSystemTelemetry() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestCameraCalibration() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestEjectDevice() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestRebootApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilRequestShutdown() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilResetAutoPowerDownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilResetBgdcConfig() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetAppData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetBgmProhibition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetDeviceIndexBehavior(u8 mode, u32 user_id, u16 param) {
    u64 ef = 0;
    const int open_ret = Kernel::sceKernelOpenEventFlag(&ef, "SceShellCoreUtilDevIdxBehavior");
    if (open_ret < 0) {
        return open_ret;
    }
    const int clear_ret = Kernel::sceKernelClearEventFlag(ef, 0ULL);
    if (clear_ret < 0) {
        Kernel::sceKernelCloseEventFlag(ef);
        return clear_ret;
    }
    const u64 pattern = (static_cast<u64>(user_id) << 32) |
                        ((static_cast<u64>(param) << 8) & 0xff00ULL) | static_cast<u64>(mode) |
                        0xff0000ULL;
    const int set_ret = Kernel::sceKernelSetEventFlag(ef, pattern);
    Kernel::sceKernelCloseEventFlag(ef);
    return set_ret < 0 ? set_ret : ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGameLiveStreamingOnAirFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGameLiveStreamingStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGnmCompositorOnScreenProfilerFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetGpuLoadEmulationModeByAppId() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetIDUMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetImposeStatusFlag(s32 flag) {
    g_impose_overlaid.store(flag != 0, std::memory_order_relaxed);
    u64 ef = 0;
    const int open_ret = Kernel::sceKernelOpenEventFlag(&ef, "SceShellCoreUtilUIStatus");
    if (open_ret < 0) {
        return ORBIS_OK;
    }
    const int ret = (flag != 0) ? Kernel::sceKernelSetEventFlag(ef, kImposeStatusBit)
                                : Kernel::sceKernelClearEventFlag(ef, ~kImposeStatusBit);
    Kernel::sceKernelCloseEventFlag(ef);
    return ret < 0 ? ret : ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetPsStoreIconLayout() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetPsStoreIconState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetRemotePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSharePlayStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSkipUpdateCheck() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSocialScreenStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSplashScreenState(u32 state) {
    constexpr u64 SplashScreenBit = 1ULL << 2;
    char name[32]{};
    std::snprintf(name, sizeof(name), "SceShellCoreUtil%x", CurrentAppId());
    u64 flag = 0;
    const s32 open_ret = Kernel::sceKernelOpenEventFlag(&flag, name);
    if (open_ret < 0) {
        return open_ret;
    }
    const s32 ret = (state & 1) != 0 ? Kernel::sceKernelSetEventFlag(flag, SplashScreenBit)
                                     : Kernel::sceKernelClearEventFlag(flag, ~SplashScreenBit);
    Kernel::sceKernelCloseEventFlag(flag);
    return ret;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSystemBGState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSystemBGWaveColor() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetSystemBGWaveState() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetUIStatus(u64 bits, u64 mask) {
    u64 ef = 0;
    const int open_ret = Kernel::sceKernelOpenEventFlag(&ef, "SceShellCoreUtilUIStatus");
    if (open_ret < 0) {
        return open_ret;
    }
    const int clear_ret = Kernel::sceKernelClearEventFlag(ef, ~mask | bits);
    if (clear_ret < 0) {
        Kernel::sceKernelCloseEventFlag(ef);
        return clear_ret;
    }
    const int set_ret = Kernel::sceKernelSetEventFlag(ef, bits & mask);
    Kernel::sceKernelCloseEventFlag(ef);
    if (set_ret >= 0 && (mask & kImposeStatusBit) != 0) {
        g_impose_overlaid.store((bits & kImposeStatusBit) != 0, std::memory_order_relaxed);
    }
    return set_ret < 0 ? set_ret : ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSetUserFocus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowCriticalErrorDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowErrorDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowErrorDialogWithFormatArgs() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowErrorDialogWithParam() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilShowPsUnderLockIndicator() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilSignalUserInput() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStartOptimization() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStartPsNowGame() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStopOptimization() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilStopPsNowGame() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTestBusTransferSpeed() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTickHeartBeat() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTriggerPapcRecalculation() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTriggerPapcUpdate() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilTurnOffScreenSaver() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountAppRight() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountDownloadDataForShellUI() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountHddForBackup() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilUnmountHddForRestore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilWriteSmrHddDummyData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceShellCoreUtilNpDebugSpecialNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_6D43644F75C38346() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_739FB849CB28F445() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_B20628FF35C74111() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcessForJvm() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocketForJvm() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcessForJvm() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAcquireFb0() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcess(s32 app_id, const char* path,
                                                 const char* const* argv, const void* param) {
    EnsureLncUtilInitialized();
    if (param == nullptr) {
        return sceLncUtilAddLocalProcess(app_id, path, argv, nullptr);
    }
    // libSceSystemService.sprx @ 0x4950..0x49ba: 0x28-byte LncUtil parameter block.
    std::array<u8, 0x28> lnc_param{};
    constexpr std::array<s32, 5> Defaults{0x28, 1, -1, -1, -1};
    std::memcpy(lnc_param.data(), Defaults.data(), sizeof(Defaults));
    const auto* src = static_cast<const u8*>(param);
    std::memcpy(lnc_param.data() + 0x08, src + 0x04, sizeof(s32));
    std::memcpy(lnc_param.data() + 0x04, src + 0x08, sizeof(u32));
    std::memcpy(lnc_param.data() + 0x10, src + 0x0c, sizeof(s32));
    std::memcpy(lnc_param.data() + 0x14, src + 0x10, sizeof(u32));
    std::memcpy(lnc_param.data() + 0x18, src + 0x18, sizeof(u64));
    std::memcpy(lnc_param.data() + 0x20, src + 0x20, sizeof(u32));
    return sceLncUtilAddLocalProcess(app_id, path, argv, lnc_param.data());
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcessForPsmKit() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeAcpClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeCpuClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeGpuClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClockToBaseMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClockToDefault() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeMemoryClockToMultiMediaMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeNumberOfGpuCu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeSamuClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeUvdClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceChangeVceClock() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableMusicPlayer() {
    LOG_DEBUG(Lib_SystemService, "called");
    Libraries::AudioOut::SetMusicPlayerDisabled(true);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisablePersonalEyeToEyeDistanceSetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableSuspendConfirmationDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnablePersonalEyeToEyeDistanceSetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnableSuspendConfirmationDialog() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppFocusedAppStatus() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppIdOfBigApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppIdOfMiniApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetAppStatus(void* status) {
    if (status == nullptr) {
        return ORBIS_LNC_UTIL_ERROR_INVALID_ARGUMENT;
    }
    EnsureLncUtilInitialized();
    return sceLncUtilGetAppStatus(status);
}

int PS4_SYSV_ABI sceSystemServiceGetAppType() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceSystemServiceGetDisplaySafeAreaInfo(OrbisSystemServiceDisplaySafeAreaInfo* info) {
    LOG_DEBUG(Lib_SystemService, "called");
    if (info == nullptr) {
        LOG_ERROR(Lib_SystemService, "OrbisSystemServiceDisplaySafeAreaInfo is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    info->ratio = 1.0f;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetEventForDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetHdrToneMapLuminance() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetLocalProcessStatusList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocket() {
    return sceLncUtilGetParentSocket();
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocketForPsmKit() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPSButtonEvent(const OrbisSystemServiceEvent* event,
                                                  void* ps_button_event) {
    constexpr u32 FirstPSButtonEvent = 0x20000001;
    constexpr u32 LastPSButtonEvent = 0x20000002;
    if (event == nullptr || ps_button_event == nullptr) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    const auto type = static_cast<u32>(event->event_type);
    if (type < FirstPSButtonEvent || type > LastPSButtonEvent) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }

    // The PS-button record moves the final payload word before the first two.
    std::array<u32, 3> payload;
    std::memcpy(payload.data(), event->param, sizeof(payload));
    const std::array<u32, 4> result{type, payload[2], payload[0], payload[1]};
    std::memcpy(ps_button_event, result.data(), sizeof(result));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetRenderingMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceGetStatus(OrbisSystemServiceStatus* status) {
    LOG_TRACE(Lib_SystemService, "called");
    if (status == nullptr) {
        LOG_ERROR(Lib_SystemService, "OrbisSystemServiceStatus is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }

    std::lock_guard<std::mutex> lock(g_event_queue_mutex);
    status->event_num = static_cast<s32>(g_event_queue.size());
    status->is_system_ui_overlaid = false;
    status->is_in_background_execution = false;
    status->is_cpu_mode7_cpu_normal = true;
    status->is_game_live_streaming_on_air = false;
    status->is_out_of_vr_play_area = false;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetTitleWorkaroundInfo() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetVersionNumberOfCameraCalibrationData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceHideSplashScreen() {
    LOG_INFO(Lib_SystemService, "called");
    g_splash_status = false;
    if (Core::PrimaryProc().process_type == Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM) {
        return sceShellCoreUtilSetSplashScreenState(0);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsAppSuspended() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsBgmPlaying() {
    LOG_DEBUG(Lib_SystemService, "called");
    return Libraries::MusicPlayerService::IsBgmPlaying() ? 1 : 0;
}

int PS4_SYSV_ABI sceSystemServiceIsEyeToEyeDistanceAdjusted() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsScreenSaverOn() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceIsShellUiFgAndGameBgCpuMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillApp(s32 app_id) {
    EnsureLncUtilInitialized();
    return sceLncUtilKillApp(app_id);
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcess(s32 app_id, s32 local_pid) {
    EnsureLncUtilInitialized();
    return sceLncUtilKillLocalProcess(app_id, local_pid);
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcessForPsmKit() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchEventDetails() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchTournamentList() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchTournamentsTeamProfile() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchWebBrowser() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLoadExec(const char* path, const char* argv[]) {
    LOG_DEBUG(Lib_SystemService, "called");
    auto emu = Common::Singleton<Core::Emulator>::Instance();
    auto mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    // Validate through the mount stack so archive-backed targets resolve.
    if (!mnt->Exists(std::string_view(path))) {
        LOG_INFO(Lib_SystemService, "Restart called with invalid file '{}', exiting.", path);
        std::quick_exit(0);
    }
    std::filesystem::path exec_path;
    if (auto handle = mnt->Open(std::string_view(path), /*writable=*/false)) {
        if (auto host = handle->GetHostPath(); host.has_value()) {
            exec_path = *host;
        } else {
            exec_path = std::filesystem::path(std::string_view(path));
        }
    } else {
        exec_path = mnt->GetHostPath(std::string_view(path));
    }
    std::vector<std::string> args;
    if (argv != nullptr) {
        for (const char** ptr = argv; *ptr != nullptr; ptr++) {
            args.push_back(std::string(*ptr));
        }
    }
    emu->Restart(exec_path, args);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToAnotherApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToGoBack() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToGoBackWithValue() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceNavigateToGoHome() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceParamGetInt(OrbisSystemServiceParamId param_id, int* value) {
    // TODO this probably should be stored in config for UI configuration
    LOG_DEBUG(Lib_SystemService, "called param_id {}", u32(param_id));
    if (value == nullptr) {
        LOG_ERROR(Lib_SystemService, "value is null");
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    switch (param_id) {
    case OrbisSystemServiceParamId::Lang: {
        const s32 sdk_version = Core::GetGuestCompiledSdkVersion();
        s32 lang = EmulatorSettings.GetConsoleLanguage();
        if (lang == 0x15 && sdk_version < Common::ElfInfo::FW_200) {
            lang = 0x12;
        }
        if (lang == 0x16 && sdk_version < Common::ElfInfo::FW_250) {
            lang = 2;
        }
        if ((lang >= 0x17 && lang <= 0x1a) && sdk_version < Common::ElfInfo::FW_500) {
            lang = 0x12;
        }
        if ((lang >= 0x1b && lang <= 0x1d) && sdk_version < Common::ElfInfo::FW_500) {
            lang = 1;
        }
        if (lang == 0x1e && sdk_version < Common::ElfInfo::FW_1000) {
            lang = 0x12;
        }
        *value = lang;
        break;
    }
    case OrbisSystemServiceParamId::DateFormat:
        *value = u32(OrbisSystemParamDateFormat::FmtDDMMYYYY);
        break;
    case OrbisSystemServiceParamId::TimeFormat:
        *value = u32(OrbisSystemParamTimeFormat::Fmt24Hour);
        break;
    case OrbisSystemServiceParamId::TimeZone: {
#ifdef _WIN32
        _tzset();
        *value = -static_cast<int>(_timezone / 60);
#else
        time_t t = time(nullptr);
        struct tm tm_val;
        localtime_r(&t, &tm_val);
        long dst_sec = (tm_val.tm_isdst > 0) ? 3600 : 0;
        long standard_offset_sec = tm_val.tm_gmtoff - dst_sec;
        *value = static_cast<int>(standard_offset_sec / 60);
#endif
        break;
    }
    case OrbisSystemServiceParamId::Summertime: {
        time_t t = time(nullptr);
        struct tm tm_val;
#ifdef _WIN32
        localtime_s(&tm_val, &t);
#else
        localtime_r(&t, &tm_val);
#endif
        *value = (tm_val.tm_isdst > 0) ? 1 : 0;
        break;
    }
    case OrbisSystemServiceParamId::GameParentalLevel:
        *value = u32(OrbisSystemParamGameParentalLevel::Off);
        break;
    case OrbisSystemServiceParamId::EnterButtonAssign:
        *value = u32(EmulatorSettings.IsCircleEnter() ? OrbisSystemParamEnterButtonAssign::Circle
                                                      : OrbisSystemParamEnterButtonAssign::Cross);
        break;
    case OrbisSystemServiceParamId::ClosedCaptionDisplay:
    case OrbisSystemServiceParamId::ClosedCaptionEnabled:
    case OrbisSystemServiceParamId::ClosedCaptionTextSize:
    case OrbisSystemServiceParamId::ClosedCaptionFont:
    case OrbisSystemServiceParamId::ClosedCaptionTextColor:
    case OrbisSystemServiceParamId::ClosedCaptionTextOpacity:
    case OrbisSystemServiceParamId::ClosedCaptionEdgeType:
    case OrbisSystemServiceParamId::ClosedCaptionEdgeColor:
    case OrbisSystemServiceParamId::ClosedCaptionBackgroundColor:
    case OrbisSystemServiceParamId::ClosedCaptionBackgroundOpacity:
    case OrbisSystemServiceParamId::ClosedCaptionWindowColor:
    case OrbisSystemServiceParamId::ClosedCaptionWindowOpacity:
    case OrbisSystemServiceParamId::AccessibilityHighContrast:
    case OrbisSystemServiceParamId::AccessibilityInvertColors:
    case OrbisSystemServiceParamId::AccessibilityLargeText:
    case OrbisSystemServiceParamId::AccessibilityBoldText:
    case OrbisSystemServiceParamId::AccessibilityZoom:
    case OrbisSystemServiceParamId::CustomButtonAssignments:
        *value = 0;
        break;
    default:
        LOG_ERROR(Lib_SystemService, "param_id {} unsupported!", u32(param_id));
        *value = 0;
    }

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceParamGetString() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServicePowerTick() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRaiseExceptionLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceSystemServiceReceiveEvent(OrbisSystemServiceEvent* event) {
    LOG_TRACE(Lib_SystemService, "called");
    if (event == nullptr) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }

    std::lock_guard<std::mutex> lock(g_event_queue_mutex);
    if (g_event_queue.empty()) {
        return ORBIS_SYSTEM_SERVICE_ERROR_NO_EVENT;
    }

    *event = g_event_queue.front();
    g_event_queue.pop();
    LOG_DEBUG(Lib_SystemService, "delivered event type={:#x} ({} still queued)",
              static_cast<u32>(event->event_type), g_event_queue.size());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReenableMusicPlayer() {
    LOG_DEBUG(Lib_SystemService, "called");
    Libraries::AudioOut::SetMusicPlayerDisabled(false);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRegisterDaemon() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReleaseFb0() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReportAbnormalTermination() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestCameraCalibration() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestToChangeRenderingMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceResumeLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetControllerFocusPermission() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetGpuLoadEmulationMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetOutOfVrPlayAreaFlag() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetOutOfVrPlayZoneWarning() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowControllerSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowDisplaySafeAreaSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowEyeToEyeDistanceSetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSuspendBackgroundApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSuspendLocalProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceTickVideoPlayback() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceTurnOffScreenSaver() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_9031A344CB540F1A() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_A9D4CF2568EAB837() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchWebApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServicePushEventToWebApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetDbgExecutablePath() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceActivateHevc() {
    return sceShellCoreUtilActivateRecordActivation(OrbisSystemServiceActivationType::Hevc);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcAbort(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateAbort(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcGetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateGetStatus(handle, status, result);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcInit(int* handle) {
    if (!handle) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType::Hevc, handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcIsActivated(bool* is_activated) {
    if (!is_activated) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType::Hevc,
                                               is_activated);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcStart(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateStartAsync(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateHevcTerm(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateTerm(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Abort(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateAbort(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2GetStatus(int handle, int* status, int* result) {
    if (handle <= 0 || !status || !result) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateGetStatus(handle, status, result);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Init(int* handle) {
    if (!handle) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateInit(OrbisSystemServiceActivationType::Mpeg2, handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2IsActivated(bool* is_activated) {
    if (!is_activated) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateIsActivated(OrbisSystemServiceActivationType::Mpeg2,
                                               is_activated);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Start(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateStartAsync(handle);
}

int PS4_SYSV_ABI sceSystemServiceActivateMpeg2Term(int handle) {
    if (handle <= 0) {
        return ORBIS_SYSTEM_SERVICE_ERROR_PARAMETER;
    }
    return sceShellCoreUtilActivateTerm(handle);
}

int PS4_SYSV_ABI sceSystemStateMgrCancelShutdownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrEnterMediaPlaybackMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrEnterStandby() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrExtendShutdownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrExtendShutdownTimerForPostAutoUpdateProcess() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrGetCurrentState() {
    // 1000 (0x3e8) = SCE_SYSTEM_STATE_MGR_STATE_NORMAL (500 = standby, 0 = init).
    return 1000;
}

int PS4_SYSV_ABI sceSystemStateMgrGetTriggerCode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsBdDriveReady() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsGpuPerformanceNormal() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsShellUIShutdownInProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrIsStandbyModeEnabled() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrLeaveMediaPlaybackMode() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrNotifySystemSuspendResumeProgress() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrReboot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrSendCecOneTouchPlayCommand() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartRebootTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartShutdownTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartStadbyTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrStartVshAutoUpdateTimer() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrTickMusicPlayback() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrTickPartyChat() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrTurnOff() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrVshAutoUpdate() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrWaitVshAutoUpdateVerifyDone() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemStateMgrWakeUp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_89F262179C22B49E() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_AC8A8FAB4A1696B8() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceInvokeAppLaunchLink() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowClosedCaptionAdvancedSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowClosedCaptionSettings() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSetPowerSaveLevel() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceInitializeForShellCore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_7C1183FC73629929() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisablePartyVoice() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReenablePartyVoice() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPlatformPrivacyDefinitionData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPlatformPrivacyDefinitionVersion() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetPlatformPrivacySetting() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDeclareReadyForSuspend() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableSuspendNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnableSuspendNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestPowerOff() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceRequestReboot() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceAddLocalProcessForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceGetParentSocketForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceKillLocalProcessForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceShowImposeMenuForPs2Emu() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceSaveVideoToken() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchStore() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceTelemetrySetData() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_C67FC780F5B6F71E() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLaunchUdsApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceLoadExecVideoServiceWebApp() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableVoiceRecognition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceReenableVoiceRecognition() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceDisableYouTubeAccountLinkNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceSystemServiceEnableYouTubeAccountLinkNotification() {
    LOG_ERROR(Lib_SystemService, "(STUBBED) called");
    return ORBIS_OK;
}

void WakeProcessAppMessaging(s32 app_id) {
    if (app_id <= 0) {
        return;
    }
    std::scoped_lock lock{g_app_messaging_mutex};
    if (const auto it = g_app_mailboxes.find(static_cast<u32>(app_id));
        it != g_app_mailboxes.end()) {
        it->second->cv.notify_all();
    }
}

void PushSystemServiceEvent(const OrbisSystemServiceEvent& event) {
    std::lock_guard<std::mutex> lock(g_event_queue_mutex);
    g_event_queue.push(event);
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib_appmessaging = module.AddLibrary("libSceAppMessaging", 1, "libSceSystemService");
    lib_appmessaging.Export<&sceAppMessagingClearEventFlag>("alZfRdr2RP8");
    lib_appmessaging.Export<&sceAppMessagingReceiveMsg>("jKgAUl6cLy0");
    lib_appmessaging.Export<&sceAppMessagingSendMsg>("+zuv20FsXrA");
    lib_appmessaging.Export<&sceAppMessagingSendMsgToShellCore>("HIwEvx4kf6o");
    lib_appmessaging.Export<&sceAppMessagingSendMsgToShellUI>("5ygy1IPUh5c");
    lib_appmessaging.Export<&sceAppMessagingSetEventFlag>("hdoMbMFIDdE");
    lib_appmessaging.Export<&sceAppMessagingTryGetEventFlag>("iKNXKsUtOjY");
    lib_appmessaging.Export<&sceAppMessagingTryReceiveMsg>("ZVRXXqj1n80");
    lib_appmessaging.Export<&Func_C8E899ABEF7F64C4>("yOiZq+9-ZMQ");
    lib_appmessaging.Export<&Func_F74BA759B9C8D2A1>("90unWbnI0qE");

    auto& lib_lncutil = module.AddLibrary("libSceLncUtil", 1, "libSceSystemService");
    lib_lncutil.Export<&sceLncUtilAcquireCpuBudgetOfExtraAudioDevices>("V350H0h35IU");
    lib_lncutil.Export<&sceLncUtilAcquireCpuBudgetOfImeForBigApp>("GmKMHwvxLlo");
    lib_lncutil.Export<&sceLncUtilAcquireCpuBudgetOfInGameStore>("mC3BKJFlbNI");
    lib_lncutil.Export<&sceLncUtilActivateCdlg>("4dWfNKOT1sg");
    lib_lncutil.Export<&sceLncUtilAddLocalProcess>("j72lst7BFuc");
    lib_lncutil.Export<&sceLncUtilBlockAppSuspend>("u1JVDP28ycg");
    lib_lncutil.Export<&sceLncUtilBlockingGetEventForDaemon>("MxXZ-poqGNs");
    lib_lncutil.Export<&sceLncUtilContinueApp>("93MnzhkAAgk");
    lib_lncutil.Export<&sceLncUtilCrashSyscore>("uaqZvga3Fkg");
    lib_lncutil.Export<&sceLncUtilDeactivateCdlg>("4oofFQudfx0");
    lib_lncutil.Export<&sceLncUtilDeclareReadyForSuspend>("GHUqRrCB2hM");
    lib_lncutil.Export<&sceLncUtilDisableSuspendNotification>("GkcNZBoiDcs");
    lib_lncutil.Export<&sceLncUtilEnableSuspendNotification>("AGnsy1zV34o");
    lib_lncutil.Export<&sceLncUtilFinishSpecialResume>("UukL0EXLQls");
    lib_lncutil.Export<&sceLncUtilForceKillApp>("vquYrvImjPg");
    lib_lncutil.Export<&sceLncUtilForceKillLocalProcess>("NS-XWAN9uoc");
    lib_lncutil.Export<&sceLncUtilGetApp0DirPath>("i-esdF3Kz-g");
    lib_lncutil.Export<&sceLncUtilGetAppCategory>("vbMEQcz6O8g");
    lib_lncutil.Export<&sceLncUtilGetAppFocusedAppStatus>("i+1kluDITlQ");
    lib_lncutil.Export<&sceLncUtilGetAppId>("MVF+elex8Sw");
    lib_lncutil.Export<&sceLncUtilGetAppIdOfBigApp>("Wu+zDz8VIFk");
    lib_lncutil.Export<&sceLncUtilGetAppIdOfMiniApp>("ppWFdoDMMSs");
    lib_lncutil.Export<&sceLncUtilGetAppLaunchedUser>("oYQC9Quj6No");
    lib_lncutil.Export<&sceLncUtilGetAppStatus>("DxRki7T2E44");
    lib_lncutil.Export<&sceLncUtilGetAppStatusListForShellUIReboot>("cyO5ShJxdnE");
    lib_lncutil.Export<&sceLncUtilGetAppTitleId>("g0wTG9KImzI");
    lib_lncutil.Export<&sceLncUtilGetAppType>("1AQf7o8gpHc");
    lib_lncutil.Export<&sceLncUtilGetCdlgExec>("7yXjWLWJFHU");
    lib_lncutil.Export<&sceLncUtilGetCoredumpState>("CgVdl9Sp1G0");
    lib_lncutil.Export<&sceLncUtilGetDbgExecutablePath>("deCYc7iaC5Q");
    lib_lncutil.Export<&sceLncUtilGetEventForDaemon>("yUh0BIPbhVo");
    lib_lncutil.Export<&sceLncUtilGetEventForShellUI>("ZucoOmNsb7w");
    lib_lncutil.Export<&sceLncUtilGetGpuCrashFullDumpAppStatus>("ojmvNKQZNUw");
    lib_lncutil.Export<&sceLncUtilGetLocalProcessStatusList>("wGobSSrBM4s");
    lib_lncutil.Export<&sceLncUtilGetParentSocket>("HRXjUojlG70");
    lib_lncutil.Export<&sceLncUtilGetResultKillApp>("kOd75qDlxBM");
    lib_lncutil.Export<&sceLncUtilGetResultLaunchAppByTitleId>("LZs6hfPMnso");
    lib_lncutil.Export<&sceLncUtilInitialize>("f-Q8Nd33FBc");
    lib_lncutil.Export<&sceLncUtilIsActiveCdlg>("PyNH7p4LVw8");
    lib_lncutil.Export<&sceLncUtilIsAppLaunched>("IGrJsPNL6n4");
    lib_lncutil.Export<&sceLncUtilIsAppSuspended>("teGoPWnEgd4");
    lib_lncutil.Export<&sceLncUtilIsCpuBudgetOfExtraAudioDevicesAvailable>("iUsONHVCDbQ");
    lib_lncutil.Export<&sceLncUtilIsPs2Emu>("i4tm7MB0ZK0");
    lib_lncutil.Export<&sceLncUtilIsShellUiFgAndGameBgCpuMode>("Ry4u8KxkVY4");
    lib_lncutil.Export<&sceLncUtilKickCoredumpOnlyProcMem>("gNn+EZtm1i0");
    lib_lncutil.Export<&sceLncUtilKillApp>("SZ2uH5Abws8");
    lib_lncutil.Export<&sceLncUtilKillAppWithReason>("RBlEzB--JeA");
    lib_lncutil.Export<&sceLncUtilKillLocalProcess>("IhlLdSAX+Jk");
    lib_lncutil.Export<&sceLncUtilLaunchApp>("+nRJUD-7qCk");
    lib_lncutil.Export<&sceLncUtilLoadExec>("wwpRNgW81Cs");
    lib_lncutil.Export<&sceLncUtilNotifyCoredumpRequestEnd>("+8LJld9LIt4");
    lib_lncutil.Export<&sceLncUtilNotifyCoredumpRequestProgress>("HKZmLmGfkd4");
    lib_lncutil.Export<&sceLncUtilNotifyVshReady>("-3moAnxKYkc");
    lib_lncutil.Export<&sceLncUtilRaiseException>("P563r-eGAh4");
    lib_lncutil.Export<&sceLncUtilRaiseExceptionLocalProcess>("CJ45DLRQOD8");
    lib_lncutil.Export<&sceLncUtilRegisterCdlgSharedMemoryName>("Qn5JIRI6ZNU");
    lib_lncutil.Export<&sceLncUtilRegisterDaemon>("V25-9U+YauY");
    lib_lncutil.Export<&sceLncUtilRegisterShellUI>("awS+eYVuXJA");
    lib_lncutil.Export<&sceLncUtilReleaseCpuBudgetOfExtraAudioDevices>("QvUYLdPhylQ");
    lib_lncutil.Export<&sceLncUtilReleaseCpuBudgetOfImeForBigApp>("1PQhPdyNCj8");
    lib_lncutil.Export<&sceLncUtilReleaseCpuBudgetOfInGameStore>("QsLhZ+8WvSM");
    lib_lncutil.Export<&sceLncUtilResumeApp>("lD-k3hDhlqA");
    lib_lncutil.Export<&sceLncUtilResumeLocalProcess>("XaC9s-Nr2u4");
    lib_lncutil.Export<&sceLncUtilSetAppFocus>("v7DYuX0G5TQ");

    lib_lncutil.Export<&sceLncUtilSetCdlgExec>("3mHuKF7fsd8");
    lib_lncutil.Export<&sceLncUtilSetControllerFocus>("X8gYbyLG1wk");
    lib_lncutil.Export<&sceLncUtilSetControllerFocusPermission>("NJYAQeP3z7c");
    lib_lncutil.Export<&sceLncUtilStartKillApp>("3+64z-ckBS8");
    lib_lncutil.Export<&sceLncUtilStartLaunchAppByTitleId>("r07vD4SP2sc");
    lib_lncutil.Export<&sceLncUtilSuspendApp>("Y8onQYjuvOU");
    lib_lncutil.Export<&sceLncUtilSuspendBackgroundApp>("8vYXkdXmh-Q");
    lib_lncutil.Export<&sceLncUtilSuspendLocalProcess>("rd+-SzL202E");
    lib_lncutil.Export<&sceLncUtilSystemSuspend>("Kt1k5aBzrcE");
    lib_lncutil.Export<&sceLncUtilTerminate>("cCod+B3EdhI");
    lib_lncutil.Export<&sceLncUtilTryBlockAppSuspend>("msW-hp1U0zo");
    lib_lncutil.Export<&sceLncUtilUnblockAppSuspend>("iRZduYIV1hs");
    lib_lncutil.Export<&sceLncUtilUnregisterCdlgSharedMemoryName>("aVRNp1nOOKY");
    lib_lncutil.Export<&sceLncUtilUnregisterDaemon>("BnMaW5wfnlQ");
    lib_lncutil.Export<&sceLncUtilUnregisterShellUI>("cqui4JUJtbY");

    auto& lib_activatehevcsoft =
        module.AddLibrary("libSceSystemServiceActivateHevcSoft", 1, "libSceSystemService");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoft>("f-WtMqIKo20");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftAbort>("s6ucQ90BW3g");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftGetStatus>("MyDvxh8+ckI");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftInit>("ytMU6x1nlmU");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftIsActivated>("djVe06YjzkI");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftStart>("PNO2xlDVdzg");
    lib_activatehevcsoft.Export<&sceSystemServiceActivateHevcSoftTerm>("P-awBIrXrTQ");

    auto& lib_shellcoreutil = module.AddLibrary("libSceShellCoreUtil", 1, "libSceSystemService");
    lib_shellcoreutil.Export<&sceShellCoreUtilAccessibilityZoomLock>("5SfMtsW8h7A");
    lib_shellcoreutil.Export<&sceShellCoreUtilAccessibilityZoomUnlock>("Uku2JpZmoqc");
    lib_shellcoreutil.Export<&sceShellCoreUtilAcquireBgmCpuBudget>("qVBNhnqUz-4");
    lib_shellcoreutil.Export<&sceShellCoreUtilAcquireRemotePlayCpuBudget>("TfVHoRVX2HM");
    lib_shellcoreutil.Export<&sceShellCoreUtilAcquireSharePlayCpuBudget>("fBuukeGZ2FE");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateAbort>("mpkohyVqCRM");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateGetStatus>("fkcM5YcqjV8");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateInit>("x5hqKRKziYU");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateIsActivated>("jktCMQNgyFc");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateRecordActivation>("xIMClZZz50k");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateStart>("MRVnLsn-GRI");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateStartAsync>("CZrOHqt6oCY");
    lib_shellcoreutil.Export<&sceShellCoreUtilActivateTerm>("ibXh+Mc4wbs");
    lib_shellcoreutil.Export<&sceShellCoreUtilChangeRunLevel>("wtNEh1E9ALA");
    lib_shellcoreutil.Export<&sceShellCoreUtilChangeToStaffModeForIDU>("v81dfnaMfUY");
    lib_shellcoreutil.Export<&sceShellCoreUtilCheckerAbort>("9VDzY7m1NN8");
    lib_shellcoreutil.Export<&sceShellCoreUtilCleanupCrashReport>("AgYSGAQGtXs");
    lib_shellcoreutil.Export<&sceShellCoreUtilClearAppData>("l5bdg4tUTGc");
    lib_shellcoreutil.Export<&sceShellCoreUtilClearPsnAccountInfo>("RnY2HTwqz3A");
    lib_shellcoreutil.Export<&sceShellCoreUtilCrashReportRequestCancel>("SYSL4KtzcAU");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeclareBeginOfExternalStorageAppMove>("KTCPKqvFTok");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeclareEndOfExternalStorageAppMove>("F20xA1NsG9s");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDiscInstalledTitleWorkaroundFile>(
        "XlcBqhyaJyI");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDownloadedHidConfigFile>("yO7OIU45UnQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDownloadedNetEvConfigFile>("4SgLbJPUxNw");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteDownloadedTitleWorkaroundFile>("ctTYL9lomv8");
    lib_shellcoreutil.Export<&sceShellCoreUtilDeleteSmrHddDummyData>("gYXxtLzFU8Y");
    lib_shellcoreutil.Export<&sceShellCoreUtilDoFsck>("0QN4BUnzF14");
    lib_shellcoreutil.Export<&sceShellCoreUtilDownloadHidConfigFileFromServer>("WN1v3xYoGDw");
    lib_shellcoreutil.Export<&sceShellCoreUtilDownloadNetEvConfigFileFromServer>("A3wbbLmrQV4");
    lib_shellcoreutil.Export<&sceShellCoreUtilDownloadTitleWorkaroundFileFromServer>("5YNnX5Pfquo");
    lib_shellcoreutil.Export<&sceShellCoreUtilEnterPowerLockSection>("9plZCCRm9x4");
    lib_shellcoreutil.Export<&sceShellCoreUtilExecuteCrashReport>("SOmyRqRpKIM");
    lib_shellcoreutil.Export<&sceShellCoreUtilExfatFormatExternalHdd>("+jVaKSG0nHk");
    lib_shellcoreutil.Export<&sceShellCoreUtilExitMiniApp>("0g6-uh4JTP8");
    lib_shellcoreutil.Export<&sceShellCoreUtilExitMiniAppWithValue>("dtx5tcGFVII");
    lib_shellcoreutil.Export<&sceShellCoreUtilFillUpSpaceOnSmrHdd>("F-g-G0oJegs");
    lib_shellcoreutil.Export<&sceShellCoreUtilFormatExternalHdd>("UG9I-iHI-ME");
    lib_shellcoreutil.Export<&sceShellCoreUtilFormatHddForRestore>("LlFmfrkpjW0");
    lib_shellcoreutil.Export<&sceShellCoreUtilFreeUpSpaceOnSmrHdd>("FmjFl9Nvwcw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppData>("WISL-JH-6Ic");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppEnableTTS>("XGxXS135WR8");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppEnterButtonAssign>("V9b3HfN19vM");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamInt>("u474-bA7ul0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamIntByBudgetType>("kyFOaxSaP0A");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamString>("f5Z7FIeoHdw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchedParamStringByBudgetType>("dZ3RfDzgmCY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAppLaunchTypeInfo>("ZIKGk+35UDU");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetAutoPowerDownRemainingSeconds>("5gIVIzipgsw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetBasicProductShape>("lAvSrKAjxCA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCheckerString>("EwfSRaPlCE4");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCheckerStringEx>("gAyT42nwElM");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCloudClientStatus>("Mg3P1Z4Xavs");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportCoreFileSetSize>("FcAheKO8u7c");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportFilterInfoStart>("jCJ+gks483A");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportInfoForBoot>("-ROAAenn4Xg");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportInfoForBootStart>("V9LadIvu5Ko");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportInfoStart>("J5OPALFNdFE");
    lib_shellcoreutil.Export<&sceShellCoreutilGetCrashReportProcessInformation>("368es-zmQuc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportResult>("NTttBlD2Xbk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportStatus>("4YQ-w9Xwn7s");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetCrashReportUploadStatus>("L6R0jU7yTTQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetDeviceIndexBehavior>("oINHTqU1qvY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetDeviceIndexBehaviorWithTimeout>("vPxKoc5MyxQ");

    lib_shellcoreutil.Export<&sceShellCoreUtilGetEffectiveTotalSizeOfUserPartition>("rkV5b-p490g");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetFreeSizeOfAvContentsTmp>("guf+xcMoCas");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetFreeSizeOfUserPartition>("ZbY5LxmH6uA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetFsckProgress>("1qbUFXlBXFw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGameLiveStreamingStatus>("-g0pBZ2JdAc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGnmCompositorOnScreenProfilerFlag>("g8T4x0GD9Wo");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGpuLoadEmulationMode>("beQ90Sx6c8g");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetGpuLoadEmulationModeByAppId>("ns8HVzVqaNo");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigFileInfoString>("kn3vBOTg-ok");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigFileString>("97L0D3+iBDE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigName>("NZWLG-imDlU");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetHidConfigNum>("RM1Xb5Hcq4w");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetIDUMode>("93trbeNjx7c");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetImposeMenuFlagForPs2Emu>("Ac3I81u9ky4");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetManifestFileStatus>("39lewWn5+G0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetNeedSizeOfAppContent>("kuErIHXWIpc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetNetEvConfigFileInfoString>("wFvgq-KXT0Q");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetOptimizationStatus>("m5OsHQx9Ni4");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetOutOfVrPlayZoneWarning>("qEUJBsB7yMk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPapcGamePcl>("lgbdvT36kTE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPbtcUserInfoList>("bTmtBchzFps");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPlatformPrivacyDefinitionEventData>("lXlP+jhO8QI");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPlatformPrivacySetting>("CKTyfq2tb7k");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetProgressOfFormatExternalHdd>("VxWJ7DUrEIQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetProgressOfFsck>("3M1tCF9VfoE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPsnAccountInfo>("x6STXhIEG0M");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPsStoreIconLayout>("1G3xnMBZpYI");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetPsStoreIconState>("zS6ZPLgQJcA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetRegion>("9coQ7gTfwhA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetRemotePlayStatus>("ai7LcBcf6Rs");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetRunLevel>("HeZzL2xbRJY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSharePlayStatus>("L5mESo+Iq+k");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetShellUIVMStats>("hQClZK9mdkk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSmrHddInfoString>("fRurGDbUulc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSocialScreenStatus>("nG+HNBwQ4sw");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSplashScreenState>("WH6O4hriE-0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSupportSiteURL>("PPQxiE4lbyY");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSuspendConfirmationDialogFlag>("9i+R1rj6Trk");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSystemBGState>("WKxOVIkISxA");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSystemBGWaveColor>("W5HtGRCZ1iE");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetSystemBGWaveState>("D-6S9JHI6A0");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetTitleWorkaroundFileInfoString>("ZGbkd2hWhJU");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetTitleWorkaroundFileString>("vq8ubGb2XjQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetUIStatus>("fORZmlh1TQo");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetUserFocus>("E4I7uCoWbkM");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetUserIdOfMorpheusUser>("plK52OfeEIc");
    lib_shellcoreutil.Export<&sceShellCoreUtilGetVersionNumberOfCameraCalibrationData>(
        "VbEHW7RrJ+w");
    lib_shellcoreutil.Export<&sceShellCoreUtilGoBackToKratosCurrentSessionGame>("0y01ndm0BA8");
    lib_shellcoreutil.Export<&sceShellCoreUtilHideBlocksFromUser>("oh68H-4hEAE");
    lib_shellcoreutil.Export<&sceShellCoreUtilIncrementVersionNumberOfCameraCalibrationData>(
        "DviyPC-JJ1k");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsAccessibilityZoomLocked>("2b-b5AouLv4");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsBgmCpuBudgetAcquired>("soq7GTbVMkw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsBgmCpuBudgetAvailable>("vYHJtZyhhEI");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsBgmPlaying>("-Lpr5gHkHkc");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsExternalStorageAppMoveInProgress>("mpeGML7ulA8");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsEyeToEyeDistanceAdjusted>("PGsAGnnRstY");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsGameLiveStreamingOnAir>("KyQY2KfMxKw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsImposeScreenOverlaid>("izo3BrmWZDM");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsInSystemSuspendBlackList>("wCbG33VsbqQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsInternalKratosUser>("mTZxVC3pebc");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsKilledOrSuspendedByLogout>("44PCVgTBBCw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsNeededCrashReport>("KH0InA0uStg");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsPowerSaveAlertRequested>("3JNHzrEDnrk");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsRemotePlayCpuBudgetAcquired>("CWcxjT6X+1c");

    lib_shellcoreutil.Export<&sceShellCoreUtilIsScreenSaverOn>("WIEUJ61AwvU");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsSharePlayCpuBudgetAcquired>("gWMlFq4N9Lw");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsShowCrashReport>("GEZ9sIz3wuM");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsTemperatureDanger>("vzWoetyaUuA");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsTitleWorkaroundEnabled>("4dsNPwVODKM");
    lib_shellcoreutil.Export<&sceShellCoreUtilIsUsbMassStorageMounted>("IHHSdVBTwBc");
    lib_shellcoreutil.Export<&sceShellCoreUtilLaunchByUri>("GYUk4t27Myw");
    lib_shellcoreutil.Export<&sceShellCoreUtilLeavePowerLockSection>("nENvUAsAKdY");
    lib_shellcoreutil.Export<&sceShellCoreUtilLog>("2rOYe6lVCVQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilMakeManifestFile>("-Sp1aaqI1SQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountAppRight>("aCkM+OaGv3g");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountDownloadDataForShellUI>("juqlPZWkJGc");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountHddForBackup>("qNe8uNe3EpQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilMountHddForRestore>("bRCLw49N4hE");
    lib_shellcoreutil.Export<&sceShellCoreUtilNavigateToAnotherApp>("1e7CmFlJveU");
    lib_shellcoreutil.Export<&sceShellCoreUtilNavigateToGoHome>("n9xRQPtUP0g");
    lib_shellcoreutil.Export<&sceShellCoreUtilNavigateToLaunchedApp>("Mi9-CweviUo");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotificationCancelForIDU>("V-5cjs+9kI0");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotificationRequestedForIDU>("VQRWOxYGays");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyBgmCoreTermination>("roUQwCYYegE");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyFarsightUIDone>("4CzZUVleMcE");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyFsReadError>("awBTm0vNaos");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyPsnAccountInfoReceived>("dk-PIxWMp8k");
    lib_shellcoreutil.Export<&sceShellCoreUtilNotifyYouTubeAccountLinkStatusChanged>("IldAc7Eq5-c");
    lib_shellcoreutil.Export<&sceShellCoreUtilPfAuthClientConsoleTokenClearCache>("Tgs5zOUfQSc");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostActivityForPsNow>("pb2XPMV5beI");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostErrorLog>("-hrMXdpZuDU");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostLaunchConfirmResult>("fCeSFo0IM-w");
    lib_shellcoreutil.Export<&sceShellCoreUtilPostPsmEventToShellUI>("cZCJTMamDOE");
    lib_shellcoreutil.Export<&sceShellCoreUtilPreNotifyOfGameLiveStreaming>("PGHjjtZxKvs");
    lib_shellcoreutil.Export<&sceShellCoreUtilPreNotifyOfRemotePlay>("K-QFvDXYSbg");
    lib_shellcoreutil.Export<&sceShellCoreUtilPreNotifyOfSharePlay>("HBA-tCWUXP8");
    lib_shellcoreutil.Export<&sceShellCoreUtilReleaseBgmCpuBudget>("EFhM9SF2aSQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilReleaseRemotePlayCpuBudget>("cfJZThTSxQ0");
    lib_shellcoreutil.Export<&sceShellCoreUtilReleaseSharePlayCpuBudget>("jKnwOdgck5g");
    lib_shellcoreutil.Export<&sceShellCoreUtilReportSessionErrorToGaikaiController>("yO-ekZ5toaQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilReportUnexpectedFatalErrorToSystemTelemetry>(
        "lF96Sr8Jf0s");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestCameraCalibration>("-yYPJb0ejO8");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestEjectDevice>("8+CmlQdq7u8");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestRebootApp>("+2paAsKqXOQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilRequestShutdown>("7JgSJnaByIs");
    lib_shellcoreutil.Export<&sceShellCoreUtilResetAutoPowerDownTimer>("IzQN+F5q3wg");
    lib_shellcoreutil.Export<&sceShellCoreUtilResetBgdcConfig>("7yUQmZWoqVg");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetAppData>("xKSgaSVX1io");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetBgmProhibition>("dS1+1D1LRHs");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetDeviceIndexBehavior>("l96YlUEtMPk");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGameLiveStreamingOnAirFlag>("bC8vo608P2E");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGameLiveStreamingStatus>("K33+EwitWlo");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGnmCompositorOnScreenProfilerFlag>("m65uKv7IAkI");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGpuLoadEmulationMode>("MeboioVomns");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetGpuLoadEmulationModeByAppId>("zd4oVXWGD2Y");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetIDUMode>("4Pd0g-lGEM0");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetImposeStatusFlag>("TJp3kdSGsIw");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetPsStoreIconLayout>("qtjjorW1V94");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetPsStoreIconState>("g787tMBA1TE");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetRemotePlayStatus>("jqj5vbglbZU");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSharePlayStatus>("l22TAIbbtFw");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSkipUpdateCheck>("IWSCO20RwIY");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSocialScreenStatus>("nA5rRwLrgIU");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSplashScreenState>("2Pms7iCE-Fo");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSystemBGState>("kfyuElAEnis");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSystemBGWaveColor>("Ujz25JX-jPM");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetSystemBGWaveState>("GB19cfR-Tis");
    lib_shellcoreutil.Export<&sceShellCoreUtilSetUIStatus>("atiUTsTFJ3k");

    lib_shellcoreutil.Export<&sceShellCoreUtilSetUserFocus>("-9djWj1NU4E");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowCriticalErrorDialog>("lW+8pdTQMmg");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowErrorDialog>("0ptZiu0jBJs");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowErrorDialogWithFormatArgs>("chZFHnGa9x4");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowErrorDialogWithParam>("yxiUUPJoyYI");
    lib_shellcoreutil.Export<&sceShellCoreUtilShowPsUnderLockIndicator>("GjOxjIVZA1Y");
    lib_shellcoreutil.Export<&sceShellCoreUtilSignalUserInput>("R013D1VIETQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilStartOptimization>("nu542EmGFD4");
    lib_shellcoreutil.Export<&sceShellCoreUtilStartPsNowGame>("HhBo--ix7Lg");
    lib_shellcoreutil.Export<&sceShellCoreUtilStopOptimization>("kozqEeuRwrk");
    lib_shellcoreutil.Export<&sceShellCoreUtilStopPsNowGame>("9dvVBukqOsw");
    lib_shellcoreutil.Export<&sceShellCoreUtilTestBusTransferSpeed>("dbwyzALlKOQ");
    lib_shellcoreutil.Export<&sceShellCoreUtilTickHeartBeat>("DWVv0MlE1sw");
    lib_shellcoreutil.Export<&sceShellCoreUtilTriggerPapcRecalculation>("VxRZE4CZQw8");
    lib_shellcoreutil.Export<&sceShellCoreUtilTriggerPapcUpdate>("CSl1MAdUbYs");
    lib_shellcoreutil.Export<&sceShellCoreUtilTurnOffScreenSaver>("lcp9E77DAB4");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountAppRight>("T9xeifEUF3w");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountDownloadDataForShellUI>("qqL5VYwFLgo");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountHddForBackup>("YvCj4cb1-jU");
    lib_shellcoreutil.Export<&sceShellCoreUtilUnmountHddForRestore>("oeyHRt5PP+Q");
    lib_shellcoreutil.Export<&sceShellCoreUtilWriteSmrHddDummyData>("JTctYix8NXU");
    lib_shellcoreutil.Export<&sceShellCoreUtilNpDebugSpecialNotification>("Hlylpx+n8Cg");
    lib_shellcoreutil.Export<&Func_6D43644F75C38346>("bUNkT3XDg0Y");
    lib_shellcoreutil.Export<&Func_739FB849CB28F445>("c5+4Scso9EU");
    lib_shellcoreutil.Export<&Func_B20628FF35C74111>("sgYo-zXHQRE");

    auto& lib_jvm = module.AddLibrary("libSceSystemService_jvm", 1, "libSceSystemService");
    lib_jvm.Export<&sceSystemServiceAddLocalProcessForJvm>("jPKapVQLX70");
    lib_jvm.Export<&sceSystemServiceGetParentSocketForJvm>("zqjkZ5VKFSg");
    lib_jvm.Export<&sceSystemServiceKillLocalProcessForJvm>("2TJ5KzC73gY");

    auto& lib = module.AddLibrary("libSceSystemService", 1, "libSceSystemService");
    lib.Export<&sceSystemServiceAcquireFb0>("0z7srulNt7U");
    lib.Export<&sceSystemServiceAddLocalProcess>("0cl8SuwosPQ");
    lib.Export<&sceSystemServiceAddLocalProcessForPsmKit>("cltshBrDLC0");
    lib.Export<&sceSystemServiceChangeAcpClock>("FI+VqGdttvI");
    lib.Export<&sceSystemServiceChangeCpuClock>("ec72vt3WEQo");
    lib.Export<&sceSystemServiceChangeGpuClock>("Z5RgV4Chwxg");
    lib.Export<&sceSystemServiceChangeMemoryClock>("LFo00RWzqRU");
    lib.Export<&sceSystemServiceChangeMemoryClockToBaseMode>("MyBXslDE+2o");
    lib.Export<&sceSystemServiceChangeMemoryClockToDefault>("qv+X8gozqF4");
    lib.Export<&sceSystemServiceChangeMemoryClockToMultiMediaMode>("fOsE5pTieqY");
    lib.Export<&sceSystemServiceChangeNumberOfGpuCu>("5MLppFJZyX4");
    lib.Export<&sceSystemServiceChangeSamuClock>("lgTlIAEJ33M");
    lib.Export<&sceSystemServiceChangeUvdClock>("BQUi7AW+2tQ");
    lib.Export<&sceSystemServiceChangeVceClock>("fzguXBQzNvI");
    lib.Export<&sceSystemServiceDisableMusicPlayer>("x1UB9bwDSOw");
    lib.Export<&sceSystemServiceDisablePersonalEyeToEyeDistanceSetting>("Mr1IgQaRff0");
    lib.Export<&sceSystemServiceDisableSuspendConfirmationDialog>("PQ+SjXAg3EM");
    lib.Export<&sceSystemServiceEnablePersonalEyeToEyeDistanceSetting>("O3irWUQ2s-g");
    lib.Export<&sceSystemServiceEnableSuspendConfirmationDialog>("Rn32O5PDlmo");
    lib.Export<&sceSystemServiceGetAppFocusedAppStatus>("xjE7xLfrLUk");
    lib.Export<&sceSystemServiceGetAppIdOfBigApp>("f4oDTxAJCHE");
    lib.Export<&sceSystemServiceGetAppIdOfMiniApp>("BBSmGrxok5o");
    lib.Export<&sceSystemServiceGetAppStatus>("t5ShV0jWEFE");
    lib.Export<&sceSystemServiceGetAppType>("YLbhAXS20C0");
    lib.Export<&sceSystemServiceGetDisplaySafeAreaInfo>("1n37q1Bvc5Y");
    lib.Export<&sceSystemServiceGetEventForDaemon>("JFg3az5ITN4");
    lib.Export<&sceSystemServiceGetGpuLoadEmulationMode>("4imyVMxX5-8");
    lib.Export<&sceSystemServiceGetHdrToneMapLuminance>("mPpPxv5CZt4");
    lib.Export<&sceSystemServiceGetLocalProcessStatusList>("ZNIuJjqdtgI");
    lib.Export<&sceSystemServiceGetParentSocket>("UMIlrOlGNQU");
    lib.Export<&sceSystemServiceGetParentSocketForPsmKit>("4ZYuSI8i2aM");
    lib.Export<&sceSystemServiceGetPSButtonEvent>("gbUBqHCEgAI");
    lib.Export<&sceSystemServiceGetRenderingMode>("jA629PcMCKU");
    lib.Export<&sceSystemServiceGetStatus>("rPo6tV8D9bM");
    lib.Export<&sceSystemServiceGetTitleWorkaroundInfo>("VrvpoJEoSSU");
    lib.Export<&sceSystemServiceGetVersionNumberOfCameraCalibrationData>("s4OcLqLsKn0");
    lib.Export<&sceSystemServiceHideSplashScreen>("Vo5V8KAwCmk");
    lib.Export<&sceSystemServiceIsAppSuspended>("d-15YTCUMVU");
    lib.Export<&sceSystemServiceIsBgmPlaying>("SYqaqLuQU6w");
    lib.Export<&sceSystemServiceIsEyeToEyeDistanceAdjusted>("O4x1B7aXRYE");
    lib.Export<&sceSystemServiceIsScreenSaverOn>("bMDbofWFNfQ");
    lib.Export<&sceSystemServiceIsShellUiFgAndGameBgCpuMode>("KQFyDkgAjVs");
    lib.Export<&sceSystemServiceKillApp>("N4RkyJh7FtA");
    lib.Export<&sceSystemServiceKillLocalProcess>("6jpZY0WUwLM");
    lib.Export<&sceSystemServiceKillLocalProcessForPsmKit>("7cTc7seJLfQ");
    lib.Export<&sceSystemServiceLaunchApp>("l4FB3wNa-Ac");
    lib.Export<&sceSystemServiceLaunchEventDetails>("wX9wVFaegaM");
    lib.Export<&sceSystemServiceLaunchTournamentList>("G5AwzWnHxks");
    lib.Export<&sceSystemServiceLaunchTournamentsTeamProfile>("wIc92b0x6hk");
    lib.Export<&sceSystemServiceLaunchWebBrowser>("-+3hY+y8bNo");
    lib.Export<&sceSystemServiceLoadExec>("JoBqSQt1yyA");
    lib.Export<&sceSystemServiceNavigateToAnotherApp>("9ScDVErRRgw");
    lib.Export<&sceSystemServiceNavigateToGoBack>("e4E3MIEAS2A");
    lib.Export<&sceSystemServiceNavigateToGoBackWithValue>("ZeubLhPDitw");
    lib.Export<&sceSystemServiceNavigateToGoHome>("x2-o9eBw3ZU");
    lib.Export<&sceSystemServiceParamGetInt>("fZo48un7LK4");
    lib.Export<&sceSystemServiceParamGetString>("SsC-m-S9JTA");
    lib.Export<&sceSystemServicePowerTick>("XbbJC3E+L5M");
    lib.Export<&sceSystemServiceRaiseExceptionLocalProcess>("2xenlv7M-UU");
    lib.Export<&sceSystemServiceReceiveEvent>("656LMQSrg6U");
    lib.Export<&sceSystemServiceReenableMusicPlayer>("9kPCz7Or+1Y");
    lib.Export<&sceSystemServiceRegisterDaemon>("Pi3K47Xw0ss");
    lib.Export<&sceSystemServiceReleaseFb0>("Oms065qIClY");
    lib.Export<&sceSystemServiceReportAbnormalTermination>("3s8cHiCBKBE");

    lib.Export<&sceSystemServiceRequestCameraCalibration>("3ZFpzcRqYsk");
    lib.Export<&sceSystemServiceRequestToChangeRenderingMode>("P71fvnHyFTQ");
    lib.Export<&sceSystemServiceResumeLocalProcess>("tMuzuZcUIcA");
    lib.Export<&sceSystemServiceSetControllerFocusPermission>("DNE77sfNw5Y");
    lib.Export<&sceSystemServiceSetGpuLoadEmulationMode>("eLWnPuja+Y8");
    lib.Export<&sceSystemServiceSetOutOfVrPlayAreaFlag>("Xn-eH9-Fu60");
    lib.Export<&sceSystemServiceSetOutOfVrPlayZoneWarning>("sgRPNJjrWjg");
    lib.Export<&sceSystemServiceShowControllerSettings>("w9wlKcHrmm8");
    lib.Export<&sceSystemServiceShowDisplaySafeAreaSettings>("tPfQU2pD4-M");
    lib.Export<&sceSystemServiceShowEyeToEyeDistanceSetting>("f8eZvJ8hV6o");
    lib.Export<&sceSystemServiceSuspendBackgroundApp>("vY1-RZtvvbk");
    lib.Export<&sceSystemServiceSuspendLocalProcess>("kTiAx7e2zU4");
    lib.Export<&sceSystemServiceTickVideoPlayback>("zlXqkzPY-ds");
    lib.Export<&sceSystemServiceTurnOffScreenSaver>("vOhqz-IMiW4");
    lib.Export<&Func_9031A344CB540F1A>("kDGjRMtUDxo");
    lib.Export<&Func_A9D4CF2568EAB837>("qdTPJWjquDc");

    auto& lib_webapp = module.AddLibrary("libSceSystemServiceWebApp", 1, "libSceSystemService");
    lib_webapp.Export<&sceSystemServiceLaunchWebApp>("f34qn7XA3QE");
    lib_webapp.Export<&sceSystemServicePushEventToWebApp>("uElcdmhh-c8");

    auto& lib_dbg = module.AddLibrary("libSceSystemServiceDbg", 1, "libSceSystemService");
    lib_dbg.Export<&sceSystemServiceGetDbgExecutablePath>("0TDfP7R4fiQ");

    auto& lib_activatehevc =
        module.AddLibrary("libSceSystemServiceActivateHevc", 1, "libSceSystemService");
    lib_activatehevc.Export<&sceSystemServiceActivateHevc>("+2uXfrrQCyk");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcAbort>("VXA8STT529w");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcGetStatus>("-9LzYPdangA");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcInit>("BgjPgbXKYjE");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcIsActivated>("2HHfdrT+rnQ");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcStart>("E9FdusyklCA");
    lib_activatehevc.Export<&sceSystemServiceActivateHevcTerm>("tImUgGSSHpc");

    auto& lib_activatempeg2 =
        module.AddLibrary("libSceSystemServiceActivateMpeg2", 1, "libSceSystemService");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Abort>("F-nn3DvNKww");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2GetStatus>("W-U8F5o2SHg");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Init>("PkRTWNBI4IQ");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2IsActivated>("aVZb961bWBU");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Start>("-7zMNJ1Ap1c");
    lib_activatempeg2.Export<&sceSystemServiceActivateMpeg2Term>("JjIspXDbL6o");

    auto& lib_systemstatemgr = module.AddLibrary("libSceSystemStateMgr", 1, "libSceSystemService");
    lib_systemstatemgr.Export<&sceSystemStateMgrCancelShutdownTimer>("eBFzDYThras");
    lib_systemstatemgr.Export<&sceSystemStateMgrEnterMediaPlaybackMode>("Ap5dJ0zHRVY");
    lib_systemstatemgr.Export<&sceSystemStateMgrEnterStandby>("Laac0S4FuhE");
    lib_systemstatemgr.Export<&sceSystemStateMgrExtendShutdownTimer>("rSquvOtwQmk");
    lib_systemstatemgr.Export<&sceSystemStateMgrExtendShutdownTimerForPostAutoUpdateProcess>(
        "FzjISMWw5Xg");
    lib_systemstatemgr.Export<&sceSystemStateMgrGetCurrentState>("ze0ky5Q1yE8");
    lib_systemstatemgr.Export<&sceSystemStateMgrGetTriggerCode>("wlxvESTUplk");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsBdDriveReady>("cmjuYpVujQs");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsGpuPerformanceNormal>("texLPLDXDso");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsShellUIShutdownInProgress>("asLBe0esmIY");
    lib_systemstatemgr.Export<&sceSystemStateMgrIsStandbyModeEnabled>("j3IrOCL+DmM");
    lib_systemstatemgr.Export<&sceSystemStateMgrLeaveMediaPlaybackMode>("88y5DztlXBE");
    lib_systemstatemgr.Export<&sceSystemStateMgrNotifySystemSuspendResumeProgress>("H2f6ZwIqLJg");
    lib_systemstatemgr.Export<&sceSystemStateMgrReboot>("uR1wFHXX1XQ");
    lib_systemstatemgr.Export<&sceSystemStateMgrSendCecOneTouchPlayCommand>("gPx1b36zyMY");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartRebootTimer>("PcJ5DLzZXSs");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartShutdownTimer>("7qf7mhzOQPo");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartStadbyTimer>("ZwhQSHTqGpE");
    lib_systemstatemgr.Export<&sceSystemStateMgrStartVshAutoUpdateTimer>("YWftBq50hcA");
    lib_systemstatemgr.Export<&sceSystemStateMgrTickMusicPlayback>("ypl-BoZZKOM");
    lib_systemstatemgr.Export<&sceSystemStateMgrTickPartyChat>("GvqPsPX4EUI");
    lib_systemstatemgr.Export<&sceSystemStateMgrTurnOff>("gK3EX6ZKtKc");
    lib_systemstatemgr.Export<&sceSystemStateMgrVshAutoUpdate>("U1dZXAjkBVo");
    lib_systemstatemgr.Export<&sceSystemStateMgrWaitVshAutoUpdateVerifyDone>("geg26leOsvw");
    lib_systemstatemgr.Export<&sceSystemStateMgrWakeUp>("6gtqLPVTdJY");
    lib_systemstatemgr.Export<&Func_89F262179C22B49E>("ifJiF5witJ4");
    lib_systemstatemgr.Export<&Func_AC8A8FAB4A1696B8>("rIqPq0oWlrg");

    auto& lib_applaunchlink =
        module.AddLibrary("libSceSystemServiceAppLaunchLink", 1, "libSceSystemService");
    lib_applaunchlink.Export<&sceSystemServiceInvokeAppLaunchLink>("rTa0Vp-4nKA");

    auto& lib_closedcaption =
        module.AddLibrary("libSceSystemServiceClosedCaption", 1, "libSceSystemService");
    lib_closedcaption.Export<&sceSystemServiceShowClosedCaptionAdvancedSettings>("uhD7g7zXIQo");
    lib_closedcaption.Export<&sceSystemServiceShowClosedCaptionSettings>("5W6LurzMZaY");

    auto& lib_eyetoeyedistance =
        module.AddLibrary("libSceSystemServiceEyeToEyeDistance", 1, "libSceSystemService");
    lib_eyetoeyedistance.Export<&sceSystemServiceDisablePersonalEyeToEyeDistanceSetting>(
        "Mr1IgQaRff0");
    lib_eyetoeyedistance.Export<&sceSystemServiceEnablePersonalEyeToEyeDistanceSetting>(
        "O3irWUQ2s-g");

    auto& lib_powersavelevel =
        module.AddLibrary("libSceSystemServicePowerSaveLevel", 1, "libSceSystemService");
    lib_powersavelevel.Export<&sceSystemServiceSetPowerSaveLevel>("nT-7-iG55M8");

    auto& lib_forshellcoreonly =
        module.AddLibrary("libSceSystemServiceForShellCoreOnly", 1, "libSceSystemService");
    lib_forshellcoreonly.Export<&sceSystemServiceInitializeForShellCore>("gD4wh2+nuuU");

    auto& lib_padspkrouting =
        module.AddLibrary("libSceSystemServicePadspkRouting", 1, "libSceSystemService");
    lib_padspkrouting.Export<&Func_7C1183FC73629929>("fBGD-HNimSk");

    auto& lib_partyvoice =
        module.AddLibrary("libSceSystemServicePartyVoice", 1, "libSceSystemService");
    lib_partyvoice.Export<&sceSystemServiceDisablePartyVoice>("45QrFvUkrjg");
    lib_partyvoice.Export<&sceSystemServiceReenablePartyVoice>("hU3bSlF2OKs");

    auto& lib_platformprivacy =
        module.AddLibrary("libSceSystemServicePlatformPrivacy", 1, "libSceSystemService");
    lib_platformprivacy.Export<&sceSystemServiceGetPlatformPrivacyDefinitionData>("5u2WeL-PR2w");
    lib_platformprivacy.Export<&sceSystemServiceGetPlatformPrivacyDefinitionVersion>("t5K+IeMVD1Q");
    lib_platformprivacy.Export<&sceSystemServiceGetPlatformPrivacySetting>("hvoLYhc4cq0");

    auto& lib_suspend = module.AddLibrary("libSceSystemServiceSuspend", 1, "libSceSystemService");
    lib_suspend.Export<&sceSystemServiceDeclareReadyForSuspend>("EqcPA3ugRP8");
    lib_suspend.Export<&sceSystemServiceDisableSuspendNotification>("Mi0qwCb+rvo");
    lib_suspend.Export<&sceSystemServiceEnableSuspendNotification>("a5Kjjq6HgcU");

    auto& lib_powercontrol =
        module.AddLibrary("libSceSystemServicePowerControl", 1, "libSceSystemService");
    lib_powercontrol.Export<&sceSystemServiceRequestPowerOff>("d4imyunHryo");
    lib_powercontrol.Export<&sceSystemServiceRequestReboot>("oEJqGsNtFIw");

    auto& lib_ps2emu = module.AddLibrary("libSceSystemServicePs2Emu", 1, "libSceSystemService");
    lib_ps2emu.Export<&sceSystemServiceAddLocalProcessForPs2Emu>("tIdXUhSLyOU");
    lib_ps2emu.Export<&sceSystemServiceGetParentSocketForPs2Emu>("qhPJ1EfqLjQ");
    lib_ps2emu.Export<&sceSystemServiceKillLocalProcessForPs2Emu>("fKqJTnoZ8C8");
    lib_ps2emu.Export<&sceSystemServiceShowImposeMenuForPs2Emu>("YtDk7X3FF08");

    auto& lib_videotoken =
        module.AddLibrary("libSceSystemServiceVideoToken", 1, "libSceSystemService");
    lib_videotoken.Export<&sceSystemServiceSaveVideoToken>("DILuzcvXjGQ");

    auto& lib_psmkit = module.AddLibrary("libSceSystemServicePsmKit", 1, "libSceSystemService");
    lib_psmkit.Export<&sceSystemServiceAddLocalProcessForPsmKit>("cltshBrDLC0");
    lib_psmkit.Export<&sceSystemServiceGetParentSocketForPsmKit>("4ZYuSI8i2aM");
    lib_psmkit.Export<&sceSystemServiceKillLocalProcessForPsmKit>("7cTc7seJLfQ");

    auto& lib_store = module.AddLibrary("libSceSystemServiceStore", 1, "libSceSystemService");
    lib_store.Export<&sceSystemServiceLaunchStore>("Zj5FGJQPFxs");

    auto& lib_telemetry =
        module.AddLibrary("libSceSystemServiceTelemetry", 1, "libSceSystemService");
    lib_telemetry.Export<&sceSystemServiceTelemetrySetData>("3nn7rnOdt1g");

    auto& lib_tournamentmlg =
        module.AddLibrary("libSceSystemServiceTournamentMlg", 1, "libSceSystemService");
    lib_tournamentmlg.Export<&sceSystemServiceLaunchTournamentList>("G5AwzWnHxks");
    lib_tournamentmlg.Export<&Func_C67FC780F5B6F71E>("xn-HgPW29x4");

    auto& lib_udsapp = module.AddLibrary("libSceSystemServiceUdsApp", 1, "libSceSystemService");
    lib_udsapp.Export<&sceSystemServiceLaunchUdsApp>("YNoDjc1BPJI");

    auto& lib_videoservicewebapp =
        module.AddLibrary("libSceSystemServiceVideoServiceWebApp", 1, "libSceSystemService");
    lib_videoservicewebapp.Export<&sceSystemServiceLoadExecVideoServiceWebApp>("AmTvo3RT5ss");

    auto& lib_voicerecognition =
        module.AddLibrary("libSceSystemServiceVoiceRecognition", 1, "libSceSystemService");
    lib_voicerecognition.Export<&sceSystemServiceDisableVoiceRecognition>("d3OnoKtNjGg");
    lib_voicerecognition.Export<&sceSystemServiceReenableVoiceRecognition>("c-aFKhn74h0");

    auto& lib_webbrowser =
        module.AddLibrary("libSceSystemServiceWebBrowser", 1, "libSceSystemService");
    lib_webbrowser.Export<&sceSystemServiceLaunchWebBrowser>("-+3hY+y8bNo");

    auto& lib_youtubeaccountlinkstatus =
        module.AddLibrary("libSceSystemServiceYouTubeAccountLinkStatus", 1, "libSceSystemService");
    lib_youtubeaccountlinkstatus.Export<&sceSystemServiceDisableYouTubeAccountLinkNotification>(
        "axzblV8OvWU");
    lib_youtubeaccountlinkstatus.Export<&sceSystemServiceEnableYouTubeAccountLinkNotification>(
        "y16IXiJfafA");
};

} // namespace Libraries::SystemService
