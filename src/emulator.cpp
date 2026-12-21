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
#include <httplib.h>
#include <hwinfo/hwinfo.h>
#include <sqlite3.h>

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
#include "core/kernel/dynlib.h"
#include "core/kernel/exec.h"
#include "core/kernel/kernel.h"
#include "core/kernel/self.h"
#include "core/kernel/self_patches.h"
#include "core/libraries/app_content/app_content.h"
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
#include "core/libraries/usbd/usbstorage.h"
#include "core/user_settings.h"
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

void SeedVshUsersFromSettings(const std::filesystem::path& user_dir,
                              const std::filesystem::path& host_system_data_dir) {
    const auto priv_home_dir = host_system_data_dir / "priv" / "home";
    const auto user_list_path = priv_home_dir / "user_list.dat";
    std::error_code ec;
    if (std::filesystem::exists(user_list_path, ec)) {
        return;
    }

    auto users = UserSettings.GetUserManager().GetAllUsers();
    if (users.empty()) {
        return;
    }

    std::stable_sort(users.begin(), users.end(), [](const User& a, const User& b) {
        const bool a_primary = a.player_index == 1;
        const bool b_primary = b.player_index == 1;
        if (a_primary != b_primary) {
            return a_primary;
        }
        return a.player_index < b.player_index;
    });

    constexpr u32 VshUidMin = 0x10000000u;
    constexpr u32 VshUidMax = 0x1fffffffu;
    constexpr size_t MaxVshUsers = 16;

    std::array<u32, MaxVshUsers> slots{};
    slots.fill(0xffffffffu);
    std::set<u32> used_uids;
    u32 next_uid = VshUidMin;
    u32 last_uid = VshUidMin;
    size_t count = 0;

    std::filesystem::create_directories(priv_home_dir, ec);
    const auto configured_home = EmulatorSettings.GetHomeDir();
    const auto vsh_home_dir = configured_home.empty() ? (user_dir / "home") : configured_home;

    for (const auto& u : users) {
        if (count >= MaxVshUsers) {
            break;
        }
        u32 uid = static_cast<u32>(u.user_id);
        if (uid < VshUidMin || uid > VshUidMax || used_uids.contains(uid)) {
            while (used_uids.contains(next_uid) && next_uid < VshUidMax) {
                ++next_uid;
            }
            uid = next_uid++;
        }
        used_uids.insert(uid);
        slots[count] = uid;
        last_uid = std::max(last_uid, uid);

        const std::string hex_uid = fmt::format("{:08x}", uid);
        std::filesystem::create_directories(priv_home_dir / hex_uid, ec);

        const auto guest_home = vsh_home_dir / hex_uid;
        std::filesystem::create_directories(guest_home, ec);
        const auto username_path = guest_home / "username.dat";
        if (!std::filesystem::exists(username_path, ec)) {
            // SceUserServiceServer recovery expects a 17-byte NUL-terminated name (len 3..16).
            std::string name = u.user_name;
            if (name.size() < 3) {
                name = fmt::format("User{}", count + 1);
            }
            std::array<char, 17> name_buf{};
            const size_t copy_len = std::min<size_t>(name.size(), name_buf.size() - 1);
            std::memcpy(name_buf.data(), name.data(), copy_len);
            Common::FS::IOFile out(username_path, Common::FS::FileAccessMode::Create);
            out.WriteRaw<char>(name_buf.data(), name_buf.size());
        }
        ++count;
    }

    if (count == 0) {
        return;
    }

    // SceUserServiceServer user_list.dat layout: 16 u32 slots + u32 last_uid + u32 reserved.
    std::array<u32, MaxVshUsers + 2> list_data{};
    std::copy(slots.begin(), slots.end(), list_data.begin());
    list_data[MaxVshUsers] = last_uid;
    list_data[MaxVshUsers + 1] = 0;

    Common::FS::IOFile list_file(user_list_path, Common::FS::FileAccessMode::Create);
    list_file.WriteRaw<u32>(list_data.data(), list_data.size());
    LOG_INFO(Loader, "Seeded {} VSH user(s) into {} from users.json", count,
             Common::FS::PathToUTF8String(user_list_path));
}

bool IsSameHostVolume(const std::filesystem::path& a, const std::filesystem::path& b) {
#ifdef _WIN32
    return Common::ToLower(Common::FS::PathToUTF8String(a.root_name())) ==
           Common::ToLower(Common::FS::PathToUTF8String(b.root_name()));
#else
    struct stat st_a{};
    struct stat st_b{};
    if (stat(a.c_str(), &st_a) != 0 || stat(b.c_str(), &st_b) != 0) {
        return false;
    }
    return st_a.st_dev == st_b.st_dev;
#endif
}

struct VshDiscoveredGame {
    std::string title_id;
    std::string title_name;
    std::unordered_map<std::string, std::string> localized_titles;
    std::string content_id;
    std::array<std::string, 7> addon_service_ids;
    std::string category{"gd"};
    std::string version{"01.00"};
    std::string app_ver{"01.00"};
    std::string format{"obs"};
    u32 system_ver = 0;
    u32 parental_level = 1;
    u32 attribute = 0;
    u32 app_type = 0;
    u64 content_size = 0;
    std::filesystem::path game_dir;
    std::filesystem::path patch_dir;
    std::string source_dir;
    bool is_external = false;

    void ReadMetadata(const PSF& psf) {
        if (const auto title = psf.GetString("TITLE"); title && !title->empty()) {
            title_name = *title;
        }
        for (const auto& entry : psf.GetEntries()) {
            const std::string_view key = entry.key;
            if (entry.param_fmt == PSFEntryFmt::Text && key.size() == 8 &&
                key.starts_with("TITLE_") && key[6] >= '0' && key[6] <= '9' && key[7] >= '0' &&
                key[7] <= '9') {
                if (const auto title = psf.GetString(key); title && !title->empty()) {
                    localized_titles.insert_or_assign(entry.key, std::string(*title));
                }
            }
        }
        for (size_t i = 0; i < addon_service_ids.size(); ++i) {
            if (const auto service =
                    psf.GetString(fmt::format("SERVICE_ID_ADDCONT_ADD_{}", i + 1))) {
                addon_service_ids[i] = *service;
            }
        }
    }
};

struct VshGameScanResult {
    std::vector<VshDiscoveredGame> games;
    std::unordered_set<std::string> connected_dirs;
    std::unordered_set<std::string> disconnected_dirs;
    bool has_external_storage = false;
    bool has_unmounted_external = false;
    bool has_enabled_dirs = false;
};

u64 ComputeDirectorySize(const std::filesystem::path& dir) {
    if (dir.empty()) {
        return 0;
    }
    u64 total = 0;
    std::error_code ec;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (entry.is_regular_file(ec)) {
            const auto sz = entry.file_size(ec);
            if (!ec) {
                total += sz;
            }
        }
    }
    return total;
}

std::string FormatUtcTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm utc_tm{};
#ifdef _WIN32
    gmtime_s(&utc_tm, &now);
#else
    gmtime_r(&now, &utc_tm);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S.000", &utc_tm);
    return buf;
}

void MountCustomUserSubdir(const std::filesystem::path& user_dir,
                           const std::filesystem::path& configured_dir,
                           std::string_view subdir_name, Core::FileSys::MntPoints* mnt) {
    if (configured_dir.empty()) {
        return;
    }
    std::error_code ec;
    if (!std::filesystem::is_directory(configured_dir, ec)) {
        return;
    }
    const auto default_dir = std::filesystem::weakly_canonical(user_dir / subdir_name, ec);
    const auto resolved_dir = std::filesystem::weakly_canonical(configured_dir, ec);
    if (!ec && resolved_dir == default_dir) {
        return;
    }
    mnt->Mount(configured_dir, fmt::format("/user/{}", subdir_name));
}

