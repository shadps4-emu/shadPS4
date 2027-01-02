// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
#include <span>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <fmt/core.h>
#include <fmt/xchar.h>
#include <hwinfo/hwinfo.h>

#include "common/assert.h"
#include "common/debug.h"
#include "common/logging/log.h"
#include "common/string_util.h"
#include "common/thread.h"
#include "core/emulator_settings.h"
#include "core/ipc/ipc.h"
#ifdef ENABLE_DISCORD_RPC
#include "common/discord_rpc_handler.h"
#endif
#include "common/elf_info.h"
#include "common/memory_patcher.h"
#include "common/ntapi.h"
#include "common/path_util.h"
#include "common/polyfill_thread.h"
#include "common/scm_rev.h"
#include "common/singleton.h"
#include "core/cpu_patches.h" // Windows static guest red-zone protection
#include "core/debug_state.h"
#include "core/debugger.h"
#include "core/devtools/widget/module_list.h"
#include "core/emulator_settings.h"
#include "core/emulator_state.h"
#include "core/file_format/psf.h"
#include "core/file_format/rif.h"
#include "core/file_format/trp.h"
#include "core/file_sys/fs.h"
#include "core/kernel/exec.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/kernel/self.h"
#include "core/kernel/self_patches.h"
#include "core/libraries/app_content/app_content.h"
#include "core/libraries/ime/ime.h"
#include "core/libraries/kernel/ipmi.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/net/net_discovery.h"
#include "core/libraries/network/http_host_overrides.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_trophy.h"
#include "core/libraries/save_data/save_backup.h"
#include "core/user_settings.h"
#include "core/vsh.h"
#include "emulator.h"
#include "video_core/cache_storage.h"
#include "video_core/renderdoc.h"

#ifdef _WIN32
#include <WinSock2.h>
#endif

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#include <core/file_format/npbind.h>

Frontend::WindowSDL* g_window = nullptr;

namespace Libraries::Kernel {}

