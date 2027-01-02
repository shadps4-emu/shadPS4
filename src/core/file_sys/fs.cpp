// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_set>
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "common/string_util.h"
#include "core/file_sys/backends/host_fs.h"
#include "core/file_sys/backends/zarchive_fs.h"
#include "core/file_sys/devices/logger.h"
#include "core/file_sys/devices/nop_device.h"
#include "core/file_sys/fs.h"
#include "core/kernel/process.h"

namespace Core::FileSys {

// Iterates a pre-collected entry list produced by merging the backend stack.
class MergedDirectory final : public IDirectory {
public:
    explicit MergedDirectory(std::vector<DirEntry> entries) : entries{std::move(entries)} {}

    bool Next(DirEntry& out) override {
        if (index >= entries.size()) {
            return false;
        }
        out = entries[index++];
        return true;
    }

    void Rewind() override {
        index = 0;
    }

private:
    std::vector<DirEntry> entries;
    size_t index{0};
};

bool MntPoints::ignore_game_patches = false;

std::string RemoveTrailingSlashes(const std::string& path) {
    // Remove trailing slashes to make comparisons simpler.
    std::string path_sanitized = path;
    while (path_sanitized.ends_with("/")) {
        path_sanitized.pop_back();
    }
    return path_sanitized;
}

std::filesystem::path OverlayPath(const std::filesystem::path& base, std::string_view suffix) {
    std::filesystem::path result = base;
    if (result.extension() == ".zar") {
        result.replace_extension();
    }
    result += std::string{suffix};
    return result;
}

std::optional<std::filesystem::path> BaseGameFromOverlay(const std::filesystem::path& path) {
    std::filesystem::path stem_path = path;
    if (stem_path.extension() == ".zar") {
        stem_path.replace_extension();
    }
    const std::string name = stem_path.filename().string();
    static constexpr std::array<std::string_view, 3> suffixes{"-UPDATE", "-patch", "-mods"};
    for (const auto suffix : suffixes) {
        if (name.size() > suffix.size() && name.ends_with(suffix)) {
            return stem_path.parent_path() / name.substr(0, name.size() - suffix.size());
        }
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> ResolveGameRoot(const std::filesystem::path& root) {
    if (std::filesystem::is_directory(root)) {
        return root;
    }
    if (root.extension() == ".zar" && std::filesystem::is_regular_file(root)) {
        return root;
    }
    std::filesystem::path with_ext = root;
    with_ext += ".zar";
    if (std::filesystem::is_regular_file(with_ext)) {
        return with_ext;
    }
    return std::nullopt;
}

bool MntPoints::IsCaseSensitiveGuestMount(std::string_view guest_mount) {
    return guest_mount == "/data" || guest_mount == "/temp" || guest_mount == "/temp0" ||
           guest_mount == "/download0";
}

std::shared_ptr<IBackend> MntPoints::CreateBackend(const std::filesystem::path& host_path,
                                                   bool read_only, bool case_sensitive) {
    if (std::filesystem::is_directory(host_path)) {
        return std::make_shared<HostFsBackend>(host_path, read_only, case_sensitive);
    }
    const auto try_zar = [](const std::filesystem::path& zar) -> std::shared_ptr<IBackend> {
        if (std::filesystem::is_regular_file(zar) && zar.extension() == ".zar") {
            auto backend = std::make_shared<ZArchiveBackend>(zar);
            if (backend->IsOpen()) {
                return backend;
            }
        }
        return nullptr;
    };
    if (auto b = try_zar(host_path)) {
        return b;
    }
    std::filesystem::path with_ext = host_path;
    with_ext += ".zar";
    return try_zar(with_ext);
}

void MntPoints::Mount(const std::filesystem::path& host_folder, const std::string& guest_folder,
                      bool read_only, std::optional<bool> case_sensitive,
                      const std::filesystem::path& overlay, const std::filesystem::path& lower) {
    std::scoped_lock lock{m_mutex};
    const auto guest_folder_sanitized = RemoveTrailingSlashes(guest_folder);
    const bool is_case_sensitive =
        case_sensitive.value_or(IsCaseSensitiveGuestMount(guest_folder_sanitized));
    auto it = std::find_if(m_mnt_pairs.begin(), m_mnt_pairs.end(), [&](const MntPair& pair) {
        return pair.mount == guest_folder_sanitized;
    });
    if (it != m_mnt_pairs.end()) {
        if (it->host_path == host_folder && it->read_only == read_only &&
            it->case_sensitive == is_case_sensitive && it->overlay == overlay &&
            it->lower == lower) {
            LOG_DEBUG(Kernel_Fs, "Mount point {} already mounted to {}, skipping",
                      guest_folder_sanitized, host_folder.string());
            return;
        }
        LOG_INFO(Kernel_Fs, "Replacing mount point {} (old: {}, new: {})", guest_folder_sanitized,
                 it->host_path.string(), host_folder.string());
        m_mnt_pairs.erase(it);
    }

    // Build the backend stack for this mount.
    std::vector<std::shared_ptr<IBackend>> stack;
    if (!overlay.empty()) {
        if (auto backend = CreateBackend(overlay, true, is_case_sensitive)) {
            stack.push_back(std::move(backend));
        }
    }
    const bool eligible_for_overlays = guest_folder_sanitized == "/app0" ||
                                       guest_folder_sanitized == "/hostapp" ||
                                       guest_folder_sanitized.ends_with("/app0");

    const auto probe_overlay =
        [this, is_case_sensitive](const std::filesystem::path& base,
                                  std::string_view suffix) -> std::shared_ptr<IBackend> {
        return CreateBackend(OverlayPath(base, suffix), /*ro=*/true, is_case_sensitive);
    };
    // check for mods , updates,patch
    if (eligible_for_overlays) {
        if (auto mods = probe_overlay(host_folder, "-mods")) {
            stack.push_back(std::move(mods));
        }
        if (!ignore_game_patches) {
            auto patch = probe_overlay(host_folder, "-UPDATE");
            if (!patch) {
                patch = probe_overlay(host_folder, "-patch");
            }
            if (patch) {
                stack.push_back(std::move(patch));
            }
        }
    }

    std::shared_ptr<IBackend> base = CreateBackend(host_folder, read_only, is_case_sensitive);
    ASSERT_MSG(base, "Mount: base path does not resolve to a backend: {}", host_folder.string());
    stack.push_back(std::move(base));
    if (!lower.empty()) {
        if (auto lower_backend = CreateBackend(lower, true, is_case_sensitive)) {
            stack.push_back(std::move(lower_backend));
        }
    }

    m_mnt_pairs.emplace_back(host_folder, guest_folder_sanitized, read_only, is_case_sensitive,
                             std::move(stack), overlay, lower);
    // Keep mounts sorted by prefix length in descending order for longest-prefix matching.
    std::stable_sort(
        m_mnt_pairs.begin(), m_mnt_pairs.end(),
        [](const MntPair& a, const MntPair& b) { return a.mount.size() > b.mount.size(); });
    LOG_INFO(Kernel_Fs, "Mounted '{}' -> '{}'", guest_folder_sanitized, host_folder.string());
}

void MntPoints::MirrorChildMounts(std::string_view src_guest, std::string_view dst_guest,
                                  bool force_read_only) {
    const std::string src = RemoveTrailingSlashes(std::string(src_guest));
    const std::string dst = RemoveTrailingSlashes(std::string(dst_guest));
    if (src.empty() || dst.empty() || src == "/" || src == dst || dst.starts_with(src + "/")) {
        return;
    }

    struct ChildMount {
        std::filesystem::path host_path;
        std::string dst_mount;
        bool read_only;
        bool case_sensitive;
        std::filesystem::path overlay;
        std::filesystem::path lower;
    };
    std::vector<ChildMount> children;
    const std::string src_prefix = src + "/";
    {
        std::scoped_lock lock{m_mutex};
        for (const auto& pair : m_mnt_pairs) {
            if (!pair.mount.starts_with(src_prefix) || pair.mount == dst ||
                pair.mount.starts_with(dst + "/")) {
                continue;
            }
            const std::string_view suffix = std::string_view(pair.mount).substr(src.size());
            const std::string mirrored =
                (dst == "/") ? std::string(suffix) : (dst + std::string(suffix));
            children.push_back({pair.host_path, mirrored, pair.read_only || force_read_only,
                                pair.case_sensitive, pair.overlay, pair.lower});
        }
    }
    for (const auto& child : children) {
        Mount(child.host_path, child.dst_mount, child.read_only, child.case_sensitive,
              child.overlay, child.lower);
    }
}

void MntPoints::Unmount(const std::string& guest_folder) {
    std::scoped_lock lock{m_mutex};
    const auto guest_folder_sanitized = RemoveTrailingSlashes(guest_folder);
    auto it = std::remove_if(m_mnt_pairs.begin(), m_mnt_pairs.end(), [&](const MntPair& pair) {
        return pair.mount == guest_folder_sanitized;
    });
    m_mnt_pairs.erase(it, m_mnt_pairs.end());
}

void MntPoints::UnmountSubtree(const std::string& guest_folder) {
    std::scoped_lock lock{m_mutex};
    const auto guest_folder_sanitized = RemoveTrailingSlashes(guest_folder);
    const std::string prefix = guest_folder_sanitized + "/";
    auto it = std::remove_if(m_mnt_pairs.begin(), m_mnt_pairs.end(), [&](const MntPair& pair) {
        return pair.mount == guest_folder_sanitized || pair.mount.starts_with(prefix);
    });
    m_mnt_pairs.erase(it, m_mnt_pairs.end());
}

void MntPoints::UnmountAll() {
    std::scoped_lock lock{m_mutex};
    m_mnt_pairs.clear();
    m_external_storage_paths.clear();
    ClearVirtualPkgCache();
}

// Normalize a guest path. Resolves redundant slashes (e.g. Turok2 double slashes like
// /app0//game.kpf) and directory traversal (e.g. /app0/../savedata0/) per POSIX pathname resolution
// standards.
std::optional<std::string> MntPoints::SanitizeGuestPath(std::string_view path) {
    if (path.empty() || path.length() >= 1024) {
        return std::nullopt;
    }
    std::filesystem::path p(path);
    std::string normalized = p.lexically_normal().generic_string();
    if (normalized.length() >= 1024) {
        return std::nullopt;
    }
    if (!normalized.empty() && normalized.front() == '/') {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && !proc->sandbox_root.empty()) {
            const std::string& root = proc->sandbox_root;
            if (normalized != root && !normalized.starts_with(root + "/")) {
                std::string sandboxed = (normalized == "/") ? root : (root + normalized);
                if (sandboxed.length() >= 1024) {
                    return std::nullopt;
                }
                if (normalized == "/sys" || normalized.starts_with("/sys/") ||
                    normalized == "/system" || normalized.starts_with("/system/")) {
                    auto* mnt = Common::Singleton<MntPoints>::Instance();
                    const auto* sb_mount = mnt->GetMount(sandboxed);
                    if ((!sb_mount || sb_mount->mount.size() <= root.size()) &&
                        mnt->GetMount(normalized) != nullptr) {
                        return normalized;
                    }
                }
                return sandboxed;
            }
        }
    }
    return normalized;
}

// Strip the mount prefix from a corrected guest path
std::string_view RelativeToMount(const std::string& corrected, const MntPoints::MntPair& mount) {
    if (corrected.size() <= mount.mount.size() + 1) {
        return {};
    }
    return std::string_view{corrected}.substr(mount.mount.size() + 1);
}

std::filesystem::path MntPoints::GetHostPath(std::string_view path, bool* is_read_only,
                                             HostPathType path_type) {
    const auto sanitized = SanitizeGuestPath(path);
    if (!sanitized) {
        return "";
    }
    const std::string& corrected_path = *sanitized;

    if (corrected_path == "/") {
        if (is_read_only) {
            *is_read_only = true;
        }
        return "/";
    }

    const auto* mount = GetMount(corrected_path);
    if (!mount) {
        return "";
    }

    if (is_read_only) {
        *is_read_only = mount->read_only;
        if (mount->read_only && IsVirtualAppPkgPath(corrected_path)) {
            const auto rel = RelativeToMount(corrected_path, *mount);
            bool has_real_file = false;
            for (const auto& backend : mount->backends) {
                if (backend->Exists(rel)) {
                    has_real_file = true;
                    break;
                }
            }
            if (!has_real_file && StatVirtualAppFile(*this, corrected_path)) {
                *is_read_only = false;
            }
        }
    }

    const bool host_backed =
        mount->backends.empty() || mount->backends.back()->RootHostPath().has_value();

    const auto corrected_path_sanitized = RemoveTrailingSlashes(corrected_path);
    std::filesystem::path host_path = mount->host_path;
    const bool is_app_mount = corrected_path.starts_with("/app0") ||
                              corrected_path.starts_with("/hostapp") ||
                              mount->mount.ends_with("/app0");
    const bool need_patch =
        path_type == HostPathType::Patch ||
        (is_app_mount && path_type != HostPathType::Base && !ignore_game_patches);
    const bool need_mods =
        path_type == HostPathType::Mod || (is_app_mount && path_type != HostPathType::Base);

    std::filesystem::path patch_path;
    if (need_patch) {
        patch_path = OverlayPath(mount->host_path, "-UPDATE");
        if (!std::filesystem::exists(patch_path)) {
            patch_path = OverlayPath(mount->host_path, "-patch");
        }
    }

    std::filesystem::path mods_path;
    if (need_mods) {
        mods_path = OverlayPath(mount->host_path, "-mods");
    }

    // If we're just retrieving the mount, return the correct mount path.
    if (corrected_path_sanitized == mount->mount) {
        if (path_type == HostPathType::Mod) {
            return mods_path;
        } else if (path_type == HostPathType::Patch) {
            return patch_path;
        } else {
            return host_path;
        }
    }

    // Remove device (e.g /app0) from path to retrieve relative path.
    const auto rel_path = RelativeToMount(corrected_path, *mount);
    if (!rel_path.empty()) {
        host_path /= rel_path;
        if (need_patch) {
            patch_path /= rel_path;
        }
        if (need_mods) {
            mods_path /= rel_path;
        }
    }

    if (path_type == HostPathType::Mod) {
        return mods_path;
    } else if (path_type == HostPathType::Patch) {
        return patch_path;
    }

    if (!mount->overlay.empty()) {
        const auto overlay_path = mount->overlay / rel_path;
        std::error_code ec;
        if (std::filesystem::is_regular_file(overlay_path, ec)) {
            return overlay_path;
        }
    }

    if (need_mods && std::filesystem::exists(mods_path)) {
        return mods_path;
    }

    if (need_patch && std::filesystem::exists(patch_path)) {
        return patch_path;
    }

    if (mount->lower.empty() &&
        (mount->case_sensitive || !NeedsCaseInsensitiveSearch || !host_backed)) {
        return host_path;
    }

    const auto search = [&](const auto& target_path) -> std::optional<std::filesystem::path> {
        if (mount->case_sensitive || !NeedsCaseInsensitiveSearch || !host_backed) {
            std::error_code ec;
            if (std::filesystem::exists(target_path, ec)) {
                return target_path;
            }
            return std::nullopt;
        }
        // If the path does not exist attempt to verify this.
        // Retrieve parent path until we find one that exists.
        std::scoped_lock lk{m_mutex};
        path_parts.clear();
        auto current_path = target_path;
        std::error_code ec;
        while (!current_path.empty() && !std::filesystem::exists(current_path, ec)) {
            if (ec) {
                LOG_ERROR(Kernel_Fs, "fs::exists returned {}", ec.message());
                current_path = "";
                break;
            }
            // We have probably cached this if it's a folder.
            if (auto it = path_cache.find(current_path); it != path_cache.end()) {
                current_path = it->second;
                break;
            }
            path_parts.emplace_back(current_path.filename());
            current_path = current_path.parent_path();
        }
        if (!current_path.empty()) {
            // We have found an anchor. Traverse parts we recoded and see if they
            // exist in filesystem but in different case.
            auto guest_path = current_path;
            while (!path_parts.empty()) {
                const auto part = path_parts.back();
                const auto add_match = [&](const auto& host_part) {
                    current_path /= host_part;
                    guest_path /= part;
                    path_cache[guest_path] = current_path;
                    path_parts.pop_back();
                };
                // Can happen when the mismatch is in upper folder.
                std::error_code ec;
                if (std::filesystem::exists(current_path / part, ec)) {
                    add_match(part);
                    continue;
                } else if (ec) {
                    LOG_ERROR(Kernel_Fs, "fs::exists returned {}", ec.message());
                }
                const auto part_low = Common::ToLower(part.string());
                bool found_match = false;
                for (const auto& path : std::filesystem::directory_iterator(current_path, ec)) {
                    const auto candidate = path.path().filename();
                    const auto filename = Common::ToLower(candidate.string());
                    // Check if a filename matches in case insensitive manner.
                    if (filename != part_low) {
                        continue;
                    }
                    // We found a match, record the actual path in the cache.
                    add_match(candidate);
                    found_match = true;
                    break;
                }
                if (!found_match) {
                    return std::optional<std::filesystem::path>({});
                }
            }
        }
        return std::optional<std::filesystem::path>(current_path);
    };

    if (need_mods) {
        if (const auto path = search(mods_path)) {
            return *path;
        }
    }

    if (need_patch) {
        if (const auto path = search(patch_path)) {
            return *path;
        }
    }
    if (const auto path = search(host_path)) {
        return *path;
    }
    if (!mount->lower.empty()) {
        const auto lower_path = rel_path.empty() ? mount->lower : (mount->lower / rel_path);
        if (const auto path = search(lower_path)) {
            std::error_code ec;
            if (mount->read_only || !std::filesystem::is_directory(*path, ec)) {
                if (is_read_only) {
                    *is_read_only = true;
                }
                return *path;
            }
            return host_path;
        }
    }

    // Opening the guest path will surely fail but at least gives
    // a better error message than the empty path.
    return host_path;
}

bool MntPoints::PromoteToWritable(std::string_view guest_path) {
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected) {
        return false;
    }
    const auto* mount = GetMount(*corrected);
    if (!mount || mount->read_only || mount->lower.empty()) {
        return false;
    }
    const auto rel = RelativeToMount(*corrected, *mount);
    if (rel.empty()) {
        return false;
    }
    const auto src = GetHostPath(*corrected, nullptr);
    const auto dst = mount->host_path / rel;
    std::error_code ec;
    if (src.empty() || !std::filesystem::exists(src, ec) ||
        std::filesystem::is_directory(src, ec)) {
        return false;
    }
    if (std::filesystem::exists(dst, ec)) {
        return true;
    }
    std::filesystem::create_directories(dst.parent_path(), ec);
    if (ec) {
        return false;
    }
    std::filesystem::copy_file(src, dst, std::filesystem::copy_options::skip_existing, ec);
    if (ec) {
        return false;
    }
    InvalidateCache(*corrected);
    return true;
}

bool MntPoints::HasChildMount(std::string_view dir) {
    while (dir.size() > 1 && dir.ends_with('/')) {
        dir.remove_suffix(1);
    }
    std::scoped_lock lock{m_mutex};
    for (const auto& mount : m_mnt_pairs) {
        if (dir == "/") {
            if (mount.mount.size() > 1 && mount.mount.starts_with('/')) {
                return true;
            }
            continue;
        }
        if (mount.mount.size() > dir.size() + 1 && mount.mount.starts_with(dir) &&
            mount.mount[dir.size()] == '/') {
            return true;
        }
    }
    return false;
}

std::vector<std::string> MntPoints::CollectChildMountSegments(std::string_view dir) {
    while (dir.size() > 1 && dir.ends_with('/')) {
        dir.remove_suffix(1);
    }
    const std::string prefix = (dir == "/") ? "/" : std::string(dir) + "/";
    std::scoped_lock lock{m_mutex};
    std::vector<std::string> result;
    std::unordered_set<std::string> seen;
    for (const auto& mount : m_mnt_pairs) {
        if (!mount.mount.starts_with(prefix) || mount.mount.size() <= prefix.size()) {
            continue;
        }
        const std::string_view rest = std::string_view{mount.mount}.substr(prefix.size());
        const size_t slash = rest.find('/');
        std::string seg{slash == std::string_view::npos ? rest : rest.substr(0, slash)};
        if (!seg.empty() && seen.insert(seg).second) {
            result.push_back(std::move(seg));
        }
    }
    return result;
}

void MntPoints::IterateDirectory(std::string_view guest_directory,
                                 const IterateDirectoryCallback& callback) {
    const auto corrected_opt = SanitizeGuestPath(guest_directory);
    if (!corrected_opt) {
        return;
    }
    const auto& corrected = *corrected_opt;
    const auto child_mounts = CollectChildMountSegments(corrected);
    std::optional<MntPair> mount;
    if (corrected != "/") {
        std::scoped_lock lock{m_mutex};
        const auto it = std::ranges::find_if(m_mnt_pairs, [&](const MntPair& entry) {
            return IsPathInMount(corrected, entry.mount);
        });
        if (it != m_mnt_pairs.end()) {
            mount = *it;
        }
    }
    if (!mount || mount->backends.empty()) {
        if (corrected == "/" || !child_mounts.empty()) {
            const std::filesystem::path base{corrected};
            callback(base / ".", false);
            callback(base / "..", false);
            for (const auto& name : child_mounts) {
                callback(base / name, /*is_file=*/false);
            }
            if (corrected == "/" && std::ranges::find(child_mounts, "dev") == child_mounts.end()) {
                callback(base / "dev", /*is_file=*/false);
            }
        }
        return;
    }
    const auto rel = std::string{RelativeToMount(corrected, *mount)};

    const auto& base_backend = mount->backends.back();
    std::filesystem::path base_host;
    if (auto root = base_backend->RootHostPath(); root.has_value()) {
        base_host = rel.empty() ? *root : (*root / rel);
    } else {
        base_host = std::filesystem::path(corrected);
    }

    // Prepend "." and ".." (PS4 exposes these as file entries via getdents).
    callback(base_host / ".", false);
    callback(base_host / "..", false);

    const auto resolve =
        [&](const std::string& leaf) -> std::optional<std::pair<std::filesystem::path, bool>> {
        const std::string entry_rel = rel.empty() ? leaf : rel + "/" + leaf;
        for (const auto& b : mount->backends) {
            if (!b->Exists(entry_rel)) {
                continue;
            }
            const bool is_dir = b->IsDirectory(entry_rel);
            std::filesystem::path host;
            if (auto root = b->RootHostPath(); root.has_value()) {
                host = rel.empty() ? (*root / leaf) : (*root / rel / leaf);
            } else {
                host = base_host / leaf;
            }
            return std::make_pair(host, is_dir);
        }
        return std::nullopt;
    };

    std::unordered_set<std::string> emitted;
    const bool use_ci_key = !mount->case_sensitive && NeedsCaseInsensitiveSearch;
    const auto emit_key = [use_ci_key](const std::string& name) {
        return use_ci_key ? Common::ToLower(name) : name;
    };

    const bool single_backend = mount->backends.size() == 1;
    const bool track_emitted = !single_backend || !child_mounts.empty();

    if (auto dir = base_backend->OpenDir(rel)) {
        DirEntry entry;
        while (dir->Next(entry)) {
            if (single_backend) {
                if (track_emitted) {
                    emitted.insert(emit_key(entry.name));
                }
                callback(base_host / entry.name, /*is_file=*/!entry.is_directory);
            } else if (auto hit = resolve(entry.name)) {
                emitted.insert(emit_key(entry.name));
                callback(hit->first, /*is_file=*/!hit->second);
            }
        }
    }

    for (size_t i = mount->backends.size() - 1; i-- > 0;) {
        const auto& overlay = mount->backends[i];
        auto dir = overlay->OpenDir(rel);
        if (!dir) {
            continue;
        }
        std::unordered_set<std::string> layer_emitted;
        DirEntry entry;
        while (dir->Next(entry)) {
            const auto key = emit_key(entry.name);
            if (emitted.contains(key)) {
                continue;
            }
            if (auto hit = resolve(entry.name)) {
                layer_emitted.insert(key);
                callback(hit->first, /*is_file=*/!hit->second);
            }
        }
        emitted.merge(layer_emitted);
    }

    for (const auto& child : child_mounts) {
        const auto key = emit_key(child);
        if (emitted.insert(key).second) {
            callback(base_host / child, /*is_file=*/false);
        }
    }
}

bool MntPoints::Exists(std::string_view guest_path) {
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected) {
        return false;
    }
    if (*corrected == "/" || HasChildMount(*corrected)) {
        return true;
    }
    const auto mount = GetMount(*corrected);
    if (!mount || mount->backends.empty()) {
        return false;
    }
    const auto rel = RelativeToMount(*corrected, *mount);
    for (const auto& backend : mount->backends) {
        if (backend->Exists(rel)) {
            return true;
        }
    }
    return StatVirtualAppFile(*this, *corrected);
}