void MountVshSystemAppMetadata(const std::filesystem::path& user_dir,
                               Core::FileSys::MntPoints* mnt) {
    std::unordered_set<std::string> mounted_titles;
    for (const auto app_dir : {"system/vsh/app", "system_ex/app"}) {
        std::error_code ec;
        for (const auto& app : std::filesystem::directory_iterator(user_dir / app_dir, ec)) {
            const auto title_id = Common::FS::PathToUTF8String(app.path().filename());
            const auto metadata = app.path() / "sce_sys";
            if (!title_id.starts_with("NPXS") ||
                !std::filesystem::is_regular_file(metadata / "param.sfo", ec) ||
                std::filesystem::is_directory(user_dir / "appmeta" / title_id, ec)) {
                continue;
            }

            if (mounted_titles.insert(title_id).second) {
                mnt->Mount(metadata, fmt::format("/user/appmeta/{}", title_id), true);
            }
        }
    }
}

VshGameScanResult MountVshGameInstallDirs(const std::filesystem::path& user_dir,
                                          Core::FileSys::MntPoints* mnt) {
    const auto addon_dir = EmulatorSettings.GetAddonInstallDir();
    MountCustomUserSubdir(user_dir, addon_dir, "addcont", mnt);
    MountCustomUserSubdir(user_dir, EmulatorSettings.GetHomeDir(), "home", mnt);

    VshGameScanResult result;
    const auto& install_dirs = EmulatorSettings.GetAllGameInstallDirs();
    std::unordered_set<std::string> mounted_titles;
    std::vector<std::filesystem::path> ext_storage_volumes;
    size_t internal_count = 0;
    size_t external_count = 0;

    for (const auto& install_dir : install_dirs) {
        if (!install_dir.enabled) {
            continue;
        }
        result.has_enabled_dirs = true;
        const std::string source_dir = Common::FS::PathToUTF8String(install_dir.path);
        std::error_code ec;
        if (!std::filesystem::is_directory(install_dir.path, ec)) {
            result.has_unmounted_external = true;
            result.disconnected_dirs.insert(source_dir);
            continue;
        }
        result.connected_dirs.insert(source_dir);
        const bool same_volume = IsSameHostVolume(user_dir, install_dir.path);
        if (!same_volume) {
            bool seen_volume = false;
            for (const auto& existing : ext_storage_volumes) {
                if (IsSameHostVolume(existing, install_dir.path)) {
                    seen_volume = true;
                    break;
                }
            }
            if (!seen_volume) {
                ext_storage_volumes.push_back(install_dir.path);
            }
        }
        for (const auto& entry : std::filesystem::directory_iterator(install_dir.path, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string dir_name = Common::FS::PathToUTF8String(entry.path().filename());
            if (dir_name.empty() || dir_name[0] == '.' || dir_name.starts_with("NPXS") ||
                dir_name.ends_with("-patch") || dir_name.ends_with("-UPDATE") ||
                dir_name.ends_with("-mods") || dir_name.ends_with("-addcont")) {
                continue;
            }
            if (std::filesystem::exists(user_dir / "system_ex" / "app" / dir_name, ec)) {
                continue;
            }
            const auto base_sce_sys = entry.path() / "sce_sys";
            const auto param_sfo = base_sce_sys / "param.sfo";
            if (!std::filesystem::is_regular_file(param_sfo, ec)) {
                continue;
            }

            VshDiscoveredGame game;
            game.title_id = dir_name;
            game.title_name = dir_name;
            game.game_dir = entry.path();
            game.source_dir = source_dir;
            game.is_external = !same_volume;

            PSF psf;
            if (psf.Open(param_sfo)) {
                if (const auto v = psf.GetString("TITLE_ID"); v && !v->empty()) {
                    game.title_id = std::string(*v);
                }
                game.ReadMetadata(psf);
                if (const auto v = psf.GetString("CONTENT_ID"); v && !v->empty()) {
                    game.content_id = std::string(*v);
                }
                if (const auto v = psf.GetString("CATEGORY"); v && !v->empty()) {
                    game.category = std::string(*v);
                }
                if (const auto v = psf.GetString("VERSION"); v && !v->empty()) {
                    game.version = std::string(*v);
                }
                if (const auto v = psf.GetString("APP_VER"); v && !v->empty()) {
                    game.app_ver = std::string(*v);
                }
                if (const auto v = psf.GetString("FORMAT"); v && !v->empty()) {
                    game.format = std::string(*v);
                }
                if (const auto v = psf.GetInteger("SYSTEM_VER")) {
                    game.system_ver = static_cast<u32>(*v);
                }
                if (const auto v = psf.GetInteger("PARENTAL_LEVEL")) {
                    game.parental_level = static_cast<u32>(*v);
                }
                if (const auto v = psf.GetInteger("ATTRIBUTE")) {
                    game.attribute = static_cast<u32>(*v);
                }
                if (const auto v = psf.GetInteger("APP_TYPE")) {
                    game.app_type = static_cast<u32>(*v);
                }
            }
            if (!mounted_titles.insert(game.title_id).second) {
                continue;
            }

            std::filesystem::path meta_dir = base_sce_sys;
            for (const std::string_view suffix : {"-UPDATE", "-patch"}) {
                const auto candidate = install_dir.path / (dir_name + std::string(suffix));
                if (!std::filesystem::is_directory(candidate, ec)) {
                    continue;
                }
                game.patch_dir = candidate;
                const auto patch_sce_sys = candidate / "sce_sys";
                PSF patch_psf;
                if (patch_psf.Open(patch_sce_sys / "param.sfo")) {
                    game.ReadMetadata(patch_psf);
                    if (const auto v = patch_psf.GetString("APP_VER"); v && !v->empty()) {
                        game.app_ver = std::string(*v);
                    }
                    if (const auto v = patch_psf.GetInteger("SYSTEM_VER")) {
                        game.system_ver = static_cast<u32>(*v);
                    }
                    if (const auto v = patch_psf.GetInteger("PARENTAL_LEVEL")) {
                        game.parental_level = static_cast<u32>(*v);
                    }
                    if (const auto v = patch_psf.GetInteger("ATTRIBUTE")) {
                        game.attribute = static_cast<u32>(*v);
                    }
                }
                if (std::filesystem::is_regular_file(patch_sce_sys / "icon0.png", ec)) {
                    meta_dir = patch_sce_sys;
                }
                break;
            }

            const auto patch_sce_sys = game.patch_dir / "sce_sys";
            const auto& installed_meta_dir =
                !game.patch_dir.empty() &&
                        std::filesystem::is_regular_file(patch_sce_sys / "param.sfo", ec)
                    ? patch_sce_sys
                    : base_sce_sys;
            const auto installed_meta_mount =
                fmt::format("/system_data/priv/appmeta/{}{}", game.is_external ? "external/" : "",
                            game.title_id);
            const auto installed_meta_path = user_dir / installed_meta_mount.substr(1);
            // ShellCore compares the installed SFO against the one it reads from app.pkg.
            if (game.is_external ||
                !std::filesystem::is_regular_file(installed_meta_path / "param.sfo", ec)) {
                mnt->Mount(installed_meta_dir, installed_meta_mount, true);
            }

            mnt->Mount(meta_dir, fmt::format("/user/appmeta/{}", game.title_id), true);
            if (!game.is_external) {
                mnt->Mount(game.game_dir, fmt::format("/user/app/{}", game.title_id), true);
                if (!game.patch_dir.empty()) {
                    mnt->Mount(game.patch_dir, fmt::format("/user/patch/{}", game.title_id), true);
                }
                ++internal_count;
            } else {
                mnt->Mount(game.game_dir, fmt::format("/mnt/ext0/user/app/{}", game.title_id),
                           true);
                mnt->Mount(meta_dir, fmt::format("/mnt/ext0/user/appmeta/{}", game.title_id), true);
                const auto addons = addon_dir / game.title_id;
                if (std::filesystem::is_directory(addons, ec)) {
                    mnt->Mount(addons, fmt::format("/mnt/ext0/user/addcont/{}", game.title_id),
                               true);
                }
                mnt->Mount(meta_dir, fmt::format("/user/appmeta/external/{}", game.title_id), true);
                if (!game.patch_dir.empty()) {
                    mnt->Mount(game.patch_dir,
                               fmt::format("/mnt/ext0/user/patch/{}", game.title_id), true);
                }
                ++external_count;
            }
            result.games.push_back(std::move(game));
        }
    }

    result.has_external_storage = !ext_storage_volumes.empty();
    mnt->SetExternalStoragePaths(std::move(ext_storage_volumes));
    if (internal_count > 0 || external_count > 0) {
        LOG_INFO(Loader, "Mounted {} internal and {} external game directories for VSH",
                 internal_count, external_count);
    }
    return result;
}

struct VshAddonMetadata {
    std::string title;
    std::string icon_url;
    bool license_only;
};

struct VshAddonIcon {
    std::filesystem::path path;
    std::string request;
};

constexpr std::string_view VshAddonImageOrigin = "https://image.api.np.km.playstation.net";

void DownloadVshAddonIcons(std::stop_token stop, const std::vector<VshAddonIcon>& icons) {
    httplib::Client client(std::string{VshAddonImageOrigin});
    client.set_connection_timeout(5);
    client.set_read_timeout(10);
    client.set_max_timeout(10000);
    constexpr size_t max_icon_bytes = 1024 * 1024;
    for (const auto& icon : icons) {
        if (stop.stop_requested()) {
            return;
        }
        std::error_code ec;
        if (std::filesystem::is_regular_file(icon.path, ec)) {
            continue;
        }
        std::vector<char> png;
        const auto result = client.Get(icon.request, [&](const char* data, size_t size) {
            if (stop.stop_requested() || size > max_icon_bytes - png.size()) {
                return false;
            }
            png.insert(png.end(), data, data + size);
            return true;
        });
        constexpr std::string_view signature = "\x89PNG\r\n\x1a\n";
        if (!result || result->status != 200 || png.size() < signature.size() ||
            !std::string_view(png.data(), png.size()).starts_with(signature)) {
            LOG_WARNING(Loader, "Unable to download VSH add-on icon {}", icon.path.string());
            continue;
        }
        auto temporary = icon.path;
        temporary += fmt::format(".{:08x}.tmp", std::random_device{}());
        std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
        file.write(png.data(), static_cast<std::streamsize>(png.size()));
        file.close();
        if (file && !std::filesystem::is_regular_file(icon.path, ec)) {
            std::filesystem::rename(temporary, icon.path, ec);
            if (!ec) {
                continue;
            }
        }
        std::filesystem::remove(temporary, ec);
    }
}

std::unordered_map<std::string, VshAddonMetadata> ReadVshAddonMetadata(
    const std::filesystem::path& system_data_dir, const VshGameScanResult& scan) {
    std::unordered_set<std::string_view> installed_titles;
    std::unordered_set<std::string> services;
    for (const auto& game : scan.games) {
        installed_titles.insert(game.title_id);
        if (const auto separator = game.content_id.rfind('-'); separator != std::string::npos) {
            services.insert(game.content_id.substr(0, separator));
        }
        services.insert(game.addon_service_ids.begin(), game.addon_service_ids.end());
    }
    const auto* user = UserSettings.GetUserManager().GetUserByPlayerIndex(1);
    if (installed_titles.empty()) {
        return {};
    }
    const auto license_dir =
        user ? EmulatorSettings.GetHomeDir() / fmt::format("{:08x}", user->user_id) / "license"
             : std::filesystem::path{};
    const std::array metadata_paths{
        system_data_dir / "priv/license/entitlement.db",
        Common::FS::GetUserPath(Common::FS::PathType::GameDataDir) /
            "sys_priv/license/entitlement.db",
    };
    constexpr auto label_offset = Libraries::AppContent::ORBIS_APP_CONTENT_ENTITLEMENT_LABEL_OFFSET;
    constexpr auto label_size = Libraries::AppContent::ORBIS_NP_UNIFIED_ENTITLEMENT_LABEL_SIZE - 1;
    std::unordered_map<std::string, RIF> licenses;
    std::unordered_map<std::string, VshAddonMetadata> addons;
    for (const auto& path : metadata_paths) {
        sqlite3* raw_db = nullptr;
        const auto utf8_path = Common::FS::PathToUTF8String(path);
        const int result =
            sqlite3_open_v2(utf8_path.c_str(), &raw_db, SQLITE_OPEN_READONLY, nullptr);
        std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw_db, sqlite3_close);
        if (result != SQLITE_OK) {
            continue;
        }
        sqlite3_stmt* raw_tables = nullptr;
        if (sqlite3_prepare_v2(db.get(),
                               "SELECT name FROM sqlite_master WHERE type='table' AND "
                               "name GLOB 'entitlement_[0-9]*' ORDER BY name",
                               -1, &raw_tables, nullptr) != SQLITE_OK) {
            continue;
        }
        std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> tables(raw_tables,
                                                                          sqlite3_finalize);
        while (sqlite3_step(tables.get()) == SQLITE_ROW) {
            const std::string_view table{
                reinterpret_cast<const char*>(sqlite3_column_text(tables.get(), 0))};
            if (!std::ranges::all_of(table.substr(sizeof("entitlement_") - 1),
                                     [](char c) { return c >= '0' && c <= '9'; })) {
                continue;
            }
            const auto query =
                fmt::format("SELECT Entitlement_id, CASE WHEN json_valid(JSON) THEN "
                            "json_extract(JSON, '$.game_meta.name') END, "
                            "CASE WHEN json_valid(JSON) THEN "
                            "json_extract(JSON, '$.game_meta.icon_url') END, "
                            "Package_type='PS4AL' FROM {} "
                            "WHERE Package_type IN ('PS4AC', 'PS4AL') AND Active_flag=1",
                            table);
            sqlite3_stmt* raw_rows = nullptr;
            if (sqlite3_prepare_v2(db.get(), query.c_str(), -1, &raw_rows, nullptr) != SQLITE_OK) {
                continue;
            }
            std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> rows(raw_rows,
                                                                            sqlite3_finalize);
            while (sqlite3_step(rows.get()) == SQLITE_ROW) {
                const auto* id = reinterpret_cast<const char*>(sqlite3_column_text(rows.get(), 0));
                const auto* title =
                    reinterpret_cast<const char*>(sqlite3_column_text(rows.get(), 1));
                const auto* icon_url =
                    reinterpret_cast<const char*>(sqlite3_column_text(rows.get(), 2));
                const bool license_only = sqlite3_column_int(rows.get(), 3) != 0;
                if (!id || (license_only && (!user || !title || *title == '\0'))) {
                    continue;
                }
                const std::string_view content_id{id};
                if (content_id.size() != label_offset + label_size ||
                    content_id[label_offset - 1] != '-' ||
                    !std::ranges::all_of(content_id, [](char c) {
                        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '_' ||
                               c == '-';
                    })) {
                    continue;
                }
                if (!license_only) {
                    if (icon_url && *icon_url != '\0' &&
                        installed_titles.contains(content_id.substr(7, 9))) {
                        addons.try_emplace(id, VshAddonMetadata{"", icon_url, false});
                    }
                    continue;
                }
                const std::string service{content_id.substr(0, label_offset - 1)};
                if (!services.contains(service)) {
                    continue;
                }
                const auto [it, loaded] = licenses.try_emplace(service);
                if (loaded) {
                    it->second.Open(license_dir / (service + ".idx"),
                                    license_dir / (service + ".rif"));
                }
                const auto& entitlements = it->second.GetAllEntitlements();
                const auto entitlement =
                    entitlements.find(std::string(content_id.substr(label_offset)));
                if (entitlement == entitlements.end() ||
                    entitlement->second.content_type != RIF_CONTENT_TYPE_PS4AL) {
                    continue;
                }
                const auto& rif_id = entitlement->second.content_id;
                if (content_id == std::string_view(rif_id, strnlen(rif_id, sizeof(rif_id)))) {
                    addons.try_emplace(id, VshAddonMetadata{title, icon_url ? icon_url : "", true});
                }
            }
        }
    }
    return addons;
}

