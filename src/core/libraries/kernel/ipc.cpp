// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/file_sys/backends/host_fs.h"
#include "core/file_sys/devices/base_device.h"
#include "core/file_sys/fs.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/aio.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"

namespace Libraries::Kernel {

namespace {

constexpr size_t ORBIS_KSEM_MAX_NAME = 255;

struct KernelSema {
    explicit KernelSema(u32 init_value) : value{init_value} {}

    std::mutex mutex;
    std::condition_variable cv;
    u32 value;
};

struct ShmEntry {
    std::filesystem::path host_path;
    bool unlinked{false};
};

std::mutex g_ksem_mutex;
u64 g_next_ksem_id = 16;
std::unordered_map<s64, std::shared_ptr<KernelSema>> g_ksem_handles;
std::unordered_map<std::string, std::shared_ptr<KernelSema>> g_ksem_named;

std::mutex g_shm_mutex;
std::unordered_map<std::string, ShmEntry> g_shm_named;
std::unordered_map<std::filesystem::path, u32> g_shm_open_counts;

s64 AllocKsemIdLocked() {
    while (g_next_ksem_id < 16 || g_ksem_handles.contains(static_cast<s64>(g_next_ksem_id))) {
        ++g_next_ksem_id;
    }
    return static_cast<s64>(g_next_ksem_id++);
}

std::shared_ptr<KernelSema> GetKsem(s64 id) {
    std::scoped_lock lk{g_ksem_mutex};
    const auto it = g_ksem_handles.find(id);
    return it == g_ksem_handles.end() ? nullptr : it->second;
}

bool ValidateShmName(const char* name, std::string& out_key) {
    if (name == nullptr) {
        *__Error() = POSIX_EFAULT;
        return false;
    }
    const size_t len = std::strlen(name);
    if (len == 0 || name[0] != '/') {
        *__Error() = POSIX_EINVAL;
        return false;
    }
    if (len >= ORBIS_MAX_PATH) {
        *__Error() = POSIX_ENAMETOOLONG;
        return false;
    }
    out_key = name;
    return true;
}

std::filesystem::path MakeShmHostPath(const std::string& name) {
    static std::atomic<u64> seq{0};
    const std::filesystem::path dir =
        Common::FS::GetUserPath(Common::FS::PathType::TempDataDir) / "shm";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const u64 hash = std::hash<std::string>{}(name);
    return dir /
           fmt::format("shm_{:016x}_{}.bin", hash, seq.fetch_add(1, std::memory_order_relaxed));
}

} // namespace

void OnShmFileClosed(const std::filesystem::path& host_path) {
    if (host_path.empty()) {
        return;
    }
    bool remove_backing = false;
    {
        std::scoped_lock lk{g_shm_mutex};
        const auto cit = g_shm_open_counts.find(host_path);
        if (cit == g_shm_open_counts.end()) {
            return;
        }
        if (--cit->second == 0) {
            g_shm_open_counts.erase(cit);
            remove_backing = true;
            for (const auto& [_, entry] : g_shm_named) {
                if (entry.host_path == host_path && !entry.unlinked) {
                    remove_backing = false;
                    break;
                }
            }
        }
    }
    if (remove_backing) {
        std::error_code ec;
        std::filesystem::remove(host_path, ec);
    }
}

s32 PS4_SYSV_ABI posix_ksem_init(s64* id, u32 value) {
    if (id == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (value > static_cast<u32>(std::numeric_limits<s32>::max())) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto sem = std::make_shared<KernelSema>(value);
    std::scoped_lock lk{g_ksem_mutex};
    const s64 handle = AllocKsemIdLocked();
    g_ksem_handles.emplace(handle, std::move(sem));
    *id = handle;
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_destroy(s64 id) {
    std::scoped_lock lk{g_ksem_mutex};
    if (g_ksem_handles.erase(id) == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_open(s64* id, const char* name, s32 oflag, u16 mode, u32 value) {
    if (id == nullptr || name == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const size_t name_len = std::strlen(name);
    if (name_len == 0 || name[0] != '/') {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (name_len > ORBIS_KSEM_MAX_NAME) {
        *__Error() = POSIX_ENAMETOOLONG;
        return -1;
    }
    const s32 allowed_flags = ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL;
    if ((oflag & ~allowed_flags) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    std::scoped_lock lk{g_ksem_mutex};
    const auto it = g_ksem_named.find(name);
    if (it != g_ksem_named.end()) {
        if ((oflag & (ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL)) ==
            (ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL)) {
            *__Error() = POSIX_EEXIST;
            return -1;
        }
        const s64 handle = AllocKsemIdLocked();
        g_ksem_handles.emplace(handle, it->second);
        *id = handle;
        return 0;
    }

    if ((oflag & ORBIS_KERNEL_O_CREAT) == 0) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    if (value > static_cast<u32>(std::numeric_limits<s32>::max())) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto sem = std::make_shared<KernelSema>(value);
    g_ksem_named.emplace(name, sem);
    const s64 handle = AllocKsemIdLocked();
    g_ksem_handles.emplace(handle, std::move(sem));
    *id = handle;
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_close(s64 id) {
    std::scoped_lock lk{g_ksem_mutex};
    if (g_ksem_handles.erase(id) == 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_unlink(const char* name) {
    if (name == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (name[0] != '/') {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::scoped_lock lk{g_ksem_mutex};
    if (g_ksem_named.erase(name) == 0) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_post(s64 id) {
    auto sem = GetKsem(id);
    if (!sem) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    {
        std::scoped_lock lk{sem->mutex};
        if (sem->value >= static_cast<u32>(std::numeric_limits<s32>::max())) {
            *__Error() = POSIX_EOVERFLOW;
            return -1;
        }
        ++sem->value;
    }
    sem->cv.notify_one();
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_trywait(s64 id) {
    auto sem = GetKsem(id);
    if (!sem) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::scoped_lock lk{sem->mutex};
    if (sem->value == 0) {
        *__Error() = POSIX_EAGAIN;
        return -1;
    }
    --sem->value;
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_wait(s64 id) {
    auto sem = GetKsem(id);
    if (!sem) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::unique_lock lk{sem->mutex};
    {
        ScopedSafeSuspend safe_suspend;
        sem->cv.wait(lk, [&] { return sem->value > 0; });
    }
    --sem->value;
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_timedwait(s64 id, const OrbisKernelTimespec* abstime) {
    auto sem = GetKsem(id);
    if (!sem) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::unique_lock lk{sem->mutex};
    if (sem->value > 0) {
        --sem->value;
        return 0;
    }
    if (abstime == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (abstime->tv_nsec < 0 || abstime->tv_nsec >= 1'000'000'000) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    {
        ScopedSafeSuspend safe_suspend;
        if (!sem->cv.wait_until(lk, abstime->TimePoint(), [&] { return sem->value > 0; })) {
            *__Error() = POSIX_ETIMEDOUT;
            return -1;
        }
    }
    --sem->value;
    return 0;
}

s32 PS4_SYSV_ABI posix_ksem_getvalue(s64 id, s32* sval) {
    if (sval == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    auto sem = GetKsem(id);
    if (!sem) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::scoped_lock lk{sem->mutex};
    *sval = static_cast<s32>(sem->value);
    return 0;
}

s32 PS4_SYSV_ABI posix_shm_open(const char* path, s32 flags, u16 mode) {
    const s32 access = flags & ORBIS_KERNEL_O_ACCMODE;
    if (access != ORBIS_KERNEL_O_RDONLY && access != ORBIS_KERNEL_O_RDWR) {
        *__Error() = access == ORBIS_KERNEL_O_WRONLY ? POSIX_EACCES : POSIX_EINVAL;
        return -1;
    }
    const s32 allowed =
        ORBIS_KERNEL_O_ACCMODE | ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL | ORBIS_KERNEL_O_TRUNC;
    if ((flags & ~allowed) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const bool is_anon = reinterpret_cast<uintptr_t>(path) == 1;
    std::string key;
    if (is_anon) {
        if (access == ORBIS_KERNEL_O_RDONLY) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        key = "/shm_anon";
    } else if (!ValidateShmName(path, key)) {
        return -1;
    }

    std::filesystem::path host_path;
    bool create_file = false;
    {
        std::scoped_lock lk{g_shm_mutex};
        if (is_anon) {
            host_path = MakeShmHostPath(key);
            create_file = true;
        } else {
            const auto it = g_shm_named.find(key);
            if (it != g_shm_named.end()) {
                if ((flags & (ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL)) ==
                    (ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL)) {
                    *__Error() = POSIX_EEXIST;
                    return -1;
                }
                host_path = it->second.host_path;
            } else {
                if ((flags & ORBIS_KERNEL_O_CREAT) == 0) {
                    *__Error() = POSIX_ENOENT;
                    return -1;
                }
                host_path = MakeShmHostPath(key);
                g_shm_named.emplace(key, ShmEntry{.host_path = host_path, .unlinked = false});
                create_file = true;
            }
        }
        ++g_shm_open_counts[host_path];
    }

    if (create_file) {
        Common::FS::IOFile creator(host_path, Common::FS::FileAccessMode::Create,
                                   Common::FS::FileType::BinaryFile,
                                   Common::FS::FileShareFlag::ShareReadWrite);
        if (!creator.IsOpen()) {
            OnShmFileClosed(host_path);
            *__Error() = POSIX_EIO;
            return -1;
        }
    }

    const bool writable = (access == ORBIS_KERNEL_O_RDWR);
    auto backend = std::make_unique<Core::FileSys::HostFile>(
        host_path,
        writable ? Common::FS::FileAccessMode::ReadWrite : Common::FS::FileAccessMode::Read,
        !writable);
    if (!backend->IsOpen()) {
        OnShmFileClosed(host_path);
        *__Error() = POSIX_EACCES;
        return -1;
    }
    if ((flags & ORBIS_KERNEL_O_TRUNC) != 0 && writable) {
        if (auto* host_file = backend->GetHostFile()) {
            host_file->SetSize(0);
        }
    }

    auto* table = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    const s32 fd = table->CreateHandle();
    auto* file = table->GetFile(fd);
    file->type = Core::FileSys::FileType::Regular;
    file->is_shm = true;
    file->m_flags = flags;
    file->m_host_name = host_path;
    file->m_guest_name = key;
    file->handle = std::move(backend);
    file->is_opened = true;
    return fd;
}

s32 PS4_SYSV_ABI posix_shm_unlink(const char* path) {
    std::string key;
    if (!ValidateShmName(path, key)) {
        return -1;
    }
    std::filesystem::path host_path;
    bool remove_now = false;
    {
        std::scoped_lock lk{g_shm_mutex};
        const auto it = g_shm_named.find(key);
        if (it == g_shm_named.end()) {
            *__Error() = POSIX_ENOENT;
            return -1;
        }
        host_path = it->second.host_path;
        g_shm_named.erase(it);
        remove_now = !g_shm_open_counts.contains(host_path);
    }
    if (remove_now) {
        std::error_code ec;
        std::filesystem::remove(host_path, ec);
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_physhm_open(const char* path, s32 flags, u16 mode) {
    *__Error() = POSIX_EINVAL;
    return -1;
}

s32 PS4_SYSV_ABI posix_physhm_unlink(const char* path) {
    *__Error() = POSIX_EINVAL;
    return -1;
}

s32 PS4_SYSV_ABI sceKernelGetIpcPath(const char* name, char* out_path) {
    if (name == nullptr || out_path == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    std::snprintf(out_path, 44, "/system_tmp/%.31s", name);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_getppid() {
    return Core::CurProc().ppid;
}

s32 PS4_SYSV_ABI posix_issetugid() {
    return 1;
}

s32 PS4_SYSV_ABI is_in_sandbox() {
    return 1;
}

namespace {

constexpr s64 MQUEUE_DEFAULT_MAXMSG = 10;
constexpr s64 MQUEUE_DEFAULT_MSGSIZE = 1024;
constexpr s64 MQUEUE_MAX_MAXMSG = 100;
constexpr s64 MQUEUE_MAX_MSGSIZE = 16384;
constexpr u32 MQUEUE_PRIO_MAX = 64;

struct MqueueMessage {
    u32 prio = 0;
    std::vector<u8> data;
};

struct MqueueNotifier {
    bool active = false;
    s32 pid = 0;
    OrbisKernelSigevent sigevent{};
};

struct MqueueObject {
    s64 maxmsg = MQUEUE_DEFAULT_MAXMSG;
    s64 msgsize = MQUEUE_DEFAULT_MSGSIZE;
    std::mutex mutex;
    std::condition_variable recv_cv;
    std::condition_variable send_cv;
    std::vector<MqueueMessage> queue;
    MqueueNotifier notifier;
};

std::mutex g_mq_namespace_mutex;
std::unordered_map<std::string, std::shared_ptr<MqueueObject>> g_mq_named;

class MqueueDevice final : public Core::Devices::BaseDevice {
public:
    explicit MqueueDevice(std::shared_ptr<MqueueObject> mq) : m_mq{std::move(mq)} {}

    std::shared_ptr<MqueueObject> Queue() const {
        return m_mq;
    }

    bool IsReadReady() const override {
        std::scoped_lock lk{m_mq->mutex};
        return !m_mq->queue.empty();
    }

    void Close() override {
        const s32 pid = Core::TryCurProc() ? Core::TryCurProc()->pid : 0;
        std::scoped_lock lk{m_mq->mutex};
        if (m_mq->notifier.active && m_mq->notifier.pid == pid) {
            m_mq->notifier = {};
        }
    }

private:
    std::shared_ptr<MqueueObject> m_mq;
};

bool ValidateMqueueName(const char* name, std::string& out_key) {
    if (name == nullptr) {
        *__Error() = POSIX_EFAULT;
        return false;
    }
    const size_t len = std::strlen(name);
    if (len < 2 || name[0] != '/' || std::strchr(name + 1, '/') != nullptr) {
        *__Error() = POSIX_EINVAL;
        return false;
    }
    if (len > ORBIS_MAX_NAME) {
        *__Error() = POSIX_ENAMETOOLONG;
        return false;
    }
    out_key.assign(name + 1, len - 1);
    return true;
}

std::shared_ptr<MqueueObject> LookupMqueueDevice(s32 mqd, bool* out_nonblock) {
    auto* table = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = table->GetFile(mqd);
    if (file == nullptr) {
        *__Error() = POSIX_EBADF;
        return nullptr;
    }
    auto dev = std::dynamic_pointer_cast<MqueueDevice>(file->device);
    if (file->type != Core::FileSys::FileType::Device || !dev) {
        *__Error() = POSIX_EBADF;
        return nullptr;
    }
    if (out_nonblock != nullptr) {
        *out_nonblock = (file->m_flags.load() & ORBIS_KERNEL_O_NONBLOCK) != 0;
    }
    return dev->Queue();
}

void NotifyMqueueWaiter(MqueueObject& mq) {
    if (!mq.notifier.active) {
        return;
    }
    const MqueueNotifier notifier = mq.notifier;
    mq.notifier = {};
    if (notifier.sigevent.sigev_notify == 1) {
        posix_kill(notifier.pid, notifier.sigevent.sigev_signo);
    } else if (notifier.sigevent.sigev_notify == 4) {
        const s32 target_tid = static_cast<s32>(notifier.sigevent.spare[0] & 0xffffffffULL);
        auto* thread_state = ThrState::Instance();
        Pthread* target_td = nullptr;
        {
            std::scoped_lock lk{thread_state->thread_list_lock};
            for (Pthread* td : thread_state->threads) {
                if (td != nullptr && td->tid.load(std::memory_order_acquire) == target_tid &&
                    td->GetHostContext() != nullptr &&
                    td->GetHostContext()->owner_proc != nullptr &&
                    td->GetHostContext()->owner_proc->pid == notifier.pid) {
                    target_td = td;
                    break;
                }
            }
        }
        if (target_td != nullptr) {
            target_td->QueueSignal(notifier.sigevent.sigev_signo);
            if (!target_td->IsSignalBlocked(notifier.sigevent.sigev_signo)) {
                target_td->WakeForSignal();
            }
        }
    }
}

std::optional<std::chrono::system_clock::time_point> AbsTimespecToSystemTp(
    const OrbisKernelTimespec* abs_timeout, bool& invalid) {
    invalid = false;
    if (abs_timeout == nullptr) {
        return std::nullopt;
    }
    if (abs_timeout->tv_sec < 0 || abs_timeout->tv_nsec < 0 ||
        abs_timeout->tv_nsec >= 1'000'000'000) {
        invalid = true;
        return std::nullopt;
    }
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::seconds(abs_timeout->tv_sec) +
            std::chrono::nanoseconds(abs_timeout->tv_nsec)));
}

} // namespace

s32 PS4_SYSV_ABI posix_kmq_open(const char* name, s32 oflag, u16 mode, const OrbisMqAttr* attr) {
    if ((oflag & ORBIS_KERNEL_O_ACCMODE) == ORBIS_KERNEL_O_ACCMODE) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if ((oflag & ORBIS_KERNEL_O_CREAT) != 0 && attr != nullptr) {
        if (attr->mq_maxmsg <= 0 || attr->mq_maxmsg > MQUEUE_MAX_MAXMSG || attr->mq_msgsize <= 0 ||
            attr->mq_msgsize > MQUEUE_MAX_MSGSIZE) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
    }
    std::string key;
    if (!ValidateMqueueName(name, key)) {
        return -1;
    }

    std::shared_ptr<MqueueObject> mq;
    {
        std::scoped_lock lk{g_mq_namespace_mutex};
        const auto it = g_mq_named.find(key);
        if (it != g_mq_named.end()) {
            if ((oflag & (ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL)) ==
                (ORBIS_KERNEL_O_CREAT | ORBIS_KERNEL_O_EXCL)) {
                *__Error() = POSIX_EEXIST;
                return -1;
            }
            mq = it->second;
        } else {
            if ((oflag & ORBIS_KERNEL_O_CREAT) == 0) {
                *__Error() = POSIX_ENOENT;
                return -1;
            }
            mq = std::make_shared<MqueueObject>();
            if (attr != nullptr) {
                mq->maxmsg = attr->mq_maxmsg;
                mq->msgsize = attr->mq_msgsize;
            }
            g_mq_named.emplace(key, mq);
        }
    }

    auto* table = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    const s32 fd = table->CreateHandle();
    auto* file = table->GetFile(fd);
    file->type = Core::FileSys::FileType::Device;
    file->m_flags = oflag & (ORBIS_KERNEL_O_ACCMODE | ORBIS_KERNEL_O_NONBLOCK);
    file->m_guest_name = name;
    file->device = std::make_shared<MqueueDevice>(std::move(mq));
    file->is_opened = true;
    table->SetFdFlags(fd, ORBIS_KERNEL_FD_CLOEXEC);
    return fd;
}

s32 PS4_SYSV_ABI posix_kmq_unlink(const char* name) {
    std::string key;
    if (!ValidateMqueueName(name, key)) {
        return -1;
    }
    std::scoped_lock lk{g_mq_namespace_mutex};
    if (g_mq_named.erase(key) == 0) {
        *__Error() = POSIX_ENOENT;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_kmq_setattr(s32 mqd, const OrbisMqAttr* attr, OrbisMqAttr* oattr) {
    if (attr != nullptr && (attr->mq_flags & ~ORBIS_KERNEL_O_NONBLOCK) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    auto* table = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = table->GetFile(mqd);
    bool nonblock = false;
    auto mq = LookupMqueueDevice(mqd, &nonblock);
    if (!mq) {
        return -1;
    }
    OrbisMqAttr prev{};
    {
        std::scoped_lock lk{mq->mutex};
        prev.mq_maxmsg = mq->maxmsg;
        prev.mq_msgsize = mq->msgsize;
        prev.mq_curmsgs = static_cast<s64>(mq->queue.size());
    }
    prev.mq_flags = nonblock ? ORBIS_KERNEL_O_NONBLOCK : 0;
    if (attr != nullptr) {
        s32 flags = file->m_flags.load();
        flags &= ~ORBIS_KERNEL_O_NONBLOCK;
        flags |= static_cast<s32>(attr->mq_flags & ORBIS_KERNEL_O_NONBLOCK);
        file->m_flags.store(flags);
    }
    if (oattr != nullptr) {
        *oattr = prev;
    }
    return 0;
}

s64 PS4_SYSV_ABI posix_kmq_timedreceive(s32 mqd, char* msg_ptr, u64 msg_len, u32* msg_prio,
                                        const OrbisKernelTimespec* abs_timeout) {
    bool nonblock = false;
    auto mq = LookupMqueueDevice(mqd, &nonblock);
    if (!mq) {
        return -1;
    }
    if (msg_len < static_cast<u64>(mq->msgsize)) {
        *__Error() = POSIX_EMSGSIZE;
        return -1;
    }
    if (msg_ptr == nullptr && msg_len > 0) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    bool invalid = false;
    const auto abs_tp = AbsTimespecToSystemTp(abs_timeout, invalid);

    std::unique_lock lk{mq->mutex};
    if (mq->queue.empty()) {
        if (nonblock) {
            *__Error() = POSIX_EAGAIN;
            return -1;
        }
        if (abs_timeout != nullptr && invalid) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        ScopedSafeSuspend safe_suspend;
        const auto ready = [&] { return IsCurrentProcessTerminating() || !mq->queue.empty(); };
        bool timed_out = false;
        if (abs_tp) {
            timed_out = !mq->recv_cv.wait_until(lk, *abs_tp, ready);
        } else {
            mq->recv_cv.wait(lk, ready);
        }
        if (IsCurrentProcessTerminating()) {
            *__Error() = POSIX_EINTR;
            return -1;
        }
        if (timed_out && mq->queue.empty()) {
            *__Error() = POSIX_ETIMEDOUT;
            return -1;
        }
    }

    MqueueMessage msg = std::move(mq->queue.front());
    mq->queue.erase(mq->queue.begin());
    mq->send_cv.notify_one();
    lk.unlock();

    if (!msg.data.empty()) {
        std::memcpy(msg_ptr, msg.data.data(), msg.data.size());
    }
    if (msg_prio != nullptr) {
        *msg_prio = msg.prio;
    }
    return static_cast<s64>(msg.data.size());
}

s32 PS4_SYSV_ABI posix_kmq_timedsend(s32 mqd, const char* msg_ptr, u64 msg_len, u32 msg_prio,
                                     const OrbisKernelTimespec* abs_timeout) {
    bool nonblock = false;
    auto mq = LookupMqueueDevice(mqd, &nonblock);
    if (!mq) {
        return -1;
    }
    if (msg_prio >= MQUEUE_PRIO_MAX) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (msg_len > static_cast<u64>(mq->msgsize)) {
        *__Error() = POSIX_EMSGSIZE;
        return -1;
    }
    if (msg_ptr == nullptr && msg_len > 0) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    bool invalid = false;
    const auto abs_tp = AbsTimespecToSystemTp(abs_timeout, invalid);

    std::unique_lock lk{mq->mutex};
    if (static_cast<s64>(mq->queue.size()) >= mq->maxmsg) {
        if (nonblock) {
            *__Error() = POSIX_EAGAIN;
            return -1;
        }
        if (abs_timeout != nullptr && invalid) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        ScopedSafeSuspend safe_suspend;
        const auto ready = [&] {
            return IsCurrentProcessTerminating() || static_cast<s64>(mq->queue.size()) < mq->maxmsg;
        };
        bool timed_out = false;
        if (abs_tp) {
            timed_out = !mq->send_cv.wait_until(lk, *abs_tp, ready);
        } else {
            mq->send_cv.wait(lk, ready);
        }
        if (IsCurrentProcessTerminating()) {
            *__Error() = POSIX_EINTR;
            return -1;
        }
        if (timed_out && static_cast<s64>(mq->queue.size()) >= mq->maxmsg) {
            *__Error() = POSIX_ETIMEDOUT;
            return -1;
        }
    }

    MqueueMessage msg;
    msg.prio = msg_prio;
    msg.data.resize(msg_len);
    if (msg_len > 0) {
        std::memcpy(msg.data.data(), msg_ptr, msg_len);
    }
    const auto insert_pos = std::find_if(mq->queue.begin(), mq->queue.end(),
                                         [msg_prio](const auto& m) { return m.prio < msg_prio; });
    mq->queue.insert(insert_pos, std::move(msg));
    mq->recv_cv.notify_one();
    NotifyMqueueWaiter(*mq);
    return 0;
}

s32 PS4_SYSV_ABI posix_kmq_notify(s32 mqd, const void* raw_sigev) {
    OrbisKernelSigevent sev{};
    if (raw_sigev != nullptr) {
        std::memcpy(&sev, raw_sigev, sizeof(sev));
        if (sev.sigev_notify != 0 && sev.sigev_notify != 1 && sev.sigev_notify != 4) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
        if ((sev.sigev_notify == 1 || sev.sigev_notify == 4) &&
            (sev.sigev_signo < 1 || sev.sigev_signo > 128)) {
            *__Error() = POSIX_EINVAL;
            return -1;
        }
    }

    auto mq = LookupMqueueDevice(mqd, nullptr);
    if (!mq) {
        return -1;
    }

    const s32 pid = Core::CurProc().pid;
    std::scoped_lock lk{mq->mutex};
    if (raw_sigev == nullptr) {
        if (mq->notifier.active && mq->notifier.pid == pid) {
            mq->notifier = {};
        }
        return 0;
    }
    if (mq->notifier.active) {
        *__Error() = POSIX_EBUSY;
        return -1;
    }
    mq->notifier.active = true;
    mq->notifier.pid = pid;
    mq->notifier.sigevent = sev;
    if (!mq->queue.empty()) {
        NotifyMqueueWaiter(*mq);
    }
    return 0;
}

void RegisterIpc(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&sceKernelGetIpcPath>("ePRSOZsroIQ");
    lib.Export<&posix_getppid>("e6ovBo9ZvJc");
    lib.Export<&posix_geteuid>("tvpHe5kBO4E");
    lib.Export<&posix_getgid>("AfuS23bX6kg");
    lib.Export<&posix_getegid>("72rYuYoDTWk");
    lib.Export<&posix_issetugid>("AxUhC3zNrhk");
    lib.Export<&is_in_sandbox>("WaThXSvAQNc");

    lib.Export<&posix_ksem_init>("TEwqtzAmezo");
    lib.Export<&posix_ksem_destroy>("asSKL30+heA");
    lib.Export<&posix_ksem_open>("k5QQrJEpRYY");
    lib.Export<&posix_ksem_close>("pv9M2jHJ6iw");
    lib.Export<&posix_ksem_unlink>("tvkQRDe6hNo");
    lib.Export<&posix_ksem_post>("s8gWJrY1W-k");
    lib.Export<&posix_ksem_wait>("rQvMIxmFD6A");
    lib.Export<&posix_ksem_trywait>("gVaofuRvLdU");
    lib.Export<&posix_ksem_timedwait>("vE+WlomLSh4");
    lib.Export<&posix_ksem_getvalue>("rOT0UMvtCCA");

    lib.Export<&posix_shm_open>("QuJYZ2KVGGQ");
    lib.Export<&posix_shm_unlink>("tPWsbOUGO8k");
    lib.Export<&posix_physhm_open>("n371J5cP+uo");
    lib.Export<&posix_physhm_unlink>("AUqJNkobQ1c");

    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_shm_open>("QuJYZ2KVGGQ");
    lib_posix.Export<&posix_shm_unlink>("tPWsbOUGO8k");
}

} // namespace Libraries::Kernel
