// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <pugixml.hpp>
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_trophy.h"
#include "core/libraries/system/userservice.h"

namespace Libraries::Np::NpTrophy {

std::filesystem::path GetTrophyXmlPath(const std::filesystem::path& xml_dir, int system_language);
OrbisNpTrophyGrade GetTrophyGradeFromChar(char trophyType);
u64 ReadFile(Common::FS::IOFile& file, void* buf, u64 nbytes);

struct OrbisNpTrophyConfig {
    struct GroupEntry {
        std::string name;
        std::string detail;
    };
    struct TrophyEntry {
        OrbisNpTrophyGrade grade = ORBIS_NP_TROPHY_GRADE_UNKNOWN;
        OrbisNpTrophyGroupId group_id = ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID;
        bool hidden = false;
        std::string name;
        std::string detail;
    };

    std::string title_id;
    u32 set_version = 0x00010000;
    std::string title;
    std::string description;
    bool has_group_feature = false;
    std::unordered_map<OrbisNpTrophyGroupId, GroupEntry> groups;
    std::array<std::optional<TrophyEntry>, ORBIS_NP_TROPHY_NUM_MAX> trophies;
};

namespace {

struct VshStorage {
    Libraries::UserService::OrbisUserServiceUserId user_id;
};

struct VshContext {
    std::string title_id;
};

struct VshTrophyProgress {
    OrbisNpTrophyGrade grade = ORBIS_NP_TROPHY_GRADE_UNKNOWN;
    OrbisNpTrophyGroupId group_id = ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID;
    bool hidden = false;
    bool unlocked = false;
    u64 timestamp = 0;
};

struct VshTitleProgress {
    bool loaded = false;
    u32 set_version = 0x00010000;
    bool has_group_feature = false;
    OrbisNpTrophyGroupArray group_array{};
    std::array<std::optional<VshTrophyProgress>, ORBIS_NP_TROPHY_NUM_MAX> trophies;
    u64 latest_timestamp = 0;
};

constexpr OrbisNpTrophyHandle FirstVshHandle = 0x1000;
constexpr OrbisNpTrophyContext FirstVshContext = 0x1000;

std::mutex vsh_mutex;
std::unordered_set<OrbisNpTrophyHandle> vsh_handles;
std::unordered_map<OrbisNpTrophyStorageId, VshStorage> vsh_storages;
std::unordered_map<OrbisNpTrophyContext, VshContext> vsh_contexts;
OrbisNpTrophyHandle next_vsh_handle = FirstVshHandle;
OrbisNpTrophyStorageId next_vsh_storage = 1;
OrbisNpTrophyContext next_vsh_context = FirstVshContext;
bool metadata_trophy_index_built = false;
std::unordered_map<std::string, std::filesystem::path> metadata_trophy_dirs;

void CopyStringField(char* dst, size_t dst_size, std::string_view src) {
    if (dst_size == 0) {
        return;
    }
    const size_t copy_len = std::min(src.size(), dst_size - 1);
    if (copy_len > 0) {
        std::memcpy(dst, src.data(), copy_len);
    }
    dst[copy_len] = '\0';
}

Rtc::OrbisRtcTick UnixSecondsToRtcTick(u64 unix_secs) {
    if (unix_secs == 0 || unix_secs > static_cast<u64>(std::numeric_limits<s64>::max()) /
                                          Rtc::sceRtcGetTickResolution()) {
        return {};
    }
    Rtc::OrbisRtcTick epoch{Rtc::UNIX_EPOCH_TICKS};
    Rtc::OrbisRtcTick tick{};
    Rtc::sceRtcTickAddSeconds(&tick, &epoch, static_cast<s64>(unix_secs));
    return tick;
}

u32 ParseTrophySetVersion(std::string_view text) {
    const auto dot = text.find('.');
    if (dot == std::string_view::npos) {
        return 0x00010000;
    }
    u32 major = 0;
    u32 minor = 0;
    const auto* p0 = text.data();
    const auto* p1 = text.data() + dot;
    const auto* p2 = text.data() + dot + 1;
    const auto* p3 = text.data() + text.size();
    if (std::from_chars(p0, p1, major).ec != std::errc{} ||
        std::from_chars(p2, p3, minor).ec != std::errc{} || major > 0xffff || minor > 0xffff) {
        return 0x00010000;
    }
    return (major << 16) | minor;
}

void IncrementNumInfo(OrbisNpTrophyNumInfo& info, OrbisNpTrophyGrade grade) {
    switch (grade) {
    case ORBIS_NP_TROPHY_GRADE_PLATINUM:
        ++info.num_platinum;
        break;
    case ORBIS_NP_TROPHY_GRADE_GOLD:
        ++info.num_gold;
        break;
    case ORBIS_NP_TROPHY_GRADE_SILVER:
        ++info.num_silver;
        break;
    case ORBIS_NP_TROPHY_GRADE_BRONZE:
        ++info.num_bronze;
        break;
    default:
        break;
    }
}

void SetTrophyInSetInfo(OrbisNpTrophySetInfo& set_info, OrbisNpTrophyId trophy_id,
                        OrbisNpTrophyGrade grade) {
    switch (grade) {
    case ORBIS_NP_TROPHY_GRADE_PLATINUM:
        ORBIS_NP_TROPHY_FLAG_SET(trophy_id, &set_info.platinum);
        break;
    case ORBIS_NP_TROPHY_GRADE_GOLD:
        ORBIS_NP_TROPHY_FLAG_SET(trophy_id, &set_info.gold);
        break;
    case ORBIS_NP_TROPHY_GRADE_SILVER:
        ORBIS_NP_TROPHY_FLAG_SET(trophy_id, &set_info.silver);
        break;
    case ORBIS_NP_TROPHY_GRADE_BRONZE:
        ORBIS_NP_TROPHY_FLAG_SET(trophy_id, &set_info.bronze);
        break;
    default:
        break;
    }
}

std::vector<std::filesystem::path> ResolveUserTrophyDirs(
    Libraries::UserService::OrbisUserServiceUserId user_id) {
    const auto home_dir = EmulatorSettings.GetHomeDir();
    const u32 uid = static_cast<u32>(user_id);
    const auto decimal = home_dir / std::to_string(user_id) / "trophy";
    const auto hexadecimal = home_dir / fmt::format("{:08x}", uid) / "trophy";
    std::error_code ec;
    std::vector<std::filesystem::path> dirs;
    if (std::filesystem::is_directory(decimal, ec)) {
        dirs.push_back(decimal);
    }
    // Game HLE and VSH can store progress for the same user under different spellings.
    if (std::filesystem::is_directory(hexadecimal, ec) &&
        (dirs.empty() || !std::filesystem::equivalent(decimal, hexadecimal, ec))) {
        dirs.push_back(hexadecimal);
    }
    if (dirs.empty() && uid >= 0x10000000u && uid < 0x10000010u) {
        dirs.push_back(home_dir / std::to_string(1000u + (uid - 0x10000000u)) / "trophy");
    }
    return dirs;
}

struct VshTitleEntry {
    std::string id;
    u64 latest_ts = 0;
};

std::vector<VshTitleEntry> ListUserTrophyTitles(
    Libraries::UserService::OrbisUserServiceUserId user_id) {
    std::unordered_map<std::string, u64> latest_by_title;
    for (const auto& trophy_dir : ResolveUserTrophyDirs(user_id)) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(trophy_dir, ec)) {
            if (!entry.is_regular_file(ec) || entry.path().extension() != ".xml") {
                continue;
            }
            pugi::xml_document doc;
            if (!doc.load_file(entry.path().native().c_str())) {
                continue;
            }
            const auto conf = doc.child("trophyconf");
            std::string id = conf.child("npcommid").text().as_string();
            if (id.empty()) {
                id = entry.path().stem().string();
            }
            if (id.empty()) {
                continue;
            }
            auto& latest_ts = latest_by_title[id];
            for (const pugi::xml_node& trophy : conf.children("trophy")) {
                if (trophy.attribute("unlockstate").as_bool()) {
                    latest_ts = std::max<u64>(latest_ts, trophy.attribute("timestamp").as_ullong());
                }
            }
        }
    }