void SyncVshAddonCatalog(const std::filesystem::path& user_dir,
                         const std::filesystem::path& system_data_dir,
                         const VshGameScanResult& scan, Core::FileSys::MntPoints* mnt,
                         std::vector<VshAddonIcon>& icons) {
    const auto addon_root = EmulatorSettings.GetAddonInstallDir();
    std::error_code ec;
    std::filesystem::directory_iterator games(addon_root, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        return;
    }
    const auto addon_metadata = ReadVshAddonMetadata(system_data_dir, scan);
    const auto mms_dir = system_data_dir / "priv/mms";
    std::filesystem::create_directories(mms_dir, ec);
    if (ec) {
        return;
    }

    const auto catalog_path = mms_dir / "addcont.db";
    const bool new_catalog = !std::filesystem::exists(catalog_path, ec);
    const auto catalog = Common::FS::PathToUTF8String(catalog_path);
    sqlite3* raw_db = nullptr;
    const int open_result = sqlite3_open_v2(catalog.c_str(), &raw_db,
                                            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw_db, sqlite3_close);
    if (open_result != SQLITE_OK) {
        LOG_WARNING(Loader, "Failed to open VSH add-on catalog {}", catalog);
        return;
    }
    sqlite3_busy_timeout(db.get(), 3000);

    constexpr std::array languages{
        "JAPANESE",   "ENGLISH_US",    "FRENCH",     "SPANISH",   "GERMAN",     "ITALIAN",
        "DUTCH",      "PORTUGUESE_PT", "RUSSIAN",    "KOREAN",    "CHINESE_T",  "CHINESE_S",
        "FINNISH",    "SWEDISH",       "DANISH",     "NORWEGIAN", "POLISH",     "PORTUGUESE_BR",
        "ENGLISH_GB", "TURKISH",       "SPANISH_LA", "ARABIC",    "FRENCH_CA",  "CZECH",
        "HUNGARIAN",  "GREEK",         "ROMANIAN",   "THAI",      "VIETNAMESE", "INDONESIAN",
        "UKRAINIAN",
    };
    std::string schema = "CREATE TABLE IF NOT EXISTS addcont ("
                         "id INTEGER PRIMARY KEY AUTOINCREMENT NOT NULL, "
                         "title_id TEXT, dir_name TEXT, content_id TEXT, title TEXT, "
                         "version INTEGER, attribute TEXT, status INTEGER";
    std::string columns = "title_id, dir_name, content_id, title, version, attribute, status";
    std::string values = "?1, ?2, ?3, ?4, ?5, ?6, ?7";
    for (size_t i = 0; i < languages.size(); ++i) {
        schema += fmt::format(", titles_{} TEXT", languages[i]);
        columns += fmt::format(", titles_{}", languages[i]);
        values += fmt::format(", ?{}", i + 8);
    }
    schema += ");"
              "CREATE INDEX IF NOT EXISTS addcont_index ON addcont(title_id, dir_name, status);"
              "CREATE UNIQUE INDEX IF NOT EXISTS addcont_unique_index ON addcont(content_id);"
              "CREATE TABLE IF NOT EXISTS shadps4_addcont (id INTEGER PRIMARY KEY);";
    if (new_catalog) {
        schema += "PRAGMA user_version = 4;";
    }
    if (sqlite3_exec(db.get(), "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_exec(db.get(), schema.c_str(), nullptr, nullptr, nullptr) != SQLITE_OK ||
        sqlite3_exec(db.get(),
                     "DELETE FROM addcont WHERE id IN (SELECT id FROM shadps4_addcont);"
                     "DELETE FROM shadps4_addcont;",
                     nullptr, nullptr, nullptr) != SQLITE_OK) {
        LOG_WARNING(Loader, "Failed to initialize VSH add-on catalog: {}",
                    sqlite3_errmsg(db.get()));
        return;
    }

    const auto insert =
        fmt::format("INSERT OR IGNORE INTO addcont ({}) VALUES ({})", columns, values);
    sqlite3_stmt* raw_stmt = nullptr;
    if (sqlite3_prepare_v2(db.get(), insert.c_str(), -1, &raw_stmt, nullptr) != SQLITE_OK) {
        LOG_WARNING(Loader, "Failed to prepare VSH add-on sync: {}", sqlite3_errmsg(db.get()));
        return;
    }
    std::unique_ptr<sqlite3_stmt, decltype(&sqlite3_finalize)> stmt(raw_stmt, sqlite3_finalize);
    constexpr auto label_offset = Libraries::AppContent::ORBIS_APP_CONTENT_ENTITLEMENT_LABEL_OFFSET;
    const auto register_addon = [&](std::string_view title_id, std::string_view content_id,
                                    std::string_view title, const PSF* psf) {
        const auto label = content_id.substr(label_offset);
        const auto bind_text = [&](int column, std::string_view value) {
            sqlite3_bind_text(stmt.get(), column, value.data(), static_cast<int>(value.size()),
                              SQLITE_TRANSIENT);
        };
        sqlite3_reset(stmt.get());
        bind_text(1, title_id);
        bind_text(2, label);
        bind_text(3, content_id);
        bind_text(4, title);
        // MMS stores the add-on flags in version and the SFO version in attribute.
        constexpr int installed_addon_flags = 0x20000000;
        constexpr int installed_status = 0;
        sqlite3_bind_int(stmt.get(), 5, installed_addon_flags);
        bind_text(6, psf ? psf->GetString("VERSION").value_or("01.00") : "01.00");
        sqlite3_bind_int(stmt.get(), 7, installed_status);
        for (size_t i = 0; i < languages.size(); ++i) {
            bind_text(static_cast<int>(i + 8),
                      psf ? psf->GetString(fmt::format("TITLE_{:02}", i)).value_or("") : "");
        }
        if (sqlite3_step(stmt.get()) != SQLITE_DONE ||
            (sqlite3_changes(db.get()) != 0 &&
             sqlite3_exec(db.get(), "INSERT INTO shadps4_addcont VALUES (last_insert_rowid())",
                          nullptr, nullptr, nullptr) != SQLITE_OK)) {
            LOG_WARNING(Loader, "Failed to register VSH add-on {}: {}", content_id,
                        sqlite3_errmsg(db.get()));
            return false;
        }
        return true;
    };
    const auto queue_icon = [&](std::string_view relative, std::string_view request) {
        const auto metadata = user_dir / "appmeta/addcont" / relative;
        const auto icon = metadata / "icon0.png";
        std::error_code icon_ec;
        if (std::filesystem::is_regular_file(icon, icon_ec)) {
            return metadata;
        }
        if (!request.starts_with(VshAddonImageOrigin)) {
            return std::filesystem::path{};
        }
        request.remove_prefix(VshAddonImageOrigin.size());
        if (!request.starts_with("/images/?") ||
            request.find_first_of("\r\n") != std::string_view::npos) {
            return std::filesystem::path{};
        }
        std::filesystem::create_directories(metadata, icon_ec);
        if (icon_ec) {
            return std::filesystem::path{};
        }
        icons.push_back({icon, std::string(request)});
        return metadata;
    };
    std::unordered_set<std::string> mounted_addons;
    for (const auto& game : games) {
        const auto title_id = Common::FS::PathToUTF8String(game.path().filename());
        const auto installed =
            std::ranges::find(scan.games, title_id, &VshDiscoveredGame::title_id);
        if (installed == scan.games.end() || !game.is_directory(ec)) {
            continue;
        }
        for (const auto& addon : std::filesystem::directory_iterator(game.path(), ec)) {
            const auto metadata = addon.path() / "sce_sys";
            PSF psf;
            if (!addon.is_directory(ec) || !psf.Open(metadata / "param.sfo") ||
                psf.GetString("TITLE_ID") != title_id || psf.GetString("CATEGORY") != "ac") {
                continue;
            }
            const auto content_id = psf.GetString("CONTENT_ID");
            constexpr auto label_size =
                Libraries::AppContent::ORBIS_NP_UNIFIED_ENTITLEMENT_LABEL_SIZE - 1;
            if (!content_id || content_id->size() != label_offset + label_size ||
                content_id->substr(7, title_id.size()) != title_id) {
                continue;
            }
            const auto label = content_id->substr(label_offset);
            const auto relative = fmt::format("{}/{}", title_id, label);
            if (label.find_first_of("/\\") != std::string_view::npos ||
                !mounted_addons.insert(relative).second) {
                continue;
            }

            if (!register_addon(title_id, *content_id, psf.GetString("TITLE").value_or(label),
                                &psf)) {
                return;
            }

            if (Common::FS::PathToUTF8String(addon.path().filename()) != label) {
                mnt->Mount(addon.path(), fmt::format("/user/addcont/{}", relative), true);
            }
            if (installed->is_external) {
                mnt->Mount(addon.path(), fmt::format("/mnt/ext0/user/addcont/{}", relative), true);
            }
            std::filesystem::path artwork;
            std::error_code icon_ec;
            if (!std::filesystem::is_regular_file(metadata / "icon0_16.png", icon_ec) &&
                !std::filesystem::is_regular_file(metadata / "icon0.png", icon_ec)) {
                const auto info = addon_metadata.find(std::string(*content_id));
                artwork =
                    queue_icon(relative, info == addon_metadata.end() ? std::string_view{}
                                                                      : info->second.icon_url);
            }
            mnt->Mount(metadata, fmt::format("/user/appmeta/addcont/{}", relative), true,
                       std::nullopt, artwork);
        }
        if (ec) {
            LOG_WARNING(Loader, "Unable to scan VSH add-ons for {}: {}", title_id, ec.message());
            return;
        }
    }
    // License-only records provide metadata to the UI; RifManager evaluates the license.
    for (const auto& [content_id, addon] : addon_metadata) {
        if (addon.license_only && !register_addon(std::string_view(content_id).substr(7, 9),
                                                  content_id, addon.title, nullptr)) {
            return;
        }
    }
    if (sqlite3_exec(db.get(), "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
        LOG_WARNING(Loader, "Failed to save VSH add-on catalog: {}", sqlite3_errmsg(db.get()));
        return;
    }

    for (const auto& [content_id, addon] : addon_metadata) {
        if (!addon.license_only) {
            continue;
        }
        const std::string_view id{content_id};
        const auto relative = fmt::format("{}/{}", id.substr(7, 9), id.substr(label_offset));
        const auto guest = fmt::format("/user/appmeta/addcont/{}", relative);
        if (mounted_addons.contains(relative) || mnt->Exists(guest + "/icon0_16.png") ||
            mnt->Exists(guest + "/icon0.png")) {
            continue;
        }
        queue_icon(relative, addon.icon_url);
    }
}

void SyncVshGamesToAppDb(const std::filesystem::path& host_system_data_dir,
                         VshGameScanResult& scan_result) {
    if (!scan_result.has_enabled_dirs) {
        return;
    }
    const auto app_db_path = host_system_data_dir / "priv" / "mms" / "app.db";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(app_db_path, ec)) {
        return;
    }

    sqlite3* raw_db = nullptr;
    const std::string db_utf8 = Common::FS::PathToUTF8String(app_db_path);
    if (sqlite3_open_v2(db_utf8.c_str(), &raw_db, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
        LOG_WARNING(Loader, "Failed to open {} for VSH game sync: {}", db_utf8,
                    raw_db ? sqlite3_errmsg(raw_db) : "out of memory");
        if (raw_db) {
            sqlite3_close(raw_db);
        }
        return;
    }
    std::unique_ptr<sqlite3, decltype(&sqlite3_close)> db(raw_db, &sqlite3_close);
    sqlite3_busy_timeout(db.get(), 3000);

    std::vector<std::string> browse_tables;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(
                db.get(),
                "SELECT name FROM sqlite_master WHERE type='table' AND name LIKE 'tbl_appbrowse_%'",
                -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto* txt = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                if (!txt) {
                    continue;
                }
                const std::string name(txt);
                const bool safe = std::all_of(name.begin(), name.end(), [](unsigned char c) {
                    return std::isalnum(c) || c == '_';
                });
                if (safe) {
                    browse_tables.push_back(name);
                }
            }
            sqlite3_finalize(stmt);
        }
    }
    if (browse_tables.empty()) {
        return;
    }

    std::unordered_map<std::string, u64> cached_sizes;
    for (const auto& table : browse_tables) {
        const std::string sql =
            fmt::format("SELECT titleId, contentSize FROM {} WHERE contentSize > 0", table);
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(), sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW) {
                const auto* tid = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
                const sqlite3_int64 sz = sqlite3_column_int64(stmt, 1);
                if (tid && sz > 0) {
                    cached_sizes[tid] = static_cast<u64>(sz);
                }
            }
            sqlite3_finalize(stmt);
        }
    }

    std::unordered_set<std::string> discovered_ids;
    discovered_ids.reserve(scan_result.games.size());
    for (auto& game : scan_result.games) {
        discovered_ids.insert(game.title_id);
        if (const auto it = cached_sizes.find(game.title_id); it != cached_sizes.end()) {
            game.content_size = it->second;
        } else {
            game.content_size =
                ComputeDirectorySize(game.game_dir) + ComputeDirectorySize(game.patch_dir);
        }
    }

    const auto has_disc_info = [&](const std::string& title_id) {
        std::error_code disc_ec;
        return std::filesystem::is_regular_file(host_system_data_dir / "priv" / "appmeta" /
                                                    title_id / "disc_info.dat",
                                                disc_ec) ||
               std::filesystem::is_regular_file(host_system_data_dir.parent_path() / "ext0" /
                                                    "system_data" / "priv" / "appmeta" / title_id /
                                                    "disc_info.dat",
                                                disc_ec);
    };

    std::unordered_map<std::string, std::string> prev_source_dirs;
    {
        sqlite3_stmt* src_stmt = nullptr;
        if (sqlite3_prepare_v2(
                db.get(), "SELECT titleId, val FROM tbl_appinfo WHERE key = '_shadps4_source_dir'",
                -1, &src_stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(src_stmt) == SQLITE_ROW) {
                const auto* tid = reinterpret_cast<const char*>(sqlite3_column_text(src_stmt, 0));
                const auto* val = reinterpret_cast<const char*>(sqlite3_column_text(src_stmt, 1));
                if (tid && val) {
                    prev_source_dirs[tid] = val;
                }
            }
            sqlite3_finalize(src_stmt);
        }
    }

    const std::string now_str = FormatUtcTimestamp();
    if (sqlite3_exec(db.get(), "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        LOG_WARNING(Loader, "Failed to begin app.db transaction: {}", sqlite3_errmsg(db.get()));
        return;
    }

    bool ok = true;
    sqlite3_stmt* info_stmt = nullptr;
    sqlite3_stmt* clear_titles_stmt = nullptr;
    ok = sqlite3_prepare_v2(db.get(),
                            "DELETE FROM tbl_appinfo WHERE titleId = ?1 "
                            "AND key GLOB 'TITLE_[0-9][0-9]'",
                            -1, &clear_titles_stmt, nullptr) == SQLITE_OK;
    if (ok &&
        sqlite3_prepare_v2(
            db.get(), "INSERT OR REPLACE INTO tbl_appinfo(titleId, key, val) VALUES(?1, ?2, ?3)",
            -1, &info_stmt, nullptr) == SQLITE_OK) {
        const auto put_text = [&](const std::string& tid, const char* key, const std::string& val) {
            sqlite3_reset(info_stmt);
            sqlite3_clear_bindings(info_stmt);
            sqlite3_bind_text(info_stmt, 1, tid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(info_stmt, 2, key, -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(info_stmt, 3, val.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(info_stmt) != SQLITE_DONE) {
                ok = false;
            }
        };
        const auto put_int = [&](const std::string& tid, const char* key, sqlite3_int64 val) {
            sqlite3_reset(info_stmt);
            sqlite3_clear_bindings(info_stmt);
            sqlite3_bind_text(info_stmt, 1, tid.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(info_stmt, 2, key, -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(info_stmt, 3, val);
            if (sqlite3_step(info_stmt) != SQLITE_DONE) {
                ok = false;
            }
        };

        for (const auto& game : scan_result.games) {
            sqlite3_reset(clear_titles_stmt);
            sqlite3_bind_text(clear_titles_stmt, 1, game.title_id.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(clear_titles_stmt) != SQLITE_DONE) {
                ok = false;
                break;
            }
            const int hdd_location = game.is_external ? 1 : 0;
            const std::string meta_path = fmt::format("/user/appmeta/{}", game.title_id);
            const std::string org_path = game.is_external
                                             ? fmt::format("/mnt/ext0/user/app/{}", game.title_id)
                                             : fmt::format("/user/app/{}", game.title_id);
            put_text(game.title_id, "TITLE_ID", game.title_id);
            put_text(game.title_id, "TITLE", game.title_name);
            for (const auto& [key, title] : game.localized_titles) {
                put_text(game.title_id, key.c_str(), title);
            }
            put_text(game.title_id, "CONTENT_ID", game.content_id);
            for (size_t i = 0; i < game.addon_service_ids.size(); ++i) {
                const auto key = fmt::format("SERVICE_ID_ADDCONT_ADD_{}", i + 1);
                const auto& service = game.addon_service_ids[i];
                if (service.empty()) {
                    put_int(game.title_id, key.c_str(), 0);
                } else {
                    put_text(game.title_id, key.c_str(), service);
                }
            }
            put_text(game.title_id, "CATEGORY", game.category);
            put_text(game.title_id, "VERSION", game.version);
            put_text(game.title_id, "APP_VER", game.app_ver);
            put_text(game.title_id, "FORMAT", game.format);
            put_text(game.title_id, "_metadata_path", meta_path);
            put_text(game.title_id, "_org_path", org_path);
            put_text(game.title_id, "_shadps4_source_dir", game.source_dir);
            put_text(game.title_id, "#_mtime", now_str);
            put_int(game.title_id, "APP_TYPE", game.app_type);
            put_int(game.title_id, "ATTRIBUTE", game.attribute);
            put_int(game.title_id, "ATTRIBUTE_INTERNAL", 0);
            put_int(game.title_id, "DISP_LOCATION_1", 0);
            put_int(game.title_id, "DISP_LOCATION_2", 0);
            put_int(game.title_id, "DOWNLOAD_DATA_SIZE", 0);
            put_int(game.title_id, "PARENTAL_LEVEL", game.parental_level);
            put_int(game.title_id, "PT_PARAM", 0);
            put_int(game.title_id, "SELF_2MIB_PAGE_AMOUNT", 0);
            put_int(game.title_id, "SYSTEM_VER", game.system_ver);
            put_int(game.title_id, "_contents_location", 0);
            put_int(game.title_id, "_current_slot", 0);
            put_int(game.title_id, "_disable_live_detail", 0);
            if (has_disc_info(game.title_id)) {
                put_int(game.title_id, "_disc_copy_type", 0);
            }
            put_int(game.title_id, "_hdd_location", hdd_location);
            put_int(game.title_id, "_external_hdd_app_status", 0);
            put_int(game.title_id, "_path_info", 0);
            put_int(game.title_id, "_path_info_2", 0);
            put_int(game.title_id, "_sort_priority", 100);
            put_int(game.title_id, "_uninstallable", 1);
            put_int(game.title_id, "_view_category", 0);
            put_int(game.title_id, "_working_status", 0);
            put_int(game.title_id, "#_contents_status", 0);
        }
        sqlite3_finalize(info_stmt);
    } else {
        ok = false;
    }
    sqlite3_finalize(clear_titles_stmt);

    std::unordered_set<std::string> pruned_titles;
    std::unordered_set<std::string> disconnected_titles;

    const std::string language_key =
        fmt::format("TITLE_{:02}", EmulatorSettings.GetConsoleLanguage());
    for (const auto& table : browse_tables) {
        if (!ok) {
            break;
        }
        sqlite3_int64 next_access_index = 0;
        {
            const std::string max_sql =
                fmt::format("SELECT COALESCE(MAX(lastAccessIndex), 0) FROM {}", table);
            sqlite3_stmt* max_stmt = nullptr;
            if (sqlite3_prepare_v2(db.get(), max_sql.c_str(), -1, &max_stmt, nullptr) ==
                SQLITE_OK) {
                if (sqlite3_step(max_stmt) == SQLITE_ROW) {
                    next_access_index = sqlite3_column_int64(max_stmt, 0);
                }
                sqlite3_finalize(max_stmt);
            }
        }

        const std::string upsert_sql =
            fmt::format("INSERT INTO {} ("
                        "titleId, contentId, titleName, metaDataPath, lastAccessTime,"
                        "contentStatus, onDisc, parentalLevel, visible, sortPriority,"
                        "pathInfo, lastAccessIndex, dispLocation, canRemove, category,"
                        "contentType, pathInfo2, presentBoxStatus, entitlement, contentSize,"
                        "installDate, platform, uiCategory, disableLiveDetail, linkType,"
                        "folderType, positionInFolder, hddLocation, externalHddAppStatus, mTime,"
                        "freePsPlusContent, entitlementActiveFlag, sizeOtherHdd, entitlementHidden,"
                        "preorderPlaceholderFlag, entitlementStatusServiceType"
                        ") VALUES ("
                        "?1, ?2, ?3, ?4, ?5,"
                        "0, ?11, ?6, 1, 100,"
                        "0, ?7, 5, 1, ?8,"
                        "0, 0, 0, 0, ?9,"
                        "?5, 0, 'game', 0, 0,"
                        "0, 0, ?10, 0, ?5,"
                        "0, 0, 0, 0,"
                        "0, 0"
                        ") ON CONFLICT(titleId) DO UPDATE SET "
                        "contentId = excluded.contentId,"
                        "titleName = excluded.titleName,"
                        "metaDataPath = excluded.metaDataPath,"
                        "contentStatus = 0,"
                        "onDisc = CASE WHEN excluded.onDisc != 0 THEN excluded.onDisc ELSE onDisc "
                        "END,"
                        "parentalLevel = excluded.parentalLevel,"
                        "visible = 1,"
                        "category = excluded.category,"
                        "contentSize = excluded.contentSize,"
                        "hddLocation = excluded.hddLocation,"
                        "externalHddAppStatus = 0,"
                        "mTime = excluded.mTime",
                        table);

        sqlite3_stmt* upsert_stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(), upsert_sql.c_str(), -1, &upsert_stmt, nullptr) ==
            SQLITE_OK) {
            for (const auto& game : scan_result.games) {
                const std::string meta_path = fmt::format("/user/appmeta/{}", game.title_id);
                sqlite3_reset(upsert_stmt);
                sqlite3_clear_bindings(upsert_stmt);
                sqlite3_bind_text(upsert_stmt, 1, game.title_id.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(upsert_stmt, 2, game.content_id.c_str(), -1, SQLITE_TRANSIENT);
                const auto localized_title = game.localized_titles.find(language_key);
                const auto& title = localized_title != game.localized_titles.end()
                                        ? localized_title->second
                                        : game.title_name;
                sqlite3_bind_text(upsert_stmt, 3, title.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(upsert_stmt, 4, meta_path.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(upsert_stmt, 5, now_str.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(upsert_stmt, 6, game.parental_level);
                sqlite3_bind_int64(upsert_stmt, 7, ++next_access_index);
                sqlite3_bind_text(upsert_stmt, 8, game.category.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_bind_int64(upsert_stmt, 9, static_cast<sqlite3_int64>(game.content_size));
                sqlite3_bind_int64(upsert_stmt, 10, game.is_external ? 1 : 0);
                sqlite3_bind_int(upsert_stmt, 11, has_disc_info(game.title_id) ? 1 : 0);
                if (sqlite3_step(upsert_stmt) != SQLITE_DONE) {
                    ok = false;
                    break;
                }
            }
            sqlite3_finalize(upsert_stmt);
        } else {
            ok = false;
        }

        std::vector<std::pair<std::string, int>> stale_rows;
        {
            const std::string sel_sql = fmt::format(
                "SELECT titleId, COALESCE(hddLocation, 0) FROM {} "
                "WHERE canRemove = 1 AND titleId NOT LIKE 'NPXS%' AND COALESCE(onDisc, 0) != 2",
                table);
            sqlite3_stmt* sel_stmt = nullptr;
            if (sqlite3_prepare_v2(db.get(), sel_sql.c_str(), -1, &sel_stmt, nullptr) ==
                SQLITE_OK) {
                while (sqlite3_step(sel_stmt) == SQLITE_ROW) {
                    const auto* tid =
                        reinterpret_cast<const char*>(sqlite3_column_text(sel_stmt, 0));
                    if (tid && !discovered_ids.contains(tid)) {
                        stale_rows.emplace_back(tid, sqlite3_column_int(sel_stmt, 1));
                    }
                }
                sqlite3_finalize(sel_stmt);
            }
        }

        sqlite3_stmt* del_stmt = nullptr;
        sqlite3_stmt* disc_stmt = nullptr;
        const std::string del_sql = fmt::format("DELETE FROM {} WHERE titleId = ?1", table);
        const std::string disc_sql = fmt::format(
            "UPDATE {} SET hddLocation = 1, externalHddAppStatus = 1 WHERE titleId = ?1", table);
        sqlite3_prepare_v2(db.get(), del_sql.c_str(), -1, &del_stmt, nullptr);
        sqlite3_prepare_v2(db.get(), disc_sql.c_str(), -1, &disc_stmt, nullptr);
        for (const auto& [tid, hdd_loc] : stale_rows) {
            bool keep_disconnected = false;
            if (const auto src_it = prev_source_dirs.find(tid);
                src_it != prev_source_dirs.end() && !src_it->second.empty()) {
                keep_disconnected = scan_result.disconnected_dirs.contains(src_it->second);
            } else {
                keep_disconnected = hdd_loc == 1 && scan_result.has_unmounted_external;
            }
            if (keep_disconnected) {
                if (disc_stmt) {
                    sqlite3_reset(disc_stmt);
                    sqlite3_bind_text(disc_stmt, 1, tid.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(disc_stmt);
                }
                disconnected_titles.insert(tid);
            } else {
                if (del_stmt) {
                    sqlite3_reset(del_stmt);
                    sqlite3_bind_text(del_stmt, 1, tid.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(del_stmt);
                }
                pruned_titles.insert(tid);
            }
        }
        if (del_stmt) {
            sqlite3_finalize(del_stmt);
        }
        if (disc_stmt) {
            sqlite3_finalize(disc_stmt);
        }
    }

    if (ok && !disconnected_titles.empty()) {
        sqlite3_stmt* upd_stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(),
                               "INSERT OR REPLACE INTO tbl_appinfo(titleId, key, val) "
                               "VALUES(?1, '_external_hdd_app_status', 1)",
                               -1, &upd_stmt, nullptr) == SQLITE_OK) {
            for (const auto& tid : disconnected_titles) {
                sqlite3_reset(upd_stmt);
                sqlite3_bind_text(upd_stmt, 1, tid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(upd_stmt);
            }
            sqlite3_finalize(upd_stmt);
        }
    }

    if (ok && !pruned_titles.empty()) {
        sqlite3_stmt* del_info_stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(), "DELETE FROM tbl_appinfo WHERE titleId = ?1", -1,
                               &del_info_stmt, nullptr) == SQLITE_OK) {
            for (const auto& tid : pruned_titles) {
                if (disconnected_titles.contains(tid)) {
                    continue;
                }
                sqlite3_reset(del_info_stmt);
                sqlite3_bind_text(del_info_stmt, 1, tid.c_str(), -1, SQLITE_TRANSIENT);
                sqlite3_step(del_info_stmt);
            }
            sqlite3_finalize(del_info_stmt);
        }
    }

    if (ok && scan_result.has_external_storage) {
        // Keep 1 when already initialized so ShellCore skips AppInsertExternalHdd2 on virtual pkgs.
        ok = sqlite3_exec(db.get(),
                          "UPDATE tbl_version SET status = 1 "
                          "WHERE category = 'external_hdd_connected' "
                          "AND EXISTS (SELECT 1 FROM tbl_version "
                          "WHERE category = 'external_hdd_id' AND status != 0);",
                          nullptr, nullptr, nullptr) == SQLITE_OK;
    }

    if (ok && sqlite3_exec(db.get(), "COMMIT;", nullptr, nullptr, nullptr) == SQLITE_OK) {
        LOG_INFO(Loader, "Synced {} game(s) into app.db (pruned={}, disconnected={})",
                 scan_result.games.size(), pruned_titles.size(), disconnected_titles.size());
    } else {
        LOG_WARNING(Loader, "Failed to sync VSH games into app.db: {}", sqlite3_errmsg(db.get()));
        sqlite3_exec(db.get(), "ROLLBACK;", nullptr, nullptr, nullptr);
    }
}

bool WriteBytesIfChanged(const std::filesystem::path& path, const std::vector<u8>& data) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(path, ec) &&
        std::filesystem::file_size(path, ec) == data.size()) {
        std::ifstream existing(path, std::ios::binary);
        if (existing) {
            std::vector<u8> current(data.size());
            if (existing.read(reinterpret_cast<char*>(current.data()),
                              static_cast<std::streamsize>(current.size())) &&
                std::equal(current.begin(), current.end(), data.begin(), data.end())) {
                return false;
            }
        }
    }
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (out) {
        out.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
        return true;
    }
    return false;
}

std::vector<u8> BuildBgftTaskPdb(const std::string& content_id, const std::string& title_id,
                                 u64 pkg_size) {
    std::vector<u8> buf(4, 0);
    const auto append_record = [&buf](u32 key, const void* val, u32 val_size) {
        const size_t base = buf.size();
        buf.resize(base + 12 + val_size);
        std::memcpy(buf.data() + base + 0, &key, sizeof(key));
        std::memcpy(buf.data() + base + 4, &val_size, sizeof(val_size));
        std::memcpy(buf.data() + base + 8, &val_size, sizeof(val_size));
        if (val_size > 0) {
            std::memcpy(buf.data() + base + 12, val, val_size);
        }
    };
    const auto append_u8 = [&](u32 key, u8 v) { append_record(key, &v, sizeof(v)); };
    const auto append_u32 = [&](u32 key, u32 v) { append_record(key, &v, sizeof(v)); };
    const auto append_u64 = [&](u32 key, u64 v) { append_record(key, &v, sizeof(v)); };
    const auto append_str = [&](u32 key, std::string_view s) {
        append_record(key, s.data(), static_cast<u32>(s.size()));
    };

    const std::string resolved_cid = content_id.size() > 15
                                         ? content_id
                                         : fmt::format("IV0000-{}_00-0000000000000000", title_id);
    // Split-PKG piece manifest JSON parsed by SceShellCore 0xafc7b0 / 0xafe856 / 0xa6e2c0.
    const std::string pieces_json = fmt::format(
        R"({{"numberOfSplitFiles":1,"pieces":[{{"url":"http://127.0.0.1/app","fileOffset":0,"fileSize":{}}}]}})",
        pkg_size);

    // Keys and formats verified against SceShellCore BGFT 0xa88e00 / 0xa58690 / 0xa8e9c0 /
    // 0xa8ef64 / 0xa49b96 / 0xa8f518.
    append_u32(0x64, 3);
    append_u32(0x6b, 6);
    append_u32(0x65, 0);
    append_u8(0x78, 0);
    append_u8(0x66, 0);
    append_u32(0x68, 0xffffffffu);
    append_u32(0x6d, 0);
    append_u32(0x72, 0);
    append_u8(0x97, 0);
    append_u32(0x98, 0);
    append_u8(0x8c, 0);
    append_u64(0x76, 0);
    append_str(0x74, resolved_cid);
    append_u64(0x193, 0xffffffffffffffffULL);
    append_u32(0x19a, 2);
    append_u8(0x19d, 0);
    append_u32(0x70, 0);
    append_str(0x1388, "http://127.0.0.1/app");
    append_str(0x1390, pieces_json);
    return buf;
}

void SyncVshGamesToBgft(const std::filesystem::path& user_dir,
                        const std::filesystem::path& host_system_data_dir,
                        const std::filesystem::path& host_ext0_dir,
                        const VshGameScanResult& scan_result, Core::FileSys::MntPoints* mnt) {
    if (!scan_result.has_enabled_dirs) {
        return;
    }

    std::unordered_set<std::string> active_internal_tasks;
    std::unordered_set<std::string> active_external_tasks;
    u32 internal_idx = 0;
    u32 external_idx = 0;

    for (const auto& game : scan_result.games) {
        const u32 task_id =
            game.is_external ? (0x10000001u + external_idx++) : (0x00000001u + internal_idx++);
        const std::string task_name = fmt::format("{:08x}", task_id);
        const std::filesystem::path task_dir =
            (game.is_external ? (host_ext0_dir / "user" / "bgft") : (user_dir / "bgft")) / "task" /
            task_name;
        const std::filesystem::path pfs_pbm_path =
            (game.is_external ? (host_ext0_dir / "system_data") : host_system_data_dir) / "playgo" /
            game.title_id / "pfs.pbm";
        const std::string app_pkg_path =
            game.is_external ? fmt::format("/mnt/ext0/user/app/{}/app.pkg", game.title_id)
                             : fmt::format("/user/app/{}/app.pkg", game.title_id);
        Core::FileSys::FileStat pkg_stat{};
        const u64 pkg_size = (mnt && mnt->Stat(app_pkg_path, pkg_stat) && pkg_stat.size > 0)
                                 ? pkg_stat.size
                                 : 0x20000ULL;

        if (game.is_external) {
            active_external_tasks.insert(task_name);
        } else {
            active_internal_tasks.insert(task_name);
        }

        std::error_code ec;
        std::filesystem::remove(task_dir / "delete", ec);
        const bool pdb_updated = WriteBytesIfChanged(
            task_dir / "d0.pdb", BuildBgftTaskPdb(game.content_id, game.title_id, pkg_size));
        if (pdb_updated) {
            std::filesystem::remove(task_dir / "d1.pdb", ec);
            std::filesystem::remove(task_dir / "f0.pdb", ec);
        } else if (!std::filesystem::is_regular_file(task_dir / "d1.pdb", ec)) {
            std::filesystem::remove(task_dir / "f0.pdb", ec);
        }
        WriteBytesIfChanged(pfs_pbm_path, Core::FileSys::BuildVirtualPpbmData(pkg_size));
    }

    const auto prune_task_root = [](const std::filesystem::path& task_root,
                                    const std::unordered_set<std::string>& keep) {
        std::error_code ec;
        if (!std::filesystem::is_directory(task_root, ec)) {
            return;
        }
        for (const auto& entry : std::filesystem::directory_iterator(task_root, ec)) {
            if (!entry.is_directory(ec)) {
                continue;
            }
            const std::string name = Common::FS::PathToUTF8String(entry.path().filename());
            if (!keep.contains(name)) {
                std::filesystem::remove_all(entry.path(), ec);
            }
        }
    };
    prune_task_root(user_dir / "bgft" / "task", active_internal_tasks);
    prune_task_root(host_ext0_dir / "user" / "bgft" / "task", active_external_tasks);
}

void Emulator::Run(std::filesystem::path file, std::vector<std::string> args,
                   std::optional<std::filesystem::path> p_game_folder,
                   std::vector<std::pair<std::filesystem::path, std::string>> mounts,
                   std::vector<std::string> const& env_vars, bool append_log) {
    Common::SetCurrentThreadName("shadPS4:Main");
    if (waitForDebuggerBeforeRun) {
        Debugger::WaitForDebuggerAttach();
    }

    if (std::filesystem::is_directory(file)) {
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

    const auto mount_usb_dir = Libraries::UsbStorage::GetUsbMountPath();
    std::error_code ec_usb;
    std::filesystem::create_directories(mount_usb_dir, ec_usb);
    mnt->Mount(mount_usb_dir, "/mnt/usb0");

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
            std::filesystem::create_directories(user_dir / "appmeta", ec_sys_ex);
        }
        mnt->Mount(host_system_ex_dir, "/system_ex", true);
        if (const auto common_ex = host_system_ex_dir / "common_ex";
            std::filesystem::exists(common_ex)) {
            mnt->Mount(common_ex, fmt::format("/{}/common_ex", sandbox_root), true);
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
            const auto host_ext0_dir = user_dir / "ext0";
            std::error_code ec_ext0;
            if (std::filesystem::is_directory(host_ext0_dir, ec_ext0)) {
                mnt->Mount(host_ext0_dir, "/mnt/ext0");
            }
            SeedVshUsersFromSettings(user_dir, host_system_data_dir);
            MountVshSystemAppMetadata(user_dir, mnt);
            auto vsh_games = MountVshGameInstallDirs(user_dir, mnt);
            if (!mnt->GetExternalStoragePaths().empty()) {
                const bool had_ext0 = std::filesystem::is_directory(host_ext0_dir, ec_ext0);
                std::filesystem::create_directories(host_ext0_dir / "user" / "app", ec_ext0);
                std::filesystem::create_directories(host_ext0_dir / "user" / "addcont", ec_ext0);
                std::filesystem::create_directories(host_ext0_dir / "user" / "appmeta", ec_ext0);
                std::filesystem::create_directories(host_ext0_dir / "user" / "bgft", ec_ext0);
                std::filesystem::create_directories(host_ext0_dir / "user" / "patch", ec_ext0);
                std::filesystem::create_directories(host_ext0_dir / "system_data", ec_ext0);
                if (!had_ext0) {
                    mnt->Mount(host_ext0_dir, "/mnt/ext0");
                }
                const auto host_ext_tmp_dir = user_dir / "ext_tmp";
                std::filesystem::create_directories(host_ext_tmp_dir, ec_ext0);
                mnt->Mount(host_ext_tmp_dir, "/mnt/ext_tmp");
            }
            std::vector<VshAddonIcon> addon_icons;
            SyncVshAddonCatalog(user_dir, host_system_data_dir, vsh_games, mnt, addon_icons);
            if (!addon_icons.empty()) {
                addon_icon_thread =
                    std::jthread{[icons = std::move(addon_icons)](std::stop_token stop) {
                        DownloadVshAddonIcons(stop, icons);
                    }};
            }
            SyncVshGamesToAppDb(host_system_data_dir, vsh_games);
            SyncVshGamesToBgft(user_dir, host_system_data_dir, host_ext0_dir, vsh_games, mnt);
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
    if (std::filesystem::exists(sys_data_priv_dir)) {
        mnt->Mount(sys_data_priv_dir, fmt::format("/{}/priv", sandbox_root));
    } else {
        const auto sys_priv_dir = mount_data_dir / "sys_priv";
        std::filesystem::create_directories(sys_priv_dir);
        mnt->Mount(sys_priv_dir, fmt::format("/{}/priv", sandbox_root));
    }
    if (const auto system_priv = host_system_dir / "priv"; std::filesystem::exists(system_priv)) {
        for (const auto& entry : std::filesystem::directory_iterator(system_priv)) {
            if (!entry.is_directory() || entry.path().filename() == "lib") {
                continue;
            }
            const auto name = entry.path().filename().string();
            mnt->Mount(entry.path(), fmt::format("/{}/priv/{}", sandbox_root, name), true);
        }
    }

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
        // Include SCE_BOOT_STAT_GLS (0x800) and SCE_BOOT_STAT_AV_CAPTURE (0x1000) so SceShellCore
        // and SceShellUI do not block for 10-30s timeouts waiting on unbooted services.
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
