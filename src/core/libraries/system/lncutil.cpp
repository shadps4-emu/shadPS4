// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/logging/log.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/system/systemservice.h"
#include "core/libraries/system/systemservice_error.h"

namespace Libraries::SystemService {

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

void EnsureLncUtilInitialized() {
    if (!LncGetInitializedClient()) {
        sceLncUtilInitialize();
    }
}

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

void RegisterLncUtil(HleModuleDefinition& module) {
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
}

} // namespace Libraries::SystemService
