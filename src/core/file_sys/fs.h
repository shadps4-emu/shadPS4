// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>
#include <tsl/robin_map.h>
#include "common/io_file.h"
#include "common/logging/formatter.h"
#include "core/file_sys/devices/base_device.h"
#include "core/file_sys/directories/base_directory.h"
#include "core/file_sys/ifile.h"

namespace Core::FileSys {

/// Builds the path of an overlay that sits next to a game
[[nodiscard]] std::filesystem::path OverlayPath(const std::filesystem::path& base,
                                                std::string_view suffix);

/// Inverse of OverlayPath.
[[nodiscard]] std::optional<std::filesystem::path> BaseGameFromOverlay(
    const std::filesystem::path& path);

[[nodiscard]] std::optional<std::filesystem::path> ResolveGameRoot(
    const std::filesystem::path& root);

[[nodiscard]] bool ConsumeVirtualPkgVerifyAllowance();
void ClearVirtualPkgVerifyAllowance();
[[nodiscard]] std::vector<u8> BuildVirtualPpbmData(u64 total_size);

#ifdef _WIN64
inline constexpr bool NeedsCaseInsensitiveSearch = false;
#else
inline constexpr bool NeedsCaseInsensitiveSearch = true;
#endif

class MntPoints {
public:
    static bool ignore_game_patches;
    struct MntPair {
        std::filesystem::path host_path;
        std::string mount; // e.g /app0
        bool read_only;
        bool case_sensitive = false;
        std::vector<std::shared_ptr<IBackend>> backends;
        std::filesystem::path overlay;
    };

    enum class HostPathType {
        Default, // Prioritizes Mod, then patch, then base
        Base,
        Patch,
        Mod
    };

    explicit MntPoints() = default;
    ~MntPoints() = default;

    static bool IsCaseSensitiveGuestMount(std::string_view guest_mount);

    std::shared_ptr<IBackend> CreateBackend(const std::filesystem::path& host_path, bool read_only,
                                            bool case_sensitive = false);

    void Mount(const std::filesystem::path& host_folder, const std::string& guest_folder,
               bool read_only = false, std::optional<bool> case_sensitive = std::nullopt,
               const std::filesystem::path& overlay = {});
    void MirrorChildMounts(std::string_view src_guest, std::string_view dst_guest,
                           bool force_read_only = false);
    void Unmount(const std::string& guest_folder);
    void UnmountSubtree(const std::string& guest_folder);
    void UnmountAll();

    std::filesystem::path GetHostPath(std::string_view guest_directory,
                                      bool* is_read_only = nullptr,
                                      HostPathType host_path = HostPathType::Default);
    using IterateDirectoryCallback =
        std::function<void(const std::filesystem::path& host_path, bool is_file)>;
    void IterateDirectory(std::string_view guest_directory,
                          const IterateDirectoryCallback& callback);

    /// Returns true if the guest path exists in any backend of the
    /// mount stack. Mirrors fs::exists() on the resolved host path.
    bool Exists(std::string_view guest_path);

    /// Returns true if the guest path resolves to a directory in any
    /// backend of the mount stack.
    bool IsDirectory(std::string_view guest_path);
    bool HasChildMount(std::string_view dir);
    bool Stat(std::string_view guest_path, FileStat& out);

    /// Opens the guest path through the mount's backend stack. Returns
    /// nullptr when the path does not exist or the caller requested
    /// writable access on a read-only mount.
    std::unique_ptr<IFile> Open(std::string_view guest_path, bool writable = false);
    // Open with an explicit host access mode.
    std::unique_ptr<IFile> Open(std::string_view guest_path, Common::FS::FileAccessMode mode);

    /// Opens a directory through the mount's backend stack.
    std::unique_ptr<IDirectory> OpenDir(std::string_view guest_path);

    /// open + read the whole file as bytes. Returns nullopt
    /// when the file does not exist or is unreadable.
    std::optional<std::vector<u8>> ReadFile(std::string_view guest_path);

    /// Normalizes and validates a guest path (resolves dot and dot-dot components).
    static std::optional<std::string> SanitizeGuestPath(std::string_view path);

    /// Invalidates path and case caches for the given guest path or all caches if empty.
    void InvalidateCache(std::string_view guest_path = "");
    void SetExternalStoragePaths(std::vector<std::filesystem::path> paths) {
        std::scoped_lock lock{m_mutex};
        m_external_storage_paths = std::move(paths);
    }
    std::vector<std::filesystem::path> GetExternalStoragePaths() {
        std::scoped_lock lock{m_mutex};
        return m_external_storage_paths;
    }
    const MntPair* GetMountFromHostPath(const std::string& host_path) {
        const auto host_norm = std::filesystem::path(host_path).generic_string();
        std::scoped_lock lock{m_mutex};
        const auto it = std::ranges::find_if(m_mnt_pairs, [&](const MntPair& mount) {
            const auto mnt_host = mount.host_path.generic_string();
            return IsPathInMount(host_norm, mnt_host);
        });
        return it == m_mnt_pairs.end() ? nullptr : &*it;
    }