bool MntPoints::IsDirectory(std::string_view guest_path) {
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected) {
        return false;
    }
    if (*corrected == "/" || HasChildMount(*corrected)) {
        return true;
    }
    const auto mount = GetMount(*corrected);
    if (!mount || mount->backends.empty()) {
        return false;
    }
    const auto rel = RelativeToMount(*corrected, *mount);
    for (const auto& backend : mount->backends) {
        if (backend->Exists(rel)) {
            return backend->IsDirectory(rel);
        }
    }
    return false;
}

void MntPoints::InvalidateCache(std::string_view guest_path) {
    if (guest_path.empty()) {
        {
            std::scoped_lock lock{m_mutex};
            path_cache.clear();
            ClearVirtualPkgCache();
        }
        for (const auto& mount : m_mnt_pairs) {
            for (const auto& backend : mount.backends) {
                backend->InvalidateCache();
            }
        }
        return;
    }
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected) {
        return;
    }
    const std::string& path_str = *corrected;
    const std::string path_slash = path_str + "/";
    {
        std::scoped_lock lock{m_mutex};
        for (auto it = path_cache.begin(); it != path_cache.end();) {
            const std::string cached = it->first.generic_string();
            if (cached == path_str || cached.starts_with(path_slash)) {
                it = path_cache.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (const auto* mount = GetMount(path_str)) {
        const auto rel = RelativeToMount(path_str, *mount);
        for (const auto& backend : mount->backends) {
            backend->InvalidateCache(rel);
        }
    }
}
bool MntPoints::Stat(std::string_view guest_path, FileStat& out) {
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected) {
        return false;
    }
    const auto mount = GetMount(*corrected);
    if (!mount || mount->backends.empty()) {
        return false;
    }
    const auto rel = RelativeToMount(*corrected, *mount);
    for (const auto& backend : mount->backends) {
        if (backend->Stat(rel, out)) {
            return true;
        }
    }
    return StatVirtualAppFile(*this, *corrected, &out);
}

std::unique_ptr<IFile> MntPoints::Open(std::string_view guest_path, bool writable) {
    return Open(guest_path, writable ? Common::FS::FileAccessMode::ReadWrite
                                     : Common::FS::FileAccessMode::Read);
}

std::unique_ptr<IFile> MntPoints::Open(std::string_view guest_path,
                                       Common::FS::FileAccessMode mode) {
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected || *corrected == "/") {
        return nullptr;
    }
    const auto mount = GetMount(*corrected);
    if (!mount || mount->backends.empty()) {
        return nullptr;
    }
    const bool writable = mode != Common::FS::FileAccessMode::Read;
    const auto rel = RelativeToMount(*corrected, *mount);
    const std::string rel_copy{rel};

    if (mode == Common::FS::FileAccessMode::Create) {
        if (mount->read_only) {
            return nullptr;
        }
        for (const auto& backend : mount->backends) {
            if (!backend->IsReadOnly()) {
                return backend->Open(rel_copy, mode);
            }
        }
        return nullptr;
    }

    for (const auto& backend : mount->backends) {
        if (backend->Exists(rel) && !backend->IsDirectory(rel)) {
            if (writable && backend->IsReadOnly()) {
                return nullptr;
            }
            return backend->Open(rel_copy, mode);
        }
    }
    if (auto virtual_file = OpenVirtualAppFile(*this, *corrected, writable)) {
        return virtual_file;
    }
    return nullptr;
}

