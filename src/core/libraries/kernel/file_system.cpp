// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>

#ifdef _WIN32
#include <sys/utime.h>
#else
#include <sys/time.h>
#endif
#include <ranges>
#include <thread>
#include <vector>
#include <magic_enum/magic_enum.hpp>

#include "common/assert.h"
#include "common/error.h"
#include "common/logging/log.h"
#include "common/scope_exit.h"
#include "common/singleton.h"
#include "common/string_util.h"
#include "core/file_sys/devices/console_device.h"
#include "core/file_sys/devices/deci_tty_device.h"
#include "core/file_sys/devices/devact_device.h"
#include "core/file_sys/devices/devctl_device.h"
#include "core/file_sys/devices/dipsw_device.h"
#include "core/file_sys/devices/dmem_device.h"
#include "core/file_sys/devices/ext_storage_device.h"
#include "core/file_sys/devices/gbase_device.h"
#include "core/file_sys/devices/logger.h"
#include "core/file_sys/devices/nop_device.h"
#include "core/file_sys/devices/notification_device.h"
#include "core/file_sys/devices/npdrm_device.h"
#include "core/file_sys/devices/random_device.h"
#include "core/file_sys/devices/rng_device.h"
#include "core/file_sys/devices/srandom_device.h"
#include "core/file_sys/devices/srtc_device.h"
#include "core/file_sys/devices/urandom_device.h"
#include "core/file_sys/devices/zero_device.h"
#include "core/file_sys/directories/normal_directory.h"
#include "core/file_sys/directories/pfs_directory.h"
#include "core/file_sys/fs.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/exception.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/net/net_kernel.h"
#include "kernel.h"

#ifdef _WIN32
#include <io.h>
#include <winsock2.h>
#else
#include <sys/select.h>
#include <sys/stat.h>
#endif

namespace D = Core::Devices;
namespace fs = std::filesystem;
using FactoryDevice = std::function<std::shared_ptr<D::BaseDevice>(u32, const char*, int, u16)>;

#define GET_DEVICE_FD(fd)                                                                          \
    [](u32, const char*, int, u16) {                                                               \
        return Common::Singleton<Core::FileSys::HandleTable>::Instance()->GetFile(fd)->device;     \
    }

// prefix path, only dev devices
static std::map<std::string, FactoryDevice> available_device = {
    // clang-format off
    {"/dev/stdin", GET_DEVICE_FD(0)},
    {"/dev/stdout", GET_DEVICE_FD(1)},
    {"/dev/stderr", GET_DEVICE_FD(2)},

    {"/dev/fd/0", GET_DEVICE_FD(0)},
    {"/dev/fd/1", GET_DEVICE_FD(1)},
    {"/dev/fd/2", GET_DEVICE_FD(2)},

    {"/dev/deci_stdin", GET_DEVICE_FD(0)},
    {"/dev/deci_stdout", GET_DEVICE_FD(1)},
    {"/dev/deci_stderr", GET_DEVICE_FD(2)},

    {"/dev/null", &D::NopDevice::Create},

    {"/dev/urandom",  &D::URandomDevice::Create },
    {"/dev/random",   &D::RandomDevice::Create },
    {"/dev/srandom",  &D::SRandomDevice::Create },
    {"/dev/console",  &D::ConsoleDevice::Create },
    {"/dev/deci_tty6",&D::DeciTtyDevice::Create },
    {"/dev/deci_tty7",&D::DeciTtyDevice::Create },
    {"/dev/rng",      &D::RngDevice::Create },
    {"/dev/zero",  &D::ZeroDevice::Create },
    {"/dev/dmem0", &D::DmemDevice::Create },
    {"/dev/dmem1", &D::DmemDevice::Create },
    {"/dev/dmem2", &D::DmemDevice::Create },
    {"/dev/dipsw", &D::DipswDevice::Create },
    {"/dev/devact",&D::DevactDevice::Create},
    {"/dev/devctl",&D::DevctlDevice::Create},
    {"/dev/gbase", &D::GbaseDevice::Create },
    {"/dev/notification0", &D::NotificationDevice::Create},
    {"/dev/notification1", &D::NotificationDevice::Create},
    {"/dev/notification2", &D::NotificationDevice::Create},
    {"/dev/notification3", &D::NotificationDevice::Create},
    {"/dev/notification4", &D::NotificationDevice::Create},
    {"/dev/npdrm", &D::NpdrmDevice::Create },
    {"/dev/srtc",  &D::SrtcDevice::Create },
    // clang-format on
};

static std::mutex g_devfs_mounts_mtx;
static std::vector<std::string> g_devfs_mounts;

static FactoryDevice FindVirtualDeviceFactory(std::string_view dev_path) {
    if (const auto it = available_device.find(std::string{dev_path});
        it != available_device.end()) {
        return it->second;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->GetExternalStoragePaths().empty()) {
        if (dev_path == "/dev/xpt0" || dev_path == "/dev/pass1" || dev_path == "/dev/da1") {
            return &D::ExtStorageDevice::Create;
        }
        if (dev_path == "/dev/es0.crypt" && D::ExtStorageDevice::IsDecrypted()) {
            return &D::ExtStorageDevice::Create;
        }
    }
    return nullptr;
}

static std::optional<std::string> ResolveVirtualDevicePath(std::string_view path) {
    if (path == "/dev" || path.starts_with("/dev/")) {
        return std::string(path);
    }
    std::scoped_lock lock{g_devfs_mounts_mtx};
    for (const auto& mount : g_devfs_mounts) {
        if (path == mount) {
            return std::string{"/dev"};
        }
        if (path.size() > mount.size() && path.starts_with(mount) && path[mount.size()] == '/') {
            std::string mapped = "/dev";
            mapped.append(path.substr(mount.size()));
            return mapped;
        }
    }
    return std::nullopt;
}

static bool IsVirtualDeviceDir(std::string_view dir) {
    const auto resolved = ResolveVirtualDevicePath(dir);
    if (!resolved) {
        return false;
    }
    for (const auto& prefix : available_device | std::views::keys) {
        if (prefix.size() > resolved->size() && prefix.starts_with(*resolved) &&
            prefix[resolved->size()] == '/') {
            return true;
        }
    }
    return false;
}

static std::vector<Core::Directories::NormalDirectory::VirtualEntry> CollectVirtualDeviceDirEntries(
    std::string_view dir) {
    constexpr u8 dt_chr = 2;
    constexpr u8 dt_dir = 4;
    const auto resolved = ResolveVirtualDevicePath(dir);
    std::vector<Core::Directories::NormalDirectory::VirtualEntry> entries;
    if (!resolved) {
        return entries;
    }
    std::map<std::string, u8> seen;
    for (const auto& prefix : available_device | std::views::keys) {
        if (prefix.size() <= resolved->size() || !prefix.starts_with(*resolved) ||
            prefix[resolved->size()] != '/') {
            continue;
        }
        const std::string_view rest = std::string_view{prefix}.substr(resolved->size() + 1);
        const size_t slash = rest.find('/');
        const std::string child{rest.substr(0, slash)};
        const u8 d_type = (slash == std::string_view::npos) ? dt_chr : dt_dir;
        seen.emplace(child, d_type);
    }
    if (*resolved == "/dev") {
        auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
        if (!mnt->GetExternalStoragePaths().empty()) {
            seen.emplace("xpt0", dt_chr);
            seen.emplace("pass1", dt_chr);
            seen.emplace("da1", dt_chr);
            if (D::ExtStorageDevice::IsDecrypted()) {
                seen.emplace("es0.crypt", dt_chr);
            }
        }
    }
    entries.reserve(seen.size());
    for (auto& [name, d_type] : seen) {
        entries.push_back({name, d_type});
    }
    return entries;
}

namespace Libraries::Kernel {

namespace {

struct FlockKey {
    Common::FS::FileIdentity identity{};
    std::string fallback_name{};

    bool HasIdentity() const {
        return identity.device != 0 || identity.file_lo != 0 || identity.file_hi != 0;
    }

    bool operator==(const FlockKey& o) const {
        if (HasIdentity() && o.HasIdentity()) {
            return identity == o.identity;
        }
        if (!HasIdentity() && !o.HasIdentity()) {
            return fallback_name == o.fallback_name;
        }
        return false;
    }
};

struct FlockKeyHash {
    size_t operator()(const FlockKey& k) const noexcept {
        if (k.HasIdentity()) {
            size_t h = std::hash<u64>{}(k.identity.device);
            h ^= std::hash<u64>{}(k.identity.file_lo) + 0x9e3779b9 + (h << 6) + (h >> 2);
            h ^= std::hash<u64>{}(k.identity.file_hi) + 0x9e3779b9 + (h << 6) + (h >> 2);
            return h;
        }
        return std::hash<std::string>{}(k.fallback_name);
    }
};

struct PosixRecordLock {
    s32 pid = 0;
    s16 type = 0;
    s64 start = 0;
    s64 end = 0;
};

struct FlockState {
    std::mutex mtx;
    std::condition_variable cv;
    bool is_exclusive = false;
    Core::FileSys::File* exclusive_owner = nullptr;
    std::unordered_map<Core::FileSys::File*, u32> shared_holders;
    u32 total_waiters = 0;
    std::vector<PosixRecordLock> record_locks;
    u32 record_waiters = 0;

