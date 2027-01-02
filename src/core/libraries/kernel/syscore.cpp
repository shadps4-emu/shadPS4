// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/fs.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/syscore.h"
#include "core/libraries/kernel/threads/pthread.h"

namespace Libraries::Kernel {

namespace {

std::mutex g_syscore_canvas_mutex;
std::unordered_map<u64, u32> g_syscore_canvas_handles;

constexpr u32 SYSCORE_EVENT_ON_APP_UNLOADED = 2;
constexpr u32 SYSCORE_EVENT_ON_PROCESS_UNLOADED = 3;
constexpr size_t SYSCORE_EVENT_SIZE = 0x1c28;

std::mutex g_syscore_event_mutex;
std::deque<std::array<u8, SYSCORE_EVENT_SIZE>> g_syscore_events;
u64 g_syscore_event_sema = 0;

constexpr u64 CanvasKey(s32 pid, u16 index) {
    return (static_cast<u64>(static_cast<u32>(pid)) << 16) | index;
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
    return IpmiWriteOut(out_buf, 0, it->second) ? ORBIS_OK : ORBIS_KERNEL_ERROR_EINVAL;
}

} // namespace

void CleanupProcessSysCoreIpmi(s32 pid) {
    std::scoped_lock lk{g_syscore_canvas_mutex};
    std::erase_if(g_syscore_canvas_handles,
                  [&](const auto& kv) { return static_cast<s32>(kv.first >> 16) == pid; });
}

void NotifySysCoreProcessExit(s32 pid, s32 app_id, bool is_app_exit) {
    if (app_id == 0) {
        return;
    }
    u64 sema = 0;
    {
        std::scoped_lock lk{g_syscore_event_mutex};
        if (g_syscore_event_sema == 0) {
            return;
        }
        std::array<u8, SYSCORE_EVENT_SIZE> event{};
        if (is_app_exit) {
            const u32 event_id = SYSCORE_EVENT_ON_APP_UNLOADED;
            std::memcpy(event.data(), &event_id, sizeof(event_id));
            std::memcpy(event.data() + 0x8, &app_id, sizeof(app_id));
        } else {
            const u32 event_id = SYSCORE_EVENT_ON_PROCESS_UNLOADED;
            std::memcpy(event.data(), &event_id, sizeof(event_id));
            std::memcpy(event.data() + 0x8, &pid, sizeof(pid));
            std::memcpy(event.data() + 0xc, &app_id, sizeof(app_id));
            std::memcpy(event.data() + 0x10, &pid, sizeof(pid));
        }
        g_syscore_events.push_back(event);
        sema = g_syscore_event_sema;
    }
    sceKernelSignalSema(sema, 1);
}

void RegisterSysCoreIpmiServices() {
    static std::once_flag syscore_sema_once;
    std::call_once(syscore_sema_once, [] {
        u64 syscore_sema = 0;
        if (sceKernelCreateSema(&syscore_sema, "SceSysCoreEventSemaphore", 0x100, 0, 1024,
                                nullptr) == ORBIS_OK) {
            std::scoped_lock lk{g_syscore_event_mutex};
            g_syscore_event_sema = syscore_sema;
        }
    });

    RegisterIpmiServiceHandler(
        "SceSysCoreApp",
        [](u32 method_id, std::span<const IpmiDataInfo> in_data, std::span<IpmiBufferInfo> out_buf,
           s32* out_op_ret) -> s32 {
            switch (method_id) {
            case 0xaa110001: { // sceApplicationGetCompiledSdkVersionByAppId
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                const u32 sdk =
                    proc->compiled_sdk_version != 0
                        ? proc->compiled_sdk_version
                        : static_cast<u32>(Common::ElfInfo::Instance().CompiledSdkVer());
                return IpmiSetOpRet(out_op_ret, IpmiWriteOut(out_buf, 0, sdk)
                                                    ? ORBIS_OK
                                                    : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa110002: { // sceApplicationGetAppInfoByAppId
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id) || out_buf.empty() ||
                    out_buf[0].data == nullptr ||
                    out_buf[0].capacity < sizeof(OrbisKernelAppInfo)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                auto* info = static_cast<OrbisKernelAppInfo*>(out_buf[0].data);
                const s32 ret = sceKernelGetAppInfo(proc->pid, info);
                if (ret == ORBIS_OK) {
                    out_buf[0].out_size = sizeof(OrbisKernelAppInfo);
                }
                return IpmiSetOpRet(out_op_ret, ret);
            }
            case 0xaa110003: { // sceApplicationAddProcess2
                struct AddProcessHeader {
                    s32 app_id;
                    s32 args_len;
                } hdr{};
                if (!IpmiReadIn(in_data, 0, hdr)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const std::string path = IpmiReadInString(in_data, 1);
                if (path.empty()) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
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
                std::array<s32, 2> socket_info{-1, -1};
                if (in_data.size() > 3) {
                    IpmiReadIn(in_data, 3, socket_info);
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
                    return IpmiSetOpRet(out_op_ret, spawn_ret);
                }
                IpmiWriteOut(out_buf, 0, child_pid);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110005:   // sceApplicationLocalProcessKill
            case 0xaa110006: { // sceApplicationLocalProcessKill2
                struct KillLocalHeader {
                    s32 app_id;
                    s32 pid;
                } hdr{};
                if (!IpmiReadIn(in_data, 0, hdr)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProc(hdr.pid);
                if (!proc || proc->app_id != hdr.app_id) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                if (proc->pid != Core::PrimaryProc().pid) {
                    TerminateChildProcess(*proc, 0, 9);
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110009: { // sceApplicationSetCanvasHandle
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 8) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                u16 index = 0;
                u32 handle = 0;
                std::memcpy(&index, in_data[0].data, sizeof(index));
                std::memcpy(&handle, static_cast<const u8*>(in_data[0].data) + 4, sizeof(handle));
                {
                    std::scoped_lock lk{g_syscore_canvas_mutex};
                    g_syscore_canvas_handles[CanvasKey(Core::CurProc().pid, index)] = handle;
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa11000a: { // sceApplicationGetCanvasHandleByPid
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 6) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                s32 pid = 0;
                u16 index = 0;
                std::memcpy(&pid, in_data[0].data, sizeof(pid));
                std::memcpy(&index, static_cast<const u8*>(in_data[0].data) + 4, sizeof(index));
                return IpmiSetOpRet(out_op_ret, LookupCanvasByPid(pid, index, out_buf));
            }
            case 0xaa11000b: { // sceApplicationGetCanvasHandleByApplicationLocalPid
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 6) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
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
                return IpmiSetOpRet(out_op_ret, LookupCanvasByPid(target_pid, index, out_buf));
            }
            case 0xaa11000c: { // sceApplicationGetCanvasHandle
                if (in_data.empty() || in_data[0].data == nullptr || in_data[0].size < 6) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                s32 app_id = 0;
                u16 index = 0;
                std::memcpy(&app_id, in_data[0].data, sizeof(app_id));
                std::memcpy(&index, static_cast<const u8*>(in_data[0].data) + 4, sizeof(index));
                const auto proc = Core::FindProcByAppId(app_id);
                const s32 target_pid = proc ? proc->pid : Core::CurProc().pid;
                return IpmiSetOpRet(out_op_ret, LookupCanvasByPid(target_pid, index, out_buf));
            }
            case 0xaa110012: { // sceApplicationIsPrimaryProcess
                s32 pid = Core::CurProc().pid;
                IpmiReadIn(in_data, 0, pid);
                const auto proc = Core::FindProc(pid);
                if (!proc || proc->exited) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                const u32 is_primary = proc->is_primary_process ? 1U : 0U;
                IpmiWriteOut(out_buf, 0, is_primary);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110014: // sceApplicationNotifyVshReady
            case 0xaa110015: // sceApplicationNotifyVshMainOnStandby
            case 0xaa110023: // sceApplicationNotifyPhase
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            case 0xaa11001c: { // sceApplicationGetProcs
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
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
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                return IpmiSetOpRet(out_op_ret, IpmiWriteOut(out_buf, 0, procs)
                                                    ? ORBIS_OK
                                                    : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa11001f: { // sceApplicationSwitchToBaseMode
                SetApplicationNeoMode(false);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110020: { // sceApplicationSwitchToNeoMode / sceApplicationSwitchToNeoMode2
                u32 flags = 0;
                IpmiReadIn(in_data, 0, flags);
                return IpmiSetOpRet(out_op_ret, sceKernelSwitchToNeoMode(flags));
            }
            case 0xaa110022: { // sceApplicationSetMemoryPstate
                s32 pstate = 0;
                if (!IpmiReadIn(in_data, 0, pstate)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa110024: { // sceApplicationOnAllResourceReleased
                struct ReleaseHeader {
                    s32 app_id;
                    s32 reason;
                } header{};
                if (!IpmiReadIn(in_data, 0, header)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            default:
                LOG_WARNING(Lib_Kernel, "IPMI SceSysCoreApp unhandled method={:#x} (in={}, out={})",
                            method_id, in_data.size(), out_buf.size());
                return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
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
                if (!IpmiReadIn(in_data, 0, hdr)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const std::string str1 = IpmiReadInString(in_data, 1);
                const std::string str2 = IpmiReadInString(in_data, 2);
                const std::string str4 = IpmiReadInString(in_data, 4);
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
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOENT);
                }
                LOG_INFO(Lib_Kernel,
                         "IPMI 0xaa120000 spawn: mode={}, exe='{}', sandbox='{}', str2='{}', "
                         "str4='{}', argc={}",
                         hdr.mode, exe_path, sandbox_root, str2, str4, args.size());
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
                    return IpmiSetOpRet(out_op_ret, spawn_ret);
                }
                if (hdr.mode == 0 || hdr.mode == 1 || hdr.mode == 5) {
                    SetApplicationFocusAppId(spawn_app_id);
                    SetControllerFocusAppId(spawn_app_id);
                }
                IpmiWriteOut(out_buf, 0, spawn_app_id);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa120009: { // sceApplicationGetShellCoreAppId
                s32 shellcore_app_id = Core::PrimaryProc().app_id;
                for (const auto& proc : Core::ListProcs()) {
                    if (proc && !proc->exited && proc->process_name.ends_with("SceShellCore.elf")) {
                        shellcore_app_id = proc->app_id;
                        break;
                    }
                }
                return IpmiSetOpRet(out_op_ret, IpmiWriteOut(out_buf, 0, shellcore_app_id)
                                                    ? ORBIS_OK
                                                    : ORBIS_KERNEL_ERROR_EINVAL);
            }
            case 0xaa12000a: { // sceApplicationSetApplicationFocus
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc || proc->exited) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                SetApplicationFocusAppId(app_id);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa12000b: { // sceApplicationSetControllerFocus
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                if (app_id == -1) {
                    SetControllerFocusAppId(app_id);
                    return IpmiSetOpRet(out_op_ret, ORBIS_OK);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                if (!proc || proc->exited) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ESRCH);
                }
                SetControllerFocusAppId(app_id);
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa12000e:   // sceApplicationSuspend
            case 0xaa12000f: { // sceApplicationResume
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                const auto proc = Core::FindProcByAppId(app_id);
                return IpmiSetOpRet(out_op_ret,
                                    (proc && !proc->exited) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH);
            }
            case 0xaa12000c:   // sceApplicationKill
            case 0xaa12000d: { // sceApplicationBlockingKill2 / sceApplicationBlockingKill3
                s32 app_id = 0;
                if (!IpmiReadIn(in_data, 0, app_id)) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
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
                        TerminateChildProcess(*proc, 0, 9);
                    }
                }
                return IpmiSetOpRet(out_op_ret, found ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH);
            }
            case 0xaa120010: { // sceSysCoreGetEventCount
                std::scoped_lock lk{g_syscore_event_mutex};
                return IpmiSetOpRet(out_op_ret, static_cast<s32>(g_syscore_events.size()));
            }
            case 0xaa120011: { // sceSysCoreReceiveEvent
                if (out_buf.empty() || out_buf[0].data == nullptr ||
                    out_buf[0].capacity < SYSCORE_EVENT_SIZE) {
                    return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EINVAL);
                }
                std::array<u8, SYSCORE_EVENT_SIZE> event{};
                {
                    std::scoped_lock lk{g_syscore_event_mutex};
                    if (g_syscore_events.empty()) {
                        return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_EAGAIN);
                    }
                    event = g_syscore_events.front();
                    g_syscore_events.pop_front();
                }
                std::memcpy(out_buf[0].data, event.data(), event.size());
                out_buf[0].out_size = event.size();
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            }
            case 0xaa120012: // sceApplicationInitializeForShellCore handshake
            case 0xaa120013: // sceApplicationSignalShellCoreHeartBeat
                return IpmiSetOpRet(out_op_ret, ORBIS_OK);
            default:
                LOG_WARNING(Lib_Kernel,
                            "IPMI SceSysCoreApp2 unhandled method={:#x} (in={}, out={})", method_id,
                            in_data.size(), out_buf.size());
                return IpmiSetOpRet(out_op_ret, ORBIS_KERNEL_ERROR_ENOSYS);
            }
        });
}

} // namespace Libraries::Kernel