std::unique_ptr<IDirectory> MntPoints::OpenDir(std::string_view guest_path) {
    const auto corrected = SanitizeGuestPath(guest_path);
    if (!corrected) {
        return nullptr;
    }
    const auto child_mounts = CollectChildMountSegments(*corrected);
    const auto mount = (*corrected == "/") ? nullptr : GetMount(*corrected);
    std::vector<DirEntry> entries;
    bool found = (*corrected == "/") || !child_mounts.empty();

    if (mount && !mount->backends.empty()) {
        const auto rel = RelativeToMount(*corrected, *mount);
        const std::string rel_copy{rel};
        std::unordered_set<std::string> seen;
        for (const auto& backend : mount->backends) {
            if (!backend->Exists(rel) || !backend->IsDirectory(rel)) {
                continue;
            }
            found = true;
            auto dir = backend->OpenDir(rel_copy);
            if (!dir) {
                continue;
            }
            std::unordered_set<std::string> layer_seen;
            DirEntry entry;
            const bool use_ci_key = !mount->case_sensitive && NeedsCaseInsensitiveSearch;
            while (dir->Next(entry)) {
                const auto key = use_ci_key ? Common::ToLower(entry.name) : entry.name;
                if (seen.contains(key)) {
                    continue;
                }
                layer_seen.insert(key);
                entries.push_back(entry);
            }
            seen.merge(layer_seen);
        }
    }

    if (!child_mounts.empty()) {
        std::unordered_set<std::string_view> exact_names;
        exact_names.reserve(entries.size());
        for (const auto& entry : entries) {
            exact_names.insert(entry.name);
        }
        for (const auto& child : child_mounts) {
            if (!exact_names.contains(child)) {
                entries.push_back(DirEntry{
                    .name = child,
                    .is_directory = true,
                });
            }
        }
    }

    if (!found) {
        return nullptr;
    }
    return std::make_unique<MergedDirectory>(std::move(entries));
}

