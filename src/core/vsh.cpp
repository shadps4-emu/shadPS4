// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <httplib.h>
#include <sqlite3.h>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/string_util.h"
#include "core/emulator_settings.h"
#include "core/file_format/psf.h"
#include "core/file_format/rif.h"
#include "core/file_sys/fs.h"
#include "core/libraries/app_content/app_content.h"
#include "core/user_settings.h"
#include "core/vsh.h"

#ifdef _WIN32
#include <Windows.h>
#else
#include <sys/stat.h>
#endif

namespace Core {

namespace {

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
    for (const auto app_dir : {"system/vsh/app", "system_ex/app", "preinst2/app"}) {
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
            if (std::filesystem::is_regular_file(
                    user_dir / "system_ex" / "app" / dir_name / "eboot.bin", ec)) {
                continue;
            }
            const auto base_sce_sys = entry.path() / "sce_sys";
            const auto param_sfo = base_sce_sys / "param.sfo";
            if (!std::filesystem::is_regular_file(param_sfo, ec) ||
                !std::filesystem::is_regular_file(entry.path() / "eboot.bin", ec)) {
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
    if (!license_dir.empty()) {
        for (const auto& service : services) {
            const auto [it, loaded] = licenses.try_emplace(service);
            if (loaded) {
                it->second.Open(license_dir / (service + ".idx"), license_dir / (service + ".rif"));
            }
            for (const auto& [label, rif_data] : it->second.GetAllEntitlements()) {
                if (rif_data.content_type != RIF_CONTENT_TYPE_PS4AL) {
                    continue;
                }
                const std::string_view content_id(
                    rif_data.content_id, strnlen(rif_data.content_id, sizeof(rif_data.content_id)));
                if (content_id.size() != label_offset + label_size ||
                    content_id[label_offset - 1] != '-' ||
                    !std::ranges::all_of(content_id, [](char c) {
                        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || c == '_' ||
                               c == '-';
                    })) {
                    continue;
                }
                addons.try_emplace(std::string(content_id), VshAddonMetadata{label, "", true});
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
    if (std::filesystem::exists(mms_dir / "addcont.db-corrupt", ec) ||
        std::filesystem::exists(mms_dir / "dbr.db-err", ec)) {
        return;
    }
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
    for (size_t i = 0; i < languages.size(); ++i) {
        schema += fmt::format(", titles_{} TEXT", languages[i]);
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

    std::unordered_set<std::string> existing_cols;
    {
        sqlite3_stmt* info_stmt = nullptr;
        if (sqlite3_prepare_v2(db.get(), "PRAGMA table_info(addcont)", -1, &info_stmt, nullptr) ==
            SQLITE_OK) {
            while (sqlite3_step(info_stmt) == SQLITE_ROW) {
                if (const auto* col =
                        reinterpret_cast<const char*>(sqlite3_column_text(info_stmt, 1))) {
                    existing_cols.emplace(col);
                }
            }
            sqlite3_finalize(info_stmt);
        }
    }

    std::string columns = "title_id, dir_name, content_id, title, version, attribute, status";
    std::string values = "?1, ?2, ?3, ?4, ?5, ?6, ?7";
    std::vector<size_t> active_lang_indices;
    active_lang_indices.reserve(languages.size());
    for (size_t i = 0; i < languages.size(); ++i) {
        const std::string col_name = fmt::format("titles_{}", languages[i]);
        if (!existing_cols.empty() && !existing_cols.contains(col_name)) {
            continue;
        }
        active_lang_indices.push_back(i);
        columns += fmt::format(", {}", col_name);
        values += fmt::format(", ?{}", active_lang_indices.size() + 7);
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
        constexpr int installed_addon_flags = 0x20000000;
        constexpr int installed_status = 0;
        sqlite3_bind_int(stmt.get(), 5, installed_addon_flags);
        bind_text(6, psf ? psf->GetString("VERSION").value_or("01.00") : "01.00");
        sqlite3_bind_int(stmt.get(), 7, installed_status);
        for (size_t idx = 0; idx < active_lang_indices.size(); ++idx) {
            const size_t lang_i = active_lang_indices[idx];
            bind_text(static_cast<int>(idx + 8),
                      psf ? psf->GetString(fmt::format("TITLE_{:02}", lang_i)).value_or("") : "");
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
    const auto mms_dir = host_system_data_dir / "priv" / "mms";
    const auto app_db_path = mms_dir / "app.db";
    std::error_code ec;
    if (!std::filesystem::is_regular_file(app_db_path, ec) ||
        std::filesystem::exists(mms_dir / "app.db-corrupt", ec) ||
        std::filesystem::exists(mms_dir / "dbr.db-err", ec)) {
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
    std::string last_error;

    const std::string language_key =
        fmt::format("TITLE_{:02}", EmulatorSettings.GetConsoleLanguage());
    for (const auto& table : browse_tables) {
        if (!ok) {
            break;
        }
        std::unordered_set<std::string> table_cols;
        {
            const std::string pragma_sql = fmt::format("PRAGMA table_info({})", table);
            sqlite3_stmt* col_stmt = nullptr;
            if (sqlite3_prepare_v2(db.get(), pragma_sql.c_str(), -1, &col_stmt, nullptr) ==
                SQLITE_OK) {
                while (sqlite3_step(col_stmt) == SQLITE_ROW) {
                    if (const auto* col =
                            reinterpret_cast<const char*>(sqlite3_column_text(col_stmt, 1))) {
                        table_cols.emplace(col);
                    }
                }
                sqlite3_finalize(col_stmt);
            }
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

        struct BrowseCol {
            const char* name;
            const char* value_expr;
            const char* update_expr;
        };
        static constexpr std::array<BrowseCol, 36> kBrowseCols = {{
            {"titleId", "?1", nullptr},
            {"contentId", "?2", "contentId = excluded.contentId"},
            {"titleName", "?3", "titleName = excluded.titleName"},
            {"metaDataPath", "?4", "metaDataPath = excluded.metaDataPath"},
            {"lastAccessTime", "?5", nullptr},
            {"contentStatus", "0", "contentStatus = 0"},
            {"onDisc", "?11",
             "onDisc = CASE WHEN excluded.onDisc != 0 THEN excluded.onDisc "
             "WHEN onDisc = 2 THEN 0 ELSE onDisc END"},
            {"parentalLevel", "?6", "parentalLevel = excluded.parentalLevel"},
            {"visible", "1", "visible = 1"},
            {"sortPriority", "100", nullptr},
            {"pathInfo", "0", nullptr},
            {"lastAccessIndex", "?7", nullptr},
            {"dispLocation", "5", nullptr},
            {"canRemove", "1", "canRemove = 1"},
            {"category", "?8", "category = excluded.category"},
            {"contentType", "0", nullptr},
            {"pathInfo2", "0", nullptr},
            {"presentBoxStatus", "0", nullptr},
            {"entitlement", "0", nullptr},
            {"contentSize", "?9", "contentSize = excluded.contentSize"},
            {"installDate", "?5", nullptr},
            {"platform", "0", nullptr},
            {"uiCategory", "'game'", nullptr},
            {"disableLiveDetail", "0", nullptr},
            {"linkType", "0", nullptr},
            {"folderType", "0", nullptr},
            {"positionInFolder", "0", nullptr},
            {"hddLocation", "?10", "hddLocation = excluded.hddLocation"},
            {"externalHddAppStatus", "0", "externalHddAppStatus = 0"},
            {"mTime", "?5", "mTime = excluded.mTime"},
            {"freePsPlusContent", "0", nullptr},
            {"entitlementActiveFlag", "0", nullptr},
            {"sizeOtherHdd", "0", nullptr},
            {"entitlementHidden", "0", nullptr},
            {"preorderPlaceholderFlag", "0", nullptr},
            {"entitlementStatusServiceType", "0", nullptr},
        }};

        std::string col_list;
        std::string val_list;
        std::string upd_list;
        for (const auto& col : kBrowseCols) {
            if (!table_cols.empty() && !table_cols.contains(col.name)) {
                continue;
            }
            if (!col_list.empty()) {
                col_list += ", ";
                val_list += ", ";
            }
            col_list += col.name;
            val_list += col.value_expr;
            if (col.update_expr != nullptr) {
                if (!upd_list.empty()) {
                    upd_list += ", ";
                }
                upd_list += col.update_expr;
            }
        }

        const std::string upsert_sql =
            fmt::format("INSERT INTO {} ({}) VALUES ({}) ON CONFLICT(titleId) DO UPDATE SET {}",
                        table, col_list, val_list, upd_list);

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
                    last_error = sqlite3_errmsg(db.get());
                    ok = false;
                    break;
                }
            }
            sqlite3_finalize(upsert_stmt);
        } else {
            last_error = sqlite3_errmsg(db.get());
            ok = false;
        }
        if (!ok) {
            break;
        }

        std::vector<std::pair<std::string, int>> stale_rows;
        {
            const std::string sel_sql =
                fmt::format("SELECT titleId, COALESCE(hddLocation, 0) FROM {} "
                            "WHERE canRemove = 1 AND COALESCE(onDisc, 0) != 2",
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
        LOG_WARNING(Loader, "Failed to sync VSH games into app.db: {}",
                    last_error.empty() ? sqlite3_errmsg(db.get()) : last_error);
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
    const std::string pieces_json = fmt::format(
        R"({{"numberOfSplitFiles":1,"pieces":[{{"url":"http://127.0.0.1/app","fileOffset":0,"fileSize":{}}}]}})",
        pkg_size);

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

} // namespace

void InitializeVshEnvironment(const std::filesystem::path& user_dir,
                              const std::filesystem::path& host_system_data_dir,
                              FileSys::MntPoints* mnt, std::jthread& addon_icon_thread) {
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
    if (EmulatorSettings.IsConnectedToNetwork() && !addon_icons.empty()) {
        addon_icon_thread = std::jthread{[icons = std::move(addon_icons)](std::stop_token stop) {
            DownloadVshAddonIcons(stop, icons);
        }};
    }
    SyncVshGamesToAppDb(host_system_data_dir, vsh_games);
    SyncVshGamesToBgft(user_dir, host_system_data_dir, host_ext0_dir, vsh_games, mnt);
}

} // namespace Core