    std::vector<VshTitleEntry> entries;
    entries.reserve(latest_by_title.size());
    for (const auto& [id, timestamp] : latest_by_title) {
        entries.push_back({id, timestamp});
    }

    std::sort(entries.begin(), entries.end(), [](const VshTitleEntry& a, const VshTitleEntry& b) {
        if (a.latest_ts != b.latest_ts) {
            return a.latest_ts > b.latest_ts;
        }
        return a.id < b.id;
    });
    return entries;
}

void FillTitleFileEntryStatus(const VshTitleEntry& entry,
                              OrbisNpTrophyTitleFileEntryStatus& status) {
    status = {};
    CopyStringField(status.title_id.data, sizeof(status.title_id.data), entry.id);
    status.status = 0;
    status.conf_file_revision = 1;
    status.data_file_revision = std::max<u64>(1, entry.latest_ts);
    status.trop_info_revision = 1;
    const auto tick = UnixSecondsToRtcTick(entry.latest_ts);
    status.time_last_update = tick;
    status.time_last_update_uc = tick;
}

std::filesystem::path ResolveTitleAssetDir(std::string_view title_id) {
    std::error_code ec;
    auto trophy_dir = Common::FS::GetUserPath(Common::FS::PathType::TrophyDir) / title_id;
    if (std::filesystem::is_directory(trophy_dir, ec)) {
        return trophy_dir;
    }

    std::scoped_lock lock{vsh_mutex};
    if (!metadata_trophy_index_built) {
        metadata_trophy_index_built = true;
        const auto meta_dir = Common::FS::GetUserPath(Common::FS::PathType::MetaDataDir);
        if (std::filesystem::is_directory(meta_dir, ec)) {
            for (const auto& entry : std::filesystem::directory_iterator(meta_dir, ec)) {
                if (!entry.is_directory(ec)) {
                    continue;
                }
                const auto trp_dir = entry.path() / "TrophyFiles" / "trophy00";
                const auto xml_path = trp_dir / "Xml" / "TROP.XML";
                if (!std::filesystem::is_regular_file(xml_path, ec)) {
                    continue;
                }
                pugi::xml_document doc;
                if (!doc.load_file(xml_path.native().c_str())) {
                    continue;
                }
                const std::string_view np_comm_id =
                    doc.child("trophyconf").child("npcommid").text().as_string();
                if (!np_comm_id.empty()) {
                    metadata_trophy_dirs.emplace(std::string(np_comm_id), trp_dir);
                }
            }
        }
    }
    if (const auto it = metadata_trophy_dirs.find(std::string(title_id));
        it != metadata_trophy_dirs.end()) {
        return it->second;
    }
    return {};
}

bool ValidateVshHandle(OrbisNpTrophyHandle handle) {
    std::scoped_lock lock{vsh_mutex};
    return vsh_handles.contains(handle);
}

bool LookupVshStorageUser(OrbisNpTrophyStorageId storage_id,
                          Libraries::UserService::OrbisUserServiceUserId& user_id) {
    std::scoped_lock lock{vsh_mutex};
    const auto it = vsh_storages.find(storage_id);
    if (it == vsh_storages.end()) {
        return false;
    }
    user_id = it->second.user_id;
    return true;
}

bool LookupVshContextTitle(OrbisNpTrophyContext context, std::string& title_id) {
    std::scoped_lock lock{vsh_mutex};
    const auto it = vsh_contexts.find(context);
    if (it == vsh_contexts.end()) {
        return false;
    }
    title_id = it->second.title_id;
    return true;
}

s32 CreateVshHandle(OrbisNpTrophyHandle* handle) {
    if (handle == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *handle = ORBIS_NP_TROPHY_INVALID_HANDLE;
    std::scoped_lock lock{vsh_mutex};
    const OrbisNpTrophyHandle id = next_vsh_handle++;
    vsh_handles.insert(id);
    *handle = id;
    return ORBIS_OK;
}

s32 DestroyVshHandle(OrbisNpTrophyHandle handle) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    std::scoped_lock lock{vsh_mutex};
    if (vsh_handles.erase(handle) == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    return ORBIS_OK;
}

VshTitleProgress LoadTitleProgress(Libraries::UserService::OrbisUserServiceUserId user_id,
                                   std::string_view title_id) {
    VshTitleProgress out{};
    const auto read_progress = [&](const std::filesystem::path& path) {
        pugi::xml_document doc;
        if (!doc.load_file(path.native().c_str())) {
            return;
        }
        const auto conf = doc.child("trophyconf");
        if (!conf) {
            return;
        }
        if (!out.loaded) {
            out.set_version =
                ParseTrophySetVersion(conf.child("trophyset-version").text().as_string());
            out.loaded = true;
        }

        for (const pugi::xml_node& g : conf.children("group")) {
            const int gid = g.attribute("id").as_int(ORBIS_NP_TROPHY_INVALID_GROUP_ID);
            if (gid >= 0 && gid < ORBIS_NP_TROPHY_GROUP_NUM_MAX) {
                out.has_group_feature = true;
                out.group_array.flag_bits[0] |= (1u << gid);
            }
        }

        for (const pugi::xml_node& node : conf.children("trophy")) {
            const int tid = node.attribute("id").as_int(ORBIS_NP_TROPHY_INVALID_TROPHY_ID);
            if (tid < 0 || tid >= ORBIS_NP_TROPHY_NUM_MAX) {
                continue;
            }
            const std::string_view ttype = node.attribute("ttype").value();
            VshTrophyProgress tp{};
            if (!ttype.empty()) {
                tp.grade = GetTrophyGradeFromChar(ttype[0]);
            }
            tp.group_id = node.attribute("gid").as_int(ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID);
            tp.hidden = std::string_view(node.attribute("hidden").value()) == "yes" ||
                        node.attribute("hidden").as_bool();
            tp.unlocked = node.attribute("unlockstate").as_bool();
            tp.timestamp = tp.unlocked ? node.attribute("timestamp").as_ullong() : 0;
            if (tp.timestamp > out.latest_timestamp) {
                out.latest_timestamp = tp.timestamp;
            }
            auto& existing = out.trophies[tid];
            if (!existing) {
                existing = tp;
            } else if (tp.unlocked && (!existing->unlocked || tp.timestamp < existing->timestamp)) {
                existing->unlocked = true;
                existing->timestamp = tp.timestamp;
            }
        }
    };
    const auto filename = fmt::format("{}.xml", title_id);
    for (const auto& dir : ResolveUserTrophyDirs(user_id)) {
        read_progress(dir / filename);
    }
    if (!out.loaded) {
        const auto asset_dir = ResolveTitleAssetDir(title_id);
        if (!asset_dir.empty()) {
            read_progress(asset_dir / "Xml" / "TROP.XML");
        }
    }
    return out;
}

s32 ComputeLocalTrophySummary(OrbisNpTrophyHandle handle,
                              Libraries::UserService::OrbisUserServiceUserId user_id,
                              OrbisNpTrophyLocalTrophySummary* summary) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (summary == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }

    *summary = {};
    summary->user_id = user_id;

    for (const auto& title : ListUserTrophyTitles(user_id)) {
        const auto progress = LoadTitleProgress(user_id, title.id);
        for (const auto& trophy : progress.trophies) {
            if (trophy && trophy->unlocked) {
                IncrementNumInfo(summary->earned_trophies, trophy->grade);
            }
        }
    }
    return ORBIS_OK;
}