std::optional<std::vector<u8>> MntPoints::ReadFile(std::string_view guest_path) {
    auto handle = Open(guest_path, /*writable=*/false);
    if (!handle) {
        return std::nullopt;
    }
    const u64 size = handle->Size();
    std::vector<u8> buf(size);
    if (size == 0) {
        return buf;
    }
    const s64 got = handle->Read(buf.data(), size);
    if (got < 0 || static_cast<u64>(got) != size) {
        return std::nullopt;
    }
    return buf;
}

int HandleTable::CreateHandle() {
    std::scoped_lock lock{m_mutex};

    auto* file = new File{};
    file->is_opened = false;
    const auto* cur_proc = Core::TryCurProc();
    const s32 owner_pid = cur_proc ? cur_proc->pid : 0;

    int existingFilesNum = m_files.size();

    for (int index = 0; index < existingFilesNum; index++) {
        if (m_files.at(index) == nullptr) {
            m_files[index] = file;
            if (static_cast<size_t>(index) < m_fd_flags.size()) {
                m_fd_flags[index] = 0;
            } else {
                m_fd_flags.resize(index + 1, 0);
            }
            if (static_cast<size_t>(index) < m_fd_owners.size()) {
                m_fd_owners[index] = owner_pid;
            } else {
                m_fd_owners.resize(index + 1, 0);
                m_fd_owners[index] = owner_pid;
            }
            return index;
        }
    }

    m_files.push_back(file);
    m_fd_flags.push_back(0);
    m_fd_owners.push_back(owner_pid);
    return m_files.size() - 1;
}