    bool IsIdle() const {
        return !is_exclusive && shared_holders.empty() && total_waiters == 0 &&
               record_locks.empty() && record_waiters == 0;
    }
};

std::mutex g_flock_map_mtx;
std::unordered_map<FlockKey, std::shared_ptr<FlockState>, FlockKeyHash> g_flock_states;

FlockKey GetFileLockKey(Core::FileSys::File* file) {
    if (!file->m_host_name.empty()) {
        if (auto info = Common::FS::GetFileInfo(file->m_host_name)) {
            return FlockKey{.identity = info->identity};
        }
        return FlockKey{.fallback_name = file->m_host_name.string()};
    }
    return FlockKey{.fallback_name = file->m_guest_name};
}

std::shared_ptr<FlockState> GetOrCreateFlockState(const FlockKey& key) {
    std::scoped_lock lock{g_flock_map_mtx};
    auto it = g_flock_states.find(key);
    if (it != g_flock_states.end()) {
        return it->second;
    }
    auto state = std::make_shared<FlockState>();
    g_flock_states.emplace(key, state);
    return state;
}

void EraseIfIdleLocked(const FlockKey& key, const std::shared_ptr<FlockState>& state) {
    if (!state->IsIdle()) {
        return;
    }
    std::scoped_lock map_lock{g_flock_map_mtx};
    if (state->IsIdle()) {
        auto it = g_flock_states.find(key);
        if (it != g_flock_states.end() && it->second == state) {
            g_flock_states.erase(it);
        }
    }
}

void ReleaseRecordLocks(Core::FileSys::File* file, s32 owner_pid) {
    if (file->type != Core::FileSys::FileType::Regular) {
        return;
    }
    const FlockKey key = GetFileLockKey(file);
    std::shared_ptr<FlockState> state;
    {
        std::scoped_lock lock{g_flock_map_mtx};
        auto it = g_flock_states.find(key);
        if (it != g_flock_states.end()) {
            state = it->second;
        }
    }
    if (!state) {
        return;
    }
    std::scoped_lock lock{state->mtx};
    const auto erased = std::erase_if(
        state->record_locks, [owner_pid](const PosixRecordLock& r) { return r.pid == owner_pid; });
    if (erased > 0) {
        state->cv.notify_all();
    }
    EraseIfIdleLocked(key, state);
}

void ApplyRecordLockLocked(FlockState& state, s32 owner_pid, s16 req_type, s64 start, s64 end) {
    std::vector<PosixRecordLock> updated;
    updated.reserve(state.record_locks.size() + 2);
    for (const auto& r : state.record_locks) {
        if (r.pid != owner_pid || r.end <= start || r.start >= end) {
            updated.push_back(r);
            continue;
        }
        if (r.start < start) {
            updated.push_back({owner_pid, r.type, r.start, start});
        }
        if (r.end > end) {
            updated.push_back({owner_pid, r.type, end, r.end});
        }
    }
    if (req_type != ORBIS_KERNEL_F_UNLCK) {
        updated.push_back({owner_pid, req_type, start, end});
    }
    std::ranges::sort(updated, [](const PosixRecordLock& a, const PosixRecordLock& b) {
        if (a.pid != b.pid) {
            return a.pid < b.pid;
        }
        if (a.start != b.start) {
            return a.start < b.start;
        }
        return a.end < b.end;
    });
    state.record_locks.clear();
    for (const auto& r : updated) {
        if (!state.record_locks.empty()) {
            auto& prev = state.record_locks.back();
            if (prev.pid == r.pid && prev.type == r.type && prev.end >= r.start) {
                prev.end = std::max(prev.end, r.end);
                continue;
            }
        }
        state.record_locks.push_back(r);
    }
}

void ReleaseFlockState(Core::FileSys::File* file) {
    const FlockKey key = GetFileLockKey(file);
    std::shared_ptr<FlockState> state;
    {
        std::scoped_lock lock{g_flock_map_mtx};
        auto it = g_flock_states.find(key);
        if (it != g_flock_states.end()) {
            state = it->second;
        }
    }
    if (state) {
        std::scoped_lock lock{state->mtx};
        bool changed = false;
        if (state->is_exclusive && state->exclusive_owner == file) {
            state->is_exclusive = false;
            state->exclusive_owner = nullptr;
            changed = true;
        }
        if (state->shared_holders.erase(file) > 0) {
            changed = true;
        }
        if (changed) {
            state->cv.notify_all();
        }
        EraseIfIdleLocked(key, state);
    }
}

} // anonymous namespace

s32 PS4_SYSV_ABI open(const char* raw_path, s32 flags, u16 mode) {
    if (raw_path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    LOG_INFO(Kernel_Fs, "path = {} flags = {:#x} mode = {:#o}", raw_path, flags, mode);

    if (raw_path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();

    bool read = (flags & 0x3) == ORBIS_KERNEL_O_RDONLY;
    bool write = (flags & 0x3) == ORBIS_KERNEL_O_WRONLY;
    bool rdwr = (flags & 0x3) == ORBIS_KERNEL_O_RDWR;

    if (!read && !write && !rdwr) {
        // Start by checking for invalid flags.
        *__Error() = POSIX_EINVAL;
        LOG_ERROR(Kernel_Fs, "Opening path {} failed, invalid flags {:#x}", raw_path, flags);
        return -1;
    }

    if (strlen(raw_path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        LOG_ERROR(Kernel_Fs, "Opening path {} failed, path is too long", raw_path);
        return -1;
    }

    bool create = (flags & ORBIS_KERNEL_O_CREAT) != 0;
    bool truncate = (flags & ORBIS_KERNEL_O_TRUNC) != 0;
    bool excl = (flags & ORBIS_KERNEL_O_EXCL) != 0;
    bool directory = (flags & ORBIS_KERNEL_O_DIRECTORY) != 0;
    bool cloexec = (flags & ORBIS_KERNEL_O_CLOEXEC) != 0;

    if (truncate && !write && !rdwr) {
        *__Error() = POSIX_EINVAL;
        LOG_ERROR(Kernel_Fs, "Opening path {} failed, O_TRUNC specified without write access",
                  raw_path);
        return -1;
    }

    constexpr s32 HandledFlags = ORBIS_KERNEL_O_ACCMODE | ORBIS_KERNEL_O_NONBLOCK |
                                 ORBIS_KERNEL_O_APPEND | ORBIS_KERNEL_O_SYNC |
                                 ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_TRUNC | ORBIS_KERNEL_O_EXCL |
                                 ORBIS_KERNEL_O_DSYNC | ORBIS_KERNEL_O_DIRECT |
                                 ORBIS_KERNEL_O_DIRECTORY | ORBIS_KERNEL_O_CLOEXEC;
    if ((flags & ~HandledFlags) != 0) {
        LOG_WARNING(Kernel_Fs, "flags {:#x} not fully handled", flags);
    }

    const auto sanitized_path = Core::FileSys::MntPoints::SanitizeGuestPath(raw_path);
    if (!sanitized_path) {
        *__Error() = POSIX_EINVAL;
        LOG_ERROR(Kernel_Fs, "Opening path {} failed, invalid path", raw_path);
        return -1;
    }
    const std::string& path = *sanitized_path;
    u32 handle = h->CreateHandle();
    auto* file = h->GetFile(handle);
    file->m_flags = flags & ~ORBIS_KERNEL_O_CLOEXEC;
    if (cloexec) {
        h->SetFdFlags(handle, ORBIS_KERNEL_FD_CLOEXEC);
    }

    if (const auto dev_path = ResolveVirtualDevicePath(path)) {
        if (dev_path->starts_with("/dev/")) {
            if (const auto factory = FindVirtualDeviceFactory(*dev_path)) {
                file->is_opened = true;
                file->type = Core::FileSys::FileType::Device;
                file->m_guest_name = path;
                file->device = factory(handle, path.data(), flags, mode);
                return handle;
            }
        }
        if (auto dev_entries = CollectVirtualDeviceDirEntries(path); !dev_entries.empty()) {
            if (write || rdwr || truncate) {
                h->DeleteHandle(handle);
                *__Error() = POSIX_EISDIR;
                return -1;
            }
            file->type = Core::FileSys::FileType::Directory;
            file->is_opened = true;
            file->m_guest_name = path;
            file->directory =
                Core::Directories::NormalDirectory::CreateVirtual(path, std::move(dev_entries));
            return handle;
        }
    }

    bool read_only = false;
    file->m_guest_name = path;
    file->m_host_name = mnt->GetHostPath(file->m_guest_name, &read_only);
    bool exists = mnt->Exists(file->m_guest_name);

    if (create) {
        if (excl && exists) {
            // Error if file exists
            h->DeleteHandle(handle);
            *__Error() = POSIX_EEXIST;
            LOG_ERROR(Kernel_Fs, "Creating {} failed, file already exists", raw_path);
            return -1;
        }

        if (!exists) {
            if (read_only) {
                // Can't create files in a read only directory
                h->DeleteHandle(handle);
                *__Error() = POSIX_EROFS;
                LOG_ERROR(Kernel_Fs, "Creating {} failed, path is read-only", raw_path);
                return -1;
            }
            const auto parent = fs::path(file->m_guest_name).parent_path().generic_string();
            if (!mnt->IsDirectory(parent)) {
                h->DeleteHandle(handle);
                *__Error() = mnt->Exists(parent) ? POSIX_ENOTDIR : POSIX_ENOENT;
                LOG_ERROR(Kernel_Fs, "Creating {} failed, parent is not a directory", raw_path);
                return -1;
            }
            std::error_code dir_ec;
            fs::create_directories(file->m_host_name.parent_path(), dir_ec);
            // Create a file if it doesn't exist
            Common::FS::IOFile out(file->m_host_name, Common::FS::FileAccessMode::Create);
            mnt->InvalidateCache(file->m_guest_name);
        }
    } else if (!exists) {
        // If we're not creating a file, and it doesn't exist, return ENOENT
        h->DeleteHandle(handle);
        *__Error() = POSIX_ENOENT;
        LOG_ERROR(Kernel_Fs, "Opening path {} failed, file does not exist", raw_path);
        return -1;
    }

    const bool is_directory = mnt->IsDirectory(file->m_guest_name);
    if (is_directory || directory) {
        if (!is_directory) {
            // If the opened file is not a directory, return ENOTDIR.
            // This will trigger when create & directory is specified, this is expected.
            h->DeleteHandle(handle);
            *__Error() = POSIX_ENOTDIR;
            LOG_ERROR(Kernel_Fs, "Opening directory {} failed, file is not a directory", raw_path);
            return -1;
        }

        if (write || rdwr) {
            // Cannot open directories with any type of write access
            h->DeleteHandle(handle);
            *__Error() = POSIX_EISDIR;
            LOG_ERROR(Kernel_Fs, "Opening directory {} failed, cannot open directories for writing",
                      raw_path);
            return -1;
        }

        if (truncate) {
            // Cannot open directories with truncate
            h->DeleteHandle(handle);
            *__Error() = POSIX_EISDIR;
            LOG_ERROR(Kernel_Fs, "Opening directory {} failed, cannot truncate directories",
                      raw_path);
            return -1;
        }

        file->type = Core::FileSys::FileType::Directory;
        file->is_opened = true;
        std::string_view guest_path = file->m_guest_name;
        if (const auto* proc = Core::TryCurProc();
            proc && !proc->sandbox_root.empty() &&
            guest_path.starts_with(proc->sandbox_root + "/")) {
            guest_path.remove_prefix(proc->sandbox_root.size());
        }
        if (guest_path.starts_with("/app0") || guest_path.starts_with("/addcont")) {
            // TODO: Properly identify type for paths like "/app0/.."
            file->directory = Core::Directories::PfsDirectory::Create(file->m_guest_name);
        } else {
            file->directory = Core::Directories::NormalDirectory::Create(file->m_guest_name);
        }
    } else {
        file->type = Core::FileSys::FileType::Regular;

        // Reject writes to read-only mounts up front, so we can report
        // the right errno instead of a generic open failure.
        if ((write || rdwr || truncate) && read_only) {
            if (mnt->PromoteToWritable(file->m_guest_name)) {
                file->m_host_name = mnt->GetHostPath(file->m_guest_name, &read_only);
            }
            if (read_only) {
                h->DeleteHandle(handle);
                *__Error() = POSIX_EROFS;
                LOG_ERROR(Kernel_Fs, "Opening {} for writing failed, path is read-only", raw_path);
                return -1;
            }
        }

        // Map the guest open flags onto a single host access mode.
        // O_APPEND is not part of it, it is applied per write (see SeekToEndIfAppend).
        Common::FS::FileAccessMode access_mode;
        if (read) {
            access_mode = Common::FS::FileAccessMode::Read;
        } else if (write) {
            access_mode = Common::FS::FileAccessMode::Write;
        } else if (rdwr) {
            access_mode = Common::FS::FileAccessMode::ReadWrite;
        } else {
            access_mode = Common::FS::FileAccessMode::Read;
        }

        file->handle = mnt->Open(file->m_guest_name, access_mode);
        if (!file->handle || !file->handle->IsOpen()) {
            h->DeleteHandle(handle);
            auto mount = mnt->GetMount(raw_path);
            *__Error() =
                mount ? (write || rdwr || truncate) && mount->read_only ? POSIX_EROFS : POSIX_EIO
                      : POSIX_EINVAL;
            LOG_ERROR(Kernel_Fs, "Opening {} failed, backend did not serve the file", raw_path);
            return -1;
        }

        if (truncate) {
            if (auto* host = file->handle->GetHostFile()) {
                host->SetSize(0);
            }
        }
    }

    file->is_opened = true;
    return handle;
}

s32 PS4_SYSV_ABI posix_open(const char* filename, s32 flags, u16 mode) {
    return open(filename, flags, mode);
}

constexpr s32 ORBIS_AT_FDCWD = -100;
constexpr s32 ORBIS_AT_SYMLINK_NOFOLLOW = 0x200;
constexpr s32 ORBIS_AT_SYMLINK_FOLLOW = 0x400;
constexpr s32 ORBIS_AT_REMOVEDIR = 0x800;

bool ResolveAtPath(s32 fd, const char* path, std::string& out_path) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return false;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return false;
    }
    if (path[0] == '/') {
        out_path = path;
        return true;
    }
    if (fd == ORBIS_AT_FDCWD) {
        const auto* proc = Core::TryCurProc();
        const std::string& cwd = proc != nullptr ? proc->cwd : std::string{"/"};
        out_path = cwd == "/" ? std::string{path} : fmt::format("{}/{}", cwd, path);
        return true;
    }
    if (fd < 0) {
        *__Error() = POSIX_EBADF;
        return false;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return false;
    }
    if (file->type != Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_ENOTDIR;
        return false;
    }
    out_path = file->m_guest_name;
    if (!out_path.empty() && out_path.back() != '/') {
        out_path += '/';
    }
    out_path += path;
    return true;
}

s32 PS4_SYSV_ABI posix_openat(s32 fd, const char* path, s32 flags, u16 mode) {
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    return open(resolved.c_str(), flags, mode);
}

s32 PS4_SYSV_ABI posix_creat(const char* path, u16 mode) {
    return open(path, ORBIS_KERNEL_O_WRONLY | ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_TRUNC, mode);
}

s32 PS4_SYSV_ABI posix_pipe(s32 fildes[2]) {
    if (fildes == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const s32 ret = Libraries::Net::sys_socketpair(
        Libraries::Net::ORBIS_NET_AF_UNIX, Libraries::Net::ORBIS_NET_SOCK_STREAM, 0, fildes);
    if (ret == 0) {
        auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
        if (auto* r = h->GetFile(fildes[0])) {
            r->is_pipe = true;
            r->is_pipe_read = true;
        }
        if (auto* w = h->GetFile(fildes[1])) {
            w->is_pipe = true;
        }
    }
    return ret;
}

s32 PS4_SYSV_ABI sceKernelOpen(const char* path, s32 flags, /* SceKernelMode*/ u16 mode) {
    s32 result = open(path, flags, mode);
    if (result < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI close(s32 fd) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (fd < 3) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (file->type == Core::FileSys::FileType::Socket) {
        return Libraries::Net::KernelClose(fd);
    }
    LOG_INFO(Kernel_Fs, "Closing {}", file->m_guest_name);
    const auto* cur_proc = Core::TryCurProc();
    ReleaseRecordLocks(file, cur_proc ? cur_proc->pid : 1);
    if (auto* to_delete = h->UnrefHandle(fd)) {
        ReleaseFlockState(to_delete);
        if (to_delete->type == Core::FileSys::FileType::Regular) {
            to_delete->handle.reset();
        } else if (to_delete->type == Core::FileSys::FileType::Equeue) {
            CloseEqueue(fd);
        } else if (to_delete->type == Core::FileSys::FileType::Device && to_delete->device) {
            to_delete->device->Close();
        }
        if (to_delete->is_shm) {
            OnShmFileClosed(to_delete->m_host_name);
        }
        to_delete->is_opened = false;
        delete to_delete;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_close(s32 fd) {
    return close(fd);
}

s32 PS4_SYSV_ABI sceKernelClose(s32 fd) {
    s32 result = close(fd);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_fcntl(s32 fd, s32 cmd, s64 arg) {
    LOG_TRACE(Kernel_Fs, "fd = {}, cmd = {}, arg = {:#x}", fd, cmd, arg);

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    switch (cmd) {
    case ORBIS_KERNEL_F_DUPFD:
    case ORBIS_KERNEL_F_DUPFD_CLOEXEC: {
        if (arg < 0 || arg >= 1024) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        const bool cloexec = (cmd == ORBIS_KERNEL_F_DUPFD_CLOEXEC);
        s32 new_fd = h->DuplicateHandleFrom(fd, static_cast<s32>(arg), cloexec);
        if (new_fd < 0) {
            *__Error() = POSIX_EMFILE;
            return -1;
        }
        if (file->type == Core::FileSys::FileType::Socket) {
            Libraries::Net::KernelDuplicate(fd, new_fd);
        }
        return new_fd;
    }
    case ORBIS_KERNEL_F_DUP2FD:
    case ORBIS_KERNEL_F_DUP2FD_CLOEXEC: {
        if (arg < 0 || arg >= 1024) {
            *__Error() = POSIX_EBADF;
            return -1;
        }
        if (fd == arg) {
            return fd;
        }
        if (h->GetFile(static_cast<s32>(arg)) != nullptr) {
            posix_close(static_cast<s32>(arg));
        }
        const bool cloexec = (cmd == ORBIS_KERNEL_F_DUP2FD_CLOEXEC);
        s32 new_fd = h->DuplicateHandleTo(fd, static_cast<s32>(arg), cloexec);
        if (new_fd < 0) {
            *__Error() = POSIX_EMFILE;
            return -1;
        }
        if (file->type == Core::FileSys::FileType::Socket) {
            Libraries::Net::KernelDuplicate(fd, new_fd);
        }
        return new_fd;
    }
    case ORBIS_KERNEL_F_GETFD: {
        return h->GetFdFlags(fd);
    }
    case ORBIS_KERNEL_F_SETFD: {
        h->SetFdFlags(fd, static_cast<s32>(arg));
        return 0;
    }
    case ORBIS_KERNEL_F_GETFL: {
        if (file->type == Core::FileSys::FileType::Socket) {
            return Libraries::Net::KernelFcntl(fd, cmd, arg);
        }
        return file->m_flags.load();
    }
    case ORBIS_KERNEL_F_SETFL: {
        if (file->type == Core::FileSys::FileType::Socket) {
            return Libraries::Net::KernelFcntl(fd, cmd, arg);
        }
        constexpr s32 settable =
            ORBIS_KERNEL_O_NONBLOCK | ORBIS_KERNEL_O_APPEND | ORBIS_KERNEL_O_DIRECT;
        s32 current = file->m_flags.load();
        s32 new_flags = (current & ~settable) | (static_cast<s32>(arg) & settable);
        file->m_flags.store(new_flags);
        return 0;
    }
    case ORBIS_KERNEL_F_GETOWN: {
        return 1;
    }
    case ORBIS_KERNEL_F_SETOWN: {
        return 0;
    }
    case ORBIS_KERNEL_F_OGETLK:
    case ORBIS_KERNEL_F_GETLK:
    case ORBIS_KERNEL_F_OSETLK:
    case ORBIS_KERNEL_F_OSETLKW:
    case ORBIS_KERNEL_F_SETLK:
    case ORBIS_KERNEL_F_SETLKW: {
        if (arg == 0) {
            *__Error() = POSIX_EFAULT;
            return -1;
        }
        auto* fl = reinterpret_cast<OrbisKernelFlock*>(arg);
        if (fl->l_type != ORBIS_KERNEL_F_RDLCK && fl->l_type != ORBIS_KERNEL_F_WRLCK &&
            fl->l_type != ORBIS_KERNEL_F_UNLCK) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        const bool is_get = (cmd == ORBIS_KERNEL_F_GETLK || cmd == ORBIS_KERNEL_F_OGETLK);
        const bool is_wait = (cmd == ORBIS_KERNEL_F_SETLKW || cmd == ORBIS_KERNEL_F_OSETLKW);
        if (is_get && fl->l_type == ORBIS_KERNEL_F_UNLCK) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        if (!is_get) {
            const s32 accmode = file->m_flags.load() & ORBIS_KERNEL_O_ACCMODE;
            if (fl->l_type == ORBIS_KERNEL_F_RDLCK && accmode == ORBIS_KERNEL_O_WRONLY) {
                *__Error() = POSIX_EBADF;
                return -1;
            }
            if (fl->l_type == ORBIS_KERNEL_F_WRLCK && accmode != ORBIS_KERNEL_O_WRONLY &&
                accmode != ORBIS_KERNEL_O_RDWR) {
                *__Error() = POSIX_EBADF;
                return -1;
            }
        }
        s64 base = 0;
        switch (fl->l_whence) {
        case 0: // SEEK_SET
            base = 0;
            break;
        case 1: // SEEK_CUR
            if (file->type == Core::FileSys::FileType::Regular) {
                std::scoped_lock file_lk{file->m_mutex};
                base = file->Tell();
            }
            break;
        case 2: // SEEK_END
            if (file->type == Core::FileSys::FileType::Regular) {
                std::scoped_lock file_lk{file->m_mutex};
                base = file->GetSize();
            }
            break;
        default:
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        constexpr s64 kMaxEnd = std::numeric_limits<s64>::max();
        s64 start = 0;
        s64 end = 0;
        if (fl->l_len == 0) {
            start = base + fl->l_start;
            end = kMaxEnd;
        } else if (fl->l_len > 0) {
            start = base + fl->l_start;
            end = (start > kMaxEnd - fl->l_len) ? kMaxEnd : (start + fl->l_len);
        } else {
            end = base + fl->l_start;
            start = end + fl->l_len;
        }
        if (start < 0 || end < start) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        if (file->type != Core::FileSys::FileType::Regular) {
            if (is_get) {
                fl->l_type = ORBIS_KERNEL_F_UNLCK;
            }
            return 0;
        }

        const auto* cur_proc = Core::TryCurProc();
        const s32 owner_pid = cur_proc ? cur_proc->pid : 1;
        const FlockKey key = GetFileLockKey(file);
        auto state = GetOrCreateFlockState(key);

        std::unique_lock lk{state->mtx};
        const auto find_conflict = [&]() -> const PosixRecordLock* {
            for (const auto& r : state->record_locks) {
                if (r.pid == owner_pid || r.end <= start || r.start >= end) {
                    continue;
                }
                if (fl->l_type == ORBIS_KERNEL_F_WRLCK || r.type == ORBIS_KERNEL_F_WRLCK) {
                    return &r;
                }
            }
            return nullptr;
        };

        if (is_get) {
            if (const auto* conflict = find_conflict()) {
                fl->l_type = conflict->type;
                fl->l_whence = 0;
                fl->l_start = conflict->start;
                fl->l_len = (conflict->end == kMaxEnd) ? 0 : (conflict->end - conflict->start);
                fl->l_pid = conflict->pid;
                fl->l_sysid = 0;
            } else {
                fl->l_type = ORBIS_KERNEL_F_UNLCK;
            }
            EraseIfIdleLocked(key, state);
            return 0;
        }

        if (fl->l_type == ORBIS_KERNEL_F_UNLCK) {
            ApplyRecordLockLocked(*state, owner_pid, ORBIS_KERNEL_F_UNLCK, start, end);
            state->cv.notify_all();
            EraseIfIdleLocked(key, state);
            return 0;
        }

        if (find_conflict() != nullptr) {
            if (!is_wait) {
                *__Error() = POSIX_EAGAIN;
                return -1;
            }
            state->record_waiters++;
            while (find_conflict() != nullptr) {
                if (cur_proc && cur_proc->exited) {
                    state->record_waiters--;
                    EraseIfIdleLocked(key, state);
                    *__Error() = POSIX_EINTR;
                    return -1;
                }
                state->cv.wait_for(lk, std::chrono::milliseconds(50));
            }
            state->record_waiters--;
        }

        ApplyRecordLockLocked(*state, owner_pid, fl->l_type, start, end);
        state->cv.notify_all();
        return 0;
    }
    case ORBIS_KERNEL_F_READAHEAD:
    case ORBIS_KERNEL_F_RDAHEAD: {
        return 0;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unsupported fcntl cmd = {} on fd = {}", cmd, fd);
        *__Error() = POSIX_EINVAL;
        return -1;
    }
}

s32 PS4_SYSV_ABI sceKernelFcntl(s32 fd, s32 cmd, s64 arg) {
    s32 result = posix_fcntl(fd, cmd, arg);
    if (result < 0) {
        if (*__Error() != POSIX_EAGAIN) {
            LOG_ERROR(Kernel_Fs, "fd = {}, cmd = {}, error = {}", fd, cmd, *__Error());
        }
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_dup(s32 old_fd) {
    LOG_TRACE(Kernel_Fs, "old_fd = {}", old_fd);
    return posix_fcntl(old_fd, ORBIS_KERNEL_F_DUPFD, 0);
}

s32 PS4_SYSV_ABI posix_dup2(s32 old_fd, s32 new_fd) {
    LOG_TRACE(Kernel_Fs, "old_fd = {}, new_fd = {}", old_fd, new_fd);
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    if (h->GetFile(old_fd) == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (new_fd < 0 || new_fd >= 1024) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (old_fd == new_fd) {
        return new_fd;
    }
    return posix_fcntl(old_fd, ORBIS_KERNEL_F_DUP2FD, new_fd);
}

// With O_APPEND set, every write goes to the end of the file. Checked per write because
// fcntl(F_SETFL) can toggle it. The caller must hold file->m_mutex.
static bool SeekToEndIfAppend(Core::FileSys::File* file) {
    if ((file->m_flags.load() & ORBIS_KERNEL_O_APPEND) == 0) {
        return true;
    }
    return file->Seek(0, Common::FS::SeekOrigin::End);
}

s64 PS4_SYSV_ABI write(s32 fd, const void* buf, u64 nbytes) {
    if (nbytes > 0 && buf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->type == Core::FileSys::FileType::Socket) {
        return Libraries::Net::KernelWrite(fd, buf, nbytes);
    }
    std::scoped_lock lk{file->m_mutex};
    if (file->type == Core::FileSys::FileType::Device) {
        s64 result = file->device->write(buf, nbytes);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    } else if (file->type == Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_EISDIR;
        return -1;
    }

    if (file->IsReadOnly()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (!SeekToEndIfAppend(file)) {
        *__Error() = POSIX_EIO;
        return -1;
    }

    const s64 written = file->Write(buf, nbytes);
    if (written > 0 && (file->m_flags.load() & (ORBIS_KERNEL_O_SYNC | ORBIS_KERNEL_O_DSYNC)) != 0) {
        file->Flush();
    }
    return written;
}

s64 PS4_SYSV_ABI posix_write(s32 fd, const void* buf, u64 nbytes) {
    return write(fd, buf, nbytes);
}

s64 PS4_SYSV_ABI sceKernelWrite(s32 fd, const void* buf, u64 nbytes) {
    s64 result = write(fd, buf, nbytes);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

static thread_local std::vector<u8> file_buf{};

s64 ReadFile(Core::FileSys::File* file, void* buf, u64 nbytes) {
    if (nbytes == 0) {
        return 0;
    }

    const auto* memory = Core::Memory::Instance();
    // Invalidate up to the actual number of bytes that could be read.
    const auto remaining = file->GetSize() - file->Tell();
    memory->InvalidateMemory(reinterpret_cast<VAddr>(buf), std::min<u64>(nbytes, remaining));
    if (file_buf.capacity() < nbytes) {
        file_buf.reserve(nbytes);
    }
    s64 bytes = file->Read(file_buf.data(), nbytes);
    if (bytes < 0) {
        return bytes;
    }
    std::memcpy(buf, file_buf.data(), bytes);
    return bytes;
}

s64 PS4_SYSV_ABI readv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt) {
    if (iovcnt <= 0 || iovcnt > 1024) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (iov == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    std::scoped_lock lk{file->m_mutex};
    if (file->type == Core::FileSys::FileType::Device) {
        s64 result = file->device->readv(iov, iovcnt);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    } else if (file->type == Core::FileSys::FileType::Directory) {
        s64 result = file->directory->readv(iov, iovcnt);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }

    if (file->IsWriteOnly()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    s64 total_read = 0;
    for (s32 i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        if (iov[i].iov_base == nullptr) {
            *__Error() = POSIX_EFAULT;
            return -1;
        }
        s64 bytes = ReadFile(file, iov[i].iov_base, iov[i].iov_len);
        if (bytes < 0) {
            return total_read > 0 ? total_read : -1;
        }
        total_read += bytes;
        if (static_cast<u64>(bytes) < iov[i].iov_len) {
            break;
        }
    }
    return total_read;
}

s64 PS4_SYSV_ABI posix_readv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt) {
    return readv(fd, iov, iovcnt);
}

s64 PS4_SYSV_ABI sceKernelReadv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt) {
    s64 result = readv(fd, iov, iovcnt);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI writev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt) {
    if (iovcnt <= 0 || iovcnt > 1024) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (iov == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    std::scoped_lock lk{file->m_mutex};

    if (file->type == Core::FileSys::FileType::Device) {
        s64 result = file->device->writev(iov, iovcnt);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    } else if (file->type == Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_EISDIR;
        return -1;
    }

    if (file->IsReadOnly()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (!SeekToEndIfAppend(file)) {
        *__Error() = POSIX_EIO;
        return -1;
    }

    s64 total_written = 0;
    for (s32 i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        if (iov[i].iov_base == nullptr) {
            *__Error() = POSIX_EFAULT;
            return -1;
        }
        s64 bytes = file->Write(iov[i].iov_base, iov[i].iov_len);
        if (bytes < 0) {
            return total_written > 0 ? total_written : -1;
        }
        total_written += bytes;
        if (static_cast<u64>(bytes) < iov[i].iov_len) {
            break;
        }
    }
    if (total_written > 0 &&
        (file->m_flags.load() & (ORBIS_KERNEL_O_SYNC | ORBIS_KERNEL_O_DSYNC)) != 0) {
        file->Flush();
    }
    return total_written;
}

s64 PS4_SYSV_ABI posix_writev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt) {
    return writev(fd, iov, iovcnt);
}

s64 PS4_SYSV_ABI sceKernelWritev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt) {
    s64 result = writev(fd, iov, iovcnt);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI posix_lseek(s32 fd, s64 offset, s32 whence) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->is_pipe) {
        *__Error() = POSIX_ESPIPE;
        return -1;
    }

    std::scoped_lock lk{file->m_mutex};
    if (file->type == Core::FileSys::FileType::Device) {
        s64 result = file->device->lseek(offset, whence);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    } else if (file->type == Core::FileSys::FileType::Directory) {
        s64 result = file->directory->lseek(offset, whence);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }

    Common::FS::SeekOrigin origin{};
    if (whence == 0) {
        origin = Common::FS::SeekOrigin::SetOrigin;
    } else if (whence == 1) {
        origin = Common::FS::SeekOrigin::CurrentPosition;
    } else if (whence == 2) {
        origin = Common::FS::SeekOrigin::End;
    } else if (whence == 3 || whence == 4) {
        // SEEK_DATA / SEEK_HOLE not supported by the backend
        *__Error() = POSIX_ENOTTY;
        return -1;
    } else {
        // whence parameter is invalid
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    if (!file->Seek(offset, origin)) {
        if (errno != 0) {
            // Seek failed in platform-specific code, errno needs to be converted.
            SetPosixErrno(errno);
            return -1;
        }
        // Shouldn't be possible, but just in case.
        return -1;
    }

    s64 result = file->Tell();
    if (result < 0) {
        // Tell failed in platform-specific code, errno needs to be converted.
        SetPosixErrno(errno);
        return -1;
    }
    return result;
}

s64 PS4_SYSV_ABI sceKernelLseek(s32 fd, s64 offset, s32 whence) {
    s64 result = posix_lseek(fd, offset, whence);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI read(s32 fd, void* buf, u64 nbytes) {
    if (nbytes > 0 && buf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->type == Core::FileSys::FileType::Socket) {
        return Libraries::Net::KernelRead(fd, buf, nbytes);
    }
    if (file->type == Core::FileSys::FileType::Device) {
        auto device = file->device;
        s64 result = device->read(buf, nbytes);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }
    std::scoped_lock lk{file->m_mutex};
    if (file->type == Core::FileSys::FileType::Directory) {
        s64 result = file->directory->read(buf, nbytes);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }

    if (file->IsWriteOnly()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    return ReadFile(file, buf, nbytes);
}

s64 PS4_SYSV_ABI posix_read(s32 fd, void* buf, u64 nbytes) {
    return read(fd, buf, nbytes);
}

s64 PS4_SYSV_ABI sceKernelRead(s32 fd, void* buf, u64 nbytes) {
    s64 result = read(fd, buf, nbytes);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_mkdir(const char* path, u16 mode) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    LOG_INFO(Kernel_Fs, "path = {} mode = {:#o}", path, mode);
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    std::string sanitized_path(path);
    while (sanitized_path.length() > 1 && sanitized_path.back() == '/') {
        sanitized_path.pop_back();
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    bool ro = false;
    const auto dir_name = mnt->GetHostPath(sanitized_path, &ro);
    LOG_INFO(Kernel_Fs, "path = {} -> host = {}", path, dir_name.string());

    if (mnt->Exists(sanitized_path) || mnt->IsDirectory(sanitized_path)) {
        if (!ro && !dir_name.empty() && mnt->IsDirectory(sanitized_path)) {
            std::error_code mat_ec;
            if (!fs::exists(dir_name, mat_ec)) {
                fs::create_directories(dir_name, mat_ec);
            }
        }
        *__Error() = POSIX_EEXIST;
        return -1;
    }

    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }

    const auto parent = fs::path(sanitized_path).parent_path().generic_string();
    if (!mnt->IsDirectory(parent)) {
        *__Error() = mnt->Exists(parent) ? POSIX_ENOTDIR : POSIX_ENOENT;
        return -1;
    }

    std::error_code ec;
    if (!dir_name.empty()) {
        fs::create_directories(dir_name.parent_path(), ec);
    }
    if (dir_name.empty() || !fs::create_directory(dir_name, ec)) {
        if (ec == std::errc::no_such_file_or_directory) {
            *__Error() = POSIX_ENOENT;
            return -1;
        }
        *__Error() = (ec.value() == EACCES || ec.value() == EPERM) ? POSIX_EACCES : POSIX_EIO;
        return -1;
    }

    mnt->InvalidateCache(sanitized_path);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelMkdir(const char* path, u16 mode) {
    s32 result = posix_mkdir(path, mode);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_rmdir(const char* path) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    bool ro = false;

    std::string sanitized_path(path);
    while (sanitized_path.length() > 1 && sanitized_path.back() == '/') {
        sanitized_path.pop_back();
    }

    const auto* mount = mnt->GetMount(sanitized_path);
    if (sanitized_path == "/" || (mount && sanitized_path == mount->mount)) {
        LOG_WARNING(Kernel_Fs, "Cannot remove mount point '{}'", sanitized_path);
        *__Error() = POSIX_EBUSY;
        return -1;
    }

    const fs::path dir_name = mnt->GetHostPath(sanitized_path, &ro);
    LOG_INFO(Kernel_Fs, "path = {} -> host = {}", path, dir_name.string());

    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }

    std::error_code ec;
    if (dir_name.empty() || !fs::exists(dir_name, ec)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    if (!fs::is_directory(dir_name, ec)) {
        *__Error() = POSIX_ENOTDIR;
        return -1;
    }

    fs::remove(dir_name, ec);

    if (ec == std::errc::directory_not_empty) {
        *__Error() = POSIX_ENOTEMPTY;
        return -1;
    }
    if (ec) {
        LOG_ERROR(Kernel_Fs, "remove failed: {}", ec.message());
        *__Error() = (ec.value() == EACCES || ec.value() == EPERM) ? POSIX_EACCES : POSIX_EIO;
        return -1;
    }
    mnt->InvalidateCache(sanitized_path);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelRmdir(const char* path) {
    s32 result = posix_rmdir(path);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_access(const char* path, s32 mode) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    LOG_INFO(Kernel_Fs, "(PARTIAL) path = {}, mode = {}", path, mode);
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const bool is_root = strncmp(path, "/", 2) == 0;
    if (is_root) {
        LOG_WARNING(Kernel_Fs, "Checking accessibility of filesystem root");
        if (mode & ORBIS_KERNEL_W_OK) {
            *__Error() = POSIX_EROFS;
            return -1;
        }
        return ORBIS_OK;
    }

    const bool is_dir = mnt->IsDirectory(path);
    const bool is_file = !is_dir && mnt->Exists(path);
    if (!is_dir && !is_file) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    if (mode & ORBIS_KERNEL_W_OK) {
        bool ro = false;
        mnt->GetHostPath(path, &ro);
        if (ro) {
            *__Error() = POSIX_EROFS;
            return -1;
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_chdir(const char* path) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    LOG_DEBUG(Kernel_Fs, "path = {} denied in sandbox", path);
    *__Error() = POSIX_EPERM;
    return -1;
}

static s32 StatPath(const char* path, OrbisKernelStat* sb, bool follow_links) {
    if (path == nullptr || sb == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    LOG_DEBUG(Kernel_Fs, "(PARTIAL) path = {}", path);
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::memset(sb, 0, sizeof(OrbisKernelStat));

    if (!follow_links) {
        const auto path_name = mnt->GetHostPath(path);
        std::error_code ec;
        if (!path_name.empty() && fs::is_symlink(path_name, ec)) {
            const auto target = fs::read_symlink(path_name, ec);
            sb->st_mode = 0000777u | 0120000u;
            sb->st_ino = 1;
            sb->st_nlink = 1;
            sb->st_size = ec ? 0 : static_cast<s64>(target.native().size());
            sb->st_blksize = 4096;
            sb->st_blocks = (sb->st_size + 511) / 512;
            return ORBIS_OK;
        }
    }

    const bool is_root = strncmp(path, "/", 2) == 0;
    const auto sanitized_path = Core::FileSys::MntPoints::SanitizeGuestPath(path);
    if (sanitized_path) {
        if (const auto dev_path = ResolveVirtualDevicePath(*sanitized_path);
            dev_path && FindVirtualDeviceFactory(*dev_path)) {
            sb->st_mode = 0020666u;
            sb->st_nlink = 1;
            sb->st_blksize = 4096;
            return ORBIS_OK;
        }
    }
    const bool is_virtual_dev_dir =
        sanitized_path.has_value() && IsVirtualDeviceDir(*sanitized_path);
    if (is_root || is_virtual_dev_dir) {
        if (is_root) {
            LOG_WARNING(Kernel_Fs, "Attempting to access filesystem root");
        }
        sb->st_mode = 0000777u | 0040000u;
        sb->st_ino = 2;
        sb->st_nlink = 2;
        sb->st_size = 65536;
        sb->st_blksize = 65536;
        sb->st_blocks = 128;
        return ORBIS_OK;
    }

    if (!sanitized_path) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    Core::FileSys::FileStat fst{};
    const bool exists = mnt->Stat(*sanitized_path, fst);
    if (!exists) {
        if (mnt->HasChildMount(*sanitized_path)) {
            sb->st_mode = 0000777u | 0040000u;
            sb->st_ino = 2;
            sb->st_nlink = 2;
            sb->st_size = 65536;
            sb->st_blksize = 65536;
            sb->st_blocks = 128;
            return ORBIS_OK;
        }
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    if (fst.inode != 0) {
        sb->st_ino = fst.inode;
        sb->st_size = static_cast<s64>(fst.size);
        sb->st_mtim.tv_sec = fst.mtime_sec;
        sb->st_mtim.tv_nsec = fst.mtime_nsec;
        sb->st_atim.tv_sec = fst.atime_sec;
        sb->st_atim.tv_nsec = fst.atime_nsec;
        sb->st_ctim.tv_sec = fst.ctime_sec;
        sb->st_ctim.tv_nsec = fst.ctime_nsec;
    }

    if (fst.is_directory) {
        sb->st_mode = 0000777u | 0040000u;
        sb->st_nlink = 2;
        sb->st_size = 65536;
        sb->st_blksize = 65536;
        sb->st_blocks = 128;
    } else {
        if (fst.inode == 0) {
            *__Error() = POSIX_EIO;
            return -1;
        }
        const auto* mount = mnt->GetMount(*sanitized_path);
        const bool is_read_only = mount ? mount->read_only : false;
        sb->st_mode = (is_read_only ? 0000555u : 0000666u) | 0100000u;
        sb->st_nlink = 1;
        sb->st_blksize = is_read_only ? 65536 : 32768;
        sb->st_blocks = (sb->st_size + 511) / 512;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_stat(const char* path, OrbisKernelStat* sb) {
    return StatPath(path, sb, true);
}

s32 PS4_SYSV_ABI posix_lstat(const char* path, OrbisKernelStat* sb) {
    return StatPath(path, sb, false);
}

s64 PS4_SYSV_ABI posix_readlink(const char* path, char* buf, size_t bufsiz) {
    if (path == nullptr || buf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (bufsiz == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (std::strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto host_path = mnt->GetHostPath(std::string_view{path});

    std::error_code ec;
    const auto status = fs::symlink_status(host_path, ec);
    if (host_path.empty() || ec || !fs::exists(status)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    if (fs::is_symlink(status)) {
        const auto target = fs::read_symlink(host_path, ec).string();
        if (ec) {
            *__Error() = POSIX_EIO;
            return -1;
        }
        const size_t copy_len = std::min(bufsiz, target.size());
        std::memcpy(buf, target.data(), copy_len);
        return static_cast<s64>(copy_len);
    }

    *__Error() = POSIX_EINVAL;
    return -1;
}

s32 PS4_SYSV_ABI sceKernelStat(const char* path, OrbisKernelStat* sb) {
    s32 result = posix_stat(path, sb);
    if (result < 0) {
        if (*__Error() == POSIX_ENOENT) {
            LOG_INFO(Kernel_Fs, "no entry for {}", path);
        } else {
            LOG_ERROR(Kernel_Fs, "error = {} for {}", *__Error(), path);
        }
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI sceKernelCheckReachability(const char* path) {
    if (path == nullptr || path[0] != '/') {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }

    const std::string_view view{path};
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    auto resolve_component = [mnt](const std::string& parent_dir, std::string_view comp,
                                   bool require_dir, std::string& out_name) -> bool {
        const auto* mount = parent_dir.empty() ? nullptr : mnt->GetMount(parent_dir);
        const bool allow_ci = mount != nullptr && !mount->case_sensitive;
        auto dir = mnt->OpenDir(parent_dir.empty() ? "/" : parent_dir);
        if (!dir) {
            return false;
        }
        const std::string lower_comp = Common::ToLower(comp);
        u32 ci_count = 0;
        Core::FileSys::DirEntry ci_entry{};
        Core::FileSys::DirEntry entry{};
        while (dir->Next(entry)) {
            if (entry.name == comp) {
                if (require_dir && !entry.is_directory) {
                    return false;
                }
                out_name = entry.name;
                return true;
            }
            if (allow_ci && Common::ToLower(entry.name) == lower_comp) {
                ++ci_count;
                if (ci_count == 1) {
                    ci_entry = entry;
                }
            }
        }
        if (allow_ci && ci_count == 1 && (!require_dir || ci_entry.is_directory)) {
            out_name = ci_entry.name;
            return true;
        }
        return false;
    };

    std::string cur;
    cur.reserve(ORBIS_MAX_PATH);
    size_t pos = 0;

    while (pos < view.size()) {
        while (pos < view.size() && view[pos] == '/') {
            ++pos;
        }
        if (pos >= view.size()) {
            break;
        }
        const size_t end = view.find('/', pos);
        const bool has_slash = (end != std::string_view::npos);
        const std::string_view comp = view.substr(pos, has_slash ? end - pos : view.size() - pos);
        pos = has_slash ? end + 1 : view.size();

        if (comp == ".") {
            continue;
        }
        if (comp == "..") {
            const size_t slash = cur.rfind('/');
            cur.resize(slash == std::string::npos ? 0 : slash);
            continue;
        }
        if (comp.size() > 255 || cur.size() + 1 + comp.size() >= ORBIS_MAX_PATH) {
            return ORBIS_KERNEL_ERROR_ENOENT;
        }

        std::string resolved;
        const std::string candidate = cur + "/" + std::string(comp);
        const std::string dev_candidate =
            Core::FileSys::MntPoints::SanitizeGuestPath(candidate).value_or(candidate);
        if (has_slash) {
            if (IsVirtualDeviceDir(dev_candidate)) {
                cur = candidate;
            } else if (resolve_component(cur, comp, true, resolved)) {
                cur.push_back('/');
                cur.append(resolved);
            } else {
                return ORBIS_KERNEL_ERROR_ENOENT;
            }
        } else {
            const auto dev_path = ResolveVirtualDevicePath(dev_candidate);
            if ((dev_path &&
                 (FindVirtualDeviceFactory(*dev_path) || IsVirtualDeviceDir(dev_candidate))) ||
                resolve_component(cur, comp, false, resolved)) {
                return ORBIS_OK;
            }
            return ORBIS_KERNEL_ERROR_ENOENT;
        }
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI fstat(s32 fd, OrbisKernelStat* sb) {
    LOG_DEBUG(Kernel_Fs, "(PARTIAL) fd = {}", fd);
    if (sb == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    std::memset(sb, 0, sizeof(OrbisKernelStat));

    switch (file->type) {
    case Core::FileSys::FileType::Blockpool:
    case Core::FileSys::FileType::Device: {
        s32 result = file->device->fstat(sb);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }
    case Core::FileSys::FileType::Regular: {
        const bool is_read_only = file->handle ? file->handle->IsReadOnly() : file->IsReadOnly();
        sb->st_mode = (is_read_only ? 0000555u : 0000666u) | 0100000u;
        sb->st_nlink = 1;
        sb->st_blksize = is_read_only ? 65536 : 32768;
        Core::FileSys::FileStat fst{};
        if (file->handle) {
            file->handle->Stat(fst);
        }
        if (fst.inode == 0) {
            *__Error() = POSIX_EIO;
            return -1;
        }
        sb->st_ino = fst.inode;
        sb->st_size = static_cast<s64>(fst.size);
        sb->st_blocks = (sb->st_size + 511) / 512;
        sb->st_mtim.tv_sec = fst.mtime_sec;
        sb->st_mtim.tv_nsec = fst.mtime_nsec;
        sb->st_atim.tv_sec = fst.atime_sec;
        sb->st_atim.tv_nsec = fst.atime_nsec;
        sb->st_ctim.tv_sec = fst.ctime_sec;
        sb->st_ctim.tv_nsec = fst.ctime_nsec;
        // TODO incomplete
        break;
    }
    case Core::FileSys::FileType::Directory: {
        s32 result = file->directory->fstat(sb);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        sb->st_nlink = 2;
        return result;
    }
    case Core::FileSys::FileType::Socket: {
        if (file->is_pipe) {
            sb->st_mode = 0010000u;
            return ORBIS_OK;
        }
        return Libraries::Net::KernelFstat(fd, sb);
    }
    case Core::FileSys::FileType::Equeue: {
        const s32 result = FstatEqueue(fd, sb);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }
    default:
        UNREACHABLE_MSG("{}", u32(file->type.load()));
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_fstat(s32 fd, OrbisKernelStat* sb) {
    return fstat(fd, sb);
}

s32 PS4_SYSV_ABI sceKernelFstat(s32 fd, OrbisKernelStat* sb) {
    s32 result = fstat(fd, sb);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

static s64 PathconfInternal(s32 name) {
    switch (name) {
    case ORBIS_PC_LINK_MAX:
        return 32767;
    case ORBIS_PC_MAX_CANON:
    case ORBIS_PC_MAX_INPUT:
    case ORBIS_PC_NAME_MAX:
        return 255;
    case ORBIS_PC_PATH_MAX:
    case ORBIS_PC_SYMLINK_MAX:
        return 1024;
    case ORBIS_PC_PIPE_BUF:
        return 512;
    case ORBIS_PC_CHOWN_RESTRICTED:
    case ORBIS_PC_NO_TRUNC:
        return 1;
    case ORBIS_PC_VDISABLE:
        return 0xff;
    case ORBIS_PC_FILESIZEBITS:
        return 64;
    case ORBIS_PC_ALLOC_SIZE_MIN:
    case ORBIS_PC_REC_INCR_XFER_SIZE:
    case ORBIS_PC_REC_MAX_XFER_SIZE:
    case ORBIS_PC_REC_MIN_XFER_SIZE:
    case ORBIS_PC_REC_XFER_ALIGN:
        return 4096;
    case ORBIS_PC_MIN_HOLE_SIZE:
        return 512;
    default:
        *__Error() = POSIX_EINVAL;
        return -1;
    }
}

s64 PS4_SYSV_ABI posix_fpathconf(s32 fd, s32 name) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    return PathconfInternal(name);
}

s64 PS4_SYSV_ABI posix_pathconf(const char* path, s32 name) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->Exists(path) && !mnt->GetMount(path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    return PathconfInternal(name);
}

static s32 FillStatfs(const std::string& guest_path, OrbisKernelStatfs* buf) {
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto* mount = mnt->GetMount(guest_path);

    std::memset(buf, 0, sizeof(OrbisKernelStatfs));
    buf->f_version = 0x20030518;
    buf->f_type = 0;
    buf->f_flags = (mount && mount->read_only) ? 0x1 : 0;
    buf->f_bsize = 4096;
    buf->f_iosize = 65536;
    buf->f_blocks = 0x10000000ULL;
    buf->f_bfree = 0x8000000ULL;
    buf->f_bavail = 0x8000000LL;
    buf->f_files = 1000000ULL;
    buf->f_ffree = 500000LL;
    buf->f_namemax = 255;
    buf->f_owner = 0;
    buf->f_fsid[0] = 0x1337;
    buf->f_fsid[1] = 0x1337;

    const bool is_ext_mount = guest_path == "/mnt/ext0" || guest_path.starts_with("/mnt/ext0/") ||
                              guest_path == "/mnt/ext_tmp" ||
                              guest_path.starts_with("/mnt/ext_tmp/");
    const auto ext_paths =
        is_ext_mount ? mnt->GetExternalStoragePaths() : std::vector<std::filesystem::path>{};
    if (!ext_paths.empty()) {
        std::uintmax_t total_cap = 0;
        std::uintmax_t total_free = 0;
        std::uintmax_t total_avail = 0;
        std::error_code ec;
        for (const auto& p : ext_paths) {
            const auto si = std::filesystem::space(p, ec);
            if (!ec && si.capacity != static_cast<std::uintmax_t>(-1)) {
                total_cap += si.capacity;
                total_free += si.free;
                total_avail += si.available;
            }
        }
        if (total_cap > 0) {
            buf->f_blocks = total_cap / buf->f_bsize;
            buf->f_bfree = total_free / buf->f_bsize;
            buf->f_bavail = static_cast<s64>(total_avail / buf->f_bsize);
        }
    } else if (mount && !mount->host_path.empty()) {
        std::error_code ec;
        const auto si = std::filesystem::space(mount->host_path, ec);
        if (!ec && si.capacity != static_cast<std::uintmax_t>(-1)) {
            buf->f_blocks = si.capacity / buf->f_bsize;
            buf->f_bfree = si.free / buf->f_bsize;
            buf->f_bavail = static_cast<s64>(si.available / buf->f_bsize);
        }
    }

    buf->f_spare[9] = buf->f_bavail > 0 ? static_cast<u64>(buf->f_bavail) * buf->f_bsize : 0ULL;

    const char* fs_type =
        (guest_path.starts_with("/app0") || guest_path.starts_with("/addcont")) ? "pfs" : "ufs";
    std::strncpy(buf->f_fstypename, fs_type, sizeof(buf->f_fstypename) - 1);
    std::strncpy(buf->f_mntonname, mount ? mount->mount.c_str() : "/",
                 sizeof(buf->f_mntonname) - 1);
    std::strncpy(buf->f_mntfromname,
                 mount ? mount->host_path.generic_string().c_str() : "/dev/da0s1",
                 sizeof(buf->f_mntfromname) - 1);

    return 0;
}

s32 PS4_SYSV_ABI posix_fstatfs(s32 fd, OrbisKernelStatfs* buf) {
    if (buf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (file->type == Core::FileSys::FileType::Socket) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (const auto* proc = Core::TryCurProc();
        proc != nullptr && proc->process_type == ORBIS_KERNEL_PROCESS_TYPE_SYSTEM) {
        return FillStatfs(file->m_guest_name, buf);
    }
    *__Error() = POSIX_EPERM;
    return -1;
}

s32 PS4_SYSV_ABI posix_statfs(const char* path, OrbisKernelStatfs* buf) {
    if (buf == nullptr || path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->Exists(path) && !mnt->GetMount(path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    return FillStatfs(path, buf);
}

s32 PS4_SYSV_ABI posix_ftruncate(s32 fd, s64 length) {
    if (length < 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);

    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->type == Core::FileSys::FileType::Device) {
        s32 result = file->device->ftruncate(length);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }

    if (file->type == Core::FileSys::FileType::Directory ||
        (file->handle && file->handle->IsReadOnly())) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    if (file->m_host_name.empty()) {
        *__Error() = POSIX_EACCES;
        return -1;
    }
    auto* host = file->GetHostFile();
    if (host == nullptr) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    if (!host->SetSize(length)) {
        *__Error() = POSIX_EIO;
        return -1;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelFtruncate(s32 fd, s64 length) {
    s32 result = posix_ftruncate(fd, length);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_truncate(const char* path, s64 length) {
    if (!path) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    if (length < 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->Exists(path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    if (mnt->IsDirectory(path)) {
        *__Error() = POSIX_EISDIR;
        return -1;
    }

    bool ro = false;
    const auto host_path = mnt->GetHostPath(path, &ro);
    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    if (host_path.empty()) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    std::error_code ec;
    fs::resize_file(host_path, static_cast<u64>(length), ec);
    if (ec) {
        *__Error() = NativeToPosixErrno(ec.value());
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelTruncate(const char* path, s64 length) {
    s32 result = posix_truncate(path, length);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "path = {}, length = {}, error = {}", path ? path : "(null)", length,
                  *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_chmod(const char* path, u32 mode) {
    if (!path) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->Exists(path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    bool ro = false;
    const auto host_path = mnt->GetHostPath(path, &ro);
    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    if (host_path.empty()) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    std::error_code ec;
    const auto host_perms =
        static_cast<fs::perms>(mode & 07777) | fs::perms::owner_read | fs::perms::owner_write;
    fs::permissions(host_path, host_perms, ec);
    if (ec) {
        *__Error() = NativeToPosixErrno(ec.value());
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelChmod(const char* path, u32 mode) {
    s32 result = posix_chmod(path, mode);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "path = {}, mode = {:o}, error = {}", path ? path : "(null)", mode,
                  *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_fchmod(s32 fd, u32 mode) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->type != Core::FileSys::FileType::Regular &&
        file->type != Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto* mount = mnt->GetMount(file->m_guest_name);
    if (mount && mount->read_only) {
        *__Error() = POSIX_EROFS;
        return -1;
    }

    if (file->m_host_name.empty()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    std::error_code ec;
    const auto host_perms =
        static_cast<fs::perms>(mode & 07777) | fs::perms::owner_read | fs::perms::owner_write;
    fs::permissions(file->m_host_name, host_perms, ec);
    if (ec) {
        *__Error() = NativeToPosixErrno(ec.value());
        return -1;
    }

    return 0;
}

s32 PS4_SYSV_ABI sceKernelFchmod(s32 fd, u32 mode) {
    s32 result = posix_fchmod(fd, mode);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "fd = {}, mode = {:o}, error = {}", fd, mode, *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_utimes(const char* path, const OrbisKernelTimeval* times) {
    if (!path) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    if (times) {
        if (times[0].tv_usec < 0 || times[0].tv_usec >= 1'000'000 || times[1].tv_usec < 0 ||
            times[1].tv_usec >= 1'000'000) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->Exists(path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    bool ro = false;
    const auto host_path = mnt->GetHostPath(path, &ro);
    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    if (host_path.empty()) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

#ifdef _WIN32
    if (times) {
        struct __utimbuf64 ubuf;
        ubuf.actime = times[0].tv_sec;
        ubuf.modtime = times[1].tv_sec;
        if (_wutime64(host_path.c_str(), &ubuf) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    } else {
        if (_wutime64(host_path.c_str(), nullptr) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    }
#else
    if (times) {
        struct timeval tv[2];
        tv[0].tv_sec = static_cast<time_t>(times[0].tv_sec);
        tv[0].tv_usec = static_cast<suseconds_t>(times[0].tv_usec);
        tv[1].tv_sec = static_cast<time_t>(times[1].tv_sec);
        tv[1].tv_usec = static_cast<suseconds_t>(times[1].tv_usec);
        if (::utimes(host_path.c_str(), tv) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    } else {
        if (::utimes(host_path.c_str(), nullptr) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    }
#endif

    return 0;
}

s32 PS4_SYSV_ABI sceKernelUtimes(const char* path, const OrbisKernelTimeval* times) {
    s32 result = posix_utimes(path, times);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "path = {}, error = {}", path ? path : "(null)", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_futimes(s32 fd, const OrbisKernelTimeval* times) {
    if (times) {
        if (times[0].tv_usec < 0 || times[0].tv_usec >= 1'000'000 || times[1].tv_usec < 0 ||
            times[1].tv_usec >= 1'000'000) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->type != Core::FileSys::FileType::Regular &&
        file->type != Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto* mount = mnt->GetMount(file->m_guest_name);
    if (mount && mount->read_only) {
        *__Error() = POSIX_EROFS;
        return -1;
    }

    if (file->m_host_name.empty()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

#ifdef _WIN32
    if (times) {
        struct __utimbuf64 ubuf;
        ubuf.actime = times[0].tv_sec;
        ubuf.modtime = times[1].tv_sec;
        if (_wutime64(file->m_host_name.c_str(), &ubuf) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    } else {
        if (_wutime64(file->m_host_name.c_str(), nullptr) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    }
#else
    if (times) {
        struct timeval tv[2];
        tv[0].tv_sec = static_cast<time_t>(times[0].tv_sec);
        tv[0].tv_usec = static_cast<suseconds_t>(times[0].tv_usec);
        tv[1].tv_sec = static_cast<time_t>(times[1].tv_sec);
        tv[1].tv_usec = static_cast<suseconds_t>(times[1].tv_usec);
        if (::utimes(file->m_host_name.c_str(), tv) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    } else {
        if (::utimes(file->m_host_name.c_str(), nullptr) != 0) {
            *__Error() = NativeToPosixErrno(errno);
            return -1;
        }
    }
#endif

    return 0;
}

s32 PS4_SYSV_ABI sceKernelFutimes(s32 fd, const OrbisKernelTimeval* times) {
    s32 result = posix_futimes(fd, times);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "fd = {}, error = {}", fd, *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_rename(const char* from, const char* to) {
    if (from == nullptr || to == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (from[0] == '\0' || to[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    if (strlen(from) >= ORBIS_MAX_PATH || strlen(to) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    bool ro = false;
    const auto src_path = mnt->GetHostPath(from, &ro);
    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    std::error_code ec;
    if (!fs::exists(src_path, ec)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    const auto dst_path = mnt->GetHostPath(to, &ro);
    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    std::string dst_guest(to);
    while (dst_guest.length() > 1 && dst_guest.back() == '/') {
        dst_guest.pop_back();
    }
    const auto dst_parent = fs::path(dst_guest).parent_path().generic_string();
    if (!mnt->IsDirectory(dst_parent)) {
        *__Error() = mnt->Exists(dst_parent) ? POSIX_ENOTDIR : POSIX_ENOENT;
        return -1;
    }
    if (src_path == dst_path ||
        (fs::exists(dst_path, ec) && fs::equivalent(src_path, dst_path, ec))) {
        return ORBIS_OK;
    }
    const bool src_is_dir = fs::is_directory(src_path, ec);
    const bool dst_is_dir = fs::is_directory(dst_path, ec);

    if (src_is_dir) {
        // A directory can't be moved into itself.
        const auto rel = dst_path.lexically_relative(src_path);
        if (!rel.empty() && *rel.begin() != "..") {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
    }

    if (fs::exists(dst_path, ec)) {
        if (src_is_dir && !dst_is_dir) {
            *__Error() = POSIX_ENOTDIR;
            return -1;
        }
        if (!src_is_dir && dst_is_dir) {
            *__Error() = POSIX_EISDIR;
            return -1;
        }
        if (dst_is_dir && !fs::is_empty(dst_path, ec)) {
            *__Error() = POSIX_ENOTEMPTY;
            return -1;
        }
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto file = h->GetFile(src_path);
    Common::FS::FileAccessMode access_mode = Common::FS::FileAccessMode::ReadWrite;
    s64 file_pos = 0;
    if (file) {
        if (auto* host = file->GetHostFile()) {
            access_mode = host->GetAccessMode();
        }
        file_pos = file->Tell();
        file->handle.reset();
    }

    // Try atomic rename first
    fs::rename(src_path, dst_path, ec);
    if (ec) {
        // Fallback to copy + remove if atomic rename failed (e.g. cross-device)
        ec.clear();
        fs::copy(src_path, dst_path,
                 fs::copy_options::overwrite_existing | fs::copy_options::recursive, ec);
        if (ec) {
            *__Error() = POSIX_EIO;
            if (file) {
                file->handle = mnt->Open(std::string_view(from), access_mode);
                if (file->handle && file_pos > 0) {
                    file->Seek(file_pos);
                }
            }
            return -1;
        }
        fs::remove_all(src_path, ec);
    }

    if (file) {
        // Reopen through the mount stack at the destination guest path.
        file->handle = mnt->Open(std::string_view(to), access_mode);
        if (file->handle && file_pos > 0) {
            file->Seek(file_pos);
        }
        file->m_host_name = dst_path;
        file->m_guest_name = to;
    }

    mnt->InvalidateCache(from);
    mnt->InvalidateCache(to);

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelRename(const char* from, const char* to) {
    s32 result = posix_rename(from, to);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI posix_preadv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt, s64 offset) {
    if (offset < 0 || iovcnt <= 0 || iovcnt > 1024) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (iov == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    std::scoped_lock lk{file->m_mutex};
    if (file->type == Core::FileSys::FileType::Device) {
        s64 result = file->device->preadv(iov, iovcnt, offset);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    } else if (file->type == Core::FileSys::FileType::Directory) {
        s64 result = file->directory->preadv(iov, iovcnt, offset);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }

    if (file->IsWriteOnly()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    const s64 pos = file->Tell();
    SCOPE_EXIT {
        file->Seek(pos);
    };
    if (!file->Seek(offset)) {
        *__Error() = POSIX_EIO;
        return -1;
    }
    s64 total_read = 0;
    for (s32 i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        if (iov[i].iov_base == nullptr) {
            *__Error() = POSIX_EFAULT;
            return -1;
        }
        s64 bytes = ReadFile(file, iov[i].iov_base, iov[i].iov_len);
        if (bytes < 0) {
            return total_read > 0 ? total_read : -1;
        }
        total_read += bytes;
        if (static_cast<u64>(bytes) < iov[i].iov_len) {
            break;
        }
    }
    return total_read;
}

s64 PS4_SYSV_ABI sceKernelPreadv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt, s64 offset) {
    s64 result = posix_preadv(fd, iov, iovcnt, offset);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI posix_pread(s32 fd, void* buf, u64 nbytes, s64 offset) {
    OrbisKernelIovec iovec{buf, nbytes};
    return posix_preadv(fd, &iovec, 1, offset);
}

s64 PS4_SYSV_ABI sceKernelPread(s32 fd, void* buf, u64 nbytes, s64 offset) {
    OrbisKernelIovec iovec{buf, nbytes};
    return sceKernelPreadv(fd, &iovec, 1, offset);
}

s32 PS4_SYSV_ABI posix_fsync(s32 fd) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    std::scoped_lock lk{file->m_mutex};
    if (file->type == Core::FileSys::FileType::Device) {
        s32 result = file->device->fsync();
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }
    file->Flush();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelFsync(s32 fd) {
    s32 result = posix_fsync(fd);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_fdatasync(s32 fd) {
    return posix_fsync(fd);
}

s32 PS4_SYSV_ABI sceKernelFdatasync(s32 fd) {
    s32 result = posix_fdatasync(fd);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

void PS4_SYSV_ABI posix_sync() {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    h->FlushAll();
}

void PS4_SYSV_ABI sceKernelSync() {
    posix_sync();
}

s32 PS4_SYSV_ABI posix_flock(s32 fd, s32 operation) {
    LOG_TRACE(Kernel_Fs, "fd = {}, operation = {:#x}", fd, operation);

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (file->type == Core::FileSys::FileType::Socket) {
        *__Error() = POSIX_EOPNOTSUPP;
        return -1;
    }

    constexpr s32 valid_mask =
        ORBIS_KERNEL_LOCK_SH | ORBIS_KERNEL_LOCK_EX | ORBIS_KERNEL_LOCK_NB | ORBIS_KERNEL_LOCK_UN;
    if ((operation & ~valid_mask) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const s32 lock_op =
        operation & (ORBIS_KERNEL_LOCK_SH | ORBIS_KERNEL_LOCK_EX | ORBIS_KERNEL_LOCK_UN);
    if (lock_op != ORBIS_KERNEL_LOCK_SH && lock_op != ORBIS_KERNEL_LOCK_EX &&
        lock_op != ORBIS_KERNEL_LOCK_UN) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const bool non_blocking = (operation & ORBIS_KERNEL_LOCK_NB) != 0;
    const FlockKey key = GetFileLockKey(file);

    std::shared_ptr<FlockState> state;
    {
        std::scoped_lock lock{g_flock_map_mtx};
        auto it = g_flock_states.find(key);
        if (it == g_flock_states.end()) {
            if (lock_op == ORBIS_KERNEL_LOCK_UN) {
                return ORBIS_OK;
            }
            state = std::make_shared<FlockState>();
            g_flock_states.emplace(key, state);
        } else {
            state = it->second;
        }
    }

    std::unique_lock lock{state->mtx};
    if (!file->is_opened) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    switch (lock_op) {
    case ORBIS_KERNEL_LOCK_EX: {
        // If this descriptor already holds exclusive lock, idempotent success.
        if (state->is_exclusive && state->exclusive_owner == file) {
            return ORBIS_OK;
        }

        auto can_acquire = [&]() {
            if (!file->is_opened) {
                return true;
            }
            if (state->is_exclusive) {
                return false;
            }
            if (state->shared_holders.empty()) {
                return true;
            }
            // Allow atomic upgrade if this descriptor is the sole shared lock holder.
            if (state->shared_holders.size() == 1 && state->shared_holders.contains(file)) {
                return true;
            }
            return false;
        };

        if (!can_acquire()) {
            if (non_blocking) {
                *__Error() = POSIX_EWOULDBLOCK;
                LOG_TRACE(Kernel_Fs, "flock: fd = {} LOCK_EX would block", fd);
                return -1;
            }
            state->total_waiters++;
            state->cv.wait(lock, can_acquire);
            state->total_waiters--;
        }

        if (!file->is_opened) {
            *__Error() = POSIX_EBADF;
            return -1;
        }

        state->shared_holders.erase(file);
        state->is_exclusive = true;
        state->exclusive_owner = file;
        return ORBIS_OK;
    }

    case ORBIS_KERNEL_LOCK_SH: {
        // If this descriptor holds exclusive lock, downgrade to shared.
        if (state->is_exclusive && state->exclusive_owner == file) {
            state->is_exclusive = false;
            state->exclusive_owner = nullptr;
            state->shared_holders[file] = 1;
            state->cv.notify_all();
            return ORBIS_OK;
        }

        auto can_acquire = [&]() { return !file->is_opened || !state->is_exclusive; };

        if (!can_acquire()) {
            if (non_blocking) {
                *__Error() = POSIX_EWOULDBLOCK;
                LOG_TRACE(Kernel_Fs, "flock: fd = {} LOCK_SH would block", fd);
                return -1;
            }
            state->total_waiters++;
            state->cv.wait(lock, can_acquire);
            state->total_waiters--;
        }

        if (!file->is_opened) {
            *__Error() = POSIX_EBADF;
            return -1;
        }

        state->shared_holders[file]++;
        return ORBIS_OK;
    }

    case ORBIS_KERNEL_LOCK_UN: {
        bool changed = false;
        if (state->is_exclusive && state->exclusive_owner == file) {
            state->is_exclusive = false;
            state->exclusive_owner = nullptr;
            changed = true;
        }
        if (state->shared_holders.erase(file) > 0) {
            changed = true;
        }
        if (changed) {
            state->cv.notify_all();
        }
        EraseIfIdleLocked(key, state);
        return ORBIS_OK;
    }

    default:
        *__Error() = POSIX_EINVAL;
        return -1;
    }
}

s32 PS4_SYSV_ABI sceKernelFlock(s32 fd, s32 operation) {
    s32 result = posix_flock(fd, operation);
    if (result < 0) {
        if (*__Error() != POSIX_EWOULDBLOCK) {
            LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        }
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

static s64 GetDents(s32 fd, char* buf, u64 nbytes, s64* basep) {
    if (buf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    if (nbytes < 512) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    switch (file->type) {
    case Core::FileSys::FileType::Directory: {
        s64 result = file->directory->getdents(buf, nbytes, basep);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }
    case Core::FileSys::FileType::Device: {
        s64 result = file->device->getdents(buf, nbytes, basep);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    }
    default: {
        // Not directory or device
        *__Error() = POSIX_ENOTDIR;
        return -1;
    }
    }

    return ORBIS_OK;
}

s64 PS4_SYSV_ABI posix_getdents(s32 fd, char* buf, u64 nbytes) {
    return GetDents(fd, buf, nbytes, nullptr);
}

s64 PS4_SYSV_ABI sceKernelGetdents(s32 fd, char* buf, u64 nbytes) {
    s64 result = posix_getdents(fd, buf, nbytes);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI getdirentries(s32 fd, char* buf, u64 nbytes, s64* basep) {
    return GetDents(fd, buf, nbytes, basep);
}

s64 PS4_SYSV_ABI posix_getdirentries(s32 fd, char* buf, u64 nbytes, s64* basep) {
    return GetDents(fd, buf, nbytes, basep);
}

s64 PS4_SYSV_ABI sceKernelGetdirentries(s32 fd, char* buf, u64 nbytes, s64* basep) {
    s64 result = GetDents(fd, buf, nbytes, basep);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI posix_pwritev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt, s64 offset) {
    if (offset < 0 || iovcnt <= 0 || iovcnt > 1024) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (iov == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    std::scoped_lock lk{file->m_mutex};

    if (file->type == Core::FileSys::FileType::Device) {
        s64 result = file->device->pwritev(iov, iovcnt, offset);
        if (result < 0) {
            ErrSceToPosix(result);
            return -1;
        }
        return result;
    } else if (file->type == Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_EISDIR;
        return -1;
    }

    if (file->IsReadOnly()) {
        *__Error() = POSIX_EBADF;
        return -1;
    }

    const s64 pos = file->Tell();
    SCOPE_EXIT {
        file->Seek(pos);
    };
    // With O_APPEND the offset is ignored, as on FreeBSD.
    if (!file->Seek(offset) || !SeekToEndIfAppend(file)) {
        *__Error() = POSIX_EIO;
        return -1;
    }
    s64 total_written = 0;
    for (s32 i = 0; i < iovcnt; i++) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        if (iov[i].iov_base == nullptr) {
            *__Error() = POSIX_EFAULT;
            return -1;
        }
        s64 bytes = file->Write(iov[i].iov_base, iov[i].iov_len);
        if (bytes < 0) {
            return total_written > 0 ? total_written : -1;
        }
        total_written += bytes;
        if (static_cast<u64>(bytes) < iov[i].iov_len) {
            break;
        }
    }
    if (total_written > 0 &&
        (file->m_flags.load() & (ORBIS_KERNEL_O_SYNC | ORBIS_KERNEL_O_DSYNC)) != 0) {
        file->Flush();
    }
    return total_written;
}

s64 PS4_SYSV_ABI posix_pwrite(s32 fd, void* buf, u64 nbytes, s64 offset) {
    OrbisKernelIovec iovec{buf, nbytes};
    return posix_pwritev(fd, &iovec, 1, offset);
}

s64 PS4_SYSV_ABI sceKernelPwrite(s32 fd, void* buf, u64 nbytes, s64 offset) {
    s64 result = posix_pwrite(fd, buf, nbytes, offset);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s64 PS4_SYSV_ABI sceKernelPwritev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt, s64 offset) {
    s64 result = posix_pwritev(fd, iov, iovcnt, offset);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

s32 PS4_SYSV_ABI posix_unlink(const char* path) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();

    bool ro = false;
    const auto host_path = mnt->GetHostPath(path, &ro);
    if (host_path.empty()) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    std::error_code ec;
    const auto sym_status = fs::symlink_status(host_path, ec);
    const bool is_symlink = !ec && fs::is_symlink(sym_status);
    if (!is_symlink && !mnt->Exists(path)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }

    if (!is_symlink && fs::is_directory(host_path, ec)) {
        *__Error() = POSIX_EPERM;
        return -1;
    }

    auto* file = h->GetFile(host_path);
    if (file == nullptr) {
        std::error_code ec;
        if (!fs::remove(host_path, ec) && ec) {
            *__Error() = POSIX_ENOENT;
            return -1;
        }
    } else if (auto* host = file->GetHostFile()) {
        host->Unlink();
    }

    mnt->InvalidateCache(path);

    LOG_INFO(Kernel_Fs, "Unlinked {}", path);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelUnlink(const char* path) {
    s32 result = posix_unlink(path);
    if (result < 0) {
        LOG_ERROR(Kernel_Fs, "error = {}", *__Error());
        return ErrnoToSceKernelError(*__Error());
    }
    return result;
}

namespace {

constexpr s32 kGuestFdSetSize = 1024;

bool GuestFdIsSet(const GuestFdSet* set, s32 fd) {
    return set != nullptr && (set->bits[fd / 64] >> (fd % 64) & 1) != 0;
}

void GuestFdSetBit(GuestFdSet* set, s32 fd) {
    set->bits[fd / 64] |= 1ull << (fd % 64);
}

} // namespace

s32 PS4_SYSV_ABI posix_select(s32 nfds, GuestFdSet* readfds, GuestFdSet* writefds,
                              GuestFdSet* exceptfds, OrbisKernelTimeval* timeout) {
    LOG_DEBUG(Kernel_Fs, "nfds = {}, readfds = {}, writefds = {}, exceptfds = {}, timeout = {}",
              nfds, fmt::ptr(readfds), fmt::ptr(writefds), fmt::ptr(exceptfds), fmt::ptr(timeout));
    if (nfds < 0 || nfds > kGuestFdSetSize) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    s64 timeout_us = -1; // no limit
    if (timeout != nullptr) {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0 || timeout->tv_usec >= 1'000'000) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        timeout_us = timeout->tv_sec > (INT64_MAX / 1'000'000 - 1)
                         ? INT64_MAX
                         : timeout->tv_sec * 1'000'000 + timeout->tv_usec;
    }

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    GuestFdSet read_ready{}, write_ready{}, except_ready{};
    s32 ready = 0;
    std::vector<Core::Net::SelectEntry> sockets;
    for (s32 i = 0; i < nfds; ++i) {
        const bool want_read = GuestFdIsSet(readfds, i);
        const bool want_write = GuestFdIsSet(writefds, i);
        const bool want_except = GuestFdIsSet(exceptfds, i);
        if (!want_read && !want_write && !want_except) {
            continue;
        }
        auto* file = h->GetFile(i);
        if (!file || !file->is_opened ||
            (file->type == Core::FileSys::FileType::Regular && !file->IsBackendOpen())) {
            LOG_ERROR(Kernel_Fs, "posix_select: fd {} is null, closed or invalid", i);
            *__Error() = POSIX_EBADF;
            return -1;
        }
        if (file->type == Core::FileSys::FileType::Socket) {
            const u32 interest =
                (want_read ? Core::Net::Host::EvIn : 0u) |
                ((want_write && !file->is_pipe_read) ? Core::Net::Host::EvOut : 0u) |
                (want_except ? (Core::Net::Host::EvErr | Core::Net::Host::EvHup) : 0u);
            if (interest != 0) {
                sockets.push_back({i, interest, 0});
            }
            continue;
        }
        const bool read_ready_now = file->type != Core::FileSys::FileType::Device ||
                                    (file->device && file->device->IsReadReady());
        if (want_read && read_ready_now) {
            GuestFdSetBit(&read_ready, i);
            ++ready;
        }
        if (want_write) {
            GuestFdSetBit(&write_ready, i);
            ++ready;
        }
    }

    if (ready > 0) {
        timeout_us = 0;
    }
    if (!sockets.empty()) {
        const s64 n = Libraries::Net::KernelSelect(sockets, timeout_us);
        if (n < 0) {
            return -1; // errno set
        }
        ready += static_cast<s32>(n);
    } else if (ready == 0 && timeout_us != 0) {
        ScopedSafeSuspend safe_suspend;
        if (timeout_us > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds{timeout_us});
        } else {
            // timeout_us < 0 with no sockets to poll. Yield briefly to prevent thread deadlock
            // and starvation while maintaining heartbeats for watchdog threads.
            std::this_thread::sleep_for(std::chrono::milliseconds{10});
        }
    }

    for (const auto& e : sockets) {
        if (e.ready & Core::Net::Host::EvIn) {
            GuestFdSetBit(&read_ready, e.id);
        }
        if (e.ready & Core::Net::Host::EvOut) {
            GuestFdSetBit(&write_ready, e.id);
        }
        if (e.ready & (Core::Net::Host::EvErr | Core::Net::Host::EvHup)) {
            GuestFdSetBit(&except_ready, e.id);
        }
    }
    if (readfds) {
        *readfds = read_ready;
    }
    if (writefds) {
        *writefds = write_ready;
    }
    if (exceptfds) {
        *exceptfds = except_ready;
    }
    return ready;
}

s32 PS4_SYSV_ABI posix_pselect(s32 nfds, void* readfds, void* writefds, void* exceptfds,
                               const OrbisKernelTimespec* timeout, const Sigset* sigmask) {
    LOG_DEBUG(Kernel_Fs,
              "nfds = {}, readfds = {}, writefds = {}, exceptfds = {}, timeout = {}, sigmask = {}",
              nfds, readfds, writefds, exceptfds, fmt::ptr(timeout), fmt::ptr(sigmask));
    OrbisKernelTimeval tv{};
    OrbisKernelTimeval* tv_ptr = nullptr;
    if (timeout != nullptr) {
        tv.tv_sec = timeout->tv_sec;
        tv.tv_usec = timeout->tv_nsec / 1'000;
        tv_ptr = &tv;
    }

    Sigset saved_mask{};
    const bool restore_mask =
        sigmask != nullptr && posix_pthread_sigmask(POSIX_SIG_SETMASK, sigmask, &saved_mask) == 0;
    SCOPE_EXIT {
        if (restore_mask) {
            const s32 saved_errno = *__Error();
            posix_pthread_sigmask(POSIX_SIG_SETMASK, &saved_mask, nullptr);
            *__Error() = saved_errno;
        }
    };

    return posix_select(nfds, static_cast<GuestFdSet*>(readfds), static_cast<GuestFdSet*>(writefds),
                        static_cast<GuestFdSet*>(exceptfds), tv_ptr);
}

s32 PS4_SYSV_ABI posix_poll(OrbisPollFd* fds, u32 nfds, s32 timeout_ms) {
    LOG_DEBUG(Kernel_Fs, "fds = {}, nfds = {}, timeout_ms = {}", fmt::ptr(fds), nfds, timeout_ms);
    if (nfds > 0 && fds == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (timeout_ms < -1) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    constexpr s16 ORBIS_POLLIN = 0x0001;
    constexpr s16 ORBIS_POLLPRI = 0x0002;
    constexpr s16 ORBIS_POLLOUT = 0x0004;
    constexpr s16 ORBIS_POLLERR = 0x0008;
    constexpr s16 ORBIS_POLLHUP = 0x0010;
    constexpr s16 ORBIS_POLLNVAL = 0x0020;
    constexpr s16 ORBIS_POLLRDNORM = 0x0040;
    constexpr s16 ORBIS_POLLRDBAND = 0x0080;
    constexpr s16 ORBIS_POLLWRBAND = 0x0100;

    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    s32 ready = 0;
    std::vector<Core::Net::SelectEntry> sockets;
    std::vector<std::pair<u32, size_t>> socket_slots;

    for (u32 i = 0; i < nfds; ++i) {
        fds[i].revents = 0;
        const s32 fd = fds[i].fd;
        if (fd < 0) {
            continue;
        }
        auto* file = h->GetFile(fd);
        if (!file || !file->is_opened ||
            (file->type == Core::FileSys::FileType::Regular && !file->IsBackendOpen())) {
            fds[i].revents = ORBIS_POLLNVAL;
            ++ready;
            continue;
        }
        const s16 ev = fds[i].events;
        if (file->type == Core::FileSys::FileType::Socket) {
            constexpr s16 in_mask = ORBIS_POLLIN | ORBIS_POLLRDNORM;
            constexpr s16 out_mask = ORBIS_POLLOUT | ORBIS_POLLWRBAND;
            const u32 interest =
                ((ev & in_mask) != 0 ? Core::Net::Host::EvIn : 0u) |
                ((ev & out_mask) != 0 && !file->is_pipe_read ? Core::Net::Host::EvOut : 0u) |
                Core::Net::Host::EvErr | Core::Net::Host::EvHup;
            size_t slot = 0;
            while (slot < sockets.size() && sockets[slot].id != fd) {
                ++slot;
            }
            if (slot == sockets.size()) {
                sockets.push_back({fd, interest, 0});
            } else {
                sockets[slot].interest |= interest;
            }
            socket_slots.emplace_back(i, slot);
            continue;
        }
        s16 allowed = ORBIS_POLLOUT;
        if (file->type != Core::FileSys::FileType::Device ||
            (file->device && file->device->IsReadReady())) {
            allowed |= ORBIS_POLLIN | ORBIS_POLLRDNORM;
        }
        const s16 rev = static_cast<s16>(ev & allowed);
        if (rev != 0) {
            fds[i].revents = rev;
            ++ready;
        }
    }

    s64 timeout_us = timeout_ms < 0 ? -1 : static_cast<s64>(timeout_ms) * 1'000;
    if (ready > 0) {
        timeout_us = 0;
    }
    if (!sockets.empty()) {
        if (Libraries::Net::KernelSelect(sockets, timeout_us) < 0) {
            return -1;
        }
        for (const auto& [poll_idx, slot] : socket_slots) {
            const auto& entry = sockets[slot];
            const s16 ev = fds[poll_idx].events;
            s16 rev = 0;
            if (entry.ready & Core::Net::Host::EvIn) {
                rev |= static_cast<s16>(ev & (ORBIS_POLLIN | ORBIS_POLLRDNORM));
            }
            if (entry.ready & Core::Net::Host::EvOut) {
                rev |= static_cast<s16>(ev & (ORBIS_POLLOUT | ORBIS_POLLWRBAND));
            }
            if (entry.ready & Core::Net::Host::EvErr) {
                rev |= ORBIS_POLLERR;
            }
            if (entry.ready & Core::Net::Host::EvHup) {
                rev |= ORBIS_POLLHUP;
                rev &= ~ORBIS_POLLOUT;
            }
            if (rev != 0) {
                fds[poll_idx].revents = rev;
                ++ready;
            }
        }
    } else if (ready == 0 && timeout_ms != 0) {
        {
            ScopedSafeSuspend safe_suspend;
            if (timeout_ms > 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds{timeout_ms});
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds{10});
            }
        }
        PthreadTestCancel();
    }

    return ready;
}

s32 PS4_SYSV_ABI posix_nmount(const OrbisKernelIovec* iov, u32 iovcnt, s32 flags) {
    Core::FileSys::ClearVirtualPkgVerifyAllowance();
    if (iov == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (iovcnt == 0 || (iovcnt % 2) != 0 || iovcnt > 256) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto read_iov_string = [](const OrbisKernelIovec& entry,
                              bool required) -> std::optional<std::string_view> {
        if (entry.iov_base == nullptr) {
            return required ? std::nullopt : std::optional<std::string_view>{std::string_view{}};
        }
        const char* str = static_cast<const char*>(entry.iov_base);
        const size_t len = strnlen(str, entry.iov_len);
        return std::string_view{str, len};
    };

    std::string_view fstype;
    std::string_view fspath;
    std::string_view target;
    std::string_view from;
    constexpr s32 ORBIS_MNT_RDONLY = 0x1;
    bool read_only = (flags & ORBIS_MNT_RDONLY) != 0;

    for (u32 i = 0; i < iovcnt; i += 2) {
        const auto key = read_iov_string(iov[i], true);
        if (!key || key->empty()) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        const auto val = read_iov_string(iov[i + 1], false);
        if (!val) {
            *__Error() = POSIX_EFAULT;
            return -1;
        }
        if (*key == "fstype") {
            fstype = *val;
        } else if (*key == "fspath") {
            fspath = *val;
        } else if (*key == "target") {
            target = *val;
        } else if (*key == "from") {
            from = *val;
        } else if (*key == "ro") {
            read_only = true;
        }
    }

    const auto sanitized_fspath = Core::FileSys::MntPoints::SanitizeGuestPath(fspath);
    if (!sanitized_fspath || sanitized_fspath->empty()) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto host_fspath = mnt->GetHostPath(*sanitized_fspath);
    std::error_code ec;
    if (host_fspath.empty() || !fs::is_directory(host_fspath, ec)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    const std::string_view src = !target.empty() ? target : from;
    if (fstype == "devfs" || src == "/dev") {
        std::scoped_lock lock{g_devfs_mounts_mtx};
        if (std::ranges::find(g_devfs_mounts, *sanitized_fspath) == g_devfs_mounts.end()) {
            g_devfs_mounts.push_back(*sanitized_fspath);
        }
        LOG_INFO(Kernel_Fs, "Mounted devfs at {}", *sanitized_fspath);
        return ORBIS_OK;
    }

    if (src.empty()) {
        if (fstype == "tmpfs" || fstype.empty()) {
            mnt->Mount(host_fspath, *sanitized_fspath, read_only);
            return ORBIS_OK;
        }
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    if (fstype == "ufs" && src == "/dev/es0.crypt" && !mnt->GetExternalStoragePaths().empty()) {
        if (*sanitized_fspath == "/mnt/ext0") {
            LOG_INFO(Kernel_Fs, "nmount(ufs) /dev/es0.crypt -> /mnt/ext0");
            return ORBIS_OK;
        }
        const auto ext0_host = mnt->GetHostPath("/mnt/ext0");
        if (!ext0_host.empty() && fs::is_directory(ext0_host, ec)) {
            mnt->Mount(ext0_host, *sanitized_fspath, read_only);
            LOG_INFO(Kernel_Fs, "nmount(ufs) /dev/es0.crypt -> {} (ro={})", *sanitized_fspath,
                     read_only);
            return ORBIS_OK;
        }
    }

    const auto sanitized_src = Core::FileSys::MntPoints::SanitizeGuestPath(src);
    if (!sanitized_src || sanitized_src->empty()) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const auto host_src = mnt->GetHostPath(*sanitized_src);
    if (host_src.empty() || !fs::is_directory(host_src, ec)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    mnt->Mount(host_src, *sanitized_fspath, read_only);
    mnt->MirrorChildMounts(*sanitized_src, *sanitized_fspath, read_only);
    LOG_INFO(Kernel_Fs, "nmount({}) {} -> {} (ro={})", fstype, *sanitized_src, *sanitized_fspath,
             read_only);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_unmount(const char* dir, s32 flags) {
    if (dir == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (dir[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    if (strlen(dir) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    const auto sanitized = Core::FileSys::MntPoints::SanitizeGuestPath(dir);
    if (!sanitized || sanitized->empty()) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    {
        std::scoped_lock lock{g_devfs_mounts_mtx};
        const auto erased = std::erase(g_devfs_mounts, *sanitized);
        if (erased > 0) {
            LOG_INFO(Kernel_Fs, "Unmounted devfs at {} (flags={:#x})", *sanitized, flags);
            return ORBIS_OK;
        }
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto* mount = mnt->GetMount(*sanitized);
    if (mount == nullptr || mount->mount != *sanitized) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    mnt->UnmountSubtree(*sanitized);
    LOG_INFO(Kernel_Fs, "Unmounted {} (flags={:#x})", *sanitized, flags);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_symlink(const char* name1, const char* name2) {
    if (name1 == nullptr || name2 == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (name1[0] == '\0' || name2[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    if (strlen(name1) >= ORBIS_MAX_PATH || strlen(name2) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }

    const auto sanitized_link = Core::FileSys::MntPoints::SanitizeGuestPath(name2);
    if (!sanitized_link || sanitized_link->empty()) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    bool ro = false;
    const auto host_link = mnt->GetHostPath(*sanitized_link, &ro);
    if (ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    if (host_link.empty()) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    std::error_code ec;
    const auto status = fs::symlink_status(host_link, ec);
    if ((!ec && fs::exists(status)) || mnt->Exists(*sanitized_link) ||
        mnt->IsDirectory(*sanitized_link)) {
        *__Error() = POSIX_EEXIST;
        return -1;
    }

    const auto parent = fs::path(*sanitized_link).parent_path().generic_string();
    if (!mnt->IsDirectory(parent)) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }

    fs::create_symlink(fs::path{name1}, host_link, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            *__Error() = POSIX_ENOENT;
        } else if (ec == std::errc::file_exists) {
            *__Error() = POSIX_EEXIST;
        } else {
            *__Error() = (ec.value() == EACCES || ec.value() == EPERM) ? POSIX_EACCES : POSIX_EIO;
        }
        return -1;
    }

    mnt->InvalidateCache(*sanitized_link);
    LOG_INFO(Kernel_Fs, "Symlink {} -> {}", *sanitized_link, name1);
    return ORBIS_OK;
}

static bool ResolveWritableGuestTarget(const char* path, std::filesystem::path& out_host_path,
                                       bool follow_links) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return false;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return false;
    }
    if (std::strlen(path) >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return false;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    bool ro = false;
    const auto host_path = mnt->GetHostPath(path, &ro);
    if (host_path.empty()) {
        *__Error() = POSIX_ENOENT;
        return false;
    }
    std::error_code ec;
    const auto status =
        follow_links ? fs::status(host_path, ec) : fs::symlink_status(host_path, ec);
    if (ec || !fs::exists(status)) {
        if (!mnt->Exists(path)) {
            *__Error() = POSIX_ENOENT;
            return false;
        }
    }
    if (ro) {
        *__Error() = POSIX_EROFS;
        return false;
    }
    out_host_path = host_path;
    return true;
}

s32 PS4_SYSV_ABI posix_mount(const char* type, const char* dir, s32 flags, void* data) {
    if (type == nullptr || dir == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    std::array<OrbisKernelIovec, 6> iov{{
        {const_cast<char*>("fstype"), sizeof("fstype")},
        {const_cast<char*>(type), std::strlen(type) + 1},
        {const_cast<char*>("fspath"), sizeof("fspath")},
        {const_cast<char*>(dir), std::strlen(dir) + 1},
    }};
    u32 count = 4;
    if (data != nullptr) {
        const char* src = nullptr;
        std::memcpy(&src, data, sizeof(src));
        if (src != nullptr && src[0] != '\0') {
            iov[4] = {const_cast<char*>("target"), sizeof("target")};
            iov[5] = {const_cast<char*>(src), std::strlen(src) + 1};
            count = 6;
        }
    }
    return posix_nmount(iov.data(), count, flags);
}

s32 PS4_SYSV_ABI posix_symlinkat(const char* name1, s32 fd, const char* name2) {
    std::string resolved;
    if (!ResolveAtPath(fd, name2, resolved)) {
        return -1;
    }
    return posix_symlink(name1, resolved.c_str());
}

s32 PS4_SYSV_ABI posix_linkat(s32 fd1, const char* name1, s32 fd2, const char* name2, s32 flag) {
    if ((flag & ~ORBIS_AT_SYMLINK_FOLLOW) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::string src_guest;
    if (!ResolveAtPath(fd1, name1, src_guest)) {
        return -1;
    }
    std::string dst_guest;
    if (!ResolveAtPath(fd2, name2, dst_guest)) {
        return -1;
    }
    if (src_guest.size() >= ORBIS_MAX_PATH || dst_guest.size() >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    const auto sanitized_dst = Core::FileSys::MntPoints::SanitizeGuestPath(dst_guest);
    if (!sanitized_dst || sanitized_dst->empty()) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    std::filesystem::path host_src;
    if (!ResolveWritableGuestTarget(src_guest.c_str(), host_src,
                                    (flag & ORBIS_AT_SYMLINK_FOLLOW) != 0)) {
        if (*__Error() != POSIX_EROFS) {
            return -1;
        }
        host_src = mnt->GetHostPath(src_guest);
    }
    bool dst_ro = false;
    const auto host_dst = mnt->GetHostPath(*sanitized_dst, &dst_ro);
    if (dst_ro) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    if (host_dst.empty()) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    std::error_code ec;
    if (fs::exists(fs::symlink_status(host_dst, ec))) {
        *__Error() = POSIX_EEXIST;
        return -1;
    }
    if (fs::is_directory(host_src, ec)) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    fs::create_hard_link(host_src, host_dst, ec);
    if (ec) {
        *__Error() = NativeToPosixErrno(ec.value());
        return -1;
    }
    mnt->InvalidateCache(*sanitized_dst);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_link(const char* name1, const char* name2) {
    return posix_linkat(ORBIS_AT_FDCWD, name1, ORBIS_AT_FDCWD, name2, 0);
}

s32 PS4_SYSV_ABI posix_fchdir(s32 fd) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (file->type != Core::FileSys::FileType::Directory) {
        *__Error() = POSIX_ENOTDIR;
        return -1;
    }
    if (auto* proc = Core::TryCurProc()) {
        proc->cwd = file->m_guest_name.empty() ? "/" : file->m_guest_name;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_getcwd(char* buf, u32 buflen) {
    if (buf == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (buflen < 2) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const auto* proc = Core::TryCurProc();
    const std::string& cwd = proc != nullptr && !proc->cwd.empty() ? proc->cwd : std::string{"/"};
    if (cwd.size() + 1 > buflen) {
        *__Error() = POSIX_ERANGE;
        return -1;
    }
    std::memcpy(buf, cwd.data(), cwd.size() + 1);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_umask(s32 newmask) {
    auto* proc = Core::TryCurProc();
    const s32 prev = proc != nullptr ? static_cast<s32>(proc->umask) : 022;
    if (proc != nullptr) {
        proc->umask = static_cast<u32>(newmask) & 07777U;
    }
    return prev;
}

s32 PS4_SYSV_ABI posix_chroot(const char* path) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    const auto* proc = Core::TryCurProc();
    if (proc == nullptr || proc->process_type != ORBIS_KERNEL_PROCESS_TYPE_SYSTEM) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (!mnt->IsDirectory(path)) {
        *__Error() = mnt->Exists(path) ? POSIX_ENOTDIR : POSIX_ENOENT;
        return -1;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_revoke(const char* path) {
    if (path == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (path[0] == '\0') {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    const auto sanitized = Core::FileSys::MntPoints::SanitizeGuestPath(path);
    if (sanitized && ResolveVirtualDevicePath(*sanitized) &&
        FindVirtualDeviceFactory(*ResolveVirtualDevicePath(*sanitized))) {
        return ORBIS_OK;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    *__Error() = mnt->Exists(path) ? POSIX_EINVAL : POSIX_ENOENT;
    return -1;
}

s32 PS4_SYSV_ABI posix_fchown(s32 fd, u32, u32) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    if (h->GetFile(fd) == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_lchown(const char* path, u32, u32) {
    std::filesystem::path host_path;
    return ResolveWritableGuestTarget(path, host_path, false) ? ORBIS_OK : -1;
}

s32 PS4_SYSV_ABI posix_fchownat(s32 fd, const char* path, u32 uid, u32 gid, s32 flag) {
    if ((flag & ~ORBIS_AT_SYMLINK_NOFOLLOW) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    std::filesystem::path host_path;
    return ResolveWritableGuestTarget(resolved.c_str(), host_path,
                                      (flag & ORBIS_AT_SYMLINK_NOFOLLOW) == 0)
               ? ORBIS_OK
               : -1;
}

s32 PS4_SYSV_ABI posix_lchmod(const char* path, u32 mode) {
    std::filesystem::path host_path;
    if (!ResolveWritableGuestTarget(path, host_path, false)) {
        return -1;
    }
    std::error_code ec;
    const auto host_perms =
        static_cast<fs::perms>(mode & 07777) | fs::perms::owner_read | fs::perms::owner_write;
    fs::permissions(host_path, host_perms, fs::perm_options::replace | fs::perm_options::nofollow,
                    ec);
    if (ec) {
        *__Error() = NativeToPosixErrno(ec.value());
        return -1;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_fchmodat(s32 fd, const char* path, u32 mode, s32 flag) {
    if ((flag & ~ORBIS_AT_SYMLINK_NOFOLLOW) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    return (flag & ORBIS_AT_SYMLINK_NOFOLLOW) != 0 ? posix_lchmod(resolved.c_str(), mode)
                                                   : posix_chmod(resolved.c_str(), mode);
}

s32 PS4_SYSV_ABI posix_chflags(const char* path, u64) {
    std::filesystem::path host_path;
    return ResolveWritableGuestTarget(path, host_path, true) ? ORBIS_OK : -1;
}

s32 PS4_SYSV_ABI posix_fchflags(s32 fd, u64) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (const auto* mount = mnt->GetMount(file->m_guest_name); mount && mount->read_only) {
        *__Error() = POSIX_EROFS;
        return -1;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_lchflags(const char* path, u64) {
    std::filesystem::path host_path;
    return ResolveWritableGuestTarget(path, host_path, false) ? ORBIS_OK : -1;
}

s32 PS4_SYSV_ABI posix_lutimes(const char* path, const OrbisKernelTimeval* times) {
    std::filesystem::path host_path;
    if (!ResolveWritableGuestTarget(path, host_path, false)) {
        return -1;
    }
    if (times != nullptr && (times[0].tv_usec < 0 || times[0].tv_usec >= 1'000'000 ||
                             times[1].tv_usec < 0 || times[1].tv_usec >= 1'000'000)) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::error_code ec;
    if (fs::is_symlink(fs::symlink_status(host_path, ec))) {
        return ORBIS_OK;
    }
    return posix_utimes(path, times);
}

s32 PS4_SYSV_ABI posix_futimesat(s32 fd, const char* path, const OrbisKernelTimeval* times) {
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    return posix_utimes(resolved.c_str(), times);
}

s32 PS4_SYSV_ABI posix_fstatat(s32 fd, const char* path, OrbisKernelStat* sb, s32 flag) {
    if ((flag & ~ORBIS_AT_SYMLINK_NOFOLLOW) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    return StatPath(resolved.c_str(), sb, (flag & ORBIS_AT_SYMLINK_NOFOLLOW) == 0);
}

s32 PS4_SYSV_ABI posix_mkdirat(s32 fd, const char* path, u16 mode) {
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    return posix_mkdir(resolved.c_str(), mode);
}

s32 PS4_SYSV_ABI posix_mkfifoat(s32 fd, const char* path, u16 mode) {
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (mnt->Exists(resolved)) {
        *__Error() = POSIX_EEXIST;
        return -1;
    }
    bool ro = false;
    mnt->GetHostPath(resolved, &ro);
    *__Error() = ro ? POSIX_EROFS : POSIX_EPERM;
    return -1;
}

s32 PS4_SYSV_ABI posix_mkfifo(const char* path, u16 mode) {
    return posix_mkfifoat(ORBIS_AT_FDCWD, path, mode);
}

s32 PS4_SYSV_ABI posix_mknodat(s32 fd, const char* path, u16 mode, u32 dev) {
    constexpr u16 ORBIS_S_IFMT = 0170000;
    constexpr u16 ORBIS_S_IFIFO = 0010000;
    if ((mode & ORBIS_S_IFMT) == ORBIS_S_IFIFO && dev == 0) {
        return posix_mkfifoat(fd, path, mode);
    }
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    *__Error() = POSIX_EPERM;
    return -1;
}

s32 PS4_SYSV_ABI posix_mknod(const char* path, u16 mode, u32 dev) {
    return posix_mknodat(ORBIS_AT_FDCWD, path, mode, dev);
}

s32 PS4_SYSV_ABI posix_renameat(s32 oldfd, const char* old_path, s32 newfd, const char* new_path) {
    std::string src;
    if (!ResolveAtPath(oldfd, old_path, src)) {
        return -1;
    }
    std::string dst;
    if (!ResolveAtPath(newfd, new_path, dst)) {
        return -1;
    }
    return posix_rename(src.c_str(), dst.c_str());
}

s32 PS4_SYSV_ABI posix_unlinkat(s32 fd, const char* path, s32 flag) {
    if ((flag & ~ORBIS_AT_REMOVEDIR) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::string resolved;
    if (!ResolveAtPath(fd, path, resolved)) {
        return -1;
    }
    return (flag & ORBIS_AT_REMOVEDIR) != 0 ? posix_rmdir(resolved.c_str())
                                            : posix_unlink(resolved.c_str());
}

s32 PS4_SYSV_ABI posix_getfsstat(OrbisKernelStatfs* buf, s64 bufsize, s32) {
    const auto* proc = Core::TryCurProc();
    if (proc == nullptr || proc->process_type != ORBIS_KERNEL_PROCESS_TYPE_SYSTEM) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto mounts = mnt->GetAllMounts();
    if (buf == nullptr || bufsize == 0) {
        return static_cast<s32>(mounts.size());
    }
    if (bufsize < 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const u64 max_count = static_cast<u64>(bufsize) / sizeof(OrbisKernelStatfs);
    s32 count = 0;
    for (const auto& mp : mounts) {
        if (static_cast<u64>(count) >= max_count) {
            break;
        }
        if (FillStatfs(mp.mount, &buf[count]) == 0) {
            ++count;
        }
    }
    return count;
}

s32 PS4_SYSV_ABI posix_sendfile(s32 fd, s32 s, s64 offset, u64 nbytes, const void* hdtr,
                                s64* sbytes, s32) {
    if (offset < 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    struct GuestSfHdtr {
        const OrbisKernelIovec* headers;
        s32 hdr_cnt;
        const OrbisKernelIovec* trailers;
        s32 trl_cnt;
    };
    auto send_iovs = [s](const OrbisKernelIovec* iov, s32 cnt, s64& sent_total) -> bool {
        if (cnt > 0 && iov == nullptr) {
            *__Error() = POSIX_EFAULT;
            return false;
        }
        for (s32 i = 0; i < cnt; ++i) {
            if (iov[i].iov_len == 0) {
                continue;
            }
            if (iov[i].iov_base == nullptr) {
                *__Error() = POSIX_EFAULT;
                return false;
            }
            const s32 w = Libraries::Net::sys_send(s, iov[i].iov_base, iov[i].iov_len, 0);
            if (w < 0) {
                return false;
            }
            sent_total += w;
        }
        return true;
    };
    GuestSfHdtr sf{};
    if (hdtr != nullptr) {
        std::memcpy(&sf, hdtr, sizeof(sf));
    }
    s64 total = 0;
    if (hdtr != nullptr && !send_iovs(sf.headers, sf.hdr_cnt, total)) {
        if (sbytes != nullptr) {
            *sbytes = total;
        }
        return -1;
    }
    std::array<u8, 65536> buf;
    u64 remaining = nbytes;
    s64 cur_off = offset;
    while (nbytes == 0 || remaining > 0) {
        const u64 to_read = nbytes == 0 ? buf.size() : std::min<u64>(remaining, buf.size());
        const s64 r = posix_pread(fd, buf.data(), to_read, cur_off);
        if (r < 0) {
            if (sbytes != nullptr) {
                *sbytes = total;
            }
            return -1;
        }
        if (r == 0) {
            break;
        }
        s64 off_in_buf = 0;
        while (off_in_buf < r) {
            const s32 w = Libraries::Net::sys_send(s, buf.data() + off_in_buf,
                                                   static_cast<u64>(r - off_in_buf), 0);
            if (w < 0) {
                if (sbytes != nullptr) {
                    *sbytes = total;
                }
                return -1;
            }
            off_in_buf += w;
            total += w;
        }
        cur_off += r;
        if (nbytes != 0) {
            remaining -= static_cast<u64>(r);
        }
    }
    if (hdtr != nullptr && !send_iovs(sf.trailers, sf.trl_cnt, total)) {
        if (sbytes != nullptr) {
            *sbytes = total;
        }
        return -1;
    }
    if (sbytes != nullptr) {
        *sbytes = total;
    }
    return ORBIS_OK;
}

void WakeProcessFiles(s32 pid) {
    auto* handle_table = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    for (const int fd : handle_table->GetHandlesByPid(pid)) {
        auto* file = handle_table->GetFile(fd);
        if (file != nullptr && file->type == Core::FileSys::FileType::Socket) {
            Libraries::Net::KernelAbort(fd);
        }
    }
}

void CloseOnExecFiles(s32 pid) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    for (const int fd : h->GetCloseOnExecHandlesByPid(pid)) {
        close(fd);
    }
}

void CleanupProcessFiles(s32 pid) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    for (const int fd : h->GetHandlesByPid(pid)) {
        close(fd);
    }
}

void RegisterFileSystem(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&open>("6c3rCVE-fTU");
    lib.Export<&posix_open>("wuCroIGjt2g");
    lib.Export<&sceKernelOpen>("1G3lF1Gg1k8");
    lib.Export<&close>("NNtFaKJbPt0");
    lib.Export<&posix_close>("bY-PO6JhzhQ");
    lib.Export<&sceKernelClose>("UK2Tl2DWUns");
    lib.Export<&write>("FxVZqBAA7ks");
    lib.Export<&posix_write>("FN4gaPmuFV8");
    lib.Export<&sceKernelWrite>("4wSze92BhLI");
    lib.Export<&readv>("+WRlkKjZvag");
    lib.Export<&readv>("I7ImcLds-uU");
    lib.Export<&sceKernelReadv>("QqxBetgJH+g");
    lib.Export<&writev>("YSHRBRLn2pI");
    lib.Export<&writev>("Z2aKdxzS4KE");
    lib.Export<&sceKernelWritev>("kAt6VDbHmro");
    lib.Export<&posix_lseek>("Oy6IpwgtYOk");
    lib.Export<&sceKernelLseek>("oib76F-12fk");
    lib.Export<&read>("DRuBt2pvICk");
    lib.Export<&posix_read>("AqBioC2vF3I");
    lib.Export<&sceKernelRead>("Cg4srZ6TKbU");
    lib.Export<&posix_mkdir>("JGMio+21L4c");
    lib.Export<&sceKernelMkdir>("1-LFLmRFxxM");
    lib.Export<&posix_rmdir>("c7ZnT7V1B98");
    lib.Export<&sceKernelRmdir>("naInUjYt3so");
    lib.Export<&posix_access>("8vE6Z6VEYyk");
    lib.Export<&posix_chdir>("6mMQ1MSPW-Q");
    lib.Export<&posix_lstat>("DRGXpDDh8Ng");
    lib.Export<&posix_stat>("E6ao34wPw+U");
    lib.Export<&sceKernelStat>("eV9wAD2riIA");
    lib.Export<&sceKernelCheckReachability>("uWyW3v98sU4");
    lib.Export<&posix_fstat>("mqQMh1zPPT8");
    lib.Export<&posix_fstat>("A0O5kF5x4LQ");
    lib.Export<&sceKernelFstat>("kBwCPsYX-m4");
    lib.Export<&posix_ftruncate>("ih4CD9-gghM");
    lib.Export<&sceKernelFtruncate>("VW3TVZiM4-E");
    lib.Export<&posix_truncate>("ayrtszI7GBg");
    lib.Export<&sceKernelTruncate>("WlyEA-sLDf0");
    lib.Export<&posix_chmod>("z0dtnPxYgtg");
    lib.Export<&sceKernelChmod>("fgIsQ10xYVA");
    lib.Export<&posix_fchmod>("n01yNbQO5W4");
    lib.Export<&sceKernelFchmod>("UtszJWHrDcA");
    lib.Export<&posix_utimes>("GDuV00CHrUg");
    lib.Export<&sceKernelUtimes>("0Cq8ipKr9n0");
    lib.Export<&posix_futimes>("+0EDo7YzcoU");
    lib.Export<&sceKernelFutimes>("NLq2b1jOaN0");
    lib.Export<&posix_rename>("NN01qLRhiqU");
    lib.Export<&sceKernelRename>("52NcYU9+lEo");
    lib.Export<&posix_preadv>("ZaRzaapAZwM");
    lib.Export<&sceKernelPreadv>("yTj62I7kw4s");
    lib.Export<&posix_pread>("ezv-RSBNKqI");
    lib.Export<&sceKernelPread>("+r3rMFwItV4");
    lib.Export<&posix_fsync>("juWbTNM+8hw");
    lib.Export<&sceKernelFsync>("fTx66l5iWIA");
    lib.Export<&posix_fdatasync>("KIbJFQ0I1Cg");
    lib.Export<&sceKernelFdatasync>("30Rh4ixbKy4");
    lib.Export<&posix_sync>("Y2OqwJQ3lr8");
    lib.Export<&sceKernelSync>("uvT2iYBBnkY");
    lib.Export<&sceKernelGetdents>("j2AIqSqJP0w");
    lib.Export<&getdirentries>("sfKygSjIbI8");
    lib.Export<&getdirentries>("f09KvIPy-QY");
    lib.Export<&posix_getdents>("2G6i6hMIUUY");
    lib.Export<&sceKernelGetdirentries>("taRWhTJFTgE");
    lib.Export<&posix_pwrite>("C2kJ-byS5rM");
    lib.Export<&posix_pwritev>("FCcmRZhWtOk");
    lib.Export<&sceKernelPwrite>("nKWi-N2HBV4");

    lib.Export<&sceKernelPwritev>("mBd4AfLP+u8");
    lib.Export<&posix_unlink>("VAzswvTOCzI");
    lib.Export<&posix_flock>("9eMlfusH4sU");
    lib.Export<&sceKernelFlock>("YDg-SQj66AQ");
    lib.Export<&sceKernelUnlink>("AUXVxWeJU-A");
    lib.Export<&posix_select>("T8fER+tIGgk");
    lib.Export<&posix_fcntl>("8nY19bKoiZk");
    lib.Export<&posix_fcntl>("t0fXUzq61Z4");
    lib.Export<&sceKernelFcntl>("SoZkxZkCHaw");
    lib.Export<&posix_dup>("iiQjzvfWDq0");
    lib.Export<&posix_dup2>("wdUufa9g-D8");
    lib.Export<&posix_dup2>("W8f1adVl+48");
    lib.Export<&posix_openat>("bGVEgWXy6dg");
    lib.Export<&posix_openat>("A8Yk5AhNDck");
    lib.Export<&posix_creat>("5AMS0IntU8I");
    lib.Export<&posix_pipe>("-Jp7F+pXxNg");
    lib.Export<&posix_fpathconf>("cZq1zIzFN7s");
    lib.Export<&posix_fpathconf>("FKPT9p58MAQ");
    lib.Export<&posix_pathconf>("oc98+zOImus");
    lib.Export<&posix_fstatfs>("17Mfe1B3X6U");
    lib.Export<&posix_fstatfs>("+rWFNYiNaEM");
    lib.Export<&posix_statfs>("ngZnQWyUvGI");
    lib.Export<&posix_pselect>("ZO2nWoTAv60");
    lib.Export<&posix_poll>("ku7D4q1Y9PI");
    lib.Export<&posix_readlink>("pd02UI9TbOA");
    lib.Export<&posix_readlink>("wPwQ0-epfJw");
    lib.Export<&posix_nmount>("3YnXspQNyw8");
    lib.Export<&posix_unmount>("tpThrBsInto");
    lib.Export<&posix_symlink>("waIF+5fE5HQ");

    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_open>("wuCroIGjt2g");
    lib_posix.Export<&posix_close>("bY-PO6JhzhQ");
    lib_posix.Export<&posix_write>("FN4gaPmuFV8");
    lib_posix.Export<&posix_lseek>("Oy6IpwgtYOk");
    lib_posix.Export<&posix_read>("AqBioC2vF3I");
    lib_posix.Export<&posix_mkdir>("JGMio+21L4c");
    lib_posix.Export<&posix_rmdir>("c7ZnT7V1B98");
    lib_posix.Export<&posix_stat>("E6ao34wPw+U");
    lib_posix.Export<&posix_fstat>("mqQMh1zPPT8");
    lib_posix.Export<&posix_ftruncate>("ih4CD9-gghM");
    lib_posix.Export<&posix_truncate>("ayrtszI7GBg");
    lib_posix.Export<&posix_chmod>("z0dtnPxYgtg");
    lib_posix.Export<&posix_fchmod>("n01yNbQO5W4");
    lib_posix.Export<&posix_utimes>("GDuV00CHrUg");
    lib_posix.Export<&posix_futimes>("+0EDo7YzcoU");
    lib_posix.Export<&posix_rename>("NN01qLRhiqU");
    lib_posix.Export<&posix_pread>("ezv-RSBNKqI");
    lib_posix.Export<&posix_fsync>("juWbTNM+8hw");
    lib_posix.Export<&posix_fdatasync>("KIbJFQ0I1Cg");
    lib_posix.Export<&posix_sync>("Y2OqwJQ3lr8");
    lib_posix.Export<&posix_pwrite>("C2kJ-byS5rM");
    lib_posix.Export<&posix_pwritev>("FCcmRZhWtOk");
    lib_posix.Export<&posix_unlink>("VAzswvTOCzI");
    lib_posix.Export<&posix_flock>("9eMlfusH4sU");
    lib_posix.Export<&posix_select>("T8fER+tIGgk");
    lib_posix.Export<&posix_fcntl>("8nY19bKoiZk");
    lib_posix.Export<&posix_fcntl>("t0fXUzq61Z4");
    lib_posix.Export<&posix_dup>("iiQjzvfWDq0");
    lib_posix.Export<&posix_dup2>("wdUufa9g-D8");
    lib_posix.Export<&posix_openat>("bGVEgWXy6dg");
    lib_posix.Export<&posix_openat>("A8Yk5AhNDck");
    lib_posix.Export<&posix_creat>("5AMS0IntU8I");
    lib_posix.Export<&posix_pipe>("-Jp7F+pXxNg");
    lib_posix.Export<&posix_fpathconf>("cZq1zIzFN7s");
    lib_posix.Export<&posix_fpathconf>("FKPT9p58MAQ");
    lib_posix.Export<&posix_pathconf>("oc98+zOImus");
    lib_posix.Export<&posix_fstatfs>("17Mfe1B3X6U");
    lib_posix.Export<&posix_fstatfs>("+rWFNYiNaEM");
    lib_posix.Export<&posix_statfs>("ngZnQWyUvGI");
    lib_posix.Export<&posix_pselect>("ZO2nWoTAv60");
    lib_posix.Export<&posix_poll>("ku7D4q1Y9PI");
    lib_posix.Export<&posix_readlink>("pd02UI9TbOA");
    lib_posix.Export<&posix_symlink>("waIF+5fE5HQ");
    lib_posix.Export<&readv>("+WRlkKjZvag");
    lib_posix.Export<&sceKernelReadv>("QqxBetgJH+g");

    auto& lib_psmkit = module.AddLibrary("libkernel_psmkit", 1, "libkernel");
    lib_psmkit.Export<&posix_access>("8vE6Z6VEYyk");
    lib_psmkit.Export<&posix_chdir>("6mMQ1MSPW-Q");
    lib_psmkit.Export<&posix_lstat>("DRGXpDDh8Ng");
    lib_psmkit.Export<&posix_pipe>("-Jp7F+pXxNg");
    lib_psmkit.Export<&posix_poll>("ku7D4q1Y9PI");

    auto& lib_sys = module.AddLibrary("libkernel_sys", 1, "libkernel");
    lib_sys.Export<&posix_readlink>("pd02UI9TbOA");
    lib_sys.Export<&posix_nmount>("3YnXspQNyw8");
    lib_sys.Export<&posix_unmount>("tpThrBsInto");
    lib_sys.Export<&posix_symlink>("waIF+5fE5HQ");
}

} // namespace Libraries::Kernel
