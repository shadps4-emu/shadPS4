// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <ranges>
#include <set>
#include <SDL3/SDL_messagebox.h>
#include <common/assert.h>
#include <common/logging/log.h>
#include <common/path_util.h>
#include <pugixml.hpp>
#include "emulator_settings.h"
#include "libraries/save_data/save_db.h"
#include "libraries/system/userservice.h"
#include "user_manager.h"
#include "user_settings.h"

namespace fs = std::filesystem;

namespace {

constexpr const char* kMigrationMarkerV2 = ".user_data_migration_v2.complete";

enum class TransferOption : s32 {
    Copy = 0,
    Move,
    MoveAndLinkBack,
    Nothing,
    SdlCancelled = -1,
};

bool IsEightCharHex(const std::string& name) {
    return name.size() == 8 &&
           name.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

std::optional<s32> ParseProfileDirUid(const std::string& name, bool& is_hex) {
    if (name.empty()) {
        return std::nullopt;
    }
    try {
        if (IsEightCharHex(name)) {
            const u64 val = std::stoull(name, nullptr, 16);
            if (val <= 0x7FFFFFFFULL) {
                is_hex = true;
                return static_cast<s32>(val);
            }
            return std::nullopt;
        }
        if (std::all_of(name.begin(), name.end(),
                        [](unsigned char c) { return std::isdigit(c); })) {
            const u64 val = std::stoull(name, nullptr, 10);
            if (val <= 0x7FFFFFFFULL) {
                is_hex = false;
                return static_cast<s32>(val);
            }
        }
    } catch (...) {
    }
    return std::nullopt;
}

bool DirectoryContainsFiles(const fs::path& dir, std::error_code& ec) {
    if (!fs::exists(dir, ec) || fs::is_symlink(dir, ec)) {
        return false;
    }
    for (const auto& entry : fs::recursive_directory_iterator(dir, ec)) {
        if (!entry.is_directory(ec)) {
            return true;
        }
    }
    return false;
}

void CleanEmptyDirectories(const fs::path& root) {
    std::error_code ec;
    if (!fs::exists(root, ec) || fs::is_symlink(root, ec)) {
        return;
    }
    if (!DirectoryContainsFiles(root, ec)) {
        fs::remove_all(root, ec);
    }
}

void MovePath(const fs::path& from, const fs::path& to) {
    std::error_code ec;
    fs::rename(from, to, ec);
    if (ec) {
        fs::copy(from, to, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
        if (!ec) {
            fs::remove_all(from, ec);
        }
    }
}

void TransferDirectoryContents(const fs::path& source_dir, const fs::path& target_dir,
                               TransferOption option) {
    std::error_code ec;
    if (!fs::exists(source_dir, ec) || fs::is_symlink(source_dir, ec)) {
        return;
    }
    fs::create_directories(target_dir, ec);

    for (const auto& entry : fs::directory_iterator(source_dir, ec)) {
        if (entry.is_symlink(ec)) {
            continue;
        }
        const auto src_path = entry.path();
        const auto dst_path = target_dir / src_path.filename();

        if (entry.is_directory(ec)) {
            if (!fs::exists(dst_path, ec)) {
                switch (option) {
                case TransferOption::Copy:
                    fs::copy(src_path, dst_path, fs::copy_options::recursive, ec);
                    break;
                case TransferOption::Move:
                    MovePath(src_path, dst_path);
                    break;
                case TransferOption::MoveAndLinkBack:
                    MovePath(src_path, dst_path);
                    fs::create_directory_symlink(dst_path, src_path, ec);
                    break;
                default:
                    break;
                }
            } else {
                TransferDirectoryContents(src_path, dst_path, option);
                if (option == TransferOption::MoveAndLinkBack && fs::is_empty(src_path, ec)) {
                    fs::remove(src_path, ec);
                    fs::create_directory_symlink(dst_path, src_path, ec);
                }
            }
        } else if (!fs::exists(dst_path, ec)) {
            switch (option) {
            case TransferOption::Copy:
                fs::copy_file(src_path, dst_path, ec);
                break;
            case TransferOption::Move:
                MovePath(src_path, dst_path);
                break;
            case TransferOption::MoveAndLinkBack:
                MovePath(src_path, dst_path);
                fs::create_symlink(dst_path, src_path, ec);
                break;
            default:
                break;
            }
        }
    }
}

void FinalizeSourceDir(const fs::path& source_root, const fs::path& target_root,
                       TransferOption option) {
    std::error_code ec;
    if (option == TransferOption::Move) {
        CleanEmptyDirectories(source_root);
    } else if (option == TransferOption::MoveAndLinkBack) {
        if (fs::exists(source_root, ec) && !fs::is_symlink(source_root, ec) &&
            fs::is_empty(source_root, ec)) {
            fs::remove(source_root, ec);
            fs::create_directory_symlink(target_root, source_root, ec);
        }
    }
}

bool HasLegacyGameDataTrophies(const fs::path& game_data_dir) {
    std::error_code ec;
    if (!fs::exists(game_data_dir, ec) || fs::is_symlink(game_data_dir, ec)) {
        return false;
    }
    for (const auto& entry : fs::directory_iterator(game_data_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto trophy_files = entry.path() / "TrophyFiles";
        if (!fs::exists(trophy_files, ec)) {
            continue;
        }
        for (const auto& sub : fs::directory_iterator(trophy_files, ec)) {
            if (sub.is_directory(ec) && fs::exists(sub.path() / "Xml" / "TROP.XML", ec)) {
                return true;
            }
        }
    }
    return false;
}

std::vector<std::pair<fs::path, fs::path>> GetLegacyUserPartitionPairs() {
    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto user_partition_dir = Common::FS::GetUserPath(Common::FS::PathType::UserPartitionDir);
    const auto trophy_conf_dir = Common::FS::GetUserPath(Common::FS::PathType::TrophyDir);
    std::error_code ec;

    fs::path legacy_trophy_src = user_dir / "trophy";
    if (fs::is_directory(legacy_trophy_src / "conf", ec) &&
        !fs::is_symlink(legacy_trophy_src / "conf", ec)) {
        legacy_trophy_src /= "conf";
    }

    std::vector<std::pair<fs::path, fs::path>> candidates = {
        {legacy_trophy_src, trophy_conf_dir},
        {user_dir / "licenses", Common::FS::GetUserPath(Common::FS::PathType::LicensesDir)},
        {user_dir / "license", Common::FS::GetUserPath(Common::FS::PathType::LicensesDir)},
        {user_dir / "data", Common::FS::GetUserPath(Common::FS::PathType::GameDataDir)},
        {user_dir / "download", Common::FS::GetUserPath(Common::FS::PathType::DownloadDir)},
        {user_dir / "temp", Common::FS::GetUserPath(Common::FS::PathType::TempDataDir)},
        {user_dir / "addcont", EmulatorSettings.GetAddonInstallDir()},
        {user_dir / "appmeta", user_partition_dir / "appmeta"},
        {user_dir / "av_contents", user_partition_dir / "av_contents"},
        {user_dir / "user_system", user_partition_dir / "system"},
    };

    std::vector<std::pair<fs::path, fs::path>> pairs;
    for (auto& [src, dst] : candidates) {
        if (src.lexically_normal() != dst.lexically_normal()) {
            pairs.emplace_back(std::move(src), std::move(dst));
        }
    }
    return pairs;
}

TransferOption AskMigrationOption() {
    TransferOption user_choice = TransferOption::Nothing;
#ifndef _WIN32
    SDL_MessageBoxButtonData btns[4]
#else
    SDL_MessageBoxButtonData btns[3]
#endif
        {
            {0, 0, "Copy"},
            {0, 1, "Move"},
#ifndef _WIN32
            {0, 2, "Move and link back"},
#endif
            {0, 3, "Skip"},
        };
    SDL_MessageBoxData msg_box{
        0,
        nullptr,
        "User Data Migration",
        "Older user data was found and needs to be migrated.\n\n"
        "How would you like to transfer your files?",
#ifndef _WIN32
        4,
#else
        3,
#endif
        btns,
        nullptr,
    };
    SDL_ShowMessageBox(&msg_box, reinterpret_cast<s32*>(&user_choice));
    return user_choice;
}

void CheckAndMigrateTrophies(TransferOption option, s32 primary_uid) {
    const auto user_dir = EmulatorSettings.GetHomeDir() / FormatUidHex(primary_uid);
    const auto old_trophy_base_dir =
        Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "game_data";
    const auto new_trophy_global_dir = Common::FS::GetUserPath(Common::FS::PathType::TrophyDir);
    std::error_code ec;
    if (!fs::exists(old_trophy_base_dir, ec) || fs::is_symlink(old_trophy_base_dir, ec)) {
        return;
    }

    for (const auto& entry : fs::directory_iterator(old_trophy_base_dir, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const auto trophy_files_dir = entry.path() / "TrophyFiles";
        if (!fs::exists(trophy_files_dir, ec)) {
            continue;
        }
        for (const auto& subentry : fs::directory_iterator(trophy_files_dir, ec)) {
            if (!subentry.is_directory(ec)) {
                continue;
            }
            const auto old_trophy_dir = subentry.path();
            const auto old_trophy_file = old_trophy_dir / "Xml" / "TROP.XML";
            if (!fs::exists(old_trophy_file, ec)) {
                continue;
            }

            pugi::xml_document doc;
            if (!doc.load_file(old_trophy_file.native().c_str())) {
                continue;
            }
            const std::string npcommid =
                doc.child("trophyconf").child("npcommid").text().as_string();
            if (npcommid.empty()) {
                continue;
            }

            const auto new_trophy_file = user_dir / "trophy" / (npcommid + ".xml");
            if (fs::exists(new_trophy_file, ec)) {
                continue;
            }

            if (!fs::exists(new_trophy_global_dir / npcommid, ec)) {
                fs::create_directories(new_trophy_global_dir / npcommid, ec);
                fs::copy(old_trophy_dir, new_trophy_global_dir / npcommid,
                         fs::copy_options::recursive, ec);
            }

            fs::create_directories(user_dir / "trophy", ec);
            switch (option) {
            case TransferOption::Copy:
                fs::copy_file(old_trophy_file, new_trophy_file, ec);
                break;
            case TransferOption::Move:
                MovePath(old_trophy_file, new_trophy_file);
                break;
            case TransferOption::MoveAndLinkBack:
                MovePath(old_trophy_file, new_trophy_file);
                fs::create_symlink(new_trophy_file, old_trophy_file, ec);
                break;
            default:
                break;
            }
        }
    }
}

bool HasUnmigratedLegacyFiles() {
    const auto user_dir_base = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto home_dir = EmulatorSettings.GetHomeDir();
    const auto old_home_dir = user_dir_base / "home";
    std::error_code ec;

    const auto scan_home = [&](const fs::path& root, bool is_legacy_root) {
        if (!fs::exists(root, ec) || fs::is_symlink(root, ec)) {
            return false;
        }
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (!parsed.has_value()) {
                continue;
            }
            const bool needs_move = is_legacy_root || !is_hex || !IsValidUserId(*parsed);
            if (needs_move && DirectoryContainsFiles(entry.path(), ec)) {
                return true;
            }
        }
        return false;
    };

    if (scan_home(home_dir, false)) {
        return true;
    }
    if (old_home_dir.lexically_normal() != home_dir.lexically_normal() &&
        scan_home(old_home_dir, true)) {
        return true;
    }
    if (DirectoryContainsFiles(user_dir_base / "savedata" / "1", ec)) {
        return true;
    }
    if (HasLegacyGameDataTrophies(user_dir_base / "game_data")) {
        return true;
    }
    for (const auto& [src, dst] : GetLegacyUserPartitionPairs()) {
        if (DirectoryContainsFiles(src, ec)) {
            return true;
        }
    }

    const auto sys_savedata_dir = user_dir_base / "system_data" / "savedata";
    if (fs::exists(sys_savedata_dir, ec) && !fs::is_symlink(sys_savedata_dir, ec)) {
        for (const auto& entry : fs::directory_iterator(sys_savedata_dir, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (parsed.has_value() && !IsValidUserId(*parsed) &&
                DirectoryContainsFiles(entry.path(), ec)) {
                return true;
            }
        }
    }

    return false;
}

} // namespace

bool UserManager::AddUser(const User& user) {
    for (const auto& u : m_users.user) {
        if (u.user_id == user.user_id)
            return false; // already exists
    }

    m_users.user.push_back(user);

    const auto user_dir = EmulatorSettings.GetHomeDir() / FormatUidHex(user.user_id);

    std::error_code ec;
    if (!std::filesystem::exists(user_dir, ec)) {
        std::filesystem::create_directories(user_dir / "savedata", ec);
        std::filesystem::create_directories(user_dir / "trophy", ec);
        std::filesystem::create_directories(user_dir / "inputs", ec);
        std::filesystem::create_directories(user_dir / "license", ec);
    }

    Save();
    return true;
}

bool UserManager::RemoveUser(s32 user_id) {
    auto it = std::remove_if(m_users.user.begin(), m_users.user.end(),
                             [user_id](const User& u) { return u.user_id == user_id; });
    if (it == m_users.user.end())
        return false; // not found

    const auto user_dir = EmulatorSettings.GetHomeDir() / FormatUidHex(user_id);

    if (std::filesystem::exists(user_dir)) {
        std::error_code ec;
        std::filesystem::remove_all(user_dir, ec);
    }

    m_users.user.erase(it, m_users.user.end());
    Save();
    return true;
}

bool UserManager::RenameUser(s32 user_id, const std::string& new_name) {
    // Find user in the internal list
    for (auto& user : m_users.user) {
        if (user.user_id == user_id) {
            if (user.user_name == new_name)
                return true; // no change

            user.user_name = new_name;
            return true;
        }
    }
    Save();
    return false;
}

User* UserManager::GetUserByID(s32 user_id) {
    for (auto& u : m_users.user) {
        if (u.user_id == user_id)
            return &u;
    }
    return nullptr;
}

User* UserManager::GetUserByPlayerIndex(s32 index) {
    for (auto& u : m_users.user) {
        if (u.player_index == index)
            return &u;
    }
    return nullptr;
}

const std::vector<User>& UserManager::GetAllUsers() const {
    return m_users.user;
}

Users UserManager::CreateDefaultUsers() {
    Users default_users;
    default_users.user = {
        {
            .user_id = USER_ID_MIN,
            .user_name = "shadPS4",
            .user_color = 1,
            .player_index = 1,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
        {
            .user_id = USER_ID_MIN + 1,
            .user_name = "shadPS4-2",
            .user_color = 2,
            .player_index = 2,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
        {
            .user_id = USER_ID_MIN + 2,
            .user_name = "shadPS4-3",
            .user_color = 3,
            .player_index = 3,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
        {
            .user_id = USER_ID_MIN + 3,
            .user_name = "shadPS4-4",
            .user_color = 4,
            .player_index = 4,
            .shadnet_npid = "",
            .shadnet_password = "",
            .shadnet_token = "",
            .shadnet_email = "",
            .shadnet_enabled = false,
        },
    };

    return default_users;
}

void UserManager::EnsureUserDirectories() const {
    const auto home_dir = EmulatorSettings.GetHomeDir();
    std::error_code ec;
    fs::create_directories(home_dir, ec);

    for (const auto& u : m_users.user) {
        if (!IsValidUserId(u.user_id)) {
            continue;
        }
        const auto user_dir = home_dir / FormatUidHex(u.user_id);
        fs::create_directories(user_dir / "savedata", ec);
        fs::create_directories(user_dir / "trophy", ec);
        fs::create_directories(user_dir / "inputs", ec);
        fs::create_directories(user_dir / "license", ec);
    }
}

bool UserManager::RunLegacyMigrationIfNeeded() {
    const auto user_dir_base = Common::FS::GetUserPath(Common::FS::PathType::UserDir);
    const auto home_dir = EmulatorSettings.GetHomeDir();
    const auto old_home_dir = user_dir_base / "home";
    std::error_code ec;

    if (fs::exists(home_dir / kMigrationMarkerV2, ec)) {
        return false;
    }

    const bool has_legacy_files = HasUnmigratedLegacyFiles();
    const bool has_legacy_uids = std::ranges::any_of(
        m_users.user, [](const User& u) { return u.user_id >= 0 && !IsValidUserId(u.user_id); });
    if (!has_legacy_files && !has_legacy_uids) {
        return false;
    }

    const TransferOption user_choice =
        has_legacy_files ? AskMigrationOption() : TransferOption::Move;
    if (user_choice == TransferOption::Nothing || user_choice == TransferOption::SdlCancelled) {
        return false;
    }

    std::map<s32, s32> uid_map;
    std::set<s32> used_uids;
    for (const auto& u : m_users.user) {
        if (IsValidUserId(u.user_id)) {
            uid_map[u.user_id] = u.user_id;
            used_uids.insert(u.user_id);
        }
    }
    auto resolve_target_uid = [&](s32 raw_id) -> s32 {
        if (const auto it = uid_map.find(raw_id); it != uid_map.end()) {
            return it->second;
        }
        s32 candidate = MapLegacyUserId(raw_id);
        while (used_uids.contains(candidate) && candidate < USER_ID_MAX) {
            ++candidate;
        }
        uid_map[raw_id] = candidate;
        used_uids.insert(candidate);
        return candidate;
    };
    for (const auto& u : m_users.user) {
        if (u.user_id >= 0) {
            resolve_target_uid(u.user_id);
        }
    }

    s32 primary_uid = USER_ID_MIN;
    if (const auto* def = GetUserByPlayerIndex(1); def != nullptr && def->user_id >= 0) {
        primary_uid = resolve_target_uid(def->user_id);
    } else if (!m_users.user.empty() && m_users.user.front().user_id >= 0) {
        primary_uid = resolve_target_uid(m_users.user.front().user_id);
    }

    std::vector<std::pair<fs::path, fs::path>> valid_hex_pairs;
    std::vector<std::pair<fs::path, fs::path>> legacy_hex_pairs;
    std::vector<std::pair<fs::path, fs::path>> decimal_pairs;

    auto add_pair_unique = [](std::vector<std::pair<fs::path, fs::path>>& list, const fs::path& src,
                              const fs::path& dst) {
        if (src.lexically_normal() == dst.lexically_normal()) {
            return;
        }
        if (std::find_if(list.begin(), list.end(), [&](const auto& p) {
                return p.first.lexically_normal() == src.lexically_normal();
            }) == list.end()) {
            list.emplace_back(src, dst);
        }
    };

    auto collect_from_root = [&](const fs::path& root, bool is_legacy_root) {
        if (!fs::exists(root, ec) || fs::is_symlink(root, ec)) {
            return;
        }
        for (const auto& entry : fs::directory_iterator(root, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (!parsed.has_value()) {
                continue;
            }
            const s32 target_uid = resolve_target_uid(*parsed);
            const fs::path target_dir = home_dir / FormatUidHex(target_uid);
            if (is_hex && IsValidUserId(*parsed)) {
                if (is_legacy_root) {
                    add_pair_unique(valid_hex_pairs, entry.path(), target_dir);
                }
            } else if (is_hex) {
                add_pair_unique(legacy_hex_pairs, entry.path(), target_dir);
            } else {
                add_pair_unique(decimal_pairs, entry.path(), target_dir);
            }
        }
    };

    collect_from_root(home_dir, false);
    if (old_home_dir.lexically_normal() != home_dir.lexically_normal()) {
        collect_from_root(old_home_dir, true);
    }

    auto process_pairs = [&](const std::vector<std::pair<fs::path, fs::path>>& pairs) {
        for (const auto& [source_root, target_root] : pairs) {
            LOG_INFO(Loader, "Migrating user profile from {} to {}", source_root.string(),
                     target_root.string());
            TransferDirectoryContents(source_root, target_root, user_choice);
            FinalizeSourceDir(source_root, target_root, user_choice);
        }
    };
    process_pairs(valid_hex_pairs);
    process_pairs(legacy_hex_pairs);
    process_pairs(decimal_pairs);

    const auto old_dino_dir = user_dir_base / "savedata" / "1";
    const auto dino_target = home_dir / FormatUidHex(primary_uid) / "savedata";
    if (fs::exists(old_dino_dir, ec) && !fs::is_symlink(old_dino_dir, ec)) {
        TransferDirectoryContents(old_dino_dir, dino_target, user_choice);
        FinalizeSourceDir(old_dino_dir, dino_target, user_choice);
        if (user_choice == TransferOption::Move) {
            CleanEmptyDirectories(old_dino_dir.parent_path());
        }
    }

    CheckAndMigrateTrophies(user_choice, primary_uid);

    for (const auto& [src, dst] : GetLegacyUserPartitionPairs()) {
        if (fs::exists(src, ec) && !fs::is_symlink(src, ec) && DirectoryContainsFiles(src, ec)) {
            LOG_INFO(Loader, "Migrating /user directory from {} to {}", src.string(), dst.string());
            TransferDirectoryContents(src, dst, user_choice);
            FinalizeSourceDir(src, dst, user_choice);
            if (user_choice == TransferOption::Move && src.filename() == "conf" &&
                src.parent_path().filename() == "trophy") {
                CleanEmptyDirectories(src.parent_path());
            }
        }
    }

    const auto sys_savedata_dir = user_dir_base / "system_data" / "savedata";
    if (fs::exists(sys_savedata_dir, ec) && !fs::is_symlink(sys_savedata_dir, ec)) {
        std::vector<std::pair<fs::path, fs::path>> db_pairs;
        for (const auto& entry : fs::directory_iterator(sys_savedata_dir, ec)) {
            if (!entry.is_directory(ec) || entry.is_symlink(ec)) {
                continue;
            }
            bool is_hex = false;
            const auto parsed = ParseProfileDirUid(entry.path().filename().string(), is_hex);
            if (parsed.has_value() && !IsValidUserId(*parsed)) {
                const s32 target_uid = resolve_target_uid(*parsed);
                add_pair_unique(db_pairs, entry.path(),
                                sys_savedata_dir / FormatUidHex(target_uid));
            }
        }
        for (const auto& [src, dst] : db_pairs) {
            TransferDirectoryContents(src, dst, user_choice);
            FinalizeSourceDir(src, dst, user_choice);
        }
    }

    for (const auto& stale_marker : {
             home_dir / ".savedata_migration.complete",
             home_dir / ".user_data_migration.complete",
             old_home_dir / ".savedata_migration.complete",
             old_home_dir / ".user_data_migration.complete",
         }) {
        if (fs::exists(stale_marker, ec)) {
            fs::remove(stale_marker, ec);
        }
    }
    if (old_home_dir.lexically_normal() != home_dir.lexically_normal()) {
        FinalizeSourceDir(old_home_dir, home_dir, user_choice);
    }

    bool users_updated = false;
    for (auto& u : m_users.user) {
        if (u.user_id >= 0 && !IsValidUserId(u.user_id)) {
            u.user_id = resolve_target_uid(u.user_id);
            users_updated = true;
        }
    }
    if (users_updated) {
        Save();
    }
    EnsureUserDirectories();

    fs::create_directories(home_dir, ec);
    std::ofstream ofs(home_dir / kMigrationMarkerV2);
    ofs << "";

    std::set<u32> rebuild_uids;
    for (const auto& u : m_users.user) {
        if (IsValidUserId(u.user_id)) {
            rebuild_uids.insert(static_cast<u32>(u.user_id));
        }
    }
    for (u32 uid : rebuild_uids) {
        Libraries::SaveData::SaveDb::RebuildFromDisk(uid);
    }
    return true;
}

bool UserManager::SetDefaultUser(u32 user_id) {
    auto it = std::find_if(m_users.user.begin(), m_users.user.end(),
                           [user_id](const User& u) { return u.user_id == user_id; });
    if (it == m_users.user.end())
        return false;

    SetControllerPort(user_id, 1); // Set default user to port 1
    return Save();
}

User UserManager::GetDefaultUser() {
    if (auto* user = GetUserByPlayerIndex(1)) {
        return *user;
    }
    if (!m_users.user.empty()) {
        return m_users.user.front();
    }
    User fallback{};
    fallback.user_id = USER_ID_MIN;
    fallback.player_index = 1;
    return fallback;
}

void UserManager::SetControllerPort(u32 user_id, int port) {
    for (auto& u : m_users.user) {
        if (u.user_id != user_id && u.player_index == port)
            u.player_index = -1;
        if (u.user_id == user_id)
            u.player_index = port;
    }
    Save();
}
// Returns a list of users that have valid home directories
std::vector<User> UserManager::GetValidUsers() const {
    std::vector<User> result;
    result.reserve(m_users.user.size());

    const auto home_dir = EmulatorSettings.GetHomeDir();

    for (const auto& user : m_users.user) {
        const auto user_dir = home_dir / FormatUidHex(user.user_id);
        if (std::filesystem::exists(user_dir)) {
            result.push_back(user);
        }
    }

    return result;
}

std::vector<std::filesystem::path> UserManager::GetLicenseDirectories(
    std::optional<s32> user_id) const {
    std::vector<std::filesystem::path> dirs;
    std::error_code ec;
    const auto home_dir = EmulatorSettings.GetHomeDir();

    const auto add_dir = [&](const fs::path& dir) {
        if (fs::is_directory(dir, ec) && std::ranges::find(dirs, dir) == dirs.end()) {
            dirs.push_back(dir);
        }
    };

    if (user_id.has_value() && IsValidUserId(*user_id)) {
        add_dir(home_dir / FormatUidHex(*user_id) / "license");
    }

    for (const auto* u : logged_in_users) {
        if (u != nullptr && IsValidUserId(u->user_id)) {
            add_dir(home_dir / FormatUidHex(u->user_id) / "license");
        }
    }

    for (const auto& u : m_users.user) {
        if (IsValidUserId(u.user_id)) {
            add_dir(home_dir / FormatUidHex(u.user_id) / "license");
        }
    }

    add_dir(Common::FS::GetUserPath(Common::FS::PathType::LicensesDir));
    return dirs;
}

LoggedInUsers UserManager::GetLoggedInUsers() const {
    return logged_in_users;
}

using namespace Libraries::UserService;

void UserManager::LoginUser(User* u, s32 player_index) {
    if (!u || player_index < 1 || player_index > static_cast<s32>(logged_in_users.size())) {
        return;
    }

    // if a controller triggers a login event for an already logged in user for the same index (e.g.
    // the primary user is logged on at boot, with no controllers being connected at that time, then
    // a controller is connected, triggering another login for the first user), do nothing
    if (logged_in_users[player_index - 1] == u) {
        return;
    }
    // if the same user is attempted to be registered in two different slots, crash
    for (auto& logged_in_user : logged_in_users) {
        ASSERT(logged_in_user != u);
    }

    u->logged_in = true;
    u->player_index = player_index;
    AddUserServiceEvent({OrbisUserServiceEventType::Login, u->user_id});
    logged_in_users[player_index - 1] = u;
}

void UserManager::LogoutUser(User* u) {
    if (!u) {
        return;
    }
    u->logged_in = false;
    AddUserServiceEvent({OrbisUserServiceEventType::Logout, u->user_id});
    if (u->player_index >= 1 && u->player_index <= static_cast<s32>(logged_in_users.size())) {
        logged_in_users[u->player_index - 1] = {};
    }
}

bool UserManager::Save() const {
    return UserSettings.Save();
}