File* HandleTable::UnrefHandle(int d) {
    File* to_delete = nullptr;
    {
        std::scoped_lock lock{m_mutex};
        if (d < 0 || static_cast<size_t>(d) >= m_files.size()) {
            return nullptr;
        }
        auto* file = m_files[d];
        if (!file) {
            return nullptr;
        }
        m_files[d] = nullptr;
        if (static_cast<size_t>(d) < m_fd_flags.size()) {
            m_fd_flags[d] = 0;
        }
        if (static_cast<size_t>(d) < m_fd_owners.size()) {
            m_fd_owners[d] = 0;
        }
        if (--file->ref_count == 0) {
            to_delete = file;
        }
    }
    return to_delete;
}

void HandleTable::DeleteHandle(int d) {
    delete UnrefHandle(d);
}

int HandleTable::DuplicateHandleFrom(int old_fd, int min_fd, bool cloexec) {
    if (old_fd == 3) {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && proc->parent_socket_fd >= 0) {
            old_fd = proc->parent_socket_fd;
        }
    }
    std::scoped_lock lock{m_mutex};
    if (old_fd < 0 || static_cast<size_t>(old_fd) >= m_files.size()) {
        return -1;
    }
    auto* file = m_files[old_fd];
    if (!file) {
        return -1;
    }
    if (min_fd < 0 || min_fd >= 1024) {
        return -1;
    }

    const s32 flags = cloexec ? 1 : 0;
    const auto* cur_proc = Core::TryCurProc();
    const s32 owner_pid = cur_proc ? cur_proc->pid : 0;

    for (size_t index = min_fd; index < m_files.size(); ++index) {
        if (m_files[index] == nullptr) {
            m_files[index] = file;
            file->ref_count++;
            if (index < m_fd_flags.size()) {
                m_fd_flags[index] = flags;
            } else {
                m_fd_flags.resize(index + 1, 0);
                m_fd_flags[index] = flags;
            }
            if (index < m_fd_owners.size()) {
                m_fd_owners[index] = owner_pid;
            } else {
                m_fd_owners.resize(index + 1, 0);
                m_fd_owners[index] = owner_pid;
            }
            return static_cast<int>(index);
        }
    }

    if (static_cast<size_t>(min_fd) > m_files.size()) {
        if (min_fd >= 1024) {
            return -1;
        }
        m_files.resize(min_fd, nullptr);
        m_fd_flags.resize(min_fd, 0);
        m_fd_owners.resize(min_fd, 0);
    }
    if (m_files.size() >= 1024) {
        return -1;
    }
    m_files.push_back(file);
    m_fd_flags.push_back(flags);
    m_fd_owners.push_back(owner_pid);
    file->ref_count++;
    return static_cast<int>(m_files.size() - 1);
}