s32 ServeIconFile(const std::filesystem::path& icon_path, void* buffer, u64 buffer_size,
                  u64* out_size) {
    if (buffer == nullptr && out_size == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (buffer != nullptr && buffer_size == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }

    Common::FS::IOFile icon(icon_path, Common::FS::FileAccessMode::Read);
    if (!icon.IsOpen()) {
        return ORBIS_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    }

    const u64 file_size = icon.GetSize();
    if (buffer == nullptr) {
        *out_size = file_size;
        return ORBIS_OK;
    }
    if (buffer_size < file_size) {
        if (out_size != nullptr) {
            *out_size = file_size;
        }
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    ReadFile(icon, buffer, file_size);
    if (out_size != nullptr) {
        *out_size = file_size;
    }
    return ORBIS_OK;
}

std::filesystem::path ResolveGroupIconPath(const std::filesystem::path& icons_dir,
                                           OrbisNpTrophyGroupId group_id) {
    if (group_id == ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID) {
        const auto gr000 = icons_dir / "GR000.PNG";
        std::error_code ec;
        if (std::filesystem::is_regular_file(gr000, ec)) {
            return gr000;
        }
        return icons_dir / "ICON0.PNG";
    }
    return icons_dir / fmt::format("GR{:03d}.PNG", group_id);
}

} // namespace

u32 PS4_SYSV_ABI sceNpTrophyGroupArrayGetNum(const OrbisNpTrophyGroupArray* groups) {
    if (groups == nullptr) {
        return 0;
    }
    return static_cast<u32>(std::popcount(groups->flag_bits[0]));
}

s32 PS4_SYSV_ABI sceNpTrophyIntAbortHandle(OrbisNpTrophyHandle handle) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophyIntCheckNetSyncTitles() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyIntCreateHandle(OrbisNpTrophyHandle* handle) {
    return CreateVshHandle(handle);
}

s32 PS4_SYSV_ABI sceNpTrophyIntDestroyHandle(OrbisNpTrophyHandle handle) {
    return DestroyVshHandle(handle);
}

s32 PS4_SYSV_ABI sceNpTrophyIntGetLocalTrophySummary(
    OrbisNpTrophyHandle handle, Libraries::UserService::OrbisUserServiceUserId user_id,
    OrbisNpTrophyLocalTrophySummary* summary) {
    return ComputeLocalTrophySummary(handle, user_id, summary);
}

s32 PS4_SYSV_ABI sceNpTrophyIntGetProgress(OrbisNpTrophyHandle handle, s32* progress) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (progress != nullptr) {
        *progress = 100;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyIntGetRunningTitle(OrbisNpTrophyHandle handle,
                                               OrbisNpTrophyTitleId* title_id) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (title_id == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    return ORBIS_NP_TROPHY_ERROR_TITLE_NOT_FOUND;
}

s32 PS4_SYSV_ABI sceNpTrophyIntGetRunningTitles(OrbisNpTrophyHandle handle,
                                                OrbisNpTrophyTitleId* title_ids, s32 max_num,
                                                u32* out_num) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (title_ids == nullptr || max_num <= 0 || out_num == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *out_num = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyIntGetTrpIconByUri(OrbisNpTrophyHandle handle, const char* uri,
                                               void* buffer, u64 buffer_size, u64* out_size) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (uri == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (buffer == nullptr && out_size == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (buffer != nullptr && buffer_size == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }

    constexpr std::string_view Prefix = "trp://localfile/";
    std::string_view sv(uri);
    if (!sv.starts_with(Prefix)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_URI;
    }
    sv.remove_prefix(Prefix.size());
    const auto slash = sv.find('/');
    if (slash == std::string_view::npos || slash == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_URI;
    }
    const std::string_view title_id = sv.substr(0, slash);
    const std::string_view rest = sv.substr(slash + 1);

    const auto asset_dir = ResolveTitleAssetDir(title_id);
    if (asset_dir.empty()) {
        return ORBIS_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    }
    const auto icons_dir = asset_dir / "Icons";

    if (rest == "icon") {
        return ServeIconFile(icons_dir / "ICON0.PNG", buffer, buffer_size, out_size);
    }
    if (rest.starts_with("trophyGroups/") && rest.ends_with("/icon")) {
        const auto id_sv = rest.substr(13, rest.size() - 18);
        OrbisNpTrophyGroupId gid = ORBIS_NP_TROPHY_INVALID_GROUP_ID;
        if (std::from_chars(id_sv.data(), id_sv.data() + id_sv.size(), gid).ec != std::errc{}) {
            return ORBIS_NP_TROPHY_ERROR_INVALID_URI;
        }
        return ServeIconFile(ResolveGroupIconPath(icons_dir, gid), buffer, buffer_size, out_size);
    }
    if (rest.starts_with("trophies/") && rest.ends_with("/icon")) {
        const auto id_sv = rest.substr(9, rest.size() - 14);
        OrbisNpTrophyId tid = ORBIS_NP_TROPHY_INVALID_TROPHY_ID;
        if (std::from_chars(id_sv.data(), id_sv.data() + id_sv.size(), tid).ec != std::errc{} ||
            tid < 0 || tid >= ORBIS_NP_TROPHY_NUM_MAX) {
            return ORBIS_NP_TROPHY_ERROR_INVALID_URI;
        }
        return ServeIconFile(icons_dir / fmt::format("TROP{:03d}.PNG", tid), buffer, buffer_size,
                             out_size);
    }
    return ORBIS_NP_TROPHY_ERROR_INVALID_URI;
}

int PS4_SYSV_ABI sceNpTrophyIntNetSyncTitle() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophyIntNetSyncTitles() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

u32 PS4_SYSV_ABI sceNpTrophyNumInfoGetTotal(const OrbisNpTrophyNumInfo* info) {
    if (info == nullptr) {
        return 0;
    }
    return info->num_platinum + info->num_gold + info->num_silver + info->num_bronze;
}

void PS4_SYSV_ABI sceNpTrophySetInfoGetTrophyFlagArray(const OrbisNpTrophySetInfo* set_info,
                                                       OrbisNpTrophyFlagArray* flags) {
    if (set_info == nullptr || flags == nullptr) {
        return;
    }
    for (int i = 0; i < OrbisNpTrophyFlagArray::NumMasks; ++i) {
        flags->flag_bits[i] = set_info->platinum.flag_bits[i] | set_info->gold.flag_bits[i] |
                              set_info->silver.flag_bits[i] | set_info->bronze.flag_bits[i];
    }
}

u32 PS4_SYSV_ABI sceNpTrophySetInfoGetTrophyNum(const OrbisNpTrophySetInfo* set_info) {
    if (set_info == nullptr) {
        return 0;
    }
    u32 total = 0;
    for (int i = 0; i < OrbisNpTrophyFlagArray::NumMasks; ++i) {
        total += static_cast<u32>(std::popcount(set_info->platinum.flag_bits[i]));
        total += static_cast<u32>(std::popcount(set_info->gold.flag_bits[i]));
        total += static_cast<u32>(std::popcount(set_info->silver.flag_bits[i]));
        total += static_cast<u32>(std::popcount(set_info->bronze.flag_bits[i]));
    }
    return total;
}

int PS4_SYSV_ABI sceNpTrophyShowTrophyList(OrbisNpTrophyContext context,
                                           OrbisNpTrophyHandle handle) {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemAbortHandle(OrbisNpTrophyHandle handle) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemBuildGroupIconUri(const OrbisNpTrophyTitleId* title_id,
                                                    OrbisNpTrophyGroupId group_id, char* uri_buf,
                                                    u64 buf_size) {
    if (uri_buf == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    if (title_id == nullptr || title_id->data[0] == '\0') {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (group_id != ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID &&
        (group_id < 0 || group_id >= ORBIS_NP_TROPHY_GROUP_NUM_MAX)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_GROUP_ID;
    }
    const std::string_view tid(title_id->data,
                               strnlen(title_id->data, ORBIS_NP_TROPHY_TITLE_ID_MAX_SIZE));
    const std::string uri = fmt::format("trp://localfile/{}/trophyGroups/{}/icon", tid, group_id);
    if (uri.size() >= buf_size) {
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    std::memset(uri_buf, 0, buf_size);
    std::memcpy(uri_buf, uri.data(), uri.size());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemBuildNetTrophyIconUri() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemBuildTitleIconUri(const OrbisNpTrophyTitleId* title_id,
                                                    char* uri_buf, u64 buf_size) {
    if (uri_buf == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    if (title_id == nullptr || title_id->data[0] == '\0') {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    const std::string_view tid(title_id->data,
                               strnlen(title_id->data, ORBIS_NP_TROPHY_TITLE_ID_MAX_SIZE));
    const std::string uri = fmt::format("trp://localfile/{}/icon", tid);
    if (uri.size() >= buf_size) {
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    std::memset(uri_buf, 0, buf_size);
    std::memcpy(uri_buf, uri.data(), uri.size());
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemBuildTrophyIconUri(const OrbisNpTrophyTitleId* title_id,
                                                     OrbisNpTrophyId trophy_id, char* uri_buf,
                                                     u64 buf_size) {
    if (uri_buf == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    if (title_id == nullptr || title_id->data[0] == '\0') {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (trophy_id < 0 || trophy_id >= ORBIS_NP_TROPHY_NUM_MAX) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }
    const std::string_view tid(title_id->data,
                               strnlen(title_id->data, ORBIS_NP_TROPHY_TITLE_ID_MAX_SIZE));
    const std::string uri = fmt::format("trp://localfile/{}/trophies/{}/icon", tid, trophy_id);
    if (uri.size() >= buf_size) {
        return ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_BUFFER;
    }
    std::memset(uri_buf, 0, buf_size);
    std::memcpy(uri_buf, uri.data(), uri.size());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemCheckNetSyncTitles() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemCheckRecoveryRequired(OrbisNpTrophyHandle handle,
                                                        OrbisNpTrophyStorageId storage_id,
                                                        bool* required) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    if (required == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *required = false;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemCloseStorage(OrbisNpTrophyStorageId storage_id) {
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    std::scoped_lock lock{vsh_mutex};
    vsh_storages.erase(storage_id);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemCreateContext(
    OrbisNpTrophyContext* context, Libraries::UserService::OrbisUserServiceUserId user_id,
    const OrbisNpTrophyTitleId* title_id, u64 options) {
    if (user_id == Libraries::UserService::ORBIS_USER_SERVICE_USER_ID_INVALID) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_USER_ID;
    }
    if (context == nullptr || title_id == nullptr || options != 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *context = ORBIS_NP_TROPHY_INVALID_CONTEXT;
    const size_t len = strnlen(title_id->data, ORBIS_NP_TROPHY_TITLE_ID_MAX_SIZE);
    if (len == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    std::scoped_lock lock{vsh_mutex};
    const OrbisNpTrophyContext id = next_vsh_context++;
    vsh_contexts.emplace(id, VshContext{std::string(title_id->data, len)});
    *context = id;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemCreateHandle(OrbisNpTrophyHandle* handle) {
    return CreateVshHandle(handle);
}

int PS4_SYSV_ABI sceNpTrophySystemDbgCtl() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemDebugLockTrophy() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemDebugUnlockTrophy() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemDestroyContext(OrbisNpTrophyContext context) {
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    std::scoped_lock lock{vsh_mutex};
    if (vsh_contexts.erase(context) == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemDestroyHandle(OrbisNpTrophyHandle handle) {
    return DestroyVshHandle(handle);
}

void PS4_SYSV_ABI sceNpTrophySystemDestroyTrophyConfig(OrbisNpTrophyConfig* config) {
    delete config;
}

int PS4_SYSV_ABI sceNpTrophySystemGetDbgParam() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemGetDbgParamInt() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetGroupIcon(OrbisNpTrophyHandle handle,
                                               OrbisNpTrophyStorageId storage_id,
                                               OrbisNpTrophyContext context,
                                               OrbisNpTrophyGroupId group_id, void* buffer,
                                               u64 buffer_size, u64* out_size) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (group_id != ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID &&
        (group_id < 0 || group_id >= ORBIS_NP_TROPHY_GROUP_NUM_MAX)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_GROUP_ID;
    }
    const auto asset_dir = ResolveTitleAssetDir(title_id);
    if (asset_dir.empty()) {
        return ORBIS_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    }
    return ServeIconFile(ResolveGroupIconPath(asset_dir / "Icons", group_id), buffer, buffer_size,
                         out_size);
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetLocalTrophySummary(
    OrbisNpTrophyHandle handle, Libraries::UserService::OrbisUserServiceUserId user_id,
    OrbisNpTrophyLocalTrophySummary* summary) {
    return ComputeLocalTrophySummary(handle, user_id, summary);
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetNextTitleFileEntryStatus(
    OrbisNpTrophyHandle handle, OrbisNpTrophyStorageId storage_id, s32 start_index, s32* out_index,
    OrbisNpTrophyTitleFileEntryStatus* status) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    if (start_index < 0 || out_index == nullptr || status == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto entries = ListUserTrophyTitles(user_id);
    if (static_cast<size_t>(start_index) >= entries.size()) {
        *out_index = -1;
        *status = {};
        return ORBIS_OK;
    }

    *out_index = start_index;
    FillTitleFileEntryStatus(entries[static_cast<size_t>(start_index)], *status);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetProgress(OrbisNpTrophyHandle handle, s32* progress) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (progress != nullptr) {
        *progress = 100;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTitleFileStatus(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyTitleFileEntryStatus* status) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (status == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto progress = LoadTitleProgress(user_id, title_id);
    if (!progress.loaded) {
        return ORBIS_NP_TROPHY_ERROR_TITLE_NOT_FOUND;
    }
    FillTitleFileEntryStatus({title_id, progress.latest_timestamp}, *status);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTitleIcon(OrbisNpTrophyHandle handle,
                                               OrbisNpTrophyStorageId storage_id,
                                               OrbisNpTrophyContext context, void* buffer,
                                               u64 buffer_size, u64* out_size) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    const auto asset_dir = ResolveTitleAssetDir(title_id);
    if (asset_dir.empty()) {
        return ORBIS_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    }
    return ServeIconFile(asset_dir / "Icons" / "ICON0.PNG", buffer, buffer_size, out_size);
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTitleSyncStatus(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyTitleSyncStatus* status) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (status == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    *status = {};
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyConfig(OrbisNpTrophyHandle handle,
                                                  OrbisNpTrophyStorageId storage_id,
                                                  OrbisNpTrophyContext context,
                                                  OrbisNpTrophyConfig** config) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (config == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *config = nullptr;

    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto asset_dir = ResolveTitleAssetDir(title_id);
    pugi::xml_document lang_doc;
    bool has_lang = false;
    if (!asset_dir.empty()) {
        const auto xml_path =
            GetTrophyXmlPath(asset_dir / "Xml", EmulatorSettings.GetConsoleLanguage());
        has_lang = static_cast<bool>(lang_doc.load_file(xml_path.native().c_str()));
    }

    pugi::xml_document base_doc;
    bool has_base = false;
    if (!asset_dir.empty()) {
        has_base = static_cast<bool>(
            base_doc.load_file((asset_dir / "Xml" / "TROP.XML").native().c_str()));
    }
    if (!has_base) {
        const auto filename = fmt::format("{}.xml", title_id);
        for (const auto& dir : ResolveUserTrophyDirs(user_id)) {
            if (base_doc.load_file((dir / filename).native().c_str())) {
                has_base = true;
                break;
            }
        }
    }
    if (!has_base && !has_lang) {
        return ORBIS_NP_TROPHY_ERROR_TITLE_NOT_FOUND;
    }

    auto cfg = std::make_unique<OrbisNpTrophyConfig>();
    cfg->title_id = title_id;

    const auto base_conf = (has_base ? base_doc : lang_doc).child("trophyconf");
    const auto lang_conf = (has_lang ? lang_doc : base_doc).child("trophyconf");

    cfg->set_version =
        ParseTrophySetVersion(base_conf.child("trophyset-version").text().as_string());
    cfg->title = lang_conf.child("title-name").text().as_string();
    if (cfg->title.empty()) {
        cfg->title = base_conf.child("title-name").text().as_string();
    }
    if (cfg->title.empty()) {
        cfg->title = title_id;
    }
    cfg->description = lang_conf.child("title-detail").text().as_string();
    if (cfg->description.empty()) {
        cfg->description = base_conf.child("title-detail").text().as_string();
    }

    for (const pugi::xml_node& g : base_conf.children("group")) {
        const int gid = g.attribute("id").as_int(ORBIS_NP_TROPHY_INVALID_GROUP_ID);
        if (gid >= 0 && gid < ORBIS_NP_TROPHY_GROUP_NUM_MAX) {
            cfg->has_group_feature = true;
            cfg->groups[gid] = {g.child("name").text().as_string(),
                                g.child("detail").text().as_string()};
        }
    }
    for (const pugi::xml_node& g : lang_conf.children("group")) {
        const int gid = g.attribute("id").as_int(ORBIS_NP_TROPHY_INVALID_GROUP_ID);
        if (gid >= 0 && gid < ORBIS_NP_TROPHY_GROUP_NUM_MAX) {
            cfg->has_group_feature = true;
            auto& dst = cfg->groups[gid];
            if (const char* n = g.child("name").text().as_string(); n[0] != '\0') {
                dst.name = n;
            }
            if (const char* d = g.child("detail").text().as_string(); d[0] != '\0') {
                dst.detail = d;
            }
        }
    }

    for (const pugi::xml_node& t : base_conf.children("trophy")) {
        const int tid = t.attribute("id").as_int(ORBIS_NP_TROPHY_INVALID_TROPHY_ID);
        if (tid < 0 || tid >= ORBIS_NP_TROPHY_NUM_MAX) {
            continue;
        }
        OrbisNpTrophyConfig::TrophyEntry entry{};
        const std::string_view ttype = t.attribute("ttype").value();
        if (!ttype.empty()) {
            entry.grade = GetTrophyGradeFromChar(ttype[0]);
        }
        entry.group_id = t.attribute("gid").as_int(ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID);
        entry.hidden = std::string_view(t.attribute("hidden").value()) == "yes" ||
                       t.attribute("hidden").as_bool();
        entry.name = t.child("name").text().as_string();
        entry.detail = t.child("detail").text().as_string();
        cfg->trophies[tid] = std::move(entry);
    }
    for (const pugi::xml_node& t : lang_conf.children("trophy")) {
        const int tid = t.attribute("id").as_int(ORBIS_NP_TROPHY_INVALID_TROPHY_ID);
        if (tid < 0 || tid >= ORBIS_NP_TROPHY_NUM_MAX || !cfg->trophies[tid].has_value()) {
            continue;
        }
        if (const char* n = t.child("name").text().as_string(); n[0] != '\0') {
            cfg->trophies[tid]->name = n;
        }
        if (const char* d = t.child("detail").text().as_string(); d[0] != '\0') {
            cfg->trophies[tid]->detail = d;
        }
    }

    *config = cfg.release();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyData(OrbisNpTrophyHandle handle,
                                                OrbisNpTrophyStorageId storage_id,
                                                OrbisNpTrophyContext context,
                                                OrbisNpTrophyId trophy_id,
                                                OrbisNpTrophyCommonData* common_data,
                                                OrbisNpTrophyUserData* user_data) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (trophy_id < 0 || trophy_id >= ORBIS_NP_TROPHY_NUM_MAX) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }
    if (common_data == nullptr && user_data == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto progress = LoadTitleProgress(user_id, title_id);
    if (!progress.loaded) {
        return ORBIS_NP_TROPHY_ERROR_TITLE_NOT_FOUND;
    }
    const auto& entry = progress.trophies[trophy_id];
    if (!entry.has_value()) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }

    if (common_data != nullptr) {
        *common_data = {};
        common_data->trophy_id = trophy_id;
        common_data->trophy_grade = entry->grade;
        common_data->group_id = entry->group_id;
        common_data->hidden = entry->hidden;
    }
    if (user_data != nullptr) {
        *user_data = {};
        user_data->trophy_id = trophy_id;
        const auto tick = UnixSecondsToRtcTick(entry->timestamp);
        user_data->time_unlocked = tick;
        user_data->time_unlocked_uc = tick;
        user_data->unlocked = entry->unlocked;
        user_data->visible = entry->unlocked || !entry->hidden;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyGroupData(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyGroupId group_id,
                                                     OrbisNpTrophyGroupCommonData* common_data,
                                                     OrbisNpTrophyGroupUserData* user_data) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (group_id != ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID &&
        (group_id < 0 || group_id >= ORBIS_NP_TROPHY_GROUP_NUM_MAX)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_GROUP_ID;
    }
    if (common_data == nullptr && user_data == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto progress = LoadTitleProgress(user_id, title_id);
    if (!progress.loaded) {
        return ORBIS_NP_TROPHY_ERROR_TITLE_NOT_FOUND;
    }

    OrbisNpTrophySetInfo set_info{};
    OrbisNpTrophyNumInfo earned{};
    u32 total_in_group = 0;
    u32 unlocked_in_group = 0;
    u64 latest_ts = 0;

    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        const auto& tp = progress.trophies[tid];
        if (!tp.has_value() || tp->group_id != group_id) {
            continue;
        }
        ++total_in_group;
        SetTrophyInSetInfo(set_info, tid, tp->grade);
        if (tp->unlocked) {
            ++unlocked_in_group;
            IncrementNumInfo(earned, tp->grade);
            if (tp->timestamp > latest_ts) {
                latest_ts = tp->timestamp;
            }
        }
    }

    if (common_data != nullptr) {
        *common_data = {};
        common_data->group_id = group_id;
        common_data->trophy_set_info = set_info;
    }
    if (user_data != nullptr) {
        *user_data = {};
        user_data->group_id = group_id;
        user_data->earned_trophies = earned;
        user_data->progress = total_in_group > 0 ? (unlocked_in_group * 100u) / total_in_group : 0u;
        const auto tick = UnixSecondsToRtcTick(latest_ts);
        user_data->time_last_unlocked = tick;
        user_data->time_last_update = tick;
        user_data->time_last_update_uc = tick;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyIcon(OrbisNpTrophyHandle handle,
                                                OrbisNpTrophyStorageId storage_id,
                                                OrbisNpTrophyContext context,
                                                OrbisNpTrophyId trophy_id, void* buffer,
                                                u64 buffer_size, u64* out_size) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (trophy_id < 0 || trophy_id >= ORBIS_NP_TROPHY_NUM_MAX) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }
    const auto asset_dir = ResolveTitleAssetDir(title_id);
    if (asset_dir.empty()) {
        return ORBIS_NP_TROPHY_ERROR_ICON_FILE_NOT_FOUND;
    }
    return ServeIconFile(asset_dir / "Icons" / fmt::format("TROP{:03d}.PNG", trophy_id), buffer,
                         buffer_size, out_size);
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyTitleData(OrbisNpTrophyHandle handle,
                                                     OrbisNpTrophyStorageId storage_id,
                                                     OrbisNpTrophyContext context,
                                                     OrbisNpTrophyTitleCommonData* common_data,
                                                     OrbisNpTrophyTitleUserData* user_data) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    std::string title_id;
    if (context == ORBIS_NP_TROPHY_INVALID_CONTEXT || !LookupVshContextTitle(context, title_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_CONTEXT;
    }
    if (common_data == nullptr && user_data == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto progress = LoadTitleProgress(user_id, title_id);
    if (!progress.loaded) {
        return ORBIS_NP_TROPHY_ERROR_TITLE_NOT_FOUND;
    }

    OrbisNpTrophyNumInfo defined{};
    OrbisNpTrophyNumInfo earned{};
    OrbisNpTrophySetInfo set_info{};
    u32 total = 0;
    u32 unlocked = 0;

    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        const auto& tp = progress.trophies[tid];
        if (!tp.has_value()) {
            continue;
        }
        ++total;
        IncrementNumInfo(defined, tp->grade);
        SetTrophyInSetInfo(set_info, tid, tp->grade);
        if (tp->unlocked) {
            ++unlocked;
            IncrementNumInfo(earned, tp->grade);
        }
    }

    if (common_data != nullptr) {
        *common_data = {};
        CopyStringField(common_data->title_id.data, sizeof(common_data->title_id.data), title_id);
        common_data->trophy_set_version = progress.set_version;
        common_data->has_group_feature = progress.has_group_feature;
        common_data->group_array = progress.group_array;
        common_data->defined_trophies = defined;
        common_data->trophy_set_info = set_info;
    }
    if (user_data != nullptr) {
        *user_data = {};
        CopyStringField(user_data->title_id.data, sizeof(user_data->title_id.data), title_id);
        user_data->earned_trophies = earned;
        user_data->progress = total > 0 ? (unlocked * 100u) / total : 0u;
        const auto tick = UnixSecondsToRtcTick(progress.latest_timestamp);
        user_data->time_last_unlocked = tick;
        user_data->time_last_synced = tick;
        user_data->time_last_update = tick;
        user_data->time_last_update_uc = tick;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetTrophyTitleIds(OrbisNpTrophyHandle handle,
                                                    OrbisNpTrophyStorageId storage_id, u32 offset,
                                                    OrbisNpTrophyTitleId* title_ids, s32 max_num,
                                                    u32* out_num) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    if (out_num == nullptr && max_num > 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto entries = ListUserTrophyTitles(user_id);

    const u32 total = static_cast<u32>(entries.size());
    if (offset >= total) {
        if (out_num != nullptr) {
            *out_num = 0;
        }
        return ORBIS_OK;
    }

    const u32 remaining = total - offset;
    if (title_ids == nullptr || max_num <= 0) {
        if (out_num != nullptr) {
            *out_num = remaining;
        }
        return ORBIS_OK;
    }

    const u32 count = std::min(remaining, static_cast<u32>(max_num));
    for (u32 i = 0; i < count; ++i) {
        std::memset(&title_ids[i], 0, sizeof(OrbisNpTrophyTitleId));
        CopyStringField(title_ids[i].data, sizeof(title_ids[i].data), entries[offset + i].id);
    }
    if (out_num != nullptr) {
        *out_num = count;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetUserFileInfo(OrbisNpTrophyHandle handle,
                                                  OrbisNpTrophyStorageId storage_id,
                                                  OrbisNpTrophyUserFileInfo* info) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    if (info == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto entries = ListUserTrophyTitles(user_id);
    const u64 latest_ts = entries.empty() ? 0 : entries.front().latest_ts;
    const auto tick = UnixSecondsToRtcTick(latest_ts);
    *info = {};
    info->title_num = static_cast<u32>(entries.size());
    info->time_last_synced_all = tick;
    info->time_last_synced_installed = tick;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemGetUserFileStatus(OrbisNpTrophyHandle handle,
                                                    OrbisNpTrophyStorageId storage_id,
                                                    OrbisNpTrophyUserFileStatus* status) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }
    if (status == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    Libraries::UserService::OrbisUserServiceUserId user_id{};
    if (!LookupVshStorageUser(storage_id, user_id)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_STORAGE;
    }

    const auto entries = ListUserTrophyTitles(user_id);
    const u64 latest_ts = entries.empty() ? 0 : entries.front().latest_ts;
    *status = {};
    status->status = 0;
    status->data_file_revision =
        std::max<u64>(1, (static_cast<u64>(entries.size()) << 32) | (latest_ts & 0xFFFFFFFFu));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemIsServerAvailable(bool* available) {
    if (available == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *available = true;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemNetSyncTitle() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemNetSyncTitles() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophySystemOpenStorage(
    OrbisNpTrophyHandle handle, Libraries::UserService::OrbisUserServiceUserId user_id, u32 flags,
    u32 tag, u64 options, OrbisNpTrophyStorageId* storage_id) {
    if (handle == ORBIS_NP_TROPHY_INVALID_HANDLE || !ValidateVshHandle(handle)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_HANDLE;
    }
    if (storage_id == nullptr || options != 0) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    std::scoped_lock lock{vsh_mutex};
    const OrbisNpTrophyStorageId id = next_vsh_storage++;
    vsh_storages.emplace(id, VshStorage{user_id});
    *storage_id = id;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemPerformRecovery() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemRemoveAll() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemRemoveTitleData() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemRemoveUserData() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemSetDbgParam() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophySystemSetDbgParamInt() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophyAbortHandle(OrbisNpTrophyHandle handle) {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpTrophyCaptureScreenshot() {
    LOG_ERROR(Lib_NpTrophy, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyDetails(const OrbisNpTrophyConfig* config,
                                                   OrbisNpTrophyId trophy_id,
                                                   OrbisNpTrophyConfigTrophyDetails* details) {
    if (config == nullptr || details == nullptr || trophy_id < 0 ||
        trophy_id >= ORBIS_NP_TROPHY_NUM_MAX) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    const auto& entry = config->trophies[trophy_id];
    if (!entry.has_value()) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_TROPHY_ID;
    }
    *details = {};
    details->trophy_id = trophy_id;
    details->trophy_grade = entry->grade;
    details->group_id = entry->group_id;
    CopyStringField(details->name, sizeof(details->name), entry->name);
    CopyStringField(details->description, sizeof(details->description), entry->detail);
    details->hidden = entry->hidden;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyFlagArray(const OrbisNpTrophyConfig* config,
                                                     OrbisNpTrophyFlagArray* flags) {
    if (config == nullptr || flags == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    ORBIS_NP_TROPHY_FLAG_ZERO(flags);
    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        if (config->trophies[tid].has_value()) {
            ORBIS_NP_TROPHY_FLAG_SET(tid, flags);
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyGroupArray(const OrbisNpTrophyConfig* config,
                                                      OrbisNpTrophyGroupArray* groups) {
    if (config == nullptr || groups == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (!config->has_group_feature) {
        return ORBIS_NP_TROPHY_ERROR_NO_GROUP_FEATURE;
    }
    groups->flag_bits[0] = 0;
    for (const auto& [gid, _] : config->groups) {
        if (gid >= 0 && gid < ORBIS_NP_TROPHY_GROUP_NUM_MAX) {
            groups->flag_bits[0] |= (1u << gid);
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyGroupDetails(const OrbisNpTrophyConfig* config,
                                                        OrbisNpTrophyGroupId group_id,
                                                        OrbisNpTrophyConfigGroupDetails* details) {
    if (config == nullptr || details == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (group_id != ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID &&
        (group_id < 0 || group_id >= ORBIS_NP_TROPHY_GROUP_NUM_MAX)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (!config->has_group_feature) {
        return ORBIS_NP_TROPHY_ERROR_NO_GROUP_FEATURE;
    }

    *details = {};
    details->group_id = group_id;
    if (group_id == ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID) {
        CopyStringField(details->title, sizeof(details->title), config->title);
        CopyStringField(details->description, sizeof(details->description), config->description);
    } else {
        const auto it = config->groups.find(group_id);
        if (it == config->groups.end()) {
            return ORBIS_NP_TROPHY_ERROR_INVALID_GROUP_ID;
        }
        CopyStringField(details->title, sizeof(details->title), it->second.name);
        CopyStringField(details->description, sizeof(details->description), it->second.detail);
    }

    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        const auto& entry = config->trophies[tid];
        if (entry.has_value() && entry->group_id == group_id) {
            IncrementNumInfo(details->defined_trophies, entry->grade);
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophySetInfo(const OrbisNpTrophyConfig* config,
                                                   OrbisNpTrophySetInfo* set_info) {
    if (config == nullptr || set_info == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *set_info = {};
    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        if (config->trophies[tid].has_value()) {
            SetTrophyInSetInfo(*set_info, tid, config->trophies[tid]->grade);
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophySetInfoInGroup(const OrbisNpTrophyConfig* config,
                                                          OrbisNpTrophyGroupId group_id,
                                                          OrbisNpTrophySetInfo* set_info) {
    if (config == nullptr || set_info == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (group_id != ORBIS_NP_TROPHY_BASE_GAME_GROUP_ID &&
        (group_id < 0 || group_id >= ORBIS_NP_TROPHY_GROUP_NUM_MAX)) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    if (!config->has_group_feature) {
        return ORBIS_NP_TROPHY_ERROR_NO_GROUP_FEATURE;
    }
    *set_info = {};
    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        const auto& entry = config->trophies[tid];
        if (entry.has_value() && entry->group_id == group_id) {
            SetTrophyInSetInfo(*set_info, tid, entry->grade);
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophySetVersion(const OrbisNpTrophyConfig* config,
                                                      u32* version) {
    if (config == nullptr || version == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *version = config->set_version;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTrophyConfigGetTrophyTitleDetails(const OrbisNpTrophyConfig* config,
                                                        OrbisNpTrophyTitleDetails* details) {
    if (config == nullptr || details == nullptr) {
        return ORBIS_NP_TROPHY_ERROR_INVALID_ARGUMENT;
    }
    *details = {};
    const size_t comm_len = std::min(config->title_id.size(), sizeof(details->np_comm_id));
    std::memcpy(details->np_comm_id, config->title_id.data(), comm_len);
    details->platform = 0x8;
    for (OrbisNpTrophyId tid = 0; tid < ORBIS_NP_TROPHY_NUM_MAX; ++tid) {
        if (config->trophies[tid].has_value()) {
            IncrementNumInfo(details->defined_trophies, config->trophies[tid]->grade);
        }
    }
    if (config->has_group_feature) {
        details->num_groups = static_cast<u32>(config->groups.size());
    }
    CopyStringField(details->title, sizeof(details->title), config->title);
    CopyStringField(details->description, sizeof(details->description), config->description);
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceNpTrophyConfigHasGroupFeature(const OrbisNpTrophyConfig* config) {
    return config != nullptr && config->has_group_feature;
}

bool PS4_SYSV_ABI Func_149656DA81D41C59(s32 err) {
    return err == ORBIS_NP_TROPHY_ERROR_INSUFFICIENT_SPACE;
}

bool PS4_SYSV_ABI Func_9F80071876FFA5F6(s32 err) {
    switch (static_cast<u32>(err)) {
    case 0x8002002du:
    case 0x80020060u:
    case 0x80551611u:
    case 0x80551615u:
    case 0x80551616u:
    case 0x80551618u:
    case 0x80551627u:
    case 0x8055168cu:
    case 0x805516a2u:
    case 0x805516a3u:
    case 0x805516a7u:
    case 0x805516aeu:
    case 0x805516b2u:
    case 0x805516b7u:
    case 0x805516b8u:
    case 0x805516c4u:
    case 0x805516ceu:
    case 0x805516e9u:
    case 0x805516f4u:
    case 0x805516fbu:
        return true;
    default:
        return false;
    }
}

bool PS4_SYSV_ABI Func_F8EF6F5350A91990(s32 err) {
    return err == static_cast<s32>(0x8055169b) || err == static_cast<s32>(0x805516d1);
}

bool PS4_SYSV_ABI Func_FA7A2DD770447552(s32 err) {
    return static_cast<u32>(err) == 0x805516b4u || Func_9F80071876FFA5F6(err);
}

void RegisterNpTrophyInternal(HleLibraryDefinition& lib) {
    lib.Export<&sceNpTrophyAbortHandle>("aTnHs7W-9Uk");
    lib.Export<&sceNpTrophyCaptureScreenshot>("cqGkYAN-gRw");
    lib.Export<&sceNpTrophyConfigGetTrophyDetails>("lhE4XS9OJXs");
    lib.Export<&sceNpTrophyConfigGetTrophyFlagArray>("qJ3IvrOoXg0");
    lib.Export<&sceNpTrophyConfigGetTrophyGroupArray>("zDjF2G+6tI0");
    lib.Export<&sceNpTrophyConfigGetTrophyGroupDetails>("7Kh86vJqtxw");
    lib.Export<&sceNpTrophyConfigGetTrophySetInfo>("ndLeNWExeZE");
    lib.Export<&sceNpTrophyConfigGetTrophySetInfoInGroup>("6EOfS5SDgoo");
    lib.Export<&sceNpTrophyConfigGetTrophySetVersion>("MW5ygoZqEBs");
    lib.Export<&sceNpTrophyConfigGetTrophyTitleDetails>("3tWKpNKn5+I");
    lib.Export<&sceNpTrophyConfigHasGroupFeature>("iqYfxC12sak");
    lib.Export<&sceNpTrophyGroupArrayGetNum>("Ht6MNTl-je4");
    lib.Export<&sceNpTrophyIntAbortHandle>("u9plkqa2e0k");
    lib.Export<&sceNpTrophyIntCheckNetSyncTitles>("pE5yhroy9m0");
    lib.Export<&sceNpTrophyIntCreateHandle>("edPIOFpEAvU");
    lib.Export<&sceNpTrophyIntDestroyHandle>("DSh3EXpqAQ4");
    lib.Export<&sceNpTrophyIntGetLocalTrophySummary>("sng98qULzPA");
    lib.Export<&sceNpTrophyIntGetProgress>("t3CQzag7-zs");
    lib.Export<&sceNpTrophyIntGetRunningTitle>("jF-mCgGuvbQ");
    lib.Export<&sceNpTrophyIntGetRunningTitles>("PeAyBjC5kp8");
    lib.Export<&sceNpTrophyIntGetTrpIconByUri>("PEo09Dkqv0o");
    lib.Export<&sceNpTrophyIntNetSyncTitle>("kF9zjnlAzIA");
    lib.Export<&sceNpTrophyIntNetSyncTitles>("UXiyfabxFNQ");
    lib.Export<&sceNpTrophyNumInfoGetTotal>("hvdThnVvwdY");
    lib.Export<&sceNpTrophySetInfoGetTrophyFlagArray>("ITUmvpBPaG0");
    lib.Export<&sceNpTrophySetInfoGetTrophyNum>("BSoSgiMVHnY");
    lib.Export<&sceNpTrophyShowTrophyList>("d9jpdPz5f-8");
    lib.Export<&sceNpTrophySystemAbortHandle>("JzJdh-JLtu0");
    lib.Export<&sceNpTrophySystemBuildGroupIconUri>("z8RCP536GOM");
    lib.Export<&sceNpTrophySystemBuildNetTrophyIconUri>("Rd2FBOQE094");
    lib.Export<&sceNpTrophySystemBuildTitleIconUri>("Q182x0rT75I");
    lib.Export<&sceNpTrophySystemBuildTrophyIconUri>("lGnm5Kg-zpA");
    lib.Export<&sceNpTrophySystemCheckNetSyncTitles>("20wAMbXP-u0");
    lib.Export<&sceNpTrophySystemCheckRecoveryRequired>("sKGFFY59ksY");
    lib.Export<&sceNpTrophySystemCloseStorage>("JMSapEtDH9Q");
    lib.Export<&sceNpTrophySystemCreateContext>("dk27olS4CEE");
    lib.Export<&sceNpTrophySystemCreateHandle>("cBzXEdzVzvs");
    lib.Export<&sceNpTrophySystemDbgCtl>("8aLlLHKP+No");
    lib.Export<&sceNpTrophySystemDebugLockTrophy>("NobVwD8qcQY");
    lib.Export<&sceNpTrophySystemDebugUnlockTrophy>("yXJlgXljItk");
    lib.Export<&sceNpTrophySystemDestroyContext>("U0TOSinfuvw");
    lib.Export<&sceNpTrophySystemDestroyHandle>("-LC9hudmD+Y");
    lib.Export<&sceNpTrophySystemDestroyTrophyConfig>("q6eAMucXIEM");
    lib.Export<&sceNpTrophySystemGetDbgParam>("WdCUUJLQodM");
    lib.Export<&sceNpTrophySystemGetDbgParamInt>("4QYFwC7tn4U");
    lib.Export<&sceNpTrophySystemGetGroupIcon>("OcllHFFcQkI");
    lib.Export<&sceNpTrophySystemGetLocalTrophySummary>("tQ3tXfVZreU");
    lib.Export<&sceNpTrophySystemGetNextTitleFileEntryStatus>("g0dxBNTspC0");
    lib.Export<&sceNpTrophySystemGetProgress>("sJSDnJRJHhI");
    lib.Export<&sceNpTrophySystemGetTitleFileStatus>("X47s4AamPGg");
    lib.Export<&sceNpTrophySystemGetTitleIcon>("7WPj4KCF3D8");
    lib.Export<&sceNpTrophySystemGetTitleSyncStatus>("pzL+aAk0tQA");
    lib.Export<&sceNpTrophySystemGetTrophyConfig>("Ro4sI9xgYl4");
    lib.Export<&sceNpTrophySystemGetTrophyData>("7+OR1TU5QOA");
    lib.Export<&sceNpTrophySystemGetTrophyGroupData>("aXhvf2OmbiE");
    lib.Export<&sceNpTrophySystemGetTrophyIcon>("Rkt0bVyaa4Y");
    lib.Export<&sceNpTrophySystemGetTrophyTitleData>("nXr5Rho8Bqk");
    lib.Export<&sceNpTrophySystemGetTrophyTitleIds>("eV1rtLr+eys");
    lib.Export<&sceNpTrophySystemGetUserFileInfo>("SsGLKTfWfm0");
    lib.Export<&sceNpTrophySystemGetUserFileStatus>("XqLLsvl48kA");
    lib.Export<&sceNpTrophySystemIsServerAvailable>("-qjm2fFE64M");
    lib.Export<&sceNpTrophySystemNetSyncTitle>("50BvYYzPTsY");
    lib.Export<&sceNpTrophySystemNetSyncTitles>("yDJ-r-8f4S4");
    lib.Export<&sceNpTrophySystemOpenStorage>("mWtsnHY8JZg");
    lib.Export<&sceNpTrophySystemPerformRecovery>("tAxnXpzDgFw");
    lib.Export<&sceNpTrophySystemRemoveAll>("tV18n8OcheI");
    lib.Export<&sceNpTrophySystemRemoveTitleData>("kV4DP0OTMNo");
    lib.Export<&sceNpTrophySystemRemoveUserData>("lZSZoN8BstI");
    lib.Export<&sceNpTrophySystemSetDbgParam>("nytN-3-pdvI");
    lib.Export<&sceNpTrophySystemSetDbgParamInt>("JsRnDKRzvRw");
    lib.Export<&Func_149656DA81D41C59>("FJZW2oHUHFk");
    lib.Export<&Func_9F80071876FFA5F6>("n4AHGHb-pfY");
    lib.Export<&Func_F8EF6F5350A91990>("+O9vU1CpGZA");
    lib.Export<&Func_FA7A2DD770447552>("+not13BEdVI");
}

} // namespace Libraries::Np::NpTrophy
