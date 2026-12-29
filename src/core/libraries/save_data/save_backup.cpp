// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <ranges>
#include <semaphore>

#include <magic_enum/magic_enum.hpp>

#include "core/libraries/kernel/threads.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "save_backup.h"
#include "save_instance.h"
#include "savedata_error.h"

#include "common/io_file.h"
#include "common/logging/formatter.h"
#include "common/logging/log.h"
#include "common/polyfill_thread.h"
#include "common/thread.h"

constexpr std::string_view sce_sys = "sce_sys";               // system folder inside save
constexpr std::string_view backup_prefix = "sce_bu_";         // backup folder prefix
constexpr std::string_view backup_prefix_tmp = "sce_bu_tmp_"; // in-progress backup folder prefix
constexpr std::string_view backup_prefix_old = "sce_bu_old_"; // previous backup folder prefix
constexpr std::string_view legacy_backup_dir = "sce_backup";  // backup folder inside save
constexpr std::array<std::string_view, 2> legacy_backup_dirs_tmp = {"sce_backup_tmp",
                                                                    "sce_backup_old"};

namespace fs = std::filesystem;

namespace Libraries::SaveData {
void DispatchBackupEvent(const Backup::BackupRequest& request);
}

namespace Libraries::SaveData::Backup {

static void CopyShareReadWrite(const std::filesystem::path& from, const std::filesystem::path& to) {
    std::error_code ec;
    if (fs::is_directory(from, ec)) {
        fs::create_directories(to);
        for (const auto& entry : fs::directory_iterator(from)) {
            CopyShareReadWrite(entry.path(), to / entry.path().filename());
        }
        return;
    }

    Common::FS::IOFile src{from, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile,
                           Common::FS::FileShareFlag::ShareReadWrite};
    if (!src.IsOpen()) {
        LOG_ERROR(Lib_SaveData, "Backup: failed to open source {}", fmt::UTF(from.u8string()));
        throw fs::filesystem_error("backup source open failed", from,
                                   std::make_error_code(std::errc::io_error));
    }
    const u64 size = src.GetSize();
    std::vector<u8> buf(size);
    if (size > 0) {
        if (src.ReadRaw<u8>(buf.data(), size) != size) {
            throw fs::filesystem_error("backup source read failed", from,
                                       std::make_error_code(std::errc::io_error));
        }
    }
    src.Close();

    Common::FS::IOFile dst{to, Common::FS::FileAccessMode::Create, Common::FS::FileType::BinaryFile,
                           Common::FS::FileShareFlag::ShareReadWrite};
    if (!dst.IsOpen()) {
        LOG_ERROR(Lib_SaveData, "Backup: failed to open destination {}", fmt::UTF(to.u8string()));
        throw fs::filesystem_error("backup destination open failed", to,
                                   std::make_error_code(std::errc::io_error));
    }
    if (size > 0) {
        if (dst.WriteRaw<u8>(buf.data(), size) != size) {
            throw fs::filesystem_error("backup destination write failed", to,
                                       std::make_error_code(std::errc::io_error));
        }
    }
    dst.Close();
}

struct LibkernelImports {
    Symbol<&Kernel::posix_pthread_attr_destroy, "zHchY8ft5pk"> posix_pthread_attr_destroy;
    Symbol<&Kernel::posix_pthread_attr_init, "wtkt-teR1so"> posix_pthread_attr_init;
    Symbol<&Kernel::posix_pthread_attr_setstack, "-SrbXpGR1f0"> posix_pthread_attr_setstack;
    Symbol<&Kernel::posix_pthread_create, "OxhIB8LB-PQ"> posix_pthread_create;
    Symbol<&Kernel::posix_pthread_join, "h9CcP3J0oVM"> posix_pthread_join;
};

static const LibkernelImports* g_libkernel{};
static constexpr size_t BackupThreadStackSize = 1_MB;

// Use an emulated thread so guest callbacks have a valid guest TLS/stack context.
static Kernel::PthreadT g_backup_thread{};
static void* g_backup_thread_stack{};
static std::counting_semaphore g_backup_thread_semaphore{0};

static std::mutex g_backup_running_mutex;

static std::mutex g_backup_queue_mutex;
static std::deque<BackupRequest> g_backup_queue;
static std::deque<BackupRequest> g_result_queue;

static std::atomic_int g_backup_progress = 0;
static std::atomic g_backup_status = WorkerStatus::NotStarted;
static std::atomic_bool g_backup_stopping = false;
static std::mutex g_backup_stop_mutex;
static std::condition_variable g_backup_stop_cv;

static void backup(const std::filesystem::path& dir_name) {
    std::unique_lock lk{g_backup_running_mutex};
    if (!fs::exists(dir_name)) {
        throw fs::filesystem_error("backup source directory missing", dir_name,
                                   std::make_error_code(std::errc::no_such_file_or_directory));
    }

    const auto parent = dir_name.parent_path();
    const auto name = dir_name.filename().string();
    const auto backup_dir = parent / (std::string(backup_prefix) + name);
    const auto backup_dir_tmp = parent / (std::string(backup_prefix_tmp) + name);
    const auto backup_dir_old = parent / (std::string(backup_prefix_old) + name);

    fs::remove_all(backup_dir_tmp);
    fs::remove_all(backup_dir_old);

    std::vector<std::filesystem::path> backup_files;
    for (const auto& entry : fs::directory_iterator(dir_name)) {
        backup_files.push_back(entry.path());
    }

    g_backup_progress = 0;

    int total_count = static_cast<int>(backup_files.size());
    int current_count = 0;

    fs::create_directory(backup_dir_tmp);
    for (const auto& file : backup_files) {
        CopyShareReadWrite(file, backup_dir_tmp / file.filename());
        current_count++;
        g_backup_progress = current_count * 100 / total_count;
    }
    bool has_existing_backup = fs::exists(backup_dir);
    if (has_existing_backup) {
        fs::rename(backup_dir, backup_dir_old);
    }
    fs::rename(backup_dir_tmp, backup_dir);
    if (has_existing_backup) {
        fs::remove_all(backup_dir_old);
    }
}

static void BackupThreadBody() {
    Common::SetCurrentThreadName("shadPS4:SaveData:BackupThread");
    while (!g_backup_stopping) {
        g_backup_status = WorkerStatus::Waiting;

        bool wait;
        BackupRequest req;
        {
            std::scoped_lock lk{g_backup_queue_mutex};
            wait = g_backup_queue.empty();
            if (!wait) {
                req = g_backup_queue.front();
            }
        }
        if (wait) {
            g_backup_thread_semaphore.acquire();
            {
                std::scoped_lock lk{g_backup_queue_mutex};
                if (g_backup_queue.empty()) {
                    continue;
                }
                req = g_backup_queue.front();
            }
        }
        if (req.save_path.empty()) {
            break;
        }
        g_backup_status = WorkerStatus::Running;

        LOG_INFO(Lib_SaveData, "Backing up the following directory: {}",
                 fmt::UTF(req.save_path.u8string()));
        try {
            backup(req.save_path);
        } catch (const std::exception& err) {
            req.error_code = static_cast<s32>(Error::INTERNAL);
            LOG_ERROR(Lib_SaveData, "Failed to backup {}: {}", fmt::UTF(req.save_path.u8string()),
                      err.what());
        }
        LOG_INFO(Lib_SaveData, "Backup finished: {}, error={}", fmt::UTF(req.save_path.u8string()),
                 req.error_code);
        {
            std::scoped_lock lk{g_backup_queue_mutex};
            g_backup_queue.front().done = true;
        }
        {
            std::scoped_lock lk{g_backup_queue_mutex};
            g_backup_queue.pop_front();
            if (req.origin != OrbisSaveDataEventType::__DO_NOT_SAVE) {
                g_result_queue.push_back(req);
                if (g_result_queue.size() > 20) {
                    g_result_queue.pop_front();
                }
            }
        }
        if (req.origin != OrbisSaveDataEventType::__DO_NOT_SAVE) {
            DispatchBackupEvent(req);
        }
        {
            // Don't backup too often, but wake immediately on StopThread().
            std::unique_lock lk{g_backup_stop_mutex};
            g_backup_stop_cv.wait_for(lk, std::chrono::seconds(5),
                                      [] { return g_backup_stopping.load(); });
        }
    }
    g_backup_status = WorkerStatus::NotStarted;
}

static void* PS4_SYSV_ABI BackupThreadEntry(void*) {
    BackupThreadBody();
    return nullptr;
}

static void JoinBackupThread() {
    if (g_backup_thread) {
        g_libkernel->posix_pthread_join(g_backup_thread, nullptr);
        g_backup_thread = nullptr;
    }
    if (g_backup_thread_stack) {
        Kernel::FreeSystemStack(g_backup_thread_stack, BackupThreadStackSize);
        g_backup_thread_stack = nullptr;
    }
}

void RegisterImports(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);
}