int HandleTable::DuplicateHandleTo(int old_fd, int target_fd, bool cloexec) {
    if (old_fd == 3) {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && proc->parent_socket_fd >= 0) {
            old_fd = proc->parent_socket_fd;
        }
    }
    File* to_delete = nullptr;
    {
        std::scoped_lock lock{m_mutex};
        if (old_fd < 0 || static_cast<size_t>(old_fd) >= m_files.size()) {
            return -1;
        }
        auto* file = m_files[old_fd];
        if (!file) {
            return -1;
        }
        if (target_fd < 0 || target_fd >= 1024) {
            return -1;
        }
        if (old_fd == target_fd) {
            return target_fd;
        }

        const auto* cur_proc = Core::TryCurProc();
        const s32 owner_pid = cur_proc ? cur_proc->pid : 0;

        if (static_cast<size_t>(target_fd) >= m_files.size()) {
            m_files.resize(target_fd + 1, nullptr);
            m_fd_flags.resize(target_fd + 1, 0);
            m_fd_owners.resize(target_fd + 1, 0);
        } else if (auto* old_file = m_files[target_fd]) {
            if (--old_file->ref_count == 0) {
                to_delete = old_file;
            }
        }
        m_files[target_fd] = file;
        m_fd_flags[target_fd] = cloexec ? 1 : 0;
        m_fd_owners[target_fd] = owner_pid;
        file->ref_count++;
    }
    delete to_delete;
    return target_fd;
}

