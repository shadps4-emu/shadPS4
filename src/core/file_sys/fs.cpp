// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_set>
#include <openssl/sha.h>
#include "common/assert.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "common/string_util.h"
#include "core/file_format/psf.h"
#include "core/file_sys/backends/host_fs.h"
#include "core/file_sys/backends/zarchive_fs.h"
#include "core/file_sys/devices/logger.h"
#include "core/file_sys/devices/nop_device.h"
#include "core/file_sys/fs.h"
#include "core/kernel/dynlib.h"

namespace Core::FileSys {

namespace {

thread_local u32 t_virtual_pkg_verify_budget = 0;

class VirtualPkgFile final : public IFile {
public:
    VirtualPkgFile(std::shared_ptr<const std::vector<u8>> data, FileStat stat)
        : m_data{std::move(data)}, m_stat{stat} {}

    s64 Read(void* dst, u64 size) override {
        if (!m_data || dst == nullptr) {
            return -1;
        }
        // SceShellCore verifies CNT headers right after reading from offset 0.
        if (m_pos == 0 && size >= 0x2000) {
            t_virtual_pkg_verify_budget = 4;
        }
        if (m_pos >= m_data->size()) {
            return 0;
        }
        const u64 to_read = std::min<u64>(size, m_data->size() - m_pos);
        std::memcpy(dst, m_data->data() + m_pos, to_read);
        m_pos += to_read;
        return static_cast<s64>(to_read);
    }

    s64 Write(const void*, u64) override {
        return -1;
    }

    bool Seek(s64 offset, Common::FS::SeekOrigin origin) override {
        if (!m_data) {
            return false;
        }
        s64 target = 0;
        switch (origin) {
        case Common::FS::SeekOrigin::SetOrigin:
            target = offset;
            break;
        case Common::FS::SeekOrigin::CurrentPosition:
            target = static_cast<s64>(m_pos) + offset;
            break;
        case Common::FS::SeekOrigin::End:
            target = static_cast<s64>(m_data->size()) + offset;
            break;
        default:
            return false;
        }
        if (target < 0) {
            return false;
        }
        m_pos = static_cast<u64>(target);
        return true;
    }

    u64 Tell() const override {
        return m_pos;
    }

    u64 Size() const override {
        return m_data ? m_data->size() : 0;
    }

    bool Flush() override {
        return true;
    }

    bool IsOpen() const override {
        return m_data != nullptr;
    }

    bool IsReadOnly() const override {
        return true;
    }

