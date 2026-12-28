// SPDX-FileCopyrightText: Copyright 2025-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifndef _WIN32
#include <csignal>
#endif

#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/memory_patcher.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/cpu_patches.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/file_format/psf.h"
#include "core/file_sys/devices/dipsw_device.h"
#include "core/file_sys/fs.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/exec.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/kernel/self.h"
#include "core/libraries/app_content/app_content.h"
#include "core/libraries/audio/audioout.h"
#include "core/libraries/composite/composite.h"
#include "core/libraries/kernel/aio.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/syscore.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/libs.h"
#include "core/libraries/net/net.h"
#include "core/libraries/net/net_kernel.h"
#include "core/libraries/pad/pad.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"
#include "core/libraries/system/systemservice.h"
#include "core/libraries/videoout/video_out.h"
#include "emulator.h"

namespace Libraries::Kernel {

static const char** s_dummy_guest_environ{};
static const char* s_dummy_guest_progname = "";

static std::mutex g_rtld_module_lock;
static std::atomic<s32> g_application_focus_app_id{0};
static std::atomic<s32> g_controller_focus_app_id{0};
static std::mutex g_metadata_mutex;
static std::optional<s32> g_active_metadata_app_id;
static Common::ElfInfo::MetadataSnapshot g_vsh_elf_snapshot{};
static PSF g_vsh_psf_snapshot{};
static std::string g_vsh_patch_serial_snapshot{};
static bool g_vsh_auto_patches_snapshot{true};
static std::mutex g_title_updater_mutex;
static std::function<void()> g_title_updater;

static void NotifyWindowTitleChanged() {
    std::function<void()> cb;
    {
        std::scoped_lock lk{g_title_updater_mutex};
        cb = g_title_updater;
    }
    if (cb) {
        cb();
    }
}

static s32 FindFallbackFocusAppId(s32 excluding_app_id) {
    s32 fallback = 0;
    for (const auto& proc : Core::ListProcs()) {
        if (!proc || proc->exited || proc->app_id == excluding_app_id) {
            continue;
        }
        if (proc->cusa_name == "NPXS20001" ||
            proc->process_name.find("SceShellUI") != std::string::npos) {
            return proc->app_id;
        }
        if (fallback == 0 && proc->pid != Core::PrimaryProc().pid) {
            fallback = proc->app_id;
        }
    }
    return fallback;
}

static void LoadChildProcessMetadata(Core::Proc& child, const std::string& guest_path) {
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::vector<std::string> candidates;
    if (!child.sandbox_root.empty()) {
        candidates.push_back(child.sandbox_root + "/app0/sce_sys/param.sfo");
        candidates.push_back(child.sandbox_root + "/sce_sys/param.sfo");
    } else if (!guest_path.empty() && guest_path.front() == '/') {
        const auto pos = guest_path.rfind('/');
        if (pos != std::string::npos && pos > 0) {
            candidates.push_back(guest_path.substr(0, pos) + "/sce_sys/param.sfo");
        }
    }

    PSF& psf = child.param_sfo;
    bool loaded_psf = false;
    std::string loaded_psf_dir;
    for (const auto& candidate : candidates) {
        if (auto handle = mnt->Open(candidate, false)) {
            if (psf.Open(handle)) {
                loaded_psf = true;
                const auto pos = candidate.rfind('/');
                if (pos != std::string::npos) {
                    loaded_psf_dir = candidate.substr(0, pos);
                }
                break;
            }
        }
    }
    if (!loaded_psf) {
        return;
    }

    std::string serial;
    if (const auto content_id = psf.GetString("CONTENT_ID");
        content_id.has_value() && content_id->size() >= 16) {
        serial = std::string(content_id->substr(7, 9));
    } else if (const auto title_id = psf.GetString("TITLE_ID")) {
        serial = std::string(*title_id);
    }
    if (!serial.empty()) {
        child.cusa_name = serial;
    }

    const u32 raw_fw = static_cast<u32>(psf.GetInteger("SYSTEM_VER").value_or(0x4700000));
    child.firmware_ver = raw_fw & 0xFFF00000;
    if (const auto raw_attrs = psf.GetInteger("ATTRIBUTE")) {
        child.psf_attributes.raw = static_cast<u32>(*raw_attrs);
    }
    child.has_psf_metadata = true;

    if (child.process_type != ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
        return;
    }

    std::vector<std::string> child_np_comm_ids;
    std::map<s32, std::string> child_trophy_index_map;
    if (!loaded_psf_dir.empty() && mnt->Exists(loaded_psf_dir + "/npbind.dat")) {
        child_trophy_index_map = Core::ExtractTrophies(
            loaded_psf_dir + "/npbind.dat", loaded_psf_dir + "/trophy", &child_np_comm_ids);
    }

    {
        std::scoped_lock lk{g_metadata_mutex};
        if (!g_active_metadata_app_id.has_value()) {
            g_vsh_elf_snapshot = Common::ElfInfo::Instance().SaveMetadata();
            g_vsh_psf_snapshot = *Common::Singleton<PSF>::Instance();
            g_vsh_patch_serial_snapshot = MemoryPatcher::g_game_serial;
            g_vsh_auto_patches_snapshot = EmulatorState::GetInstance()->IsAutoPatchesLoadEnabled();
        }
        g_active_metadata_app_id = child.app_id;
        *Common::Singleton<PSF>::Instance() = psf;
        MemoryPatcher::g_game_serial = !serial.empty() ? serial : child.cusa_name;
        EmulatorState::GetInstance()->SetAutoPatchesLoadEnabled(true);

        auto meta = Common::ElfInfo::Instance().SaveMetadata();
        meta.initialized = true;
        if (!serial.empty()) {
            meta.game_serial = serial;
        }
        meta.title = std::string(psf.GetString("TITLE").value_or("Unknown title"));
        meta.app_ver = std::string(psf.GetString("APP_VER").value_or("Unknown version"));
        meta.firmware_ver = child.firmware_ver;
        meta.raw_firmware_ver = raw_fw;
        meta.sdk_ver = child.compiled_sdk_version != 0
                           ? child.compiled_sdk_version
                           : Common::ElfInfo::ParsePubtoolSdkVer(
                                 psf.GetString("PUBTOOLINFO").value_or(""), raw_fw);
        meta.psf_attributes = child.psf_attributes;
        if (!loaded_psf_dir.empty()) {
            if (auto splash = mnt->ReadFile(loaded_psf_dir + "/pic1.png")) {
                meta.splash_data = std::move(*splash);
            }
            const auto app0_pos = loaded_psf_dir.rfind("/sce_sys");
            if (app0_pos != std::string::npos) {
                bool is_read_only = false;
                const auto host_app0 =
                    mnt->GetHostPath(loaded_psf_dir.substr(0, app0_pos), &is_read_only);
                if (!host_app0.empty()) {
                    meta.game_folder = host_app0;
                }
            }
        }
        meta.np_comm_ids = std::move(child_np_comm_ids);
        meta.trophy_index_map = std::move(child_trophy_index_map);
        Common::ElfInfo::Instance().RestoreMetadata(meta);
        child.neo_mode = -1;
    }
    NotifyWindowTitleChanged();
}

s32 PS4_SYSV_ABI sceKernelIsInSandbox() {
    return 1;
}

s32 PS4_SYSV_ABI sceKernelHasNeoMode() {
    return EmulatorSettings.IsNeo();
}

s32 PS4_SYSV_ABI sceKernelIsAuthenticNeo() {
    return EmulatorSettings.IsNeo();
}

s32 PS4_SYSV_ABI sceKernelIsNeoMode() {
    return Core::IsGuestNeoMode();
}

s32 PS4_SYSV_ABI sceKernelSwitchToNeoMode(u32 flags) {
    LOG_INFO(Lib_Kernel, "called with flags: {:#x}", flags);
    if (!EmulatorSettings.IsNeo()) {
        return ORBIS_KERNEL_ERROR_ENODEV;
    }
    Core::CurProc().neo_mode = 1;
    Core::UpdateGuestTscMultiplier();
    return 0;
}

s32 PS4_SYSV_ABI sceKernelIsDevkit() {
    LOG_INFO(Lib_Kernel, "called, isDevkit: {}", EmulatorSettings.IsDevKit());
    return EmulatorSettings.IsDevKit();
}

s32 PS4_SYSV_ABI sceKernelIsProspero() {
    LOG_INFO(Lib_Kernel, "called: returning false");
    return 0;
}

s32 PS4_SYSV_ABI sceKernelIsCEX() {
    return !sceKernelIsDevkit();
}

s32 PS4_SYSV_ABI sceKernelGetMainSocId() {
    // These hardcoded values are based on hardware observations.
    // Different models of PS4/PS4 Pro likely return slightly different values.
    LOG_DEBUG(Lib_Kernel, "called");
    if (EmulatorSettings.IsNeo()) {
        return 0x740f30;
    }
    return 0x710f10;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver) {
    if (!ver) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *ver = Core::GetGuestCompiledSdkVersion();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPid(s32 pid, s32* ver) {
    const auto proc = Core::FindProc(pid);
    if (!proc) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (ver != nullptr) {
        const u32 sdk = proc->compiled_sdk_version;
        *ver = sdk != 0 ? static_cast<s32>(sdk) : Common::ElfInfo::Instance().CompiledSdkVer();
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPath(const char* path, s32* ver) {
    if (ver == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (sceKernelIsInSandbox() == 1 && !EmulatorSettings.IsDevKit()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (path == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    auto& dl = Core::CurProc().p_dynlib;
    std::shared_lock lk{dl.sx_bind};
    const std::string_view req_name{path};
    const std::filesystem::path req_base = std::filesystem::path(req_name).filename();
    for (const auto& module : dl.objects) {
        if (module.lib_path == req_name ||
            (!module.lib_path.empty() &&
             std::filesystem::path(module.lib_path).filename() == req_base) ||
            module.name == req_name) {
            if (module.id == 0) {
                *ver = static_cast<s32>(dl.sdk_version);
                return ORBIS_OK;
            }
            if (module.module_param_virtual_addr != 0) {
                const auto* param = reinterpret_cast<const Core::OrbisModuleParam*>(
                    module.module_param_virtual_addr);
                *ver = static_cast<s32>(param->sdk_version);
                return ORBIS_OK;
            }
            *ver = static_cast<s32>(dl.sdk_version);
            return ORBIS_OK;
        }
    }
    return ORBIS_KERNEL_ERROR_ENOENT;
}

s32 PS4_SYSV_ABI sceKernelInternalMemoryGetModuleSegmentInfo(u64* seg_info) {
    if (seg_info != nullptr) {
        seg_info[0] = 0;
        seg_info[1] = 0;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetCpumode() {
    LOG_DEBUG(Lib_Kernel, "called");
    const auto* proc = Core::TryCurProc();
    const auto& attrs = (proc != nullptr && proc->has_psf_metadata)
                            ? proc->psf_attributes
                            : Common::ElfInfo::Instance().GetPSFAttributes();
    const u32 is_cpu6 = attrs.six_cpu_mode.Value();
    const u32 is_cpu7 = attrs.seven_cpu_mode.Value();
    if (is_cpu6 == 1 && is_cpu7 == 1) {
        return 2;
    }
    if (is_cpu6 == 1) {
        return 0;
    }
    if (is_cpu7 == 1) {
        return 5;
    }
    return Core::GetGuestCompiledSdkVersion() >= static_cast<s32>(Common::ElfInfo::FW_300) ? 5 : 2;
}

u64 GetProcessCpuMask() {
    return sceKernelGetCpumode() == 5 ? 0x7fULL : 0x3fULL;
}

s32 PS4_SYSV_ABI sceKernelGetCurrentCpu() {
    u64 mask = GetProcessCpuMask();
    if (g_curthread != nullptr) {
        if (const auto* host_ctx = g_curthread->GetHostContext();
            host_ctx != nullptr && host_ctx->affinity_mask != 0) {
            mask = host_ctx->affinity_mask;
        }
    }
    if (std::has_single_bit(mask)) {
        return static_cast<s32>(std::countr_zero(mask));
    }
    const s32 raw_cpu = Common::GetCurrentCpu();
    const u32 host_cpu =
        raw_cpu >= 0 ? static_cast<u32>(raw_cpu)
                     : (g_curthread != nullptr
                            ? static_cast<u32>(g_curthread->tid.load(std::memory_order_relaxed))
                            : 0);
    if (host_cpu < 64 && (mask & (1ULL << host_cpu)) != 0) {
        return static_cast<s32>(host_cpu);
    }
    u32 nth = host_cpu % static_cast<u32>(std::popcount(mask));
    while (nth-- > 0) {
        mask &= mask - 1;
    }
    return static_cast<s32>(std::countr_zero(mask));
}

static std::string_view ModuleStem(std::string_view path) {
    if (const auto slash = path.find_last_of("/\\"); slash != std::string_view::npos) {
        path.remove_prefix(slash + 1);
    }
    if (path.ends_with(".sprx")) {
        path.remove_suffix(5);
    } else if (path.ends_with(".prx")) {
        path.remove_suffix(4);
    }
    return path;
}

static s32 SyscallResult(Core::KernelError error) {
    if (error != Core::KernelError::Ok) {
        *__Error() = Core::ToErrno(error);
        return -1;
    }
    return 0;
}

void* PS4_SYSV_ABI sceKernelGetProcParam() {
    VAddr address{};
    u64 size{};
    return Core::SysDynlibGetProcParam(Core::CurProc(), &address, &size) == Core::KernelError::Ok
               ? reinterpret_cast<void*>(address)
               : nullptr;
}

static s32 LoadStartModuleImpl(const char* module_filename, u64 args, const void* argp, u32 flags,
                               u32 allowed_flags, const void* opt, s32* out_res) {
    if (!module_filename) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if ((flags & ~allowed_flags) != 0 || opt != nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto& process = Core::CurProc();
    auto& dl = process.p_dynlib;
    constexpr size_t MaxPath = 0x400;
    const size_t path_length = strnlen(module_filename, MaxPath);
    if (path_length == MaxPath) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    const std::string guest_path(module_filename, path_length);
    if (guest_path.empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    LOG_INFO(Lib_Kernel, "called filename = {}, args = {}, flags = {:#x}", guest_path, args, flags);

    s32 handle{};
    if (const auto error = Core::SysDynlibLoadPrx(process, guest_path.c_str(), flags, &handle);
        error != Core::KernelError::Ok) {
        return ToOrbisError(error);
    }
    auto* object = dl.FindObjByHandle(handle);
    if (!object) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    if (object->started) {
        return handle;
    }

    if (!object->is_hle) {
        std::vector<std::string> needed_names;
        {
            std::shared_lock lk{dl.sx_bind};
            for (const auto& entry : object->needed) {
                if (!entry.obj && !entry.name.empty()) {
                    needed_names.emplace_back(entry.name);
                }
            }
        }
        if (!needed_names.empty()) {
            thread_local std::unordered_set<std::string> loading_deps;
            const std::string self_stem{ModuleStem(guest_path)};
            const bool inserted_self = loading_deps.insert(self_stem).second;
            auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
            const auto slash = guest_path.find_last_of("/\\");
            const std::string_view caller_dir = slash == std::string_view::npos
                                                    ? std::string_view{}
                                                    : std::string_view{guest_path}.substr(0, slash);
            bool loaded_any_dep = false;
            for (const auto& dep_name : needed_names) {
                const std::string dep_stem{ModuleStem(dep_name)};
                if (dep_stem.empty() || loading_deps.contains(dep_stem) ||
                    dl.HasLoadedModule(dep_name)) {
                    continue;
                }
                std::string dep_path;
                if (dep_name.contains('/')) {
                    dep_path = dep_name;
                } else {
                    const std::string caller_candidate =
                        caller_dir.empty() ? std::string{}
                                           : fmt::format("{}/{}", caller_dir, dep_name);
                    const std::string caller_sprx =
                        caller_dir.empty() ? std::string{}
                                           : fmt::format("{}/{}.sprx", caller_dir, dep_stem);
                    const std::string priv_sprx = fmt::format("/system/priv/lib/{}.sprx", dep_stem);
                    const std::string common_sprx =
                        fmt::format("/system/common/lib/{}.sprx", dep_stem);
                    if (!caller_candidate.empty() && mnt->Exists(caller_candidate)) {
                        dep_path = caller_candidate;
                    } else if (!caller_sprx.empty() && mnt->Exists(caller_sprx)) {
                        dep_path = caller_sprx;
                    } else if (mnt->Exists(priv_sprx)) {
                        dep_path = priv_sprx;
                    } else if (mnt->Exists(common_sprx)) {
                        dep_path = common_sprx;
                    } else {
                        dep_path = fmt::format("/system/common/lib/{}", dep_name);
                    }
                }
                loading_deps.insert(dep_stem);
                const s32 dep_handle =
                    LoadStartModuleImpl(dep_path.c_str(), 0, nullptr, 0, ~u32{0}, nullptr, nullptr);
                loading_deps.erase(dep_stem);
                if (dep_handle >= 0) {
                    loaded_any_dep = true;
                }
            }
            if (inserted_self) {
                loading_deps.erase(self_stem);
            }
            if (loaded_any_dep) {
                dl.RefreshNeededAndDag(*object);
            }
        }
    }

    const bool had_tls = object->tls.image_size != 0;
    if (had_tls) {
        process.p_dynlib.IncrementTlsGeneration();
    }

    auto abort_module_load = [&](s32 ret) -> s32 {
        Core::SysDynlibUnloadPrx(process, handle);
        if (had_tls) {
            process.p_dynlib.IncrementTlsGeneration();
        }
        return ret;
    };

    VAddr module_param_addr{};
    if (const auto error = Core::SysDynlibGetObjMember(process, handle, 8, &module_param_addr);
        error != Core::KernelError::Ok) {
        return abort_module_load(ToOrbisError(error));
    }
    if (!EmulatorSettings.IsDevKit() && module_param_addr != 0) {
        const auto* module_param =
            reinterpret_cast<const Core::OrbisModuleParam*>(module_param_addr);
        if (module_param->size < sizeof(Core::OrbisModuleParam)) {
            return abort_module_load(ORBIS_KERNEL_ERROR_ENOEXEC);
        }
        const u32 module_sdk = module_param->sdk_version & 0xffff0000;
        if (module_sdk > CURRENT_FIRMWARE_VERSION) {
            return abort_module_load(ORBIS_KERNEL_ERROR_ESDKVERSION);
        }
    }

    using InitProc = PS4_SYSV_ABI s32 (*)(u64, const void*, void*);
    s32 start_result{};
    bool ran_init = false;
    if (object->is_hle) {
        if (object->hle_dt_init && False(object->rtld_flags & Core::RtldFlags::OnFiniList)) {
            void* module_start_param = dl.Dlsym(handle, "BaOKcng8g88", true);
            start_result = object->hle_dt_init(args, argp, module_start_param);
            ran_init = true;
        }
    } else {
        VAddr init_addr{};
        if (const auto error = Core::SysDynlibGetObjMember(process, handle, 1, &init_addr);
            error != Core::KernelError::Ok) {
            return ToOrbisError(error);
        }
        if (init_addr != 0) {
            void* module_start_param = dl.Dlsym(handle, "BaOKcng8g88", true);
            start_result = reinterpret_cast<InitProc>(init_addr)(args, argp, module_start_param);
            ran_init = true;
        }
    }
    if (ran_init) {
        if (out_res) {
            *out_res = start_result;
        }

        s32 app_sdk{};
        if (start_result < 0 && sceKernelGetCompiledSdkVersion(&app_sdk) == ORBIS_OK &&
            app_sdk > 0x1ffffff) {
            VAddr fini_addr{};
            if (Core::SysDynlibGetObjMember(process, handle, 2, &fini_addr) ==
                    Core::KernelError::Ok &&
                fini_addr != 0) {
                void* module_stop_param = dl.Dlsym(handle, "KpDMrPHvt3Q", true);
                reinterpret_cast<InitProc>(fini_addr)(0, nullptr, module_stop_param);
            }
            Core::SysDynlibUnloadPrx(process, handle);
            return (flags & 0x10000) ? ORBIS_KERNEL_ERROR_ESTART : ORBIS_KERNEL_ERROR_EINVAL;
        }
    }
    object->started = true;
    return handle;
}

s32 PS4_SYSV_ABI sceKernelLoadStartModule(const char* moduleFileName, u64 args, const void* argp,
                                          u32 flags, const void* pOpt, s32* pRes) {
    return LoadStartModuleImpl(moduleFileName, args, argp, flags, 0, pOpt, pRes);
}

s32 PS4_SYSV_ABI sceKernelLoadStartModuleInternalForMono(const char* moduleFileName, u64 args,
                                                         const void* argp, u32 flags,
                                                         const void* pOpt, s32* pRes) {
    return LoadStartModuleImpl(moduleFileName, args, argp, flags, 0x20000, pOpt, pRes);
}

s32 PS4_SYSV_ABI sceKernelLoadStartModuleForSysmodule(const char* moduleFileName, u64 args,
                                                      const void* argp, u32 flags, const void* pOpt,
                                                      s32* pRes) {
    return LoadStartModuleImpl(moduleFileName, args, argp, flags, ~u32{0}, pOpt, pRes);
}

static s32 PS4_SYSV_ABI SysDynlibLoadPrx(const char* path, u32 flags, s32* handle, u32) {
    return SyscallResult(Core::SysDynlibLoadPrx(Core::CurProc(), path, flags, handle));
}

static s32 PS4_SYSV_ABI SysDynlibUnloadPrx(s32 handle) {
    return SyscallResult(Core::SysDynlibUnloadPrx(Core::CurProc(), handle));
}

static s32 PS4_SYSV_ABI SysDynlibGetObjMember(s32 handle, u32 member, VAddr* value) {
    return SyscallResult(Core::SysDynlibGetObjMember(Core::CurProc(), handle, member, value));
}

using ThreadAtexitCountFn = s32(PS4_SYSV_ABI*)(s32);
using ThreadAtexitReportFn = void(PS4_SYSV_ABI*)(s32);

static void PS4_SYSV_ABI _sceKernelSetThreadAtexitCount(ThreadAtexitCountFn fn) {
    Core::CurProc().thread_atexit_count = fn;
}

static void PS4_SYSV_ABI _sceKernelSetThreadAtexitReport(ThreadAtexitReportFn fn) {
    Core::CurProc().thread_atexit_report = fn;
}

static s32 PS4_SYSV_ABI _sceKernelRtldThreadAtexitIncrement(VAddr addr) {
    std::scoped_lock lk{g_rtld_module_lock};
    auto* mod = Core::CurProc().p_dynlib.GetLibByAddr(addr, 7);
    if (!mod) {
        return -1;
    }
    ++mod->thread_dtor_count;
    return 0;
}

static void PS4_SYSV_ABI _sceKernelRtldThreadAtexitDecrement(VAddr addr) {
    std::scoped_lock lk{g_rtld_module_lock};
    if (auto* mod = Core::CurProc().p_dynlib.GetLibByAddr(addr, 7)) {
        --mod->thread_dtor_count;
    }
}

s32 PS4_SYSV_ABI sceKernelStopUnloadModule(s32 handle, u64 args, const void* argp, u32 flags,
                                           const void* pOpt, s32* pRes) {
    if (flags != 0 || pOpt != nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (handle == 0) {
        LOG_ERROR(Lib_Kernel, "Unloading main module is prohibited.");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto& process = Core::CurProc();
    auto& dl = process.p_dynlib;
    std::unique_lock lk{g_rtld_module_lock};

    auto* object = dl.FindObjByHandle(handle);
    if (!object) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    LOG_INFO(Lib_Kernel, "called handle = {:#x}, name = {}, ref_count = {}", handle, object->name,
             object->ref_count);

    const s32 dtor_count = object->thread_dtor_count.load();
    if (dtor_count != 0 && object->ref_count == 1 &&
        !(process.thread_atexit_count && process.thread_atexit_count(handle) == dtor_count)) {
        LOG_ERROR(Lib_Kernel, "cannot unload {}", object->name);
        if (process.thread_atexit_report) {
            process.thread_atexit_report(handle);
        }
        return ORBIS_KERNEL_ERROR_EBUSY;
    }

    const bool had_tls = object->tls.image_size != 0;
    if (object->ref_count == 1) {
        VAddr fini_addr{};
        if (!object->is_hle) {
            Core::SysDynlibGetObjMember(process, handle, 2, &fini_addr);
        }
        if (fini_addr != 0) {
            lk.unlock();
            void* module_stop_param = dl.Dlsym(handle, "KpDMrPHvt3Q", true);
            using FiniProc = PS4_SYSV_ABI s32 (*)(u64, const void*, void*);
            const s32 stop_result =
                reinterpret_cast<FiniProc>(fini_addr)(args, argp, module_stop_param);
            if (pRes) {
                *pRes = stop_result;
            }
            lk.lock();
        }
        if (object->thread_dtor_count.load() != 0) {
            UNREACHABLE_MSG("Thread-specific destructor created after module_stop");
        }
        if (had_tls) {
            process.p_dynlib.IncrementTlsGeneration();
        }
    }

    const auto result = Core::SysDynlibUnloadPrx(process, handle);
    if (result != Core::KernelError::Ok) {
        if (result == Core::KernelError::Srch || result == Core::KernelError::Fault) {
            return ToOrbisError(result);
        }
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelDlsym(s32 handle, const char* symbol, void** addrp) {
    const auto result = Core::SysDynlibDlsym(Core::CurProc(), handle, symbol, addrp);
    if (result == Core::KernelError::Srch && addrp) {
        *addrp = nullptr;
    }
    return ToOrbisError(result);
}

static Core::LibraryInfo* FindLibByAddrWithHleKernel(Core::DynlibsInfo& dl, VAddr addr, u32 flags) {
    if (auto* module = dl.GetLibByAddr(addr, flags)) {
        return module;
    }
    if (flags == 1 && dl.libkernel && dl.libkernel->is_hle && dl.libkernel->rel_data) {
        std::shared_lock lk{dl.sx_bind};
        const auto& rel = *dl.libkernel->rel_data;
        if (rel.symbol_table != nullptr) {
            using ElfSym = std::remove_pointer_t<decltype(rel.symbol_table)>;
            const size_t count = rel.symbol_table_total_size / sizeof(ElfSym);
            const VAddr base = dl.libkernel->GetRelocBase();
            for (size_t i = 0; i < count; ++i) {
                const auto& sym = rel.symbol_table[i];
                if (sym.st_value != 0 && base + sym.st_value == addr) {
                    return dl.libkernel;
                }
            }
        }
    }
    return nullptr;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfoForUnwind(VAddr addr, s32 flags,
                                                 OrbisModuleInfoForUnwind* info) {
    if (static_cast<u32>(flags) - 1 >= 2) {
        if (info) {
            std::memset(info, 0, sizeof(OrbisModuleInfoForUnwind));
        }
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (!info) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size <= 0x12f) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    LOG_INFO(Lib_Kernel, "called addr = {:#x}, flags = {:#x}", addr, flags);
    auto& dl = Core::CurProc().p_dynlib;
    auto* module = FindLibByAddrWithHleKernel(dl, addr, static_cast<u32>(flags));
    if (!module) {
        std::memset(info, 0, sizeof(OrbisModuleInfoForUnwind));
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    Core::OrbisKernelModuleInfoEx mod_info{};
    mod_info.st_size = sizeof(mod_info);
    if (Core::SysDynlibGetInfoEx(Core::CurProc(), module->id, 2, &mod_info) !=
        Core::KernelError::Ok) {
        std::memset(info, 0, sizeof(OrbisModuleInfoForUnwind));
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    std::memcpy(info->name.data(), mod_info.name.data(), info->name.size());
    info->eh_frame_hdr_addr = mod_info.eh_frame_hdr_addr;
    info->eh_frame_addr = mod_info.eh_frame_addr;
    info->eh_frame_size = mod_info.eh_frame_size;
    info->seg0_addr = mod_info.segments[0].address;
    info->seg0_size = mod_info.segments[0].size;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfoFromAddr(VAddr addr, s32 flags,
                                                Core::OrbisKernelModuleInfoEx* info) {
    if (static_cast<u32>(flags) - 1 >= 2) {
        if (info) {
            std::memset(info, 0, sizeof(Core::OrbisKernelModuleInfoEx));
        }
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (info == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    LOG_DEBUG(Lib_Kernel, "called addr = {:#x}, flags = {:#x}, caller = {:p}, info = {:p}", addr,
              flags, reinterpret_cast<void*>(Core::g_guest_caller_address),
              static_cast<void*>(info));
    auto& dl = Core::CurProc().p_dynlib;
    auto* module = FindLibByAddrWithHleKernel(dl, addr, static_cast<u32>(flags));
    if (!module) {
        std::memset(info, 0, sizeof(Core::OrbisKernelModuleInfoEx));
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    Core::OrbisKernelModuleInfoEx mod_info{};
    mod_info.st_size = sizeof(mod_info);
    if (Core::SysDynlibGetInfoEx(Core::CurProc(), module->id, 0, &mod_info) !=
        Core::KernelError::Ok) {
        std::memset(info, 0, sizeof(Core::OrbisKernelModuleInfoEx));
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *info = mod_info;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfo(s32 handle, Core::OrbisKernelModuleInfo* info) {
    return ToOrbisError(Core::SysDynlibGetInfo(Core::CurProc(), handle, info));
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfo2(s32 handle, Core::OrbisKernelModuleInfo* info) {
    return ToOrbisError(Core::SysDynlibGetInfo2(Core::CurProc(), handle, info));
}

s32 PS4_SYSV_ABI sceKernelGetModuleInfoInternal(s32 handle, Core::OrbisKernelModuleInfoEx* info) {
    std::scoped_lock lock{g_rtld_module_lock};
    const auto error = Core::SysDynlibGetInfoEx(Core::CurProc(), handle, 0, info);
    if (error == Core::KernelError::Ok || error == Core::KernelError::Fault ||
        error == Core::KernelError::Srch || error == Core::KernelError::Perm) {
        return ToOrbisError(error);
    }
    return ORBIS_KERNEL_ERROR_EINVAL;
}

s32 PS4_SYSV_ABI __elf_phdr_match_addr(const Core::OrbisKernelModuleInfoEx* info, VAddr addr) {
    const u32 count = std::min<u32>(info->segment_count, info->segments.size());
    for (u32 i = 0; i < count; ++i) {
        const auto& seg = info->segments[i];
        if ((seg.prot & 4) != 0 && seg.address <= addr &&
            addr < seg.address + static_cast<u32>(seg.size)) {
            return 1;
        }
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelGetModuleList(s32* handles, u64 num_array, u64* out_count) {
    return ToOrbisError(Core::SysDynlibGetList(Core::CurProc(), handles, num_array, out_count));
}

s32 PS4_SYSV_ABI sceKernelGetModuleList2(s32* handles, u64 num_array, u64* out_count) {
    return ToOrbisError(Core::SysDynlibGetList2(Core::CurProc(), handles, num_array, out_count));
}

s32 PS4_SYSV_ABI sceKernelGetModuleListInternal(s32* handles, u64 num_array, u64* out_count) {
    return ToOrbisError(Core::SysDynlibGetList(Core::CurProc(), handles, num_array, out_count));
}

s32 PS4_SYSV_ABI sceKernelIsModuleLoaded(const char* name) {
    if (name == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    auto& dl = Core::CurProc().p_dynlib;
    std::shared_lock lk{dl.sx_bind};
    const std::string_view req{name};
    const auto req_base = std::filesystem::path(req).filename();
    for (const auto& module : dl.objects) {
        if (module.lib_path == req || module.name == req ||
            (!module.lib_path.empty() &&
             std::filesystem::path(module.lib_path).filename() == req_base)) {
            return ORBIS_OK;
        }
    }
    return ORBIS_KERNEL_ERROR_ESRCH;
}

s32 PS4_SYSV_ABI sceKernelGetExecutableModuleHandle() {
    auto& dl = Core::CurProc().p_dynlib;
    std::shared_lock lock{dl.sx_bind};
    return dl.libprogram ? dl.libprogram->id : -1;
}

s32 PS4_SYSV_ABI __sys_get_proc_type_info(void* info) {
    return SyscallResult(Core::SysGetProcTypeInfo(Core::CurProc(), info));
}

static void EnsureCredsInitialized(Core::Proc& proc) {
    if (proc.cred_initialized) {
        return;
    }
    const u32 default_id =
        (proc.process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM || proc.p_dynlib.is_system_proc) ? 0
                                                                                                : 1;
    proc.uid = proc.euid = proc.suid = default_id;
    proc.gid = proc.egid = proc.sgid = default_id;
    proc.pgid = (default_id == 0 || proc.ppid == 0) ? proc.pid : proc.ppid;
    proc.sid = (default_id == 0 || proc.ppid == 0) ? proc.pid : proc.ppid;
    proc.groups = {default_id};
    proc.login_name = "root";
    proc.cred_initialized = true;
}

u32 PS4_SYSV_ABI posix_getuid() {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    return proc.uid;
}

namespace {

bool GuestExecutableExists(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::error_code ec;
    if (path.front() == '/') {
        return (mnt->Exists(path) && !mnt->IsDirectory(path)) ||
               std::filesystem::is_regular_file(path, ec);
    }
    return std::filesystem::is_regular_file(path, ec);
}

std::vector<std::string> CollectExecStrings(char* const list[]) {
    std::vector<std::string> values;
    if (list != nullptr) {
        for (int i = 0; i < 128 && list[i] != nullptr; ++i) {
            values.emplace_back(list[i]);
        }
    }
    return values;
}

std::vector<std::string> CollectExecArgv(const std::string& fallback_arg0, char* const argv[]) {
    std::vector<std::string> args = CollectExecStrings(argv);
    if (args.empty() && !fallback_arg0.empty()) {
        args.push_back(fallback_arg0);
    }
    return args;
}

struct RforkTrampolineArgs {
    s32 child_pid;
    s32 PS4_SYSV_ABI (*func)(void*);
    void* arg;
};

void* PS4_SYSV_ABI RforkTrampoline(void* raw) {
    auto* ctx = static_cast<RforkTrampolineArgs*>(raw);
    const s32 child_pid = ctx->child_pid;
    auto* func = ctx->func;
    void* arg = ctx->arg;
    delete ctx;

    const s32 status = func(arg);
    const auto proc = Core::FindProc(child_pid);
    OnProcessExit(child_pid, proc ? proc->app_id : 0);
    Core::MarkProcExited(child_pid, status);
    return nullptr;
}

static void PS4_SYSV_ABI OrbisRtldExit() {
    LOG_DEBUG(Lib_Kernel, "OrbisRtldExit called");
}

s32 RunExecInProcess(const std::string& resolved_path, const std::vector<std::string>& args,
                     const std::vector<std::string>& envp) {
    if (resolved_path.empty()) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::error_code ec;
    if ((resolved_path.front() == '/' && mnt->IsDirectory(resolved_path)) ||
        std::filesystem::is_directory(resolved_path, ec)) {
        *__Error() = POSIX_EACCES;
        return -1;
    }
    if (!GuestExecutableExists(resolved_path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    auto& cur = Core::CurProc();
    if (cur.pid == Core::PrimaryProc().pid || cur.p_dynlib.libprogram != nullptr) {
        LOG_WARNING(Lib_Kernel, "execve({}, pid={}) on running image unsupported", resolved_path,
                    cur.pid);
        *__Error() = POSIX_ENOSYS;
        return -1;
    }
    std::string prev_name = cur.process_name;
    cur.process_name = std::filesystem::path(resolved_path).filename().string();
    Libraries::InitHLELibs(cur.hle_modules);
    Core::ExecveImage image{};
    if (const auto exec_error = Core::KernExecve(cur, resolved_path, args, envp, image);
        exec_error != Core::KernelError::Ok) {
        cur.process_name = std::move(prev_name);
        *__Error() = Core::ToErrno(exec_error);
        return -1;
    }
    CloseOnExecFiles(cur.pid);
    for (auto& act : cur.posix_actions) {
        if (act.__sigaction_handler.handler != nullptr &&
            reinterpret_cast<uintptr_t>(act.__sigaction_handler.handler) !=
                static_cast<uintptr_t>(1)) {
            act.__sigaction_handler.handler = nullptr;
            act.sa_flags = 0;
        }
    }
    cur.sce_exception_handlers = {};
    if (cur.p_dynlib.libkernel && cur.p_dynlib.libkernel->is_hle &&
        cur.p_dynlib.libkernel->hle_process_entry) {
        cur.p_dynlib.libkernel->hle_process_entry(image.stack.stack_base);
    }
    Core::RunMainEntry(image.initial_entry_addr, image.stack.stack_base,
                       reinterpret_cast<VAddr>(&OrbisRtldExit));
}

s32 StartChildGuestProcess(Core::Proc& proc, const Core::ExecveImage& image,
                           std::string thread_name) {
    struct ChildProcessStart {
        Core::Proc* proc;
        Core::ExecveImage image;
        std::string thread_name;
    };
#ifdef _WIN32
    using StartFunc = DWORD (*)(void*);
    constexpr auto entry_fn = +[](void* raw) -> DWORD {
#else
    using StartFunc = void* (*)(void*);
    constexpr auto entry_fn = +[](void* raw) -> void* {
#endif
        std::unique_ptr<ChildProcessStart> start{static_cast<ChildProcessStart*>(raw)};
        Core::Proc& proc = *start->proc;
        const Core::ExecveImage image = start->image;
        const std::string thread_name = std::move(start->thread_name);
        start.reset();
        Core::SetCurProc(&proc);
        auto& dl = proc.p_dynlib;
        Common::SetCurrentThreadName(thread_name.c_str());
        DebugState.AddCurrentThreadToGuestList();
#ifndef _WIN32
        sigset_t emptyset;
        sigemptyset(&emptyset);
        pthread_sigmask(SIG_SETMASK, &emptyset, nullptr);
#endif
        if (dl.libkernel && dl.libkernel->is_hle) {
            ASSERT_MSG(dl.libkernel->hle_process_entry,
                       "The HLE libkernel has no process-entry implementation");
            dl.libkernel->hle_process_entry(image.stack.stack_base);
            UNREACHABLE_MSG("HLE libkernel process entry returned without entering the eboot");
        }
        ASSERT_MSG(image.initial_entry_addr != 0, "Exec has no initial entry address");
        if (g_curthread == nullptr) {
            Libraries::Kernel::InitializePrimaryThread(proc.main_thread, proc.initial_stack_start,
                                                       proc.initial_stack_size);
        }
        Core::RunMainEntry(image.initial_entry_addr, image.stack.stack_base);
    };

    const VAddr stack_pointer = image.stack.stack_base & ~VAddr{0xf};
    ASSERT_MSG(stack_pointer > image.stack.stack_start,
               "Exec stack leaves no room for process startup frames");
    const Core::NativeStack guest_stack{
        .stack_pointer = reinterpret_cast<void*>(stack_pointer),
        .stack_limit = reinterpret_cast<void*>(image.stack.stack_start),
        .stack_base = reinterpret_cast<void*>(image.stack.user_stack_top),
    };
    auto* start = new ChildProcessStart{&proc, image, std::move(thread_name)};
    const int ret = proc.main_thread.Create(static_cast<StartFunc>(entry_fn), start, &guest_stack);
    if (ret != 0) {
        delete start;
    }
    return ret;
}

} // namespace

s32 SpawnGuestProcess(const std::string& guest_path, const std::vector<std::string>& args,
                      s32 app_id, s32 process_type, bool is_primary_process, s32* out_pid,
                      std::string_view sandbox_root, s32 parent_socket_fd) {
    std::string normalized_sandbox{sandbox_root};
    while (normalized_sandbox.size() > 1 && normalized_sandbox.ends_with('/')) {
        normalized_sandbox.pop_back();
    }
    const std::string check_path =
        (!normalized_sandbox.empty() && !guest_path.empty() && guest_path.front() == '/')
            ? (normalized_sandbox + guest_path)
            : guest_path;
    bool exists = GuestExecutableExists(check_path);
    if (!exists && check_path != guest_path &&
        (guest_path.starts_with("/sys/") || guest_path.starts_with("/system/") ||
         guest_path.starts_with("/system_ex/"))) {
        exists = GuestExecutableExists(guest_path);
    }
    if (!exists) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    auto& parent = Core::CurProc();
    const s32 resolved_app_id = app_id != 0 ? app_id : parent.app_id;
    std::string proc_name = std::filesystem::path(guest_path).filename().string();
    auto child = Core::CreateProc(parent.pid, resolved_app_id, process_type, std::move(proc_name),
                                  is_primary_process);
    child->parent_socket_fd = parent_socket_fd;
    if (parent_socket_fd >= 0) {
        Common::Singleton<Core::FileSys::HandleTable>::Instance()->SetFdOwner(parent_socket_fd,
                                                                              child->pid);
    }
    bool is_system_binary = (process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM);
    if (!is_system_binary) {
        const auto host_exe =
            Common::Singleton<Core::FileSys::MntPoints>::Instance()->GetHostPath(check_path);
        if (!host_exe.empty()) {
            const auto& user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
            for (const auto& root : {user_dir / "system", user_dir / "system_ex"}) {
                std::error_code ec;
                const auto rel = std::filesystem::relative(host_exe, root, ec);
                if (!ec && !rel.empty() && *rel.begin() != "..") {
                    is_system_binary = true;
                    break;
                }
            }
        }
    }
    child->p_dynlib.is_system_proc = is_system_binary;
    child->cusa_name =
        parent.cusa_name.empty() ? Common::ElfInfo::Instance().GameSerial() : parent.cusa_name;
    constexpr std::string_view sandbox_prefix = "/mnt/sandbox/";
    if (normalized_sandbox.starts_with(sandbox_prefix)) {
        const std::string_view leaf =
            std::string_view{normalized_sandbox}.substr(sandbox_prefix.size());
        const size_t sep = leaf.find('_');
        if (sep == 9) {
            child->cusa_name = std::string{leaf.substr(0, sep)};
        }
    }
    child->sandbox_root = std::move(normalized_sandbox);
    LoadChildProcessMetadata(*child, guest_path);

    const std::filesystem::path title_id = child->cusa_name;
    if (is_primary_process && !child->sandbox_root.empty() && child->has_psf_metadata &&
        process_type == ORBIS_KERNEL_PROCESS_TYPE_BIG_APP && child->cusa_name.size() == 9 &&
        title_id == title_id.filename()) {
        Core::ScopedCurProc proc_scope{child.get()};
        auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
        const auto guest_download_dir = child->sandbox_root + "/download0";
        if (!mnt->IsDirectory(guest_download_dir)) {
            const auto download_dir =
                Common::FS::GetUserPath(Common::FS::PathType::DownloadDir) / title_id;
            std::error_code ec;
            std::filesystem::create_directories(download_dir, ec);
            if (ec) {
                LOG_WARNING(Lib_Kernel, "Unable to initialize {}: {}", download_dir.string(),
                            ec.message());
            } else {
                mnt->Mount(download_dir, guest_download_dir, /*read_only=*/false,
                           /*case_sensitive=*/true);
                child->owns_download_mount = true;
            }
        }
    }

    {
        Core::ScopedCurProc proc_scope{child.get()};
        Libraries::InitHLELibs(child->hle_modules);
    }

    std::vector<std::string> launch_args = args;
    if (launch_args.empty()) {
        launch_args.push_back(guest_path);
    }

    Core::ExecveImage image{};
    {
        Core::ScopedCurProc proc_scope{child.get()};
        const auto exec_error = Core::KernExecve(*child, guest_path, launch_args, {}, image);
        if (exec_error != Core::KernelError::Ok) {
            const s32 orbis_err = ToOrbisError(exec_error);
            LOG_ERROR(Lib_Kernel, "SpawnGuestProcess: KernExecve({}) failed: {:#x}", guest_path,
                      orbis_err);
            OnProcessExit(child->pid, child->app_id);
            Core::MarkProcExited(child->pid, -1);
            FinalizeExitedChildProcess(*child);
            Core::EraseProc(child->pid);
            return orbis_err;
        }
    }

    const u32 sdk = child->p_dynlib.sdk_version;
    if (sdk != 0) {
        child->compiled_sdk_version = sdk;
    } else if (child->compiled_sdk_version == 0) {
        child->compiled_sdk_version = parent.compiled_sdk_version;
    }

    const int start_ret =
        StartChildGuestProcess(*child, image, fmt::format("Proc{}:Main", child->pid));
    if (start_ret != 0) {
        LOG_ERROR(Lib_Kernel, "SpawnGuestProcess: StartChildGuestProcess({}) failed: {}",
                  guest_path, start_ret);
        OnProcessExit(child->pid, child->app_id);
        Core::MarkProcExited(child->pid, -1);
        FinalizeExitedChildProcess(*child);
        Core::EraseProc(child->pid);
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }

    if (out_pid != nullptr) {
        *out_pid = child->pid;
    }
    return ORBIS_OK;
}

static s32 PS4_SYSV_ABI getargc() {
    return Core::CurProc().guest_argc;
}

static const char** PS4_SYSV_ABI getargv() {
    return Core::CurProc().guest_argv;
}

static VAddr ParseInitialStack(Core::Proc& process, VAddr stack_base) {
    const auto argc = static_cast<s32>(*reinterpret_cast<const u64*>(stack_base));
    auto** argv = reinterpret_cast<const char**>(stack_base + sizeof(u64));
    process.guest_environ = argv + argc + 1;
    auto** env = process.guest_environ;
    while (*env != nullptr) {
        ++env;
    }

    std::array<const Core::ElfAuxEntry*, 0x18> aux_info{};
    for (auto* aux = reinterpret_cast<const Core::ElfAuxEntry*>(env + 1);
         aux->type != Core::ElfAuxType::Null; ++aux) {
        const auto type = static_cast<u64>(aux->type);
        if (type < aux_info.size()) {
            aux_info[type] = aux;
        }
    }

    process.guest_argc = argc;
    process.guest_argv = argv;
    process.guest_progname = "";
    if (argc > 0 && argv[0]) {
        const char* slash = std::strrchr(argv[0], '/');
        process.guest_progname = slash ? slash + 1 : argv[0];
    }

    const auto* entry = aux_info[static_cast<u64>(Core::ElfAuxType::Entry)];
    ASSERT_MSG(entry && entry->value != 0, "libkernel startup has no AT_ENTRY address");
    return entry->value;
}

static VAddr OrbisRtldEntry(Core::Proc& process, VAddr stack_base) {
    const VAddr main_entry = ParseInitialStack(process, stack_base);
    auto& dl = process.p_dynlib;

    using MutexEnable = PS4_SYSV_ABI void (*)();
    MutexEnable mutex_enable{};
    if (auto* libc_internal = dl.libc_internal; libc_internal && !libc_internal->is_hle) {
        using MallocInit = PS4_SYSV_ABI s32 (*)();
        auto malloc_init =
            reinterpret_cast<MallocInit>(dl.Dlsym(libc_internal->id, "_malloc_init"));
        mutex_enable = reinterpret_cast<MutexEnable>(
            dl.Dlsym(libc_internal->id, "sceLibcInternalMemoryMutexEnable"));
        ASSERT_MSG(malloc_init && mutex_enable,
                   "Unable to resolve libSceLibcInternal heap initialization functions");
        ASSERT_MSG(malloc_init() == 0, "libSceLibcInternal _malloc_init failed");
    }

    if (g_curthread == nullptr) {
        Libraries::Kernel::InitializePrimaryThread(process.main_thread, process.initial_stack_start,
                                                   process.initial_stack_size);
    } else if (g_curhostthread != nullptr) {
        g_curhostthread->owner_proc = &process;
        g_curhostthread->tls_dl = &process.p_dynlib;
    }
    Libraries::Kernel::InitializePrimaryThreadTls();
    if (mutex_enable) {
        mutex_enable();
    }

    using InitProc = PS4_SYSV_ABI s32 (*)(u64, const void*, void*);
    for (const auto& entry : dl.list_main) {
        auto* object = entry.obj;
        if (!object || object->id == 0 || object->started) {
            continue;
        }
        if (object->is_hle && object->hle_dt_init) {
            if (False(object->rtld_flags & Core::RtldFlags::OnFiniList)) {
                void* module_start = dl.Dlsym(object->id, "BaOKcng8g88", true);
                object->hle_dt_init(0, nullptr, module_start);
            }
        } else if (const VAddr init_addr = object->init_proc_addr; init_addr != 0) {
            void* module_start = dl.Dlsym(object->id, "BaOKcng8g88", true);
            reinterpret_cast<InitProc>(init_addr)(0, nullptr, module_start);
        }
        object->started = true;
    }

    ASSERT_MSG(Core::SysDynlibDoCopyRelocations(process) == Core::KernelError::Ok,
               "libkernel copy-relocation check failed");

    const s32 sysmodule_handle = sceKernelLoadStartModuleForSysmodule(
        "/system/common/lib/libSceSysmodule.sprx", 0, nullptr, 0, nullptr, nullptr);
    ASSERT_MSG(sysmodule_handle >= 0, "Unable to load libSceSysmodule.sprx: {:#x}",
               sysmodule_handle);

    void* preload_module{};
    const s32 dlsym_result =
        sceKernelDlsym(sysmodule_handle, "sceSysmodulePreloadModuleForLibkernel", &preload_module);
    ASSERT_MSG(dlsym_result == ORBIS_OK && preload_module,
               "Unable to resolve sceSysmodulePreloadModuleForLibkernel: {:#x}", dlsym_result);
    using PreloadProc = PS4_SYSV_ABI s32 (*)();
    const s32 preload_result = reinterpret_cast<PreloadProc>(preload_module)();
    ASSERT_MSG(preload_result == ORBIS_OK, "sceSysmodulePreloadModuleForLibkernel failed: {:#x}",
               preload_result);

    if (dl.libprogram) {
        std::vector<std::string> program_needed;
        {
            std::shared_lock lk{dl.sx_bind};
            for (const auto& entry : dl.libprogram->needed) {
                if (!entry.obj && !entry.name.empty()) {
                    program_needed.emplace_back(entry.name);
                }
            }
        }
        bool loaded_program_needed = false;
        for (const auto& dep_name : program_needed) {
            if (dl.HasLoadedModule(dep_name)) {
                continue;
            }
            const auto stem = ModuleStem(dep_name);
            const bool deferred_system_lle =
                process.process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
                SysModule::IsDeferredSystemLleModule(stem);
            if (!deferred_system_lle && (process.hle_modules.FindModule(stem) != nullptr ||
                                         stem == "libSceDipsw" || stem == "libSceSysCore")) {
                const std::string dep_path =
                    dep_name.starts_with('/') ? dep_name : ("/system/common/lib/" + dep_name);
                if (sceKernelLoadStartModuleForSysmodule(dep_path.c_str(), 0, nullptr, 0, nullptr,
                                                         nullptr) >= 0) {
                    loaded_program_needed = true;
                }
            }
        }
        if (loaded_program_needed) {
            dl.RefreshNeededAndDag(*dl.libprogram);
        }
    }

    return main_entry;
}

[[noreturn]] void HleProcessEntry(VAddr stack_base) {
    auto& process = Core::CurProc();
    ASSERT_MSG(Core::SysDynlibProcessNeededAndRelocate(process) == Core::KernelError::Ok,
               "libkernel process-needed-and-relocate syscall failed");
    const VAddr main_entry = OrbisRtldEntry(process, stack_base);
    Core::RunMainEntry(main_entry, stack_base, reinterpret_cast<VAddr>(&OrbisRtldExit));
}

void SetApplicationFocusAppId(s32 app_id) {
    g_application_focus_app_id.store(app_id, std::memory_order_relaxed);
    if (app_id > 0) {
        s32 expected = -1;
        g_controller_focus_app_id.compare_exchange_strong(expected, app_id,
                                                          std::memory_order_relaxed);
    }
    NotifyWindowTitleChanged();
}

s32 GetApplicationFocusAppId() {
    return g_application_focus_app_id.load(std::memory_order_relaxed);
}

void SetControllerFocusAppId(s32 app_id) {
    g_controller_focus_app_id.store(app_id, std::memory_order_relaxed);
}

s32 GetControllerFocusAppId() {
    return g_controller_focus_app_id.load(std::memory_order_relaxed);
}

s32 PS4_SYSV_ABI sceApplicationSetApplicationFocus(s32 app_id) {
    LOG_INFO(Lib_Kernel, "called, app_id = {:#x}", app_id);
    SetApplicationFocusAppId(app_id);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceApplicationSetControllerFocus(s32 app_id) {
    LOG_INFO(Lib_Kernel, "called, app_id = {:#x}", app_id);
    SetControllerFocusAppId(app_id);
    return ORBIS_OK;
}

void SetApplicationNeoMode(bool enabled) {
    Core::PrimaryProc().neo_mode = enabled ? 1 : 0;
    Core::UpdateGuestTscMultiplier();
}

void RegisterWindowTitleUpdater(std::function<void()> callback) {
    std::scoped_lock lk{g_title_updater_mutex};
    g_title_updater = std::move(callback);
}

void GetFocusedWindowTitleMetadata(std::string& id, std::string& title, std::string& app_ver) {
    std::scoped_lock lock{g_metadata_mutex};
    const s32 focused_app_id = GetApplicationFocusAppId();
    const auto& info = Common::ElfInfo::Instance();
    if (focused_app_id == 0 ||
        (g_active_metadata_app_id.has_value() && focused_app_id == *g_active_metadata_app_id)) {
        id = std::string(info.GameSerial());
        title = std::string(info.Title());
        app_ver = std::string(info.AppVer());
        return;
    }

    if (const auto focused_proc = Core::FindProcByAppId(focused_app_id);
        focused_proc && !focused_proc->exited &&
        focused_proc->process_type != ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
        focused_proc->has_psf_metadata) {
        if (const auto proc_title = focused_proc->param_sfo.GetString("TITLE");
            proc_title && !proc_title->empty()) {
            const auto title_id = focused_proc->param_sfo.GetString("TITLE_ID");
            id = title_id && !title_id->empty() ? std::string(*title_id) : focused_proc->cusa_name;
            title = std::string(*proc_title);
            app_ver = std::string(
                focused_proc->param_sfo.GetString("APP_VER").value_or("Unknown version"));
            return;
        }
    }

    if (g_vsh_elf_snapshot.initialized) {
        id = g_vsh_elf_snapshot.game_serial;
        title = g_vsh_elf_snapshot.title;
        app_ver = g_vsh_elf_snapshot.app_ver;
        return;
    }

    id = std::string(info.GameSerial());
    title = std::string(info.Title());
    app_ver = std::string(info.AppVer());
}

void OnProcessExit(s32 pid, s32 app_id) {
    CleanupProcessIpmi(pid);
    Libraries::Composite::CleanupProcessComposite(pid);
    Libraries::VideoOut::CleanupProcessVideoOut(pid);
    Libraries::Pad::CleanupProcessPad(pid);
    Libraries::AudioOut::CleanupProcessAudioOut(pid);
    Libraries::AppContent::CleanupProcessAppContent(pid);
    Libraries::Kernel::CleanupProcessAio(pid);
    CleanupProcessEqueues(pid);
    WakeProcessSemaphores(pid);
    WakeProcessEventFlags(pid);
    if (app_id == 0) {
        return;
    }
    for (const auto& proc : Core::ListProcs()) {
        if (proc && !proc->exited && proc->pid != pid && proc->app_id == app_id) {
            return;
        }
    }
    const s32 fallback = FindFallbackFocusAppId(app_id);
    if (g_application_focus_app_id.load(std::memory_order_relaxed) == app_id) {
        g_application_focus_app_id.store(fallback, std::memory_order_relaxed);
    }
    const s32 controller_focus = g_controller_focus_app_id.load(std::memory_order_relaxed);
    if (controller_focus == app_id || controller_focus == -1) {
        g_controller_focus_app_id.store(fallback, std::memory_order_relaxed);
    }
    bool metadata_restored = false;
    {
        std::scoped_lock lk{g_metadata_mutex};
        if (g_active_metadata_app_id == app_id) {
            Common::ElfInfo::Instance().RestoreMetadata(g_vsh_elf_snapshot);
            *Common::Singleton<PSF>::Instance() = g_vsh_psf_snapshot;
            MemoryPatcher::g_game_serial = g_vsh_patch_serial_snapshot;
            EmulatorState::GetInstance()->SetAutoPatchesLoadEnabled(g_vsh_auto_patches_snapshot);
            g_active_metadata_app_id.reset();
            Core::UpdateGuestTscMultiplier();
            metadata_restored = true;
        }
    }
    if (metadata_restored || fallback != 0) {
        NotifyWindowTitleChanged();
    }
}

void FinalizeExitedChildProcess(Core::Proc& proc) {
    if (proc.pid == Core::PrimaryProc().pid ||
        proc.resources_cleaned.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    proc.p_dynlib.SetSkipGuestHeapFree(true);
    ThrState::Instance()->CollectForProcess(&proc);
    CleanupProcessSemaphores(proc.pid);
    CleanupProcessEventFlags(proc.pid);
    CleanupProcessFiles(proc.pid);
    Libraries::Net::CleanupProcessNet(proc.pid);
    if (proc.parent_socket_fd >= 0) {
        posix_close(proc.parent_socket_fd);
        proc.parent_socket_fd = -1;
    }
    proc.p_dynlib.StopUnloadAll();
    if (proc.owns_download_mount) {
        auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
        mnt->Unmount(proc.sandbox_root + "/download0");
    }
    Core::Memory::Instance()->ReleaseProcessMemory(proc.pid);
}

void TerminateChildProcess(Core::Proc& proc, s32 exit_code, s32 term_sig) {
    if (proc.pid == Core::PrimaryProc().pid) {
        return;
    }
    if (proc.terminating.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    Core::WakeProcWaiters();
    WakeProcessIpmi(proc.pid);
    WakeProcessEqueues(proc.pid);
    WakeProcessSemaphores(proc.pid);
    WakeProcessEventFlags(proc.pid);
    WakeProcessFiles(proc.pid);
    if (proc.parent_socket_fd >= 0) {
        Libraries::Net::KernelAbort(proc.parent_socket_fd);
    }
    Libraries::AudioOut::WakeProcessAudioOut(proc.pid);
    Libraries::VideoOut::WakeProcessVideoOut(proc.pid);
    Libraries::Kernel::CleanupProcessAio(proc.pid);
    bool has_other_live_proc = false;
    if (proc.app_id != 0) {
        for (const auto& other : Core::ListProcs()) {
            if (other && other->pid != proc.pid && other->app_id == proc.app_id && !other->exited &&
                !other->terminating.load(std::memory_order_acquire)) {
                has_other_live_proc = true;
                break;
            }
        }
        if (!has_other_live_proc) {
            Libraries::SystemService::WakeProcessAppMessaging(proc.app_id);
        }
    }
    const bool self_exit = g_curhostthread != nullptr && g_curhostthread->owner_proc == &proc;
    TerminateProcessThreads(proc, self_exit);
    OnProcessExit(proc.pid, proc.app_id);
    Core::MarkProcExited(proc.pid, exit_code, term_sig);
    if (!self_exit) {
        FinalizeExitedChildProcess(proc);
    }
    NotifySysCoreProcessExit(proc.pid, proc.app_id, !has_other_live_proc);
}

s32 PS4_SYSV_ABI exit(s32 status) {
    auto& proc = Core::CurProc();
    if (proc.pid == Core::PrimaryProc().pid) {
        UNREACHABLE_MSG("Exiting with status code {}", status);
    }
    TerminateChildProcess(proc, status, 0);
    posix_pthread_exit(reinterpret_cast<void*>(static_cast<intptr_t>(status)));
    return 0;
}

s32 PS4_SYSV_ABI posix_waitpid(s32 pid, s32* status, s32 options) {
    s32 err = POSIX_ECHILD;
    const s32 rc = Core::ReapChildProc(Core::CurProc().pid, pid, options, status, &err);
    if (rc < 0) {
        *__Error() = err;
        return -1;
    }
    return rc;
}

s32 PS4_SYSV_ABI posix_wait(s32* status) {
    return posix_waitpid(-1, status, 0);
}

s32 PS4_SYSV_ABI posix_execve(const char* path, char* const argv[], char* const envp[]) {
    if (path == nullptr || argv == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const std::string target{path};
    return RunExecInProcess(target, CollectExecArgv(target, argv), CollectExecStrings(envp));
}

s32 PS4_SYSV_ABI posix_execv(const char* path, char* const argv[]) {
    return posix_execve(path, argv, nullptr);
}

s32 PS4_SYSV_ABI posix_execvp(const char* file, char* const argv[]) {
    if (file == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    std::string target{file};
    if (!target.contains('/') && !GuestExecutableExists(target)) {
        const std::string app_candidate = fmt::format("/app0/{}", target);
        if (GuestExecutableExists(app_candidate)) {
            target = app_candidate;
        }
    }
    return RunExecInProcess(target, CollectExecArgv(file, argv), {});
}

s32 PS4_SYSV_ABI posix_rfork_thread(s32 flags, void* stack, s32 PS4_SYSV_ABI (*func)(void*),
                                    void* arg) {
    constexpr u32 RfFdg = 1u << 2;
    constexpr u32 RfProc = 1u << 4;
    constexpr u32 RfMem = 1u << 5;
    constexpr u32 RfNowait = 1u << 6;
    constexpr u32 RfCfdg = 1u << 12;
    constexpr u32 RfThread = 1u << 13;
    constexpr u32 RfSigshare = 1u << 14;
    constexpr u32 RfLinuxThpn = 1u << 16;
    constexpr u32 RfStopped = 1u << 17;
    constexpr u32 RfHighPid = 1u << 18;
    constexpr u32 RfTsigZmb = 1u << 19;
    constexpr u32 RfTsigMask = 0xffu << 20;
    constexpr u32 RfProcdesc = 1u << 28;
    constexpr u32 RfPpwait = 1u << 31;
    constexpr u32 RfValidFlags = RfFdg | RfProc | RfMem | RfNowait | RfCfdg | RfThread |
                                 RfSigshare | RfLinuxThpn | RfStopped | RfHighPid | RfTsigZmb |
                                 RfTsigMask | RfProcdesc | RfPpwait;
    const u32 uflags = static_cast<u32>(flags);
    if (func == nullptr || (uflags & ~RfValidFlags) != 0 || (uflags & RfProc) == 0 ||
        (uflags & (RfFdg | RfCfdg)) == (RfFdg | RfCfdg)) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto& parent = Core::CurProc();
    EnsureCredsInitialized(parent);
    auto child =
        Core::CreateProc(parent.pid, parent.app_id, parent.process_type, parent.process_name,
                         /*is_primary_process=*/false);
    child->cusa_name = parent.cusa_name;
    child->sandbox_root = parent.sandbox_root;
    child->cwd = parent.cwd;
    child->umask = parent.umask;
    child->compiled_sdk_version = parent.compiled_sdk_version;
    child->uid = parent.uid;
    child->euid = parent.euid;
    child->suid = parent.suid;
    child->gid = parent.gid;
    child->egid = parent.egid;
    child->sgid = parent.sgid;
    child->pgid = parent.pgid;
    child->sid = parent.sid;
    child->groups = parent.groups;
    child->login_name = parent.login_name;
    child->cred_initialized = true;
    child->posix_actions = parent.posix_actions;
    child->sce_exception_handlers = parent.sce_exception_handlers;

    auto* trampoline_args = new RforkTrampolineArgs{child->pid, func, arg};
    PthreadAttrT attr{};
    posix_pthread_attr_init(&attr);
    posix_pthread_attr_setdetachstate(&attr, 1);

    PthreadT thread{};
    s32 err = 0;
    {
        Core::ScopedCurProc proc_scope{child.get()};
        const std::string thr_name = fmt::format("rfork{}", child->pid);
        err = CreatePthread(&thread, &attr, RforkTrampoline, trampoline_args, thr_name.c_str());
    }
    posix_pthread_attr_destroy(&attr);
    if (err != 0) {
        delete trampoline_args;
        Core::EraseProc(child->pid);
        *__Error() = err;
        return -1;
    }
    return child->pid;
}

constexpr s32 ORBIS_KERNEL_ERROR_MDBG_UNAVAILABLE = static_cast<s32>(0x8001ffff);

s32 PS4_SYSV_ABI sceKernelSetProcessName(const char* name) {
    if (name == nullptr) {
        return ORBIS_OK;
    }
    if (std::strlen(name) >= 32) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    Core::CurProc().process_name = name;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetProcessName(s32 pid, char* name) {
    if (pid >= 100000) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (name == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto proc =
        (pid == -1 || pid == 0) ? Core::FindProc(Core::CurProc().pid) : Core::FindProc(pid);
    if (!proc) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const size_t len = std::min<size_t>(proc->process_name.size(), 31);
    std::memcpy(name, proc->process_name.data(), len);
    name[len] = '\0';
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetThreadName(u32 tid, char* name) {
    return ORBIS_KERNEL_ERROR_ESRCH;
}

s32 PS4_SYSV_ABI sceKernelSetProcessProperty(const char* prop_name, u64 prop_data, size_t prop_size,
                                             u64 unk1, u64 unk2) {
    if (prop_name == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ORBIS_KERNEL_ERROR_MDBG_UNAVAILABLE;
}

s32 PS4_SYSV_ABI sceKernelSetProcessPropertyString(const char* prop_name, const char* prop_value) {
    if (prop_name == nullptr || prop_value == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return ORBIS_KERNEL_ERROR_MDBG_UNAVAILABLE;
}

namespace {
std::mutex g_budget_mutex;
std::unordered_map<s64, s32> g_budget_ptypes;
} // namespace

s32 PS4_SYSV_ABI sceKernelGetResourceLimit(s32 process_type, OrbisKernelResourceLimit* out_limits,
                                           s32* in_out_count) {
    if (out_limits == nullptr || in_out_count == nullptr || *in_out_count <= 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    constexpr std::array<u32, 11> ResourceTypes = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11};
    const s32 count = std::min<s32>(*in_out_count, static_cast<s32>(ResourceTypes.size()));
    for (s32 i = 0; i < count; ++i) {
        out_limits[i] = OrbisKernelResourceLimit{
            .type = ResourceTypes[static_cast<size_t>(i)],
            .flags = 0,
            .limit = 0x100000000ULL,
            .reserved = 0,
        };
    }
    *in_out_count = count;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelCreateBudget(s64* out_budget_id, const char* name, s32 process_type,
                                       u64 unk, s32 count, const OrbisKernelResourceLimit* limits) {
    if (out_budget_id == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    static std::atomic<s64> next_budget_id{1};
    const s64 id = next_budget_id.fetch_add(1, std::memory_order_relaxed);
    {
        std::scoped_lock lk{g_budget_mutex};
        g_budget_ptypes[id] = process_type;
    }
    *out_budget_id = id;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetBudget(s64* out_budget_id) {
    const auto& proc = Core::CurProc();
    if (proc.process_type != ORBIS_KERNEL_PROCESS_TYPE_SYSTEM && !proc.p_dynlib.is_system_proc) {
        return ORBIS_KERNEL_ERROR_ENOSYS;
    }
    if (out_budget_id == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *out_budget_id = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelDeleteBudget(s64 budget_id) {
    std::scoped_lock lk{g_budget_mutex};
    g_budget_ptypes.erase(budget_id);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGetProcessTypeOfBudget(s64 budget_id) {
    if (budget_id <= 0) {
        return Core::CurProc().process_type;
    }
    std::scoped_lock lk{g_budget_mutex};
    const auto it = g_budget_ptypes.find(budget_id);
    return it != g_budget_ptypes.end() ? it->second : ORBIS_KERNEL_ERROR_ESRCH;
}

s32 PS4_SYSV_ABI sceKernelCheckDipsw(u32 index) {
    if (index > 0xffff) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Core::Devices::DipswDevice::CheckBit(static_cast<u16>(index));
}

s32 PS4_SYSV_ABI sceKernelIsDevelopmentMode() {
    return Core::Devices::DipswDevice::CheckBit(0) > 0 ? 1 : 0;
}

s32 PS4_SYSV_ABI sceKernelIsAssistMode() {
    if (Core::Devices::DipswDevice::CheckBit(2) > 0) {
        return 1;
    }
    return Core::FileSys::ConsumeVirtualPkgVerifyAllowance() ? 1 : 0;
}

s32 PS4_SYSV_ABI posix_wait3(s32* status, s32 options, void* rusage) {
    return posix_wait4(-1, status, options, rusage);
}

s32 PS4_SYSV_ABI posix_wait4(s32 pid, s32* status, s32 options, void* rusage) {
    const s32 rc = posix_waitpid(pid, status, options);
    if (rc >= 0 && rusage != nullptr) {
        std::memset(rusage, 0, sizeof(OrbisKernelRusage));
    }
    return rc;
}

s32 PS4_SYSV_ABI posix_kill(s32 pid, s32 sig) {
    if (sig < 0 || sig > 128) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto& cur = Core::CurProc();
    EnsureCredsInitialized(cur);

    std::vector<std::shared_ptr<Core::Proc>> targets;
    if (pid > 0) {
        if (auto found = Core::FindProc(pid)) {
            targets.push_back(std::move(found));
        }
    } else if (pid == 0 || pid < -1) {
        const s32 target_pgid = pid == 0 ? cur.pgid : -pid;
        for (const auto& proc : Core::ListProcs()) {
            if (!proc || proc->exited) {
                continue;
            }
            const s32 proc_pgid = proc->pgid != 0 ? proc->pgid : proc->pid;
            if (proc_pgid == target_pgid) {
                targets.push_back(proc);
            }
        }
    } else {
        for (const auto& proc : Core::ListProcs()) {
            if (!proc || proc->exited || proc->pid == Core::PrimaryProc().pid ||
                proc->pid == cur.pid) {
                continue;
            }
            targets.push_back(proc);
        }
    }

    if (targets.empty()) {
        *__Error() = POSIX_ESRCH;
        return -1;
    }
    if (sig == 0) {
        return 0;
    }

    const auto is_default_fatal = [](s32 signo) {
        switch (signo) {
        case 1:  // SIGHUP
        case 2:  // SIGINT
        case 3:  // SIGQUIT
        case 4:  // SIGILL
        case 6:  // SIGABRT
        case 8:  // SIGFPE
        case 9:  // SIGKILL
        case 11: // SIGSEGV
        case 13: // SIGPIPE
        case 14: // SIGALRM
        case 15: // SIGTERM
            return true;
        default:
            return false;
        }
    };

    for (const auto& target : targets) {
        if (target->exited) {
            continue;
        }
        const uintptr_t handler =
            reinterpret_cast<uintptr_t>(target->posix_actions[sig - 1].__sigaction_handler.handler);
        const bool ignored = (sig != 9 && handler == 1);
        if (ignored) {
            continue;
        }
        if ((sig == 9 || (handler == 0 && is_default_fatal(sig))) &&
            target->pid != Core::PrimaryProc().pid) {
            TerminateChildProcess(*target, 0, sig);
            continue;
        }
        auto* thread_state = ThrState::Instance();
        Pthread* target_td = (target->pid == cur.pid) ? g_curthread : nullptr;
        if (target_td == nullptr) {
            std::scoped_lock lk{thread_state->thread_list_lock};
            for (Pthread* td : thread_state->threads) {
                if (td != nullptr && td->GetHostContext() != nullptr &&
                    td->GetHostContext()->owner_proc == target.get()) {
                    target_td = td;
                    break;
                }
            }
        }
        if (target_td != nullptr) {
            target_td->QueueSignal(sig);
            if (!target_td->IsSignalBlocked(sig)) {
                target_td->WakeForSignal();
            }
        }
    }
    return 0;
}

u32 PS4_SYSV_ABI posix_geteuid() {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    return proc.euid;
}

u32 PS4_SYSV_ABI posix_getgid() {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    return proc.gid;
}

u32 PS4_SYSV_ABI posix_getegid() {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    return proc.egid;
}

s32 PS4_SYSV_ABI posix_setuid(u32 uid) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    if (proc.euid != 0 && uid != proc.uid && uid != proc.euid && uid != proc.suid) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (proc.euid == 0) {
        proc.uid = proc.euid = proc.suid = uid;
    } else {
        proc.euid = uid;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_seteuid(u32 euid) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    if (proc.euid != 0 && euid != proc.uid && euid != proc.euid && euid != proc.suid) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    proc.euid = euid;
    return 0;
}

s32 PS4_SYSV_ABI posix_setreuid(u32 ruid, u32 euid) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    constexpr u32 NoChange = static_cast<u32>(-1);
    const u32 new_ruid = ruid == NoChange ? proc.uid : ruid;
    const u32 new_euid = euid == NoChange ? proc.euid : euid;
    if (proc.euid != 0 &&
        ((ruid != NoChange && ruid != proc.uid && ruid != proc.euid) ||
         (euid != NoChange && euid != proc.uid && euid != proc.euid && euid != proc.suid))) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (ruid != NoChange || new_euid != proc.uid) {
        proc.suid = new_euid;
    }
    proc.uid = new_ruid;
    proc.euid = new_euid;
    return 0;
}

s32 PS4_SYSV_ABI posix_setegid(u32 egid) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    if (proc.euid != 0 && egid != proc.gid && egid != proc.egid && egid != proc.sgid) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    proc.egid = egid;
    return 0;
}

s32 PS4_SYSV_ABI posix_setregid(u32 rgid, u32 egid) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    constexpr u32 NoChange = static_cast<u32>(-1);
    const u32 new_rgid = rgid == NoChange ? proc.gid : rgid;
    const u32 new_egid = egid == NoChange ? proc.egid : egid;
    if (proc.euid != 0 &&
        ((rgid != NoChange && rgid != proc.gid && rgid != proc.egid) ||
         (egid != NoChange && egid != proc.gid && egid != proc.egid && egid != proc.sgid))) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (rgid != NoChange || new_egid != proc.gid) {
        proc.sgid = new_egid;
    }
    proc.gid = new_rgid;
    proc.egid = new_egid;
    return 0;
}

s32 PS4_SYSV_ABI posix_getgroups(u32 gidsetsize, u32* gidset) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    const u32 count = static_cast<u32>(proc.groups.size());
    if (gidsetsize == 0) {
        return static_cast<s32>(count);
    }
    if (gidsetsize < count) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (gidset == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    std::memcpy(gidset, proc.groups.data(), proc.groups.size() * sizeof(u32));
    return static_cast<s32>(count);
}

s32 PS4_SYSV_ABI posix_setgroups(s32 gidsetsize, const u32* gidset) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    if (proc.euid != 0) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (gidsetsize < 0 || gidsetsize > 1024) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (gidsetsize > 0 && gidset == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    proc.groups.assign(gidset, gidset + gidsetsize);
    return 0;
}

s32 PS4_SYSV_ABI posix_getlogin(char* namebuf, u32 namelen) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    if (namebuf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (namelen == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const size_t copy_len = std::min<size_t>(proc.login_name.size(), namelen - 1);
    std::memcpy(namebuf, proc.login_name.data(), copy_len);
    namebuf[copy_len] = '\0';
    return 0;
}

static const char* PS4_SYSV_ABI posix_getlogin_str() {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    return proc.login_name.empty() ? nullptr : proc.login_name.c_str();
}

s32 PS4_SYSV_ABI posix_getlogin_r(char* namebuf, s32 namelen) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    const s32 needed = static_cast<s32>(proc.login_name.size()) + 1;
    if (namelen < needed) {
        return POSIX_ERANGE;
    }
    if (namebuf == nullptr) {
        return POSIX_EFAULT;
    }
    std::memcpy(namebuf, proc.login_name.c_str(), static_cast<size_t>(needed));
    return 0;
}

s32 PS4_SYSV_ABI posix_setlogin(const char* namebuf) {
    auto& proc = Core::CurProc();
    EnsureCredsInitialized(proc);
    if (proc.euid != 0) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (namebuf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    constexpr size_t MaxLogName = 17; // FreeBSD MAXLOGNAME including NUL
    const auto* end = std::memchr(namebuf, '\0', MaxLogName);
    if (end == nullptr) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const size_t len = static_cast<const char*>(end) - namebuf;
    proc.login_name.assign(namebuf, len);
    return 0;
}

s32 PS4_SYSV_ABI posix_setpgid(s32 pid, s32 pgid) {
    if (pgid < 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const auto found = (pid == 0 || pid == Core::CurProc().pid) ? nullptr : Core::FindProc(pid);
    auto* target = (pid == 0 || pid == Core::CurProc().pid)
                       ? &Core::CurProc()
                       : ((found && !found->exited) ? found.get() : nullptr);
    if (target == nullptr) {
        *__Error() = POSIX_ESRCH;
        return -1;
    }
    EnsureCredsInitialized(*target);
    target->pgid = pgid == 0 ? target->pid : pgid;
    return 0;
}

s32 PS4_SYSV_ABI posix_getsid(s32 pid) {
    const auto found = (pid == 0 || pid == Core::CurProc().pid) ? nullptr : Core::FindProc(pid);
    auto* target = (pid == 0 || pid == Core::CurProc().pid)
                       ? &Core::CurProc()
                       : ((found && !found->exited) ? found.get() : nullptr);
    if (target == nullptr) {
        *__Error() = POSIX_ESRCH;
        return -1;
    }
    EnsureCredsInitialized(*target);
    return target->sid;
}

s32 PS4_SYSV_ABI posix_getpriority(s32 which, s32 who) {
    constexpr s32 PrioProcess = 0;
    constexpr s32 PrioPgrp = 1;
    constexpr s32 PrioUser = 2;
    if (which != PrioProcess && which != PrioPgrp && which != PrioUser) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const auto found = (which != PrioProcess || who == 0 || who == Core::CurProc().pid)
                           ? nullptr
                           : Core::FindProc(who);
    auto* target = (which != PrioProcess || who == 0 || who == Core::CurProc().pid)
                       ? &Core::CurProc()
                       : ((found && !found->exited) ? found.get() : nullptr);
    if (target == nullptr) {
        *__Error() = POSIX_ESRCH;
        return -1;
    }
    EnsureCredsInitialized(*target);
    return target->nice_prio;
}

s32 PS4_SYSV_ABI posix_setpriority(s32 which, s32 who, s32 prio) {
    constexpr s32 PrioProcess = 0;
    constexpr s32 PrioPgrp = 1;
    constexpr s32 PrioUser = 2;
    if (which != PrioProcess && which != PrioPgrp && which != PrioUser) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const auto found = (which != PrioProcess || who == 0 || who == Core::CurProc().pid)
                           ? nullptr
                           : Core::FindProc(who);
    auto* target = (which != PrioProcess || who == 0 || who == Core::CurProc().pid)
                       ? &Core::CurProc()
                       : ((found && !found->exited) ? found.get() : nullptr);
    if (target == nullptr) {
        *__Error() = POSIX_ESRCH;
        return -1;
    }
    EnsureCredsInitialized(*target);
    const s32 clamped = std::clamp(prio, -20, 20);
    if (Core::CurProc().euid != 0 && clamped < target->nice_prio) {
        *__Error() = POSIX_EACCES;
        return -1;
    }
    target->nice_prio = clamped;
    return 0;
}

void RegisterProcess(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&s_dummy_guest_environ>("+2thxYZ4syk");
    lib.Export<&s_dummy_guest_progname>("djxxOmW6-aw");
    lib.Export<&sceKernelSetProcessName>("8UVYwy0F2Hk");
    lib.Export<&sceKernelGetProcessName>("fUJRLEbJOuQ");
    lib.Export<&sceKernelGetThreadName>("4vkZwDJbMx0");
    lib.Export<&sceKernelSetProcessProperty>("-W4xI5aVI8w");
    lib.Export<&sceKernelSetProcessPropertyString>("U5HG6wD4smU");
    lib.Export<&sceKernelGetResourceLimit>("S2-4Sh3qnm8");
    lib.Export<&sceKernelCreateBudget>("BVafm-M0GNw");
    lib.Export<&sceKernelGetBudget>("OX9wtyjVAJY");
    lib.Export<&sceKernelDeleteBudget>("vs+KPSoE7AM");
    lib.Export<&sceKernelIsInSandbox>("xeu-pV8wkKs");
    lib.Export<&sceKernelGetCompiledSdkVersion>("WB66evu8bsU");
    lib.Export<&sceKernelGetCompiledSdkVersionByPid>("8BrtU9maWG4");
    lib.Export<&sceKernelGetCompiledSdkVersionByPath>("jgYD8N1DILg");
    lib.Export<&sceKernelInternalMemoryGetModuleSegmentInfo>("-YTW+qXc3CQ");
    lib.Export<&sceKernelIsNeoMode>("WslcK1FQcGI");
    lib.Export<&sceKernelHasNeoMode>("rNRtm1uioyY");
    lib.Export<&sceKernelIsAuthenticNeo>("cbn9Di01j0k");
    lib.Export<&sceKernelSwitchToNeoMode>("+DVcq4YF6Xg");
    lib.Export<&sceKernelIsDevkit>("QNjGUdj1HPM");
    lib.Export<&sceKernelIsProspero>("mpxAdqW7dKY");
    lib.Export<&sceKernelIsCEX>("8aCOCGoRkUI");
    lib.Export<&sceKernelGetMainSocId>("0vTn5IDMU9A");
    lib.Export<&sceKernelGetCpumode>("VOx8NGmHXTs");
    lib.Export<&sceKernelGetCurrentCpu>("g0VTBxfJyu0");
    lib.Export<&sceKernelGetProcParam>("959qrazPIrg");
    lib.Export<&sceKernelLoadStartModule>("wzvqT4UqKX8");
    lib.Export<&sceKernelLoadStartModuleInternalForMono>("Y1nEpkCieOY");
    lib.Export<&sceKernelLoadStartModuleForSysmodule>("Gg3+yWL6DWU");
    lib.Export<&SysDynlibLoadPrx>("nZHk+lpqwVQ");
    lib.Export<&SysDynlibUnloadPrx>("GQli4UAXTfQ");
    lib.Export<&SysDynlibGetObjMember>("6eh9QGpaRWw");
    lib.Export<&_sceKernelSetThreadAtexitCount>("pB-yGZ2nQ9o");
    lib.Export<&_sceKernelSetThreadAtexitReport>("WhCc1w3EhSI");
    lib.Export<&_sceKernelRtldThreadAtexitIncrement>("Tz4RNUCBbGI");
    lib.Export<&_sceKernelRtldThreadAtexitDecrement>("8OnWXlgQlvo");
    lib.Export<&sceKernelStopUnloadModule>("QKd0qM58Qes");
    lib.Export<&sceKernelDlsym>("LwG8g3niqwA");
    lib.Export<&sceKernelGetModuleInfoForUnwind>("RpQJJVKTiFM");
    lib.Export<&sceKernelGetModuleInfoFromAddr>("f7KBOafysXo");
    lib.Export<&sceKernelGetModuleInfo>("kUpgrXIrz7Q");
    lib.Export<&sceKernelGetModuleInfo2>("QgsKEUfkqMA");
    lib.Export<&sceKernelGetModuleInfoInternal>("HZO7xOos4xc");
    lib.Export<&__elf_phdr_match_addr>("Fjc4-n1+y2g");
    lib.Export<&sceKernelGetModuleList>("IuxnUuXk6Bg");
    lib.Export<&sceKernelGetModuleListInternal>("u+mlUkWpU3Y");
    lib.Export<&sceKernelGetModuleList2>("ZzzC3ZGVAkc");
    lib.Export<&sceKernelGetExecutableModuleHandle>("wJABa1X4+ec");
    lib.Export<&__sys_get_proc_type_info>("nG-FYqFutUo");
    lib.Export<&getargc>("iKJMWrAumPE");
    lib.Export<&getargv>("FJmglmTMdr4");
    lib.Export<&posix_getuid>("kg4x8Prhfxw");
    lib.Export<&posix_getlogin_str>("AfMxh2e9V3Q");
    lib.Export<&posix_getlogin_r>("78FiHequa9U");
    lib.Export<&exit>("6Z83sYWFlA8");
    lib.Export<&posix_waitpid>("dTnYqqLIQ6c");
    lib.Export<&posix_wait>("ldVb3lc75PE");
    lib.Export<&posix_wait3>("NKF4F8SQyx4");
    lib.Export<&posix_wait4>("UFKprwxNhT8");
    lib.Export<&posix_wait4>("RFlsu7nfopM");
    lib.Export<&posix_execve>("kdguLiAheLI");
    lib.Export<&posix_execve>("-3nj+K1elI0");
    lib.Export<&posix_execv>("KaK52lYTBIs");
    lib.Export<&posix_execvp>("0NJDcQ2B8vE");
    lib.Export<&posix_rfork_thread>("bSDxEpGzmUE");

    auto& lib_psmkit = module.AddLibrary("libkernel_psmkit", 1, "libkernel");
    lib_psmkit.Export<&sceKernelSetProcessProperty>("-W4xI5aVI8w");
    lib_psmkit.Export<&sceKernelGetModuleInfoFromAddr>("f7KBOafysXo");

    auto& lib_cpumode_platform = module.AddLibrary("libkernel_cpumode_platform", 1, "libkernel");
    lib_cpumode_platform.Export<&sceKernelIsProspero>("mpxAdqW7dKY");

    auto& lib_module_info = module.AddLibrary("libkernel_module_info", 1, "libkernel");
    lib_module_info.Export<&sceKernelGetModuleInfo2>("QgsKEUfkqMA");
    lib_module_info.Export<&sceKernelGetModuleList2>("ZzzC3ZGVAkc");

    auto& lib_module_load_check = module.AddLibrary("libkernel_module_load_check", 1, "libkernel");
    lib_module_load_check.Export<&sceKernelIsModuleLoaded>("21+rb7xOlJk");

    auto& lib_jvm = module.AddLibrary("libkernel_jvm", 1, "libkernel");
    lib_jvm.Export<&posix_kill>("W0xkN0+ZkCE");
    lib_jvm.Export<&sceKernelGetExecutableModuleHandle>("wJABa1X4+ec");
}

void RegisterDipsw(HleModuleDefinition& module) {
    auto& lib_dipsw = module.AddLibrary("libSceDipsw", 1, "libSceDipsw");
    lib_dipsw.Export<&sceKernelCheckDipsw>("JSNgID8Bupk");
    lib_dipsw.Export<&sceKernelIsDevelopmentMode>("UtO0OHMCgmI");
    lib_dipsw.Export<&sceKernelIsAssistMode>("PKg59uLpHNI");
}

void RegisterSysCore(HleModuleDefinition& module) {
    auto& lib_syscore = module.AddLibrary("libSceSysCore", 1, "libSceSysCore");
    lib_syscore.Export<&sceApplicationSetApplicationFocus>("S5pL+zLvJPI");
    lib_syscore.Export<&sceApplicationSetControllerFocus>("bn3xT3DX1o8");
}

} // namespace Libraries::Kernel

namespace Core {

s32 IsGuestNeoMode() {
    auto* proc = TryCurProc();
    if (proc != nullptr) {
        if (proc->neo_mode == -1) {
            const bool supports_neo =
                proc->has_psf_metadata
                    ? proc->psf_attributes.support_neo_mode.Value() != 0
                    : Common::ElfInfo::Instance().GetPSFAttributes().support_neo_mode.Value() != 0;
            proc->neo_mode = (EmulatorSettings.IsNeo() && supports_neo) ? 1 : 0;
        }
        return proc->neo_mode;
    }
    const bool supports_neo =
        Common::ElfInfo::Instance().GetPSFAttributes().support_neo_mode.Value() != 0;
    return (EmulatorSettings.IsNeo() && supports_neo) ? 1 : 0;
}

s32 GetGuestCompiledSdkVersion() {
    const auto* proc = TryCurProc();
    if (proc != nullptr) {
        if (proc->compiled_sdk_version != 0) {
            return static_cast<s32>(proc->compiled_sdk_version);
        }
        if (proc->p_dynlib.libprogram) {
            return static_cast<s32>(proc->p_dynlib.sdk_version);
        }
    }
    return Common::ElfInfo::Instance().CompiledSdkVer();
}

} // namespace Core