s32 HandleTable::GetFdFlags(int d) {
    if (d == 3) {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && proc->parent_socket_fd >= 0) {
            d = proc->parent_socket_fd;
        }
    }
    std::scoped_lock lock{m_mutex};
    if (d < 0 || static_cast<size_t>(d) >= m_fd_flags.size()) {
        return 0;
    }
    return m_fd_flags[d];
}

void HandleTable::SetFdFlags(int d, s32 flags) {
    if (d == 3) {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && proc->parent_socket_fd >= 0) {
            d = proc->parent_socket_fd;
        }
    }
    std::scoped_lock lock{m_mutex};
    if (d < 0 || static_cast<size_t>(d) >= m_files.size() || m_files[d] == nullptr) {
        return;
    }
    if (static_cast<size_t>(d) >= m_fd_flags.size()) {
        m_fd_flags.resize(d + 1, 0);
    }
    m_fd_flags[d] = flags & 1;
}

void HandleTable::SetFdOwner(int d, s32 pid) {
    std::scoped_lock lock{m_mutex};
    if (d < 0 || static_cast<size_t>(d) >= m_files.size() || m_files[d] == nullptr) {
        return;
    }
    if (static_cast<size_t>(d) >= m_fd_owners.size()) {
        m_fd_owners.resize(d + 1, 0);
    }
    m_fd_owners[d] = pid;
}