    void Stat(FileStat& out) override {
        out = m_stat;
    }

private:
    std::shared_ptr<const std::vector<u8>> m_data;
    FileStat m_stat{};
    u64 m_pos{0};
};

struct VirtualAppFileTarget {
    std::string_view parent_guest;
    std::string_view tid;
    bool is_pbm{false};
};

std::optional<VirtualAppFileTarget> ParseVirtualAppFilePath(std::string_view guest_path) {
    bool is_pbm = false;
    if (guest_path.ends_with("/app.pkg")) {
        is_pbm = false;
    } else if (guest_path.ends_with("/app.pbm")) {
        is_pbm = true;
    } else {
        return std::nullopt;
    }
    const std::string_view parent = guest_path.substr(0, guest_path.size() - 8);
    constexpr std::array<std::string_view, 2> prefixes = {"/user/app/", "/mnt/ext0/user/app/"};
    for (const auto prefix : prefixes) {
        if (!parent.starts_with(prefix)) {
            continue;
        }
        const std::string_view tid = parent.substr(prefix.size());
        if (!tid.empty() && tid.find('/') == std::string_view::npos) {
            return VirtualAppFileTarget{parent, tid, is_pbm};
        }
    }
    return std::nullopt;
}

} // namespace

bool ConsumeVirtualPkgVerifyAllowance() {
    if (t_virtual_pkg_verify_budget == 0) {
        return false;
    }
    --t_virtual_pkg_verify_budget;
    return true;
}

void ClearVirtualPkgVerifyAllowance() {
    t_virtual_pkg_verify_budget = 0;
}

std::vector<u8> BuildVirtualPpbmData(u64 total_size) {
    constexpr size_t kPpbmSize = 0x200;
    constexpr size_t kBitmapOffset = 0x100;
    constexpr size_t kShaOffset = kPpbmSize - 0x20;
    std::vector<u8> pbm(kPpbmSize, 0);
    std::memcpy(pbm.data(), "ppbm", 4);
    pbm[0x14] = 0x00;
    pbm[0x15] = 0x10;
    constexpr u32 kBlockSize = 0x10000;
    std::memcpy(pbm.data() + 0x18, &kBlockSize, sizeof(kBlockSize));
    std::memcpy(pbm.data() + 0x20, &total_size, sizeof(total_size));
    // pfs.pbm outer/inner extents verified against SceShellCore 0xaafd90 / 0xab0880.
    std::memcpy(pbm.data() + 0x30, &total_size, sizeof(total_size));
    std::memcpy(pbm.data() + 0x38, &total_size, sizeof(total_size));
    std::memset(pbm.data() + kBitmapOffset, 0xff, kShaOffset - kBitmapOffset);
    SHA256(pbm.data(), kShaOffset, pbm.data() + kShaOffset);
    return pbm;
}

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
                      const std::filesystem::path& overlay) {
    std::scoped_lock lock{m_mutex};
    const auto guest_folder_sanitized = RemoveTrailingSlashes(guest_folder);
    const bool is_case_sensitive =
        case_sensitive.value_or(IsCaseSensitiveGuestMount(guest_folder_sanitized));
    auto it = std::find_if(m_mnt_pairs.begin(), m_mnt_pairs.end(), [&](const MntPair& pair) {
        return pair.mount == guest_folder_sanitized;
    });
    if (it != m_mnt_pairs.end()) {
        if (it->host_path == host_folder && it->read_only == read_only &&
            it->case_sensitive == is_case_sensitive && it->overlay == overlay) {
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

    m_mnt_pairs.emplace_back(host_folder, guest_folder_sanitized, read_only, is_case_sensitive,
                             std::move(stack), overlay);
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
                                pair.case_sensitive, pair.overlay});
        }
    }
    for (const auto& child : children) {
        Mount(child.host_path, child.dst_mount, child.read_only, child.case_sensitive,
              child.overlay);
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
    m_virtual_pkgs.clear();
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
        if (mount->read_only) {
            if (const auto parsed = ParseVirtualAppFilePath(corrected_path);
                parsed && !parsed->is_pbm) {
                const auto rel = RelativeToMount(corrected_path, *mount);
                bool has_real_file = false;
                for (const auto& backend : mount->backends) {
                    if (backend->Exists(rel)) {
                        has_real_file = true;
                        break;
                    }
                }
                if (!has_real_file && GetVirtualAppPkg(corrected_path) != nullptr) {
                    *is_read_only = false;
                }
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

    if (mount->case_sensitive || !NeedsCaseInsensitiveSearch || !host_backed) {
        return host_path;
    }

    const auto search = [&](const auto host_path) {
        // If the path does not exist attempt to verify this.
        // Retrieve parent path until we find one that exists.
        std::scoped_lock lk{m_mutex};
        path_parts.clear();
        auto current_path = host_path;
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

    // Opening the guest path will surely fail but at least gives
    // a better error message than the empty path.
    return host_path;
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
            // Keep the backends alive while enumeration races with mount changes.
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
    return GetVirtualAppFile(*corrected) != nullptr;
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
            m_virtual_pkgs.clear();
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
    return GetVirtualAppFile(*corrected, &out) != nullptr;
}

std::shared_ptr<const std::vector<u8>> MntPoints::GetVirtualAppFile(std::string_view guest_path,
                                                                    FileStat* out_stat) {
    const auto parsed = ParseVirtualAppFilePath(guest_path);
    if (!parsed) {
        return nullptr;
    }
    if (!parsed->is_pbm) {
        return GetVirtualAppPkg(guest_path, out_stat);
    }
    FileStat pkg_stat{};
    const auto pkg = GetVirtualAppPkg(fmt::format("{}/app.pkg", parsed->parent_guest), &pkg_stat);
    if (!pkg) {
        return nullptr;
    }
    auto pbm = std::make_shared<std::vector<u8>>(BuildVirtualPpbmData(pkg->size()));
    if (out_stat != nullptr) {
        *out_stat = pkg_stat;
        out_stat->size = pbm->size();
        out_stat->inode = pkg_stat.inode ^ 0x10101u;
        if (out_stat->inode == 0) {
            out_stat->inode = 0x50424d01u;
        }
    }
    return pbm;
}

std::shared_ptr<const std::vector<u8>> MntPoints::GetVirtualAppPkg(std::string_view guest_path,
                                                                   FileStat* out_stat) {
    const auto parsed = ParseVirtualAppFilePath(guest_path);
    if (!parsed || parsed->is_pbm) {
        return nullptr;
    }
    const std::string_view parent_guest = parsed->parent_guest;
    const std::string_view tid = parsed->tid;
    const auto game_dir = GetHostPath(parent_guest);
    if (game_dir.empty()) {
        return nullptr;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(game_dir / "eboot.bin", ec)) {
        return nullptr;
    }

    std::filesystem::path sfo_path;
    if (!ignore_game_patches) {
        for (const std::string_view suffix : {"-UPDATE", "-patch"}) {
            const auto candidate = OverlayPath(game_dir, suffix) / "sce_sys" / "param.sfo";
            if (std::filesystem::is_regular_file(candidate, ec)) {
                sfo_path = candidate;
                break;
            }
        }
    }
    if (sfo_path.empty()) {
        sfo_path = game_dir / "sce_sys" / "param.sfo";
        if (!std::filesystem::is_regular_file(sfo_path, ec)) {
            return nullptr;
        }
    }

    const auto sfo_info = Common::FS::GetFileInfo(sfo_path);
    if (!sfo_info || sfo_info->size == 0 || sfo_info->size > 0x100000) {
        return nullptr;
    }

    const std::string key{guest_path};
    {
        std::scoped_lock lock{m_mutex};
        if (const auto it = m_virtual_pkgs.find(key); it != m_virtual_pkgs.end()) {
            if (it->second.sfo_size == sfo_info->size &&
                it->second.sfo_mtime_sec == sfo_info->mtime_sec) {
                if (out_stat != nullptr) {
                    *out_stat = it->second.stat;
                }
                return it->second.data;
            }
        }
    }

    Common::FS::IOFile sfo_file{sfo_path, Common::FS::FileAccessMode::Read};
    if (!sfo_file.IsOpen()) {
        return nullptr;
    }
    std::vector<u8> sfo_bytes(sfo_info->size);
    if (sfo_file.Read(sfo_bytes) != sfo_bytes.size()) {
        return nullptr;
    }

    std::string content_id;
    PSF psf;
    if (psf.Open(sfo_bytes)) {
        if (const auto cid = psf.GetString("CONTENT_ID")) {
            content_id = std::string(*cid);
        }
    }
    if (content_id.empty()) {
        content_id = fmt::format("IV0000-{}_00-0000000000000000", tid);
    }

    constexpr u32 kTableOffset = 0x2000;
    constexpr u32 kEntryCount = 5;
    constexpr u32 kDigestsOffset = 0x2100;
    constexpr u32 kDigestsSize = kEntryCount * 0x20;
    constexpr u32 kEekpfsOffset = 0x2200;
    constexpr u32 kEekpfsSize = 0x100;
    constexpr u32 kParamSfoOffset = 0x2300;
    constexpr u32 kPlaygoDatSize = 0x180;
    const u32 playgo_dat_offset =
        static_cast<u32>((kParamSfoOffset + sfo_bytes.size() + 0xfULL) & ~0xfULL);
    const u32 playgo_sha_offset =
        static_cast<u32>((playgo_dat_offset + kPlaygoDatSize + 0xfULL) & ~0xfULL);
    constexpr u64 kPfsSize = 0x10000;
    const u64 est_pfs_offset =
        (std::max<u64>(0x10000,
                       kTableOffset +
                           (((playgo_sha_offset + 0x100 - kTableOffset) + 0xfffULL) & ~0xfffULL)) +
         0xffffULL) &
        ~0xffffULL;
    const u32 playgo_sha_size = static_cast<u32>(((est_pfs_offset + kPfsSize) >> 16) * 4);
    const u32 main_ent_size = static_cast<u32>(
        ((playgo_sha_offset + playgo_sha_size - kTableOffset) + 0xfffULL) & ~0xfffULL);
    const u64 pfs_offset =
        (std::max<u64>(0x10000, kTableOffset + main_ent_size) + 0xffffULL) & ~0xffffULL;
    const u64 total_size = pfs_offset + kPfsSize;

    // Single-chunk PlayGo descriptor matching total_size (verified against SceShellCore
    // 0xaa98f0 / 0xaa8bd0 / 0xa2b830) so all chunks report installed against virtual app.pbm.
    std::vector<u8> playgo_dat(kPlaygoDatSize, 0);
    const auto write_le16 = [&playgo_dat](size_t off, u16 val) {
        std::memcpy(playgo_dat.data() + off, &val, sizeof(val));
    };
    const auto write_le32 = [&playgo_dat](size_t off, u32 val) {
        std::memcpy(playgo_dat.data() + off, &val, sizeof(val));
    };
    const auto write_le64 = [&playgo_dat](size_t off, u64 val) {
        std::memcpy(playgo_dat.data() + off, &val, sizeof(val));
    };
    std::memcpy(playgo_dat.data() + 0x000, "plgo", 4);
    write_le16(0x004, 0x3000u);
    write_le16(0x008, 1u);
    write_le16(0x00a, 1u);
    write_le16(0x00c, 1u);
    write_le16(0x00e, 1u);
    write_le32(0x010, kPlaygoDatSize);
    std::memset(playgo_dat.data() + 0x020, 0xff, 0x20);
    std::memcpy(playgo_dat.data() + 0x040, content_id.data(),
                std::min<size_t>(content_id.size(), 36));
    write_le32(0x0c0, 0x100u);
    write_le32(0x0c4, 0x020u);
    write_le32(0x0c8, 0x120u);
    write_le32(0x0cc, 0x002u);
    write_le32(0x0d0, 0x130u);
    write_le32(0x0d4, 0x009u);
    write_le32(0x0d8, 0x140u);
    write_le32(0x0dc, 0x010u);
    write_le32(0x0e0, 0x150u);
    write_le32(0x0e4, 0x020u);
    write_le32(0x0e8, 0x170u);
    write_le32(0x0ec, 0x002u);
    write_le32(0x0f0, 0x174u);
    write_le32(0x0f4, 0x00cu);
    write_le32(0x0f8, 0x140u);
    write_le32(0x0fc, 0x010u);
    write_le16(0x100, 0x0080u);
    playgo_dat[0x102] = 3;
    write_le16(0x10e, 1u);
    write_le64(0x110, 0xffffffffffffffffULL);
    std::memcpy(playgo_dat.data() + 0x130, "Chunk #0", 9);
    write_le64(0x148, total_size);
    playgo_dat[0x150] = 1;
    write_le16(0x164, 1u);
    write_le16(0x166, 1u);
    std::memcpy(playgo_dat.data() + 0x174, "Scenario #0", 12);

    auto pkg = std::make_shared<std::vector<u8>>(total_size, 0);
    auto* buf = pkg->data();

    const auto write_be16 = [buf](size_t off, u16 val) {
        buf[off + 0] = static_cast<u8>((val >> 8) & 0xff);
        buf[off + 1] = static_cast<u8>(val & 0xff);
    };
    const auto write_be32 = [buf](size_t off, u32 val) {
        buf[off + 0] = static_cast<u8>((val >> 24) & 0xff);
        buf[off + 1] = static_cast<u8>((val >> 16) & 0xff);
        buf[off + 2] = static_cast<u8>((val >> 8) & 0xff);
        buf[off + 3] = static_cast<u8>(val & 0xff);
    };
    const auto write_be64 = [buf](size_t off, u64 val) {
        for (size_t i = 0; i < 8; ++i) {
            buf[off + i] = static_cast<u8>((val >> ((7 - i) * 8)) & 0xff);
        }
    };

    // CNT header fields verified against SceShellCore 0x16f520 / 0x16f830 / 0x16b270 / 0xa267a0.
    write_be32(0x000, 0x7f434e54u);
    write_be32(0x004, 0x00000001u);
    write_be32(0x010, kEntryCount);
    write_be16(0x014, 0u);
    write_be16(0x016, static_cast<u16>(kEntryCount));
    write_be32(0x018, kTableOffset);
    write_be32(0x01c, main_ent_size);
    write_be64(0x020, kTableOffset);
    write_be64(0x028, total_size - kTableOffset);
    std::memcpy(buf + 0x040, content_id.data(), std::min<size_t>(content_id.size(), 36));
    write_be32(0x070, 0xfu);
    write_be32(0x074, 0x1au);
    write_be32(0x078, 0x02000000u);

    write_be32(0x400, 1u);
    write_be32(0x404, 1u);
    write_be64(0x408, 0x8000000000000000ULL);
    write_be64(0x410, pfs_offset);
    write_be64(0x418, kPfsSize);
    write_be64(0x420, pfs_offset);
    write_be64(0x428, kPfsSize);
    write_be64(0x430, total_size);
    write_be32(0x438, static_cast<u32>(kPfsSize));
    write_be32(0x43c, static_cast<u32>(kPfsSize));

    const auto write_entry = [&](size_t idx, u32 id, u32 offset, u32 size) {
        const size_t base = kTableOffset + idx * 0x20;
        write_be32(base + 0x00, id);
        write_be32(base + 0x10, offset);
        write_be32(base + 0x14, size);
    };
    write_entry(0, 0x0001u, kDigestsOffset, kDigestsSize);
    write_entry(1, 0x0020u, kEekpfsOffset, kEekpfsSize);
    write_entry(2, 0x1000u, kParamSfoOffset, static_cast<u32>(sfo_bytes.size()));
    write_entry(3, 0x1001u, playgo_dat_offset, static_cast<u32>(playgo_dat.size()));
    write_entry(4, 0x1002u, playgo_sha_offset, playgo_sha_size);

    std::memcpy(buf + kParamSfoOffset, sfo_bytes.data(), sfo_bytes.size());
    std::memcpy(buf + playgo_dat_offset, playgo_dat.data(), playgo_dat.size());

    SHA256(buf + kEekpfsOffset, kEekpfsSize, buf + kDigestsOffset + 1 * 0x20);
    SHA256(buf + kParamSfoOffset, sfo_bytes.size(), buf + kDigestsOffset + 2 * 0x20);
    SHA256(buf + playgo_dat_offset, playgo_dat.size(), buf + kDigestsOffset + 3 * 0x20);
    SHA256(buf + playgo_sha_offset, playgo_sha_size, buf + kDigestsOffset + 4 * 0x20);
    SHA256(buf + kTableOffset, main_ent_size, buf + 0x100);
    SHA256(buf + kDigestsOffset, kDigestsSize, buf + 0x160);
    SHA256(buf + pfs_offset, kPfsSize, buf + 0x440);
    std::memcpy(buf + 0x460, buf + 0x440, 0x20);
    SHA256(buf, 0xfe0, buf + 0xfe0);

    FileStat fst{};
    fst.size = total_size;
    fst.inode = static_cast<u32>(sfo_info->identity.file_lo ^ 0x504b4701ULL);
    if (fst.inode == 0) {
        fst.inode = 0x504b4701u;
    }
    fst.mtime_sec = sfo_info->mtime_sec;
    fst.mtime_nsec = sfo_info->mtime_nsec;
    fst.atime_sec = sfo_info->atime_sec;
    fst.atime_nsec = sfo_info->atime_nsec;
    fst.ctime_sec = sfo_info->ctime_sec;
    fst.ctime_nsec = sfo_info->ctime_nsec;
    fst.is_directory = false;

    {
        std::scoped_lock lock{m_mutex};
        m_virtual_pkgs[key] = VirtualPkgEntry{
            .data = pkg,
            .stat = fst,
            .sfo_size = sfo_info->size,
            .sfo_mtime_sec = sfo_info->mtime_sec,
        };
    }
    if (out_stat != nullptr) {
        *out_stat = fst;
    }
    LOG_INFO(Kernel_Fs, "Synthesized virtual app.pkg for {} (cid={}, size={:#x})", guest_path,
             content_id, total_size);
    return pkg;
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
        return mount->backends.back()->Open(rel_copy, mode);
    }

    for (const auto& backend : mount->backends) {
        if (backend->Exists(rel) && !backend->IsDirectory(rel)) {
            if (writable && mount->read_only) {
                return nullptr;
            }
            return backend->Open(rel_copy, mode);
        }
    }
    const auto virtual_target = ParseVirtualAppFilePath(*corrected);
    // SceShellCore BGFT (0xacd930 -> 0xa10020) opens app.pkg with O_WRONLY before checking
    // app.pbm; serve the virtual handle without exposing the read-only game mount for writes.
    if (virtual_target && (!writable || !virtual_target->is_pbm)) {
        FileStat fst{};
        if (auto pkg = GetVirtualAppFile(*corrected, &fst)) {
            return std::make_unique<VirtualPkgFile>(std::move(pkg), fst);
        }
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
    file->owner_pid = cur_proc ? cur_proc->pid : 0;

    int existingFilesNum = m_files.size();

    for (int index = 0; index < existingFilesNum; index++) {
        if (m_files.at(index) == nullptr) {
            m_files[index] = file;
            if (static_cast<size_t>(index) < m_fd_flags.size()) {
                m_fd_flags[index] = 0;
            } else {
                m_fd_flags.resize(index + 1, 0);
            }
            return index;
        }
    }

    m_files.push_back(file);
    m_fd_flags.push_back(0);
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
            return static_cast<int>(index);
        }
    }

    if (static_cast<size_t>(min_fd) > m_files.size()) {
        if (min_fd >= 1024) {
            return -1;
        }
        m_files.resize(min_fd, nullptr);
        m_fd_flags.resize(min_fd, 0);
    }
    if (m_files.size() >= 1024) {
        return -1;
    }
    m_files.push_back(file);
    m_fd_flags.push_back(flags);
    file->ref_count++;
    return static_cast<int>(m_files.size() - 1);
}

int HandleTable::DuplicateHandleTo(int old_fd, int target_fd, bool cloexec) {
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

        if (static_cast<size_t>(target_fd) >= m_files.size()) {
            m_files.resize(target_fd + 1, nullptr);
            m_fd_flags.resize(target_fd + 1, 0);
        } else if (auto* old_file = m_files[target_fd]) {
            if (--old_file->ref_count == 0) {
                to_delete = old_file;
            }
        }
        m_files[target_fd] = file;
        m_fd_flags[target_fd] = cloexec ? 1 : 0;
        file->ref_count++;
    }
    delete to_delete;
    return target_fd;
}

s32 HandleTable::GetFdFlags(int d) {
    std::scoped_lock lock{m_mutex};
    if (d < 0 || static_cast<size_t>(d) >= m_fd_flags.size()) {
        return 0;
    }
    return m_fd_flags[d];
}

void HandleTable::SetFdFlags(int d, s32 flags) {
    std::scoped_lock lock{m_mutex};
    if (d < 0 || static_cast<size_t>(d) >= m_files.size() || m_files[d] == nullptr) {
        return;
    }
    if (static_cast<size_t>(d) >= m_fd_flags.size()) {
        m_fd_flags.resize(d + 1, 0);
    }
    m_fd_flags[d] = flags & 1;
}

File* HandleTable::GetFile(int d) {
    std::scoped_lock lock{m_mutex};
    if (d < 0 || d >= m_files.size()) {
        return nullptr;
    }
    return m_files.at(d);
}

File* HandleTable::GetSocket(int d) {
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
    for (size_t i = 3; i < m_files.size(); ++i) {
        if (m_files[i] != nullptr && m_files[i]->owner_pid == pid) {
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