    const MntPair* GetMount(std::string_view guest_path) {
        std::string normalized;
        if (guest_path.find("..") != std::string_view::npos ||
            guest_path.find("//") != std::string_view::npos) {
            normalized = std::filesystem::path(guest_path).lexically_normal().generic_string();
            guest_path = normalized;
        }
        std::scoped_lock lock{m_mutex};
        const auto it = std::ranges::find_if(
            m_mnt_pairs, [&](const auto& mount) { return IsPathInMount(guest_path, mount.mount); });
        return it == m_mnt_pairs.end() ? nullptr : &*it;
    }

private:
    static bool IsPathInMount(std::string_view path, std::string_view mount) {
        return path.starts_with(mount) &&
               (path.size() == mount.size() || path[mount.size()] == '/');
    }

    struct VirtualPkgEntry {
        std::shared_ptr<const std::vector<u8>> data;
        FileStat stat{};
        u64 sfo_size{0};
        s64 sfo_mtime_sec{0};
    };

    std::shared_ptr<const std::vector<u8>> GetVirtualAppPkg(std::string_view guest_path,
                                                            FileStat* out_stat = nullptr);
    std::shared_ptr<const std::vector<u8>> GetVirtualAppFile(std::string_view guest_path,
                                                             FileStat* out_stat = nullptr);
    std::vector<std::string> CollectChildMountSegments(std::string_view dir);
    std::vector<MntPair> m_mnt_pairs;
    std::vector<std::filesystem::path> m_external_storage_paths;
    std::vector<std::filesystem::path> path_parts;
    tsl::robin_map<std::filesystem::path, std::filesystem::path> path_cache;
    tsl::robin_map<std::string, VirtualPkgEntry> m_virtual_pkgs;
    std::mutex m_mutex;
};

enum class FileType {
    Regular,
    Directory,
    Device,
    Socket,
    Equeue,
    Blockpool,
};

struct File {
    std::atomic_bool is_opened{};
    bool is_pipe{false};
    bool is_pipe_read{false};
    bool is_shm{false};
    std::atomic<FileType> type{FileType::Regular};
    std::atomic<u32> ref_count{1};
    std::atomic<s32> m_flags{0};
    s32 owner_pid{0};
    std::filesystem::path m_host_name;
    std::string m_guest_name;
    std::unique_ptr<IFile> handle;
    std::mutex m_mutex;
    std::shared_ptr<Directories::BaseDirectory> directory; // only valid for type == Directory
    std::shared_ptr<Devices::BaseDevice> device;           // only valid for type == Device

    bool IsBackendOpen() const {
        return handle && handle->IsOpen();
    }

    s64 Read(void* dst, u64 size) {
        return handle ? handle->Read(dst, size) : -1;
    }

    s64 Write(const void* src, u64 size) {
        return handle ? handle->Write(src, size) : -1;
    }

    bool Seek(s64 offset, Common::FS::SeekOrigin origin = Common::FS::SeekOrigin::SetOrigin) {
        return handle ? handle->Seek(offset, origin) : false;
    }

    s64 Tell() const {
        return handle ? static_cast<s64>(handle->Tell()) : -1;
    }

    u64 GetSize() const {
        return handle ? handle->Size() : 0;
    }

    bool Flush() {
        return handle ? handle->Flush() : false;
    }

    bool IsReadOnly() const {
        return handle ? handle->IsReadOnly() : false;
    }

    bool IsWriteOnly() const {
        return handle ? handle->IsWriteOnly() : false;
    }

    Common::FS::IOFile* GetHostFile() const {
        return handle ? handle->GetHostFile() : nullptr;
    }
};

class HandleTable {
public:
    HandleTable() = default;
    virtual ~HandleTable() = default;

    int CreateHandle();
    void DeleteHandle(int d);
    File* UnrefHandle(int d);
    int DuplicateHandleFrom(int old_fd, int min_fd = 0, bool cloexec = false);
    int DuplicateHandleTo(int old_fd, int target_fd, bool cloexec = false);
    s32 GetFdFlags(int d);
    void SetFdFlags(int d, s32 flags);
    File* GetFile(int d);
    File* GetSocket(int d);
    std::vector<int> GetSocketHandles();
    std::vector<int> GetHandlesByPid(s32 pid);
    File* GetFile(const std::filesystem::path& host_name);
    int GetFileDescriptor(File* file);

    void CreateStdHandles();
    void FlushAll();

private:
    std::vector<File*> m_files;
    std::vector<s32> m_fd_flags;
    std::mutex m_mutex;
};

} // namespace Core::FileSys