File* HandleTable::GetFile(int d) {
    if (d == 3) {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && proc->parent_socket_fd >= 0) {
            d = proc->parent_socket_fd;
        }
    }
    std::scoped_lock lock{m_mutex};
    if (d < 0 || d >= m_files.size()) {
        return nullptr;
    }
    return m_files.at(d);
}

File* HandleTable::GetSocket(int d) {
    if (d == 3) {
        if (const auto* proc = Core::TryCurProc(); proc != nullptr && proc->parent_socket_fd >= 0) {
            d = proc->parent_socket_fd;
        }
    }
    std::scoped_lock lock{m_mutex};
    if (d < 0 || d >= m_files.size()) {
        return nullptr;
    }
    auto file = m_files.at(d);
    if (!file) {
        return nullptr;
    }
    if (file->type != Core::FileSys::FileType::Socket) {
        return nullptr;
    }
    return file;
}

std::vector<int> HandleTable::GetSocketHandles() {
    std::scoped_lock lock{m_mutex};
    std::vector<int> handles;
    for (int index = 0; index < m_files.size(); index++) {
        const auto* file = m_files.at(index);
        if (file && file->type == Core::FileSys::FileType::Socket) {
            handles.push_back(index);
        }
    }
    return handles;
}

std::vector<int> HandleTable::GetHandlesByPid(s32 pid) {
    std::scoped_lock lock{m_mutex};
    std::vector<int> handles;
    if (pid == 0) {
        return handles;
    }
    const size_t limit = std::min(m_files.size(), m_fd_owners.size());
    for (size_t i = 3; i < limit; ++i) {
        if (m_files[i] != nullptr && m_fd_owners[i] == pid) {
            handles.push_back(static_cast<int>(i));
        }
    }
    return handles;
}

std::vector<int> HandleTable::GetCloseOnExecHandlesByPid(s32 pid) {
    std::scoped_lock lock{m_mutex};
    std::vector<int> handles;
    if (pid == 0) {
        return handles;
    }
    const size_t limit = std::min({m_files.size(), m_fd_owners.size(), m_fd_flags.size()});
    for (size_t i = 3; i < limit; ++i) {
        if (m_files[i] != nullptr && m_fd_owners[i] == pid && (m_fd_flags[i] & 1) != 0) {
            handles.push_back(static_cast<int>(i));
        }
    }
    return handles;
}

File* HandleTable::GetFile(const std::filesystem::path& host_name) {
    std::scoped_lock lock{m_mutex};
    for (auto* file : m_files) {
        if (file != nullptr && file->m_host_name == host_name) {
            return file;
        }
    }
    return nullptr;
}

void HandleTable::CreateStdHandles() {
    auto setup = [this](const char* path, auto* device) {
        int fd = CreateHandle();
        auto* file = GetFile(fd);
        file->is_opened = true;
        file->type = FileType::Device;
        file->m_guest_name = path;
        file->device =
            std::shared_ptr<Devices::BaseDevice>{reinterpret_cast<Devices::BaseDevice*>(device)};
    };
    // order matters
    setup("/dev/stdin", new Devices::Logger("stdin", false));   // stdin
    setup("/dev/stdout", new Devices::Logger("stdout", false)); // stdout
    setup("/dev/stderr", new Devices::Logger("stderr", true));  // stderr
}

int HandleTable::GetFileDescriptor(File* file) {
    std::scoped_lock lock{m_mutex};
    auto it = std::find(m_files.begin(), m_files.end(), file);

    if (it != m_files.end()) {
        return std::distance(m_files.begin(), it);
    }
    return 0;
}

void HandleTable::FlushAll() {
    std::scoped_lock lock{m_mutex};
    for (auto* file : m_files) {
        if (file != nullptr && file->is_opened) {
            std::scoped_lock lk{file->m_mutex};
            if (file->type == FileType::Device && file->device) {
                file->device->fsync();
            } else if (file->type == FileType::Regular) {
                file->Flush();
            }
        }
    }
}

} // namespace Core::FileSys