void StartThread() {
    if (g_backup_status != WorkerStatus::NotStarted) {
        return;
    }
    JoinBackupThread();
    while (g_backup_thread_semaphore.try_acquire()) {
    }
    g_backup_stopping = false;
    LOG_DEBUG(Lib_SaveData, "Starting backup thread");
    g_backup_status = WorkerStatus::Waiting;
    Kernel::PthreadAttrT attr{};
    g_libkernel->posix_pthread_attr_init(&attr);
    g_backup_thread_stack = Kernel::AllocateSystemStack(BackupThreadStackSize);
    g_libkernel->posix_pthread_attr_setstack(&attr, g_backup_thread_stack, BackupThreadStackSize);
    g_libkernel->posix_pthread_create(&g_backup_thread, &attr, BackupThreadEntry, nullptr);
    g_libkernel->posix_pthread_attr_destroy(&attr);
}

void StopThread(bool from_guest) {
    if (g_backup_status == WorkerStatus::NotStarted || g_backup_status == WorkerStatus::Stopping) {
        return;
    }
    LOG_DEBUG(Lib_SaveData, "Stopping backup thread");
    {
        std::scoped_lock lk{g_backup_stop_mutex};
        g_backup_stopping = true;
    }
    g_backup_stop_cv.notify_all();
    g_backup_status = WorkerStatus::Stopping;
    {
        std::scoped_lock lk{g_backup_queue_mutex};
        g_backup_queue.emplace_back(BackupRequest{});
    }
    g_backup_thread_semaphore.release();
    if (from_guest) {
        // Called from a guest thread (sceSaveDataTerminate): a guest join is valid here.
        JoinBackupThread();
    } else {
        // Called from a host thread (Emulator::Shutdown via at_quick_exit).
        for (int i = 0; i < 100 && g_backup_status != WorkerStatus::NotStarted; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
    std::scoped_lock lk{g_backup_queue_mutex};
    g_backup_queue.clear();
}

bool NewRequest(Libraries::UserService::OrbisUserServiceUserId user_id, std::string_view title_id,
                std::string_view dir_name, OrbisSaveDataEventType origin) {
    auto save_path = SaveInstance::MakeDirSavePath(user_id, title_id, dir_name);

    if (g_backup_stopping ||
        (g_backup_status != WorkerStatus::Waiting && g_backup_status != WorkerStatus::Running)) {
        LOG_ERROR(Lib_SaveData, "Called backup while status is {}. Backup request to {} ignored",
                  magic_enum::enum_name(g_backup_status.load()), fmt::UTF(save_path.u8string()));
        return false;
    }
    {
        std::scoped_lock lk{g_backup_queue_mutex};
        for (const auto& it : g_backup_queue) {
            if (it.dir_name == dir_name) {
                LOG_TRACE(Lib_SaveData, "Backup request to {} ignored. Already queued", dir_name);
                return false;
            }
        }
        g_backup_queue.push_back(BackupRequest{
            .user_id = user_id,
            .title_id = std::string{title_id},
            .dir_name = std::string{dir_name},
            .origin = origin,
            .save_path = std::move(save_path),
        });
    }
    g_backup_thread_semaphore.release();
    return true;
}

bool Restore(const std::filesystem::path& save_path) {
    LOG_INFO(Lib_SaveData, "Restoring backup for {}", fmt::UTF(save_path.u8string()));
    std::unique_lock lk{g_backup_running_mutex};
    const auto backup_dir = MakeBackupPath(save_path);
    if (!fs::exists(save_path) || !fs::exists(backup_dir)) {
        return false;
    }
    for (const auto& entry : fs::directory_iterator(save_path)) {
        fs::remove_all(entry.path());
    }

    for (const auto& entry : fs::directory_iterator(backup_dir)) {
        fs::copy(entry.path(), save_path / entry.path().filename(), fs::copy_options::recursive);
    }

    return true;
}

std::unique_lock<std::mutex> LockForWrite() {
    return std::unique_lock{g_backup_running_mutex};
}

void MoveLegacyBackup(const std::filesystem::path& save_path) {
    std::unique_lock lk{g_backup_running_mutex};
    std::error_code ec;
    const auto legacy_dir = save_path / legacy_backup_dir;
    if (fs::is_directory(legacy_dir, ec)) {
        const auto backup_dir = MakeBackupPath(save_path);
        if (!fs::exists(backup_dir, ec)) {
            LOG_INFO(Lib_SaveData, "Moving backup of {} out of the save directory",
                     fmt::UTF(save_path.u8string()));
            fs::rename(legacy_dir, backup_dir, ec);
        }
        fs::remove_all(legacy_dir, ec);
    }
    for (const auto dir : legacy_backup_dirs_tmp) {
        fs::remove_all(save_path / dir, ec);
    }
}

WorkerStatus GetWorkerStatus() {
    return g_backup_status;
}

bool IsBackupExecutingFor(const std::filesystem::path& save_path) {
    std::scoped_lock lk{g_backup_queue_mutex};
    const auto& it =
        std::ranges::find(g_backup_queue, save_path, [](const auto& v) { return v.save_path; });
    return it != g_backup_queue.end() && !it->done;
}

bool HasPendingEvents() {
    std::scoped_lock lk{g_backup_queue_mutex};
    return !g_backup_queue.empty() || g_backup_status == WorkerStatus::Running;
}

std::filesystem::path MakeBackupPath(const std::filesystem::path& save_path) {
    return save_path.parent_path() / (std::string(backup_prefix) + save_path.filename().string());
}

std::optional<BackupRequest> PopLastEvent() {
    std::scoped_lock lk{g_backup_queue_mutex};
    if (g_result_queue.empty()) {
        return std::nullopt;
    }
    auto req = std::move(g_result_queue.front());
    g_result_queue.pop_front();
    return req;
}

void PushBackupEvent(BackupRequest&& req) {
    std::scoped_lock lk{g_backup_queue_mutex};
    g_result_queue.push_back(std::move(req));
    if (g_result_queue.size() > 20) {
        g_result_queue.pop_front();
    }
}

float GetProgress() {
    return static_cast<float>(g_backup_progress) / 100.0f;
}

void ClearProgress() {
    g_backup_progress = 0;
}

} // namespace Libraries::SaveData::Backup