namespace Core {

std::mutex exit_mutex{};

static std::string BuildWindowTitle(std::string_view id, std::string_view title,
                                    std::string_view app_version) {
    const bool has_metadata = !id.empty() || !title.empty() || !app_version.empty();
    const std::string game_title =
        has_metadata ? fmt::format(" | {} - {} <{}>", id, title, app_version) : std::string{};
    const std::string remote_url(Common::g_scm_remote_url);
    const std::string remote_host = Common::GetRemoteNameFromLink();
    if (Common::g_is_release) {
        if (remote_host == "shadps4-emu" || remote_url.empty()) {
            return fmt::format("shadPS4 v{}{}", Common::g_version, game_title);
        }
        return fmt::format("shadPS4 {}/v{}{}", remote_host, Common::g_version, game_title);
    }
    if (remote_host == "shadps4-emu" || remote_url.empty()) {
        return fmt::format("shadPS4 v{} {} {}{}", Common::g_version, Common::g_scm_branch,
                           Common::g_scm_desc, game_title);
    }
    return fmt::format("shadPS4 v{} {}/{} {}{}", Common::g_version, remote_host,
                       Common::g_scm_branch, Common::g_scm_desc, game_title);
}

namespace {

struct GuestProcessStart {
    Proc* proc;
    ExecveImage image;
};

#ifdef WIN32
DWORD RunGuestProcess(void* arg) {
#else
void* RunGuestProcess(void* arg) {
#endif
    std::unique_ptr<GuestProcessStart> start{static_cast<GuestProcessStart*>(arg)};
    Proc& proc = *start->proc;
    const ExecveImage image = start->image;
    start.reset();
    SetCurProc(&proc);
    auto& dl = proc.p_dynlib;
    Common::SetCurrentThreadName("Game:Main");
    DebugState.AddCurrentThreadToGuestList();

#ifndef _WIN32
    sigset_t emptyset;
    sigemptyset(&emptyset);
    pthread_sigmask(SIG_SETMASK, &emptyset, nullptr);
#endif

    if (proc.pid == PrimaryProc().pid) {
        if (auto& ipc = IPC::Instance()) {
            ipc.WaitForStart();
        }
    }
    if (dl.libkernel && dl.libkernel->is_hle) {
        ASSERT_MSG(dl.libkernel->hle_process_entry,
                   "The HLE libkernel has no process-entry implementation");
        dl.libkernel->hle_process_entry(image.stack.stack_base);
        UNREACHABLE_MSG("HLE libkernel process entry returned without entering the eboot");
    }

    ASSERT_MSG(image.initial_entry_addr != 0, "Exec has no initial entry address");
    if (Libraries::Kernel::g_curthread == nullptr) {
        Libraries::Kernel::InitializePrimaryThread(proc.main_thread, proc.initial_stack_start,
                                                   proc.initial_stack_size);
    }
    RunMainEntry(image.initial_entry_addr, image.stack.stack_base);
}

} // namespace
Emulator::Emulator() {
    // Initialize NT API functions, set high priority and disable WER
#ifdef _WIN32
    Common::NtApi::Initialize();
    SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
    SetErrorMode(SetErrorMode(0) | SEM_NOGPFAULTERRORBOX);
    // need to init this in order for winsock2 to work
    WORD versionWanted = MAKEWORD(2, 2);
    WSADATA wsaData;
    WSAStartup(versionWanted, &wsaData);
#endif
    std::at_quick_exit([]() { Common::Singleton<Core::Emulator>::Instance()->Shutdown(); });
}

Emulator::~Emulator() {}

void Emulator::Shutdown() {
    static bool exit_done = false;
    static thread_local bool in_shutdown = false;
    if (in_shutdown) {
        return;
    }
    in_shutdown = true;
    std::scoped_lock l{exit_mutex};
    if (exit_done) {
        return;
    }
    Libraries::Ime::SaveImeKeyboardPreference();
    Common::Log::Flush();
    Libraries::SaveData::Backup::StopThread();
    Storage::DataBase::Instance().Close();
    play_time_thread.request_stop();
    if (play_time_thread.joinable()) {
        play_time_thread.join();
    }
    const auto* elf_info = Common::Singleton<Common::ElfInfo>::Instance();
    if (elf_info->initialized) {
        UpdatePlayTime(elf_info->GameSerial());
    }
    if (controllers) {
        controllers->ResetLightbarColors();
        // need to give SDL time to do this before the runtime exits
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    exit_done = true;
}

s32 ReadCompiledSdkVersion(const std::string& guest_or_host_path) {
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::unique_ptr<Core::FileSys::IFile> handle;
    if (!guest_or_host_path.empty() && guest_or_host_path.front() == '/') {
        handle = mnt->Open(guest_or_host_path, /*writable=*/false);
    }

    Core::Loader::Elf elf;
    if (handle) {
        elf.Open(std::move(handle));
    } else {
        elf.Open(std::filesystem::path{guest_or_host_path});
    }

    if (!elf.IsElfFile()) {
        return 0;
    }
    const auto elf_pheader = elf.GetProgramHeader();
    auto i_procparam = std::find_if(elf_pheader.begin(), elf_pheader.end(), [](const auto& entry) {
        return entry.p_type == PT_SCE_PROCPARAM;
    });

    if (i_procparam != elf_pheader.end()) {
        Core::OrbisProcParam param{};
        if (!elf.TryLoadSegment(u64(&param), i_procparam->p_offset,
                                std::min<u64>(i_procparam->p_filesz, sizeof(param)))) {
            return 0;
        }
        return param.sdk_version;
    }
    return 0;
}

std::map<s32, std::string> ExtractTrophies(std::string_view npbind_guest,
                                           std::string_view trophy_dir_guest,
                                           std::vector<std::string>* out_np_comm_ids) {
    std::map<s32, std::string> trophy_index_map{};

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();

    NPBindFile npbind;
    const auto npbind_bytes = mnt->ReadFile(npbind_guest);
    if (!npbind_bytes || !npbind.Load(std::span<const u8>{*npbind_bytes})) {
        LOG_WARNING(Common_Filesystem, "Failed to load npbind.dat file");
        return trophy_index_map;
    }

    auto np_comm_ids = npbind.GetNpCommIds();
    if (np_comm_ids.empty()) {
        LOG_WARNING(Common_Filesystem, "No NPCommIDs in npbind.dat");
        return trophy_index_map;
    }
    if (out_np_comm_ids != nullptr) {
        *out_np_comm_ids = np_comm_ids;
    } else {
        auto& game_info = Common::ElfInfo::Instance();
        game_info.SetNpCommIds(np_comm_ids);
    }

    if (!mnt->IsDirectory(trophy_dir_guest)) {
        LOG_WARNING(Common_Filesystem, "Game does not contain a trophy directory");
        return trophy_index_map;
    }

    auto dir = mnt->OpenDir(trophy_dir_guest);
    if (!dir) {
        return trophy_index_map;
    }

    const std::string pattern = "trophy";
    Core::FileSys::DirEntry entry;
    while (dir->Next(entry)) {
        if (entry.is_directory) {
            continue;
        }
        // Extension check: match TROPHY00.TRP as well as trophy00.trp.
        const std::string name_lower = Common::ToLower(entry.name);
        if (!name_lower.ends_with(".trp")) {
            continue;
        }
        const std::string stem = name_lower.substr(0, name_lower.size() - 4);
        if (!stem.starts_with(pattern)) {
            continue;
        }

        // Extract the number part
        const std::string num_str = stem.substr(pattern.length());
        s32 trophy_index;
        try {
            trophy_index = std::stoi(num_str);
        } catch (...) {
            continue;
        }

        if (static_cast<s32>(np_comm_ids.size()) <= trophy_index) {
            LOG_WARNING(Common_Filesystem, "Trophy index {} does not have a corresponding NPCommId",
                        trophy_index);
            continue;
        }

        const std::string np_comm_id = np_comm_ids[trophy_index];
        trophy_index_map[trophy_index] = np_comm_id;
        LOG_DEBUG(Loader, "Mapped trophy index {} to NPCommID: {}", trophy_index, np_comm_id);

        // Extract the actual trophies if they're not extracted yet.
        const auto& trophy_output_dir =
            Common::FS::GetUserPath(Common::FS::PathType::TrophyDir) / np_comm_id;
        if (!std::filesystem::exists(trophy_output_dir)) {
            const std::string entry_guest = std::string(trophy_dir_guest) + "/" + entry.name;
            std::filesystem::path trp_source;
            std::filesystem::path temp_extract;
            if (auto handle = mnt->Open(entry_guest, /*writable=*/false)) {
                if (auto host = handle->GetHostPath(); host.has_value()) {
                    trp_source = *host;
                } else {
                    // Archive-backed: dump bytes to a temp file for TRP.
                    if (auto bytes = mnt->ReadFile(entry_guest)) {
                        temp_extract = std::filesystem::temp_directory_path() /
                                       (np_comm_id + "_" + entry.name);
                        Common::FS::IOFile out(temp_extract, Common::FS::FileAccessMode::Create);
                        out.WriteRaw<u8>(bytes->data(), bytes->size());
                        out.Close();
                        trp_source = temp_extract;
                    }
                }
            }
            if (trp_source.empty()) {
                LOG_ERROR(Loader, "Couldn't read trophy file {}", entry.name);
                continue;
            }
            TRP trp;
            bool ok = trp.Extract(trp_source, np_comm_id, trophy_output_dir);
            if (!ok) {
                // if it's an update and doesn't contain trophies fallback to base
                const auto base_source = mnt->GetHostPath(
                    entry_guest, nullptr, Core::FileSys::MntPoints::HostPathType::Base);
                if (!base_source.empty() && base_source != trp_source &&
                    std::filesystem::is_regular_file(base_source)) {
                    LOG_WARNING(Loader, "Retrying trophy extraction with base game file {}",
                                base_source.string());
                    ok = trp.Extract(base_source, np_comm_id, trophy_output_dir);
                }
            }
            if (!temp_extract.empty()) {
                std::error_code ec;
                std::filesystem::remove(temp_extract, ec);
            }
            if (!ok) {
                LOG_ERROR(Loader, "Couldn't extract trophy file {}", entry.name);
                continue;
            }
        }

        // Move extracted trophy contents into each user's folder
        for (User user : UserSettings.GetUserManager().GetValidUsers()) {
            auto const user_trophy_file = EmulatorSettings.GetHomeDir() /
                                          std::to_string(user.user_id) / "trophy" /
                                          (np_comm_id + ".xml");
            if (!std::filesystem::exists(user_trophy_file)) {
                auto temp = user_trophy_file.parent_path();
                std::filesystem::create_directories(temp);
                std::error_code ec;
                const auto tropconf = trophy_output_dir / "Xml" / "TROPCONF.XML";
                std::filesystem::copy_file(tropconf, user_trophy_file, ec);
                if (ec) {
                    LOG_ERROR(Loader, "Failed to copy {} to {}: {}", tropconf.string(),
                              user_trophy_file.string(), ec.message());
                }
            }
        }
    }

    if (trophy_index_map.empty()) {
        LOG_WARNING(Common_Filesystem, "No usable trophy files found in {}", trophy_dir_guest);
    }

    return trophy_index_map;
}

void Emulator::Run(std::filesystem::path file, std::vector<std::string> args,
                   std::optional<std::filesystem::path> p_game_folder,
                   std::vector<std::pair<std::filesystem::path, std::string>> mounts,
                   std::vector<std::string> const& env_vars, bool append_log) {
    Common::SetCurrentThreadName("shadPS4:Main");
    if (waitForDebuggerBeforeRun) {
        Debugger::WaitForDebuggerAttach();
    }

    bool use_default_executable = false;
    if (std::filesystem::is_directory(file)) {
        use_default_executable = true;
        file /= "eboot.bin";
    }

    std::filesystem::path game_folder;

    // Archive detection.
    std::filesystem::path archive_path;
    std::filesystem::path archive_inner;
    {
        std::filesystem::path accum;
        bool found = false;
        for (const auto& comp : file) {
            if (!found) {
                accum /= comp;
                if (comp.extension() == ".zar") {
                    found = true;
                    archive_path = accum;
                }
            } else {
                archive_inner /= comp;
            }
        }
        // Only treat it as an archive if the .zar element is a real file.
        if (found && !std::filesystem::is_regular_file(archive_path)) {
            found = false;
        }
        if (found && archive_inner.empty()) {
            use_default_executable = true;
            archive_inner = "eboot.bin";
        }
    }
    const bool from_archive = !archive_path.empty();

    const auto rebase_to_base_game = [](std::filesystem::path& folder) {
        if (const auto base = FileSys::BaseGameFromOverlay(folder)) {
            if (const auto resolved = FileSys::ResolveGameRoot(*base)) {
                LOG_INFO(Loader, "Launched from overlay {}, using base game {} as /app0",
                         folder.string(), resolved->string());
                folder = *resolved;
            } else {
                LOG_WARNING(Loader, "Launched from overlay {} but no base game was found",
                            folder.string());
            }
        }
    };

    const auto resolve_relative_path = [](const std::filesystem::path& path,
                                          const std::filesystem::path& base) {
        // WinFSP-backed mounts can reject canonical path queries while normal reads still work.
        std::error_code relative_error;
        auto relative_path = std::filesystem::relative(path, base, relative_error);
        if (relative_error) {
            LOG_WARNING(Common_Filesystem,
                        "Failed to canonicalize executable path {} relative to {}: {}. Falling "
                        "back to lexical path resolution.",
                        Common::FS::PathToUTF8String(path), Common::FS::PathToUTF8String(base),
                        relative_error.message());

            relative_path = path.lexically_relative(base);
        }
        return relative_path;
    };

    std::filesystem::path eboot_name;
    if (from_archive) {
        game_folder = archive_path;
        file = archive_path / archive_inner;
        eboot_name = archive_inner;
        rebase_to_base_game(game_folder);
    } else {
        if (p_game_folder.has_value()) {
            game_folder = p_game_folder.value();
            // For executables launched from an update, we need to use the update path as the root
            std::filesystem::path relative_root = game_folder;
            for (auto dir = file.parent_path(); dir.has_relative_path(); dir = dir.parent_path()) {
                const auto overlay_base = FileSys::BaseGameFromOverlay(dir);
                if (overlay_base &&
                    overlay_base->lexically_normal() == game_folder.lexically_normal()) {
                    // Found the update/mod root dir
                    relative_root = dir;
                    break;
                }
            }
            eboot_name = resolve_relative_path(file, relative_root);
        } else {
            game_folder = file.parent_path();
            eboot_name = resolve_relative_path(file, game_folder);
            rebase_to_base_game(game_folder);
        }
    }

    if (eboot_name.empty()) {
        LOG_ERROR(Common_Filesystem, "Failed to derive executable path {} relative to {}",
                  Common::FS::PathToUTF8String(file), Common::FS::PathToUTF8String(game_folder));
        return;
    }

    const auto& user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto host_system_dir = user_dir / "system";
    std::error_code ec_sys_rel;
    const auto rel_system = std::filesystem::relative(file, host_system_dir, ec_sys_rel);
    const bool is_system_elf =
        !from_archive && !ec_sys_rel && !rel_system.empty() && *rel_system.begin() != "..";

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (is_system_elf) {
        mnt->Mount(host_system_dir, "/system", true);
    } else {
        // Applications expect to be run from /app0 so mount the file's parent path as app0.
        mnt->Mount(game_folder, "/app0", true);
        // Certain games may use /hostapp as well such as CUSA001100
        mnt->Mount(game_folder, "/hostapp", true);
    }

    // Load param.sfo details if it exists
    std::string id;
    std::string title;
    std::string app_version;
    u32 sdk_version = 0;
    u32 fw_version = 0x4700000;
    bool param_sfo_exists = false;
    Common::PSFAttributes psf_attributes{};

    if (!is_system_elf) {
        if (auto psf_handle = mnt->Open("/app0/sce_sys/param.sfo", /*writable=*/false)) {
            auto* param_sfo = Common::Singleton<PSF>::Instance();
            ASSERT_MSG(param_sfo->Open(psf_handle), "Failed to open param.sfo");
            param_sfo_exists = true;

            const auto content_id = param_sfo->GetString("CONTENT_ID");
            const auto title_id = param_sfo->GetString("TITLE_ID");
            if (content_id.has_value() && !content_id->empty()) {
                id = std::string(*content_id, 7, 9);
            } else if (title_id.has_value()) {
                id = *title_id;
            }
            title = param_sfo->GetString("TITLE").value_or("Unknown title");
            fw_version = param_sfo->GetInteger("SYSTEM_VER").value_or(0x4700000);
            app_version = param_sfo->GetString("APP_VER").value_or("Unknown version");
            if (const auto raw_attributes = param_sfo->GetInteger("ATTRIBUTE")) {
                psf_attributes.raw = *raw_attributes;
            }
            if (use_default_executable) {
                if (const auto category = param_sfo->GetString("CATEGORY");
                    category.has_value() && (*category == "gdk" || *category == "gpk")) {
                    eboot_name = "eboot2.bin";
                }
            }

            // Extract sdk version from pubtool info.
            std::string_view pubtool_info =
                param_sfo->GetString("PUBTOOLINFO").value_or("Unknown value");
            u64 sdk_ver_offset = pubtool_info.find("sdk_ver");

            if (sdk_ver_offset == pubtool_info.npos) {
                // Default to using firmware version if SDK version is not found.
                sdk_version = fw_version;
            } else {
                // Increment offset to account for sdk_ver= part of string.
                sdk_ver_offset += 8;
                u64 sdk_ver_len = pubtool_info.find(",", sdk_ver_offset);
                if (sdk_ver_len == pubtool_info.npos) {
                    // If there's no more commas, this is likely the last entry of pubtool info.
                    // Use string length instead.
                    sdk_ver_len = pubtool_info.size();
                }
                sdk_ver_len -= sdk_ver_offset;
                std::string sdk_ver_string =
                    pubtool_info.substr(sdk_ver_offset, sdk_ver_len).data();
                // Number is stored in base 16.
                sdk_version = std::stoi(sdk_ver_string, nullptr, 16);
            }
        }
    }

    EmulatorSettings.Load(id);
    // Switch to configured log
    Common::Log::Switch((!id.empty() && EmulatorSettings.IsLogSeparate()) ? id + ".log"
                                                                          : "shad_log.txt",
                        append_log);

    auto guest_eboot_path = is_system_elf ? ("/system/" + rel_system.generic_string())
                                          : ("/app0/" + eboot_name.generic_string());

    auto& game_info = Common::ElfInfo::Instance();
    game_info.initialized = true;
    game_info.game_serial = id;
    game_info.title = title;
    game_info.app_ver = app_version;
    game_info.firmware_ver = fw_version & 0xFFF00000;
    game_info.raw_firmware_ver = fw_version;
    game_info.sdk_ver = ReadCompiledSdkVersion(guest_eboot_path);
    game_info.psf_attributes = psf_attributes;

    if (auto splash = mnt->ReadFile("/app0/sce_sys/pic1.png")) {
        game_info.splash_data = std::move(*splash);
    } else {
        LOG_INFO(Loader, "No splash image found at /app0/sce_sys/pic1.png");
    }

    game_info.game_folder = game_folder;

    ASSERT_MSG(mnt->Exists(guest_eboot_path), "Guest app's main executable {} does not exist",
               guest_eboot_path);

    LOG_INFO(Loader, "Starting shadps4 emulator v{} ", Common::g_version);
    LOG_INFO(Loader, "Revision {}", Common::g_scm_rev);
    LOG_INFO(Loader, "Branch {}", Common::g_scm_branch);
    LOG_INFO(Loader, "Description {}", Common::g_scm_desc);
    LOG_INFO(Loader, "Remote {}", Common::g_scm_remote_url);

    LOG_INFO(Config, "Game-specific config used: {}",
             EmulatorState::GetInstance()->IsGameSpecifigConfigUsed());

    LOG_INFO(Config, "General isNeo: {}", EmulatorSettings.IsNeo());
    LOG_INFO(Config, "General isDevKit: {}", EmulatorSettings.IsDevKit());
    LOG_INFO(Config, "General isConnectedToNetwork: {}", EmulatorSettings.IsConnectedToNetwork());
    LOG_INFO(Config, "General isShadNetEnabled: {}", EmulatorSettings.IsShadNetEnabled());
#ifdef _WIN32
    LOG_INFO(Config, "General isRedZonePatchingEnabled: {}",
             EmulatorSettings.IsRedZonePatchingEnabled());
#endif
    LOG_INFO(Config, "General p2pPort: {}", EmulatorSettings.GetP2PPort());
    LOG_INFO(Config, "Log sync: {}", EmulatorSettings.IsLogSync());
    LOG_INFO(Config, "Log skipDuplicate: {}", EmulatorSettings.IsLogSkipDuplicate());
#ifdef _WIN32
    LOG_INFO(Config, "Log type: {}", EmulatorSettings.GetLogType());
#endif
    LOG_INFO(Config, "GPU isNullGpu: {}", EmulatorSettings.IsNullGPU());
    LOG_INFO(Config, "GPU readbacksMode: {}", EmulatorSettings.GetReadbacksMode());
    LOG_INFO(Config, "GPU readbackLinearImages: {}",
             EmulatorSettings.IsReadbackLinearImagesEnabled());
    LOG_INFO(Config, "GPU directMemoryAccess: {}", EmulatorSettings.IsDirectMemoryAccessEnabled());
    LOG_INFO(Config, "GPU shouldDumpShaders: {}", EmulatorSettings.IsDumpShaders());
    LOG_INFO(Config, "GPU vblankFrequency: {}", EmulatorSettings.GetVblankFrequency());
    LOG_INFO(Config, "GPU shouldCopyGPUBuffers: {}", EmulatorSettings.IsCopyGpuBuffers());
#ifdef __linux__
    LOG_INFO(Config, "GPU userfaultfdTracking: {}", EmulatorSettings.IsUserfaultfdTracking());
#endif
    LOG_INFO(Config, "GPU inlineFetchShader: {}", EmulatorSettings.IsInlineFetchShader());
    LOG_INFO(Config, "GPU fastShaderMath: {}", EmulatorSettings.IsFastShaderMath());
    LOG_INFO(Config, "GPU submitDrawInterval: {}", EmulatorSettings.GetSubmitDrawInterval());
    LOG_INFO(Config, "Vulkan gpuId: {}", EmulatorSettings.GetGpuId());
    LOG_INFO(Config, "Vulkan vkValidation: {}", EmulatorSettings.IsVkValidationEnabled());
    LOG_INFO(Config, "Vulkan vkValidationCore: {}", EmulatorSettings.IsVkValidationCoreEnabled());
    LOG_INFO(Config, "Vulkan vkValidationSync: {}", EmulatorSettings.IsVkValidationSyncEnabled());
    LOG_INFO(Config, "Vulkan vkValidationGpu: {}", EmulatorSettings.IsVkValidationGpuEnabled());
    LOG_INFO(Config, "Vulkan crashDiagnostics: {}", EmulatorSettings.IsVkCrashDiagnosticEnabled());
    LOG_INFO(Config, "Vulkan hostMarkers: {}", EmulatorSettings.IsVkHostMarkersEnabled());
    LOG_INFO(Config, "Vulkan guestMarkers: {}", EmulatorSettings.IsVkGuestMarkersEnabled());
    LOG_INFO(Config, "Vulkan rdocEnable: {}", EmulatorSettings.IsRenderdocEnabled());
    LOG_INFO(Config, "Vulkan PipelineCacheEnabled: {}", EmulatorSettings.IsPipelineCacheEnabled());
    LOG_INFO(Config, "Vulkan PipelineCacheArchived: {}",
             EmulatorSettings.IsPipelineCacheArchived());

    hwinfo::Memory ram;
    hwinfo::OS os;
    const auto cpus = hwinfo::getAllCPUs();
    for (const auto& cpu : cpus) {
        LOG_INFO(Config, "CPU Model: {}", cpu.modelName());
        LOG_INFO(Config, "CPU Physical Cores: {}, Logical Cores: {}", cpu.numPhysicalCores(),
                 cpu.numLogicalCores());
    }
    LOG_INFO(Config, "Total RAM: {} GB", std::round(ram.total_Bytes() / pow(1024, 3)));
    LOG_INFO(Config, "Operating System: {}", os.name());

    if (param_sfo_exists) {
        LOG_INFO(Loader, "Game id: {} Title: {}", id, title);
        LOG_INFO(Loader, "Fw: {:#x} App Version: {}", fw_version, app_version);
        LOG_INFO(Loader, "param.sfo SDK version: {:#x}", sdk_version);
        LOG_INFO(Loader, "eboot SDK version: {:#x}", game_info.sdk_ver);
        LOG_INFO(Loader, "PSVR Supported: {}", (bool)psf_attributes.support_ps_vr.Value());
        LOG_INFO(Loader, "PSVR Required: {}", (bool)psf_attributes.require_ps_vr.Value());
    }
    if (!args.empty()) {
        const auto argc = std::min<size_t>(args.size(), 32);
        for (auto i = 0; i < argc; i++) {
            LOG_INFO(Loader, "Game argument {}: {}", i, args[i]);
        }
        if (args.size() > 32) {
            LOG_ERROR(Loader, "Too many game arguments, only passing the first 32");
        }
    } else {
        args.insert(args.begin(), guest_eboot_path);
    }

    const auto mods_folder = FileSys::OverlayPath(game_folder, "-mods");

    if (std::filesystem::exists(mods_folder) && !std::filesystem::is_empty(mods_folder)) {
        LOG_INFO(Loader, "Files found in game mods folder");
    }

#ifdef _WIN32
    // Enable red-zone patching if the setting is enabled
    if (EmulatorSettings.IsRedZonePatchingEnabled()) {
        WindowsGuestRedZoneProtection::SetActiveMode(
            WindowsGuestRedZoneProtectionMode::StaticPatching);
    }
#endif

    // Create stdin/stdout/stderr
    Common::Singleton<FileSys::HandleTable>::Instance()->CreateStdHandles();

    // Initialize components
    memory = Core::Memory::Instance();
    controllers = Common::Singleton<Input::GameControllers>::Instance();
    auto& process = Core::CurProc();
    process.process_name = Common::FS::PathToUTF8String(file.filename());
    process.has_param_sfo = param_sfo_exists ? 1 : 0;
    if (param_sfo_exists) {
        process.param_sfo = *Common::Singleton<PSF>::Instance();
    }
    auto& dl = process.p_dynlib;
    if (is_system_elf) {
        process.process_type = Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM;
        dl.is_system_proc = true;
    }

    // Load renderdoc module
    VideoCore::LoadRenderDoc();

    // Initialize patcher
    if (!id.empty()) {
        MemoryPatcher::g_game_serial = id;
    }

    // Extract and load trophies.
    game_info.trophy_index_map =
        ExtractTrophies("/app0/sce_sys/npbind.dat", "/app0/sce_sys/trophy");

    const std::string window_title = BuildWindowTitle(id, title, app_version);
    window = std::make_unique<Frontend::WindowSDL>(EmulatorSettings.GetWindowWidth(),
                                                   EmulatorSettings.GetWindowHeight(), controllers,
                                                   window_title);

    g_window = window.get();
    Libraries::Kernel::RegisterWindowTitleUpdater([]() {
        if (g_window == nullptr) {
            return;
        }
        std::string id;
        std::string title;
        std::string app_ver;
        Libraries::Kernel::GetFocusedWindowTitleMetadata(id, title, app_ver);
        g_window->SetTitle(BuildWindowTitle(id, title, app_ver));
    });

    if (auto icon = mnt->ReadFile("/app0/sce_sys/icon0.png")) {
        window->SetIcon(*icon);
    } else {
        window->SetIcon({});
    }

    const auto& mount_data_dir = Common::FS::GetUserPath(Common::FS::PathType::GameDataDir);
    mnt->Mount(mount_data_dir, "/data");

    // Mounting temp folders
    const auto& mount_temp_dir = Common::FS::GetUserPath(Common::FS::PathType::TempDataDir) / id;
    std::filesystem::create_directory(mount_temp_dir);
    mnt->Mount(mount_temp_dir, "/temp");

    const auto& mount_download_dir =
        Common::FS::GetUserPath(Common::FS::PathType::DownloadDir) / id;
    if (!std::filesystem::exists(mount_download_dir)) {
        std::filesystem::create_directory(mount_download_dir);
    }
    mnt->Mount(mount_download_dir, "/download0");

    const auto& mount_captures_dir = Common::FS::GetUserPath(Common::FS::PathType::CapturesDir);
    if (!std::filesystem::exists(mount_captures_dir)) {
        std::filesystem::create_directory(mount_captures_dir);
    }
    VideoCore::SetOutputDir(mount_captures_dir, id);

    auto has_non_empty_dir = [](const std::filesystem::path& path) {
        std::error_code ec;
        return std::filesystem::is_directory(path, ec) && !std::filesystem::is_empty(path, ec);
    };

    // Mount system fonts
    const auto& fonts_dir = EmulatorSettings.GetFontsDir();
    if (!std::filesystem::exists(fonts_dir)) {
        std::filesystem::create_directory(fonts_dir);
    }

    // Fonts are mounted into the sandboxed system directory, construct the appropriate path.
    const char* sandbox_root = Libraries::Kernel::sceKernelGetFsSandboxRandomWord();
    std::string guest_font_dir = "/";
    guest_font_dir.append(sandbox_root).append("/common/font");
    const auto& host_font_dir = fonts_dir / "font";
    if (!std::filesystem::exists(host_font_dir)) {
        std::filesystem::create_directory(host_font_dir);
    }
    const auto system_font_dir = host_system_dir / "common" / "font";
    const auto active_font_dir =
        has_non_empty_dir(host_font_dir) || !has_non_empty_dir(system_font_dir) ? host_font_dir
                                                                                : system_font_dir;
    mnt->Mount(active_font_dir, guest_font_dir);

    // There is a second font directory, mount that too.
    guest_font_dir.append("2");
    const auto& host_font2_dir = fonts_dir / "font2";
    if (!std::filesystem::exists(host_font2_dir)) {
        std::filesystem::create_directory(host_font2_dir);
    }
    const auto system_font2_dir = host_system_dir / "common" / "font2";
    const auto active_font2_dir =
        has_non_empty_dir(host_font2_dir) || !has_non_empty_dir(system_font2_dir)
            ? host_font2_dir
            : system_font2_dir;
    mnt->Mount(active_font2_dir, guest_font_dir);

    const auto dictionaries_dir = EmulatorSettings.GetImeDictionaryDir();
    std::error_code dictionary_error;
    std::filesystem::create_directories(dictionaries_dir, dictionary_error);
    if (!dictionary_error) {
        mnt->Mount(dictionaries_dir, "/priv/ime/dic", true);
    } else {
        LOG_WARNING(Loader, "Unable to create IME dictionary directory: {}",
                    dictionary_error.message());
    }

    mnt->Mount(user_dir, "/user");
    const auto host_sandbox_dir = user_dir / "mnt" / "sandbox";
    std::error_code ec_sandbox;
    std::filesystem::remove_all(host_sandbox_dir, ec_sandbox);
    std::filesystem::create_directories(host_sandbox_dir, ec_sandbox);
    mnt->Mount(host_sandbox_dir, "/mnt/sandbox");
    const auto host_rnps_dir = user_dir / "mnt" / "rnps";
    std::filesystem::create_directories(host_rnps_dir, ec_sandbox);
    mnt->Mount(host_rnps_dir, "/mnt/rnps");
    const auto host_system_tmp_dir = user_dir / "system_tmp";
    std::filesystem::remove_all(host_system_tmp_dir, ec_sandbox);
    std::filesystem::create_directories(host_system_tmp_dir, ec_sandbox);
    mnt->Mount(host_system_tmp_dir, "/system_tmp");
    const auto host_update_dir = user_dir / "update";
    std::filesystem::create_directories(host_update_dir, ec_sandbox);
    mnt->Mount(host_update_dir, "/update");
    const auto user_system_dir = user_dir / "user_system";
    std::filesystem::create_directories(user_system_dir);
    mnt->Mount(user_system_dir, "/user/system");
    const auto licenses_dir = Common::FS::GetUserPath(Common::FS::PathType::LicensesDir);
    const auto user_license_dir = user_dir / "license";
    std::error_code ec_user_lic;
    if (!std::filesystem::exists(user_license_dir, ec_user_lic) ||
        std::filesystem::is_empty(user_license_dir, ec_user_lic)) {
        mnt->Mount(licenses_dir, "/user/license");
    }

    if (std::filesystem::exists(host_system_dir)) {
        mnt->Mount(host_system_dir, "/system", true);
        mnt->Mount(active_font_dir, "/system/common/font", true);
        mnt->Mount(active_font2_dir, "/system/common/font2", true);
        if (const auto system_common = host_system_dir / "common";
            std::filesystem::exists(system_common)) {
            mnt->Mount(system_common, fmt::format("/{}/common", sandbox_root), true);
        }
    }

    const auto host_system_ex_dir = user_dir / "system_ex";
    if (std::filesystem::exists(host_system_ex_dir)) {
        if (is_system_elf) {
            std::error_code ec_sys_ex;
            std::filesystem::create_directories(host_system_ex_dir / "common_ex" / "lib",
                                                ec_sys_ex);
            std::filesystem::create_directories(user_dir / "app", ec_sys_ex);
            std::filesystem::create_directories(user_dir / "appmeta", ec_sys_ex);
        }
        mnt->Mount(host_system_ex_dir, "/system_ex", true);
        if (const auto common_ex = host_system_ex_dir / "common_ex";
            std::filesystem::exists(common_ex)) {
            mnt->Mount(common_ex, fmt::format("/{}/common_ex", sandbox_root), true);
        }
    }

    if (is_system_elf) {
        std::error_code ec_preinst;
        for (const char* rel : {"preinst/common", "preinst/priv", "preinst/license",
                                "preinst2/common", "preinst2/priv", "preinst2/app"}) {
            std::filesystem::create_directories(user_dir / rel, ec_preinst);
        }
    }
    for (const char* name : {"preinst", "preinst2"}) {
        if (const auto host_dir = user_dir / name; std::filesystem::exists(host_dir)) {
            mnt->Mount(host_dir, fmt::format("/{}", name), true);
        }
    }

    std::jthread addon_icon_thread;
    const auto host_system_data_dir = user_dir / "system_data";
    if (is_system_elf) {
        std::error_code ec;
        std::filesystem::create_directories(host_system_data_dir, ec);
        if (ec) {
            LOG_ERROR(Loader, "Unable to initialize {}: {}", host_system_data_dir.string(),
                      ec.message());
            return;
        }
    }
    if (std::filesystem::exists(host_system_data_dir)) {
        if (is_system_elf) {
            InitializeVshEnvironment(user_dir, host_system_data_dir, mnt, addon_icon_thread);
        }
        mnt->Mount(host_system_data_dir, "/system_data");
        const auto sys_data_common_mms_dir = host_system_data_dir / "common" / "mms";
        std::filesystem::create_directories(sys_data_common_mms_dir, ec_sandbox);
        mnt->Mount(sys_data_common_mms_dir, fmt::format("/{}/common/mms", sandbox_root));
        const auto sys_data_sqlite_dir =
            host_system_data_dir / "nobackup" / "temp" / "sqlite" / "system";
        std::filesystem::create_directories(sys_data_sqlite_dir, ec_sandbox);
        mnt->Mount(sys_data_sqlite_dir, fmt::format("/{}/sqlite", sandbox_root));
    }

    if (is_system_elf && std::filesystem::exists(licenses_dir)) {
        const auto configured_home = EmulatorSettings.GetHomeDir();
        const auto vsh_home_dir = configured_home.empty() ? (user_dir / "home") : configured_home;
        std::error_code ec_lic;
        if (std::filesystem::exists(vsh_home_dir, ec_lic) &&
            !std::filesystem::is_empty(licenses_dir, ec_lic)) {
            for (const auto& entry : std::filesystem::directory_iterator(vsh_home_dir, ec_lic)) {
                if (!entry.is_directory(ec_lic)) {
                    continue;
                }
                const auto uid_name = Common::FS::PathToUTF8String(entry.path().filename());
                if (uid_name.size() != 8) {
                    continue;
                }
                const auto user_lic_dir = entry.path() / "license";
                std::error_code ec_ulic;
                if (std::filesystem::exists(user_lic_dir, ec_ulic) &&
                    !std::filesystem::is_empty(user_lic_dir, ec_ulic)) {
                    continue;
                }
                mnt->Mount(licenses_dir, fmt::format("/user/home/{}/license", uid_name));
            }
        }
    }

    const auto& sys_modules_dir = EmulatorSettings.GetSysModulesDir();
    const auto system_priv_lib = host_system_dir / "priv" / "lib";
    const auto system_common_lib = host_system_dir / "common" / "lib";
    const bool use_sys_modules =
        has_non_empty_dir(sys_modules_dir) || !has_non_empty_dir(system_priv_lib);
    const auto active_priv_lib = use_sys_modules ? sys_modules_dir : system_priv_lib;
    const auto active_common_lib = use_sys_modules || !has_non_empty_dir(system_common_lib)
                                       ? active_priv_lib
                                       : system_common_lib;
    if (std::filesystem::exists(active_common_lib)) {
        mnt->Mount(active_common_lib, fmt::format("/{}/common/lib", sandbox_root), true);
        mnt->Mount(active_common_lib, "/system/common/lib", true);
    }
    if (std::filesystem::exists(active_priv_lib)) {
        mnt->Mount(active_priv_lib, fmt::format("/{}/priv/lib", sandbox_root), true);
        if (std::filesystem::exists(host_system_dir)) {
            mnt->Mount(active_priv_lib, "/system/priv/lib", true);
        }
    }

    const auto sys_data_priv_dir = host_system_data_dir / "priv";
    const auto active_priv_dir = std::filesystem::exists(sys_data_priv_dir)
                                     ? sys_data_priv_dir
                                     : (mount_data_dir / "sys_priv");
    if (!std::filesystem::exists(active_priv_dir)) {
        std::filesystem::create_directories(active_priv_dir);
    }
    const auto system_priv = host_system_dir / "priv";
    mnt->Mount(active_priv_dir, fmt::format("/{}/priv", sandbox_root), false, std::nullopt, {},
               std::filesystem::exists(system_priv) ? system_priv : std::filesystem::path{});

    for (auto const& mount_pair : mounts) {
        LOG_INFO(Loader, "Mounting {} to {}", mount_pair.first.string(), mount_pair.second);
        mnt->Mount(mount_pair.first, mount_pair.second);
    }

    if (std::filesystem::is_empty(active_font_dir) || std::filesystem::is_empty(active_font2_dir)) {
        LOG_WARNING(Loader, "No dumped system fonts, expect missing text or instability");
    }

    for (size_t i = 0; i < env_vars.size(); i++) {
        LOG_INFO(Loader, "Env {:02}: {}", i, env_vars[i]);
    }

    // Initialize kernel and library facilities.
    Libraries::InitHLELibs(process.hle_modules);

    if (is_system_elf) {
        u64 boot_status_ef = 0;
        const s32 ret = Libraries::Kernel::sceKernelCreateEventFlag(
            &boot_status_ef, "SceBootStatusFlags", 0x120, 0x1804, nullptr);
        if (ret != 0) {
            LOG_ERROR(Kernel, "Failed to create SceBootStatusFlags event flag: {:#x}",
                      static_cast<u32>(ret));
        }
    }

    std::jthread init_thread{[&, this]() {
        ExecveImage image{};
        const auto exec_error = KernExecve(process, guest_eboot_path, args, env_vars, image);
        if (exec_error != KernelError::Ok) {
            LOG_CRITICAL(Loader, "kern_execve failed for {}: {}", guest_eboot_path, exec_error);
            std::quick_exit(0);
        }

        PrepareGuestProcess(process, image, id, game_info.title);

#ifdef WIN32
        using StartFunc = DWORD (*)(void*);
#else
        using StartFunc = void* (*)(void*);
#endif
        auto* start = new GuestProcessStart{&process, image};
        const VAddr stack_pointer = image.stack.stack_base & ~VAddr{0xf};
        ASSERT_MSG(stack_pointer > image.stack.stack_start,
                   "Exec stack leaves no room for process startup frames");
        const NativeStack guest_stack{
            .stack_pointer = reinterpret_cast<void*>(stack_pointer),
            .stack_limit = reinterpret_cast<void*>(image.stack.stack_start),
            .stack_base = reinterpret_cast<void*>(image.stack.user_stack_top),
        };
        const int ret = process.main_thread.Create(static_cast<StartFunc>(RunGuestProcess), start,
                                                   &guest_stack);
        ASSERT_MSG(ret == 0, "Unable to start guest process thread: {}", ret);
        if (ret != 0) {
            delete start;
        }
    }};

    window->InitTimers();
    while (window->IsOpen()) {
        window->WaitEvent();
    }

    std::quick_exit(0);
}

void Emulator::PrepareGuestProcess(Proc& process, const ExecveImage& image,
                                   const std::string& title_id, const std::string& title) {
#ifdef ENABLE_DISCORD_RPC
    if (EmulatorSettings.IsDiscordRPCEnabled()) {
        auto* rpc = Common::Singleton<DiscordRPCHandler::RPC>::Instance();
        if (rpc->getRPCEnabled() == false) {
            rpc->init();
        }
        rpc->setStatusPlaying(title, title_id);
    }
#endif

    if (EmulatorSettings.IsConnectedToNetwork() && EmulatorSettings.IsDeviceDiscoveryEnabled()) {
        Libraries::Net::DiscoveryResponder::Instance().Start();
    }

    Libraries::Http::SetHostOverridesTitleId(title_id);

    if (!title_id.empty()) {
        start_time = std::chrono::steady_clock::now();
        play_time_thread = std::jthread([this, title_id](std::stop_token stop) {
            while (Common::StoppableTimedWait(stop, std::chrono::seconds(60))) {
                UpdatePlayTime(title_id);
            }
        });
    }

    auto& dl = process.p_dynlib;
    if (EmulatorSettings.IsDebugDump()) {
        dl.DebugDump();
    }
    ASSERT_MSG(image.main_object && image.main_object == dl.libprogram,
               "kern_execve returned no main executable");
}

void Emulator::Restart(std::filesystem::path eboot_path,
                       const std::vector<std::string>& guest_args) {
    std::vector<std::string> args;

    auto& game_info = Common::ElfInfo::Instance();
    const auto& game_folder = game_info.GetGameFolder();
    const bool from_archive =
        std::filesystem::is_regular_file(game_folder) && game_folder.extension() == ".zar";

    args.push_back("--log-append");

    if (from_archive) {
        // Archive-backed base game: relaunch by pointing --game at the
        // .zar itself. Run() re-detects the extension and re-mounts it.
        std::filesystem::path relaunch = game_folder;
        std::string guest = Common::FS::PathToUTF8String(eboot_path);
        for (const std::string_view prefix : {"/app0/", "/hostapp/"}) {
            if (guest.starts_with(prefix)) {
                guest.erase(0, prefix.size());
                break;
            }
        }
        if (!guest.empty() && guest != "eboot.bin") {
            relaunch /= guest;
        }

        args.push_back("--game");
        args.push_back(Common::FS::PathToUTF8String(relaunch));
    } else {
        auto mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
        auto game_path = mnt->GetHostPath("/app0");

        args.push_back("--game");
        args.push_back(Common::FS::PathToUTF8String(eboot_path));

        args.push_back("--override-root");
        args.push_back(Common::FS::PathToUTF8String(game_path));
    }

    if (FileSys::MntPoints::ignore_game_patches) {
        args.push_back("--ignore-game-patch");
    }

    if (!MemoryPatcher::patch_file.empty()) {
        args.push_back("--patch");
        args.push_back(MemoryPatcher::patch_file);
    }

    if (waitForDebuggerBeforeRun) {
        args.push_back("--wait-for-debugger");
    }

    if (guest_args.size() > 0) {
        args.push_back("--");
        for (const auto& arg : guest_args) {
            args.push_back(arg);
        }
    }

    Relaunch(std::move(args));
}

[[noreturn]] void Emulator::Relaunch(std::vector<std::string> args) {
    const auto guest_args = std::find(args.begin(), args.end(), "--");
    args.insert(guest_args, {"--wait-for-pid", std::to_string(Debugger::GetCurrentPid())});

    LOG_INFO(Common, "Relaunching the emulator with args: {}", fmt::join(args, " "));
    Libraries::Np::NpHandler::GetInstance().Shutdown();
    Common::Log::Shutdown();

    auto& ipc = IPC::Instance();

    if (ipc.IsEnabled()) {
        ipc.SendRestart(args);
        while (true) {
            std::this_thread::sleep_for(std::chrono::minutes(1));
        }
    }
#if defined(_WIN32)
    std::wstring cmdline;
    // Emulator executable
    const auto executable = Common::UTF8ToUTF16W(executableName);
    cmdline += L"\"";
    cmdline += executable;
    cmdline += L"\"";
    for (const auto& arg : args) {
        cmdline += L" \"";
        cmdline += Common::UTF8ToUTF16W(arg);
        cmdline += L"\"";
    }
    cmdline += L'\0';

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    bool success = CreateProcessW(executable.c_str(), cmdline.data(), nullptr, nullptr, TRUE, 0,
                                  nullptr, nullptr, &si, &pi);

    if (!success) {
        std::cerr << "Failed to restart game: {}" << GetLastError() << std::endl;
        std::quick_exit(1);
    }

    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
#else
    std::vector<char*> argv;

    // Emulator executable
    argv.push_back(const_cast<char*>(executableName));

    for (const auto& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid == 0) {
        // Child process - execute the new instance
        execvp(executableName, argv.data());
        std::cerr << "Failed to restart game: execvp failed" << std::endl;
        std::quick_exit(1);
    } else if (pid < 0) {
        std::cerr << "Failed to restart game: fork failed" << std::endl;
        std::quick_exit(1);
    }
#endif

    std::quick_exit(0);
}

void Emulator::UpdatePlayTime(const std::string_view serial) {
    if (serial.empty() || start_time == std::chrono::steady_clock::time_point{}) {
        return;
    }

    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto filePath = (user_dir / "play_time.txt").string();

    std::ifstream in(filePath);
    if (!in && !std::ofstream(filePath)) {
        LOG_INFO(Loader, "Error opening play_time.txt");
        return;
    }

    const auto end_time = std::chrono::steady_clock::now();
    const auto duration = std::chrono::duration_cast<std::chrono::seconds>(end_time - start_time);
    start_time = end_time;
    const int total_seconds = static_cast<int>(duration.count());

    std::vector<std::string> lines;
    std::string line;
    while (std::getline(in, line)) {
        lines.push_back(line);
    }
    in.close();

    int accumulated_seconds = 0;
    bool found = false;

    for (const auto& l : lines) {
        std::istringstream iss(l);
        std::string s, time_str;
        if (iss >> s >> time_str && s == serial) {
            int h, m, s_;
            char c1, c2;
            std::istringstream ts(time_str);
            if (ts >> h >> c1 >> m >> c2 >> s_ && c1 == ':' && c2 == ':') {
                accumulated_seconds = h * 3600 + m * 60 + s_;
                found = true;
                break;
            }
        }
    }

    accumulated_seconds += total_seconds;
    int hours = accumulated_seconds / 3600;
    int minutes = (accumulated_seconds % 3600) / 60;
    int seconds = accumulated_seconds % 60;

    std::string playTimeSaved = fmt::format("{:d}:{:02d}:{:02d}", hours, minutes, seconds);

    const std::time_t last_time_played = std::time(nullptr);

    std::ofstream outfile(filePath, std::ios::trunc);
    bool lineUpdated = false;
    for (const auto& l : lines) {
        std::istringstream iss(l);
        std::string s;
        if (iss >> s && s == serial) {
            outfile << fmt::format("{} {} {}\n", serial, playTimeSaved, last_time_played);
            lineUpdated = true;
        } else {
            outfile << l << "\n";
        }
    }

    if (!lineUpdated) {
        outfile << fmt::format("{} {} {}\n", serial, playTimeSaved, last_time_played);
    }

    LOG_INFO(Loader, "Playing time for {}: {} {}", serial, playTimeSaved, last_time_played);
}

} // namespace Core
