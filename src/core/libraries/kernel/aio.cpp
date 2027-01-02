// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "aio.h"
#include "common/logging/log.h"
#include "core/file_sys/fs.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/threads/thread_state.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"
#include "file_system.h"

namespace Libraries::Kernel {

static constexpr s32 ORBIS_KERNEL_AIO_MAX_QUEUES = 512;
static constexpr s32 ORBIS_KERNEL_AIO_MAX_REQUESTS = 128;

namespace {

struct AioRequestSlot {
    bool allocated = false;
    bool cancelled = false;
    bool in_flight = false;
    bool is_write = false;
    s32 pid = 0;
    s32 state = ORBIS_KERNEL_ERROR_ESRCH;
    std::vector<OrbisKernelAioRWRequest> requests;
};

std::mutex g_aio_mutex;
std::condition_variable g_aio_queue_cv;
std::condition_variable g_aio_wait_cv;
std::array<AioRequestSlot, ORBIS_KERNEL_AIO_MAX_QUEUES> g_slots;
std::deque<OrbisKernelAioSubmitId> g_job_queue;
s32 g_id_index = 1;
bool g_aio_initialized = false;
bool g_stop_worker = false;

void AbortRemainingRequests(const AioRequestSlot& slot, size_t start_index) {
    for (size_t i = start_index; i < slot.requests.size(); i++) {
        if (slot.requests[i].result != nullptr) {
            slot.requests[i].result->state = ORBIS_KERNEL_AIO_STATE_ABORTED;
            slot.requests[i].result->returnValue = ORBIS_KERNEL_ERROR_ECANCELED;
        }
    }
}

void AioWorkerLoop() {
    while (true) {
        OrbisKernelAioSubmitId job_id = 0;
        std::vector<OrbisKernelAioRWRequest> reqs;
        bool is_write = false;

        {
            std::unique_lock lk{g_aio_mutex};
            g_aio_queue_cv.wait(lk, [] { return g_stop_worker || !g_job_queue.empty(); });
            if (g_stop_worker && g_job_queue.empty()) {
                return;
            }
            job_id = g_job_queue.front();
            g_job_queue.pop_front();

            auto& slot = g_slots[job_id];
            if (!slot.allocated) {
                continue;
            }
            if (slot.cancelled) {
                AbortRemainingRequests(slot, 0);
                slot.state = ORBIS_KERNEL_AIO_STATE_ABORTED;
                g_aio_wait_cv.notify_all();
                continue;
            }
            slot.in_flight = true;
            reqs = slot.requests;
            is_write = slot.is_write;
        }

        bool all_ok = true;
        bool cancelled_mid_batch = false;
        static constexpr u64 kMaxChunkSize = 0x100000;
        for (size_t i = 0; i < reqs.size(); i++) {
            const auto& req = reqs[i];
            u64 done = 0;
            bool req_aborted = false;
            s64 final_ret = 0;

            while (done < req.nbyte) {
                {
                    std::scoped_lock lk{g_aio_mutex};
                    const auto& slot = g_slots[job_id];
                    if (!slot.allocated || slot.cancelled) {
                        req_aborted = true;
                        break;
                    }
                }

                const u64 chunk = std::min<u64>(req.nbyte - done, kMaxChunkSize);
                void* chunk_buf = static_cast<u8*>(req.buf) + done;
                const s64 chunk_off = req.offset + static_cast<s64>(done);
                const s64 ret = is_write ? sceKernelPwrite(req.fd, chunk_buf, chunk, chunk_off)
                                         : sceKernelPread(req.fd, chunk_buf, chunk, chunk_off);
                if (ret < 0) {
                    final_ret = ret;
                    all_ok = false;
                    req_aborted = true;
                    break;
                }
                done += static_cast<u64>(ret);
                final_ret = static_cast<s64>(done);
                if (static_cast<u64>(ret) < chunk) {
                    break;
                }
            }

            if (req_aborted) {
                std::scoped_lock lk{g_aio_mutex};
                const auto& slot = g_slots[job_id];
                if (!slot.allocated || slot.cancelled) {
                    AbortRemainingRequests(slot, i);
                    cancelled_mid_batch = true;
                    break;
                }
            }

            {
                std::scoped_lock lk{g_aio_mutex};
                const auto& slot = g_slots[job_id];
                if (!slot.allocated || slot.cancelled) {
                    AbortRemainingRequests(slot, i);
                    cancelled_mid_batch = true;
                    break;
                }
            }

            if (req.result != nullptr) {
                req.result->state =
                    req_aborted ? ORBIS_KERNEL_AIO_STATE_ABORTED : ORBIS_KERNEL_AIO_STATE_COMPLETED;
                req.result->returnValue = final_ret;
            }
        }

        {
            std::scoped_lock lk{g_aio_mutex};
            auto& slot = g_slots[job_id];
            slot.in_flight = false;
            if (slot.allocated) {
                const bool completed = all_ok && !cancelled_mid_batch && !slot.cancelled;
                slot.state =
                    completed ? ORBIS_KERNEL_AIO_STATE_COMPLETED : ORBIS_KERNEL_AIO_STATE_ABORTED;
            }
        }
        g_aio_wait_cv.notify_all();
    }
}

struct AioWorkerHost {
    std::thread worker;

    void EnsureStarted() {
        if (!worker.joinable()) {
            g_stop_worker = false;
            worker = std::thread(AioWorkerLoop);
        }
    }

    ~AioWorkerHost() {
        {
            std::scoped_lock lk{g_aio_mutex};
            g_stop_worker = true;
        }
        g_aio_queue_cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }
};

AioWorkerHost g_worker_host;

s32 AllocateSlotLocked(std::vector<OrbisKernelAioRWRequest> reqs, bool is_write,
                       OrbisKernelAioSubmitId& out_id) {
    for (s32 attempt = 0; attempt < ORBIS_KERNEL_AIO_MAX_QUEUES - 1; attempt++) {
        const s32 candidate = g_id_index;
        g_id_index = (g_id_index + 1) % ORBIS_KERNEL_AIO_MAX_QUEUES;
        if (g_id_index == 0) {
            g_id_index = 1;
        }
        auto& slot = g_slots[candidate];
        if (slot.allocated || slot.in_flight) {
            continue;
        }
        slot.allocated = true;
        slot.cancelled = false;
        slot.is_write = is_write;
        slot.pid = Core::CurProc().pid;
        slot.state = ORBIS_KERNEL_ERROR_ESRCH;
        slot.state = ORBIS_KERNEL_AIO_STATE_PROCESSING;
        slot.requests = std::move(reqs);
        out_id = candidate;
        return ORBIS_OK;
    }
    return ORBIS_KERNEL_ERROR_EAGAIN;
}

bool IsValidSlotId(OrbisKernelAioSubmitId id) {
    return id > 0 && id < ORBIS_KERNEL_AIO_MAX_QUEUES;
}

s32 PollAioRequestsImpl(const OrbisKernelAioSubmitId* id, s32 num, s32* state) {
    if (state == nullptr || id == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    std::scoped_lock lk{g_aio_mutex};
    for (s32 i = 0; i < num; i++) {
        if (!IsValidSlotId(id[i]) || !g_slots[id[i]].allocated) {
            state[i] = ORBIS_KERNEL_ERROR_ESRCH;
        } else {
            state[i] = g_slots[id[i]].state;
        }
    }
    return ORBIS_OK;
}

s32 CancelAioRequestsImpl(const OrbisKernelAioSubmitId* id, s32 num, s32* state) {
    if (state == nullptr || id == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    bool woke_waiters = false;
    {
        std::scoped_lock lk{g_aio_mutex};
        for (s32 i = 0; i < num; i++) {
            if (!IsValidSlotId(id[i]) || !g_slots[id[i]].allocated) {
                state[i] = ORBIS_KERNEL_ERROR_ESRCH;
                continue;
            }
            auto& slot = g_slots[id[i]];
            if (slot.state == ORBIS_KERNEL_AIO_STATE_PROCESSING) {
                slot.cancelled = true;
                const auto it = std::find(g_job_queue.begin(), g_job_queue.end(), id[i]);
                if (it != g_job_queue.end()) {
                    g_job_queue.erase(it);
                    AbortRemainingRequests(slot, 0);
                    slot.state = ORBIS_KERNEL_AIO_STATE_ABORTED;
                    woke_waiters = true;
                }
            }
            state[i] = slot.state;
        }
    }
    if (woke_waiters) {
        g_aio_wait_cv.notify_all();
    }
    return ORBIS_OK;
}

s32 DeleteAioRequestsImpl(const OrbisKernelAioSubmitId* id, s32 num, s32* ret) {
    if (ret == nullptr || id == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    {
        std::scoped_lock lk{g_aio_mutex};
        for (s32 i = 0; i < num; i++) {
            if (!IsValidSlotId(id[i]) || !g_slots[id[i]].allocated) {
                ret[i] = ORBIS_KERNEL_ERROR_ESRCH;
                continue;
            }
            auto& slot = g_slots[id[i]];
            std::erase(g_job_queue, id[i]);
            slot.allocated = false;
            slot.cancelled = true;
            slot.state = ORBIS_KERNEL_ERROR_ESRCH;
            slot.requests.clear();
            ret[i] = ORBIS_OK;
        }
    }
    g_aio_wait_cv.notify_all();
    return ORBIS_OK;
}

s32 SubmitAioCommandsImpl(OrbisKernelAioRWRequest req[], s32 size, bool is_write, bool multiple,
                          OrbisKernelAioSubmitId id[]) {
    if (req == nullptr || id == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (size < 1 || size > ORBIS_KERNEL_AIO_MAX_REQUESTS) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    for (s32 i = 0; i < size; i++) {
        if (req[i].result == nullptr) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
    }

    {
        std::scoped_lock lk{g_aio_mutex};
        g_aio_initialized = true;
        g_worker_host.EnsureStarted();

        if (!multiple) {
            std::vector<OrbisKernelAioRWRequest> batch(req, req + size);
            OrbisKernelAioSubmitId assigned = 0;
            const s32 rc = AllocateSlotLocked(std::move(batch), is_write, assigned);
            if (rc != ORBIS_OK) {
                return rc;
            }
            id[0] = assigned;
            g_job_queue.push_back(assigned);
        } else {
            std::vector<OrbisKernelAioSubmitId> assigned_ids;
            assigned_ids.reserve(size);
            for (s32 i = 0; i < size; i++) {
                std::vector<OrbisKernelAioRWRequest> single{req[i]};
                OrbisKernelAioSubmitId assigned = 0;
                const s32 rc = AllocateSlotLocked(std::move(single), is_write, assigned);
                if (rc != ORBIS_OK) {
                    for (const auto rollback_id : assigned_ids) {
                        g_slots[rollback_id].allocated = false;
                        g_slots[rollback_id].state = ORBIS_KERNEL_ERROR_ESRCH;
                        g_slots[rollback_id].requests.clear();
                    }
                    return rc;
                }
                assigned_ids.push_back(assigned);
            }
            for (s32 i = 0; i < size; i++) {
                id[i] = assigned_ids[i];
                g_job_queue.push_back(assigned_ids[i]);
            }
        }
    }

    g_aio_queue_cv.notify_all();
    return ORBIS_OK;
}

s32 WaitAioRequestsImpl(const OrbisKernelAioSubmitId* id, s32 num, s32* state, u32 mode,
                        const u32* usec) {
    if (state == nullptr || id == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    const auto is_done = [mode](OrbisKernelAioSubmitId req_id) {
        if (!IsValidSlotId(req_id)) {
            return true;
        }
        const auto& slot = g_slots[req_id];
        if (!slot.allocated) {
            return true;
        }
        if (mode == 2) {
            return slot.state == ORBIS_KERNEL_AIO_STATE_COMPLETED ||
                   slot.state == ORBIS_KERNEL_AIO_STATE_ABORTED;
        }
        return slot.state != ORBIS_KERNEL_AIO_STATE_PROCESSING;
    };

    const auto all_or_any_done = [&]() {
        if (IsCurrentProcessTerminating()) {
            return true;
        }
        return (mode == 2) ? std::any_of(id, id + num, is_done)
                           : std::all_of(id, id + num, is_done);
    };

    std::unique_lock lk{g_aio_mutex};
    bool timed_out = false;
    {
        ScopedSafeSuspend safe_suspend;
        if (usec == nullptr) {
            g_aio_wait_cv.wait(lk, all_or_any_done);
        } else if (*usec == 0) {
            timed_out = !all_or_any_done();
        } else {
            timed_out =
                !g_aio_wait_cv.wait_for(lk, std::chrono::microseconds(*usec), all_or_any_done);
        }
    }
    if (IsCurrentProcessTerminating()) {
        lk.unlock();
        PthreadTestCancel();
    }

    for (s32 i = 0; i < num; i++) {
        state[i] = (IsValidSlotId(id[i]) && g_slots[id[i]].allocated) ? g_slots[id[i]].state
                                                                      : ORBIS_KERNEL_ERROR_ESRCH;
    }

    return timed_out ? ORBIS_KERNEL_ERROR_ETIMEDOUT : ORBIS_OK;
}

} // namespace

s32 PS4_SYSV_ABI sceKernelAioInitializeImpl(void* p, s32 size) {
    if (p == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    std::scoped_lock lk{g_aio_mutex};
    if (g_aio_initialized) {
        return ORBIS_KERNEL_ERROR_EBUSY;
    }
    if (size != static_cast<s32>(sizeof(OrbisKernelAioParam))) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    g_aio_initialized = true;
    g_worker_host.EnsureStarted();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelAioDeleteRequest(OrbisKernelAioSubmitId id, s32* ret) {
    return DeleteAioRequestsImpl(&id, 1, ret);
}

s32 PS4_SYSV_ABI sceKernelAioDeleteRequests(OrbisKernelAioSubmitId id[], s32 num, s32 ret[]) {
    if (num < 1 || num > ORBIS_KERNEL_AIO_MAX_REQUESTS) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return DeleteAioRequestsImpl(id, num, ret);
}

s32 PS4_SYSV_ABI sceKernelAioPollRequest(OrbisKernelAioSubmitId id, s32* state) {
    return PollAioRequestsImpl(&id, 1, state);
}

s32 PS4_SYSV_ABI sceKernelAioPollRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[]) {
    if (num < 1 || num > ORBIS_KERNEL_AIO_MAX_REQUESTS) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return PollAioRequestsImpl(id, num, state);
}

s32 PS4_SYSV_ABI sceKernelAioCancelRequest(OrbisKernelAioSubmitId id, s32* state) {
    return CancelAioRequestsImpl(&id, 1, state);
}

s32 PS4_SYSV_ABI sceKernelAioCancelRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[]) {
    if (num < 1 || num > ORBIS_KERNEL_AIO_MAX_REQUESTS) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return CancelAioRequestsImpl(id, num, state);
}

s32 PS4_SYSV_ABI sceKernelAioWaitRequest(OrbisKernelAioSubmitId id, s32* state, u32* usec) {
    return WaitAioRequestsImpl(&id, 1, state, 1, usec);
}

s32 PS4_SYSV_ABI sceKernelAioWaitRequests(OrbisKernelAioSubmitId id[], s32 num, s32 state[],
                                          u32 mode, u32* usec) {
    if (num < 1 || num > ORBIS_KERNEL_AIO_MAX_REQUESTS || (mode != 1 && mode != 2)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return WaitAioRequestsImpl(id, num, state, mode, usec);
}

s32 PS4_SYSV_ABI sceKernelAioSubmitReadCommands(OrbisKernelAioRWRequest req[], s32 size, s32 prio,
                                                OrbisKernelAioSubmitId* id) {
    return SubmitAioCommandsImpl(req, size, /*is_write=*/false, /*multiple=*/false, id);
}

s32 PS4_SYSV_ABI sceKernelAioSubmitReadCommandsMultiple(OrbisKernelAioRWRequest req[], s32 size,
                                                        s32 prio, OrbisKernelAioSubmitId id[]) {
    return SubmitAioCommandsImpl(req, size, /*is_write=*/false, /*multiple=*/true, id);
}

s32 PS4_SYSV_ABI sceKernelAioSubmitWriteCommands(OrbisKernelAioRWRequest req[], s32 size, s32 prio,
                                                 OrbisKernelAioSubmitId* id) {
    return SubmitAioCommandsImpl(req, size, /*is_write=*/true, /*multiple=*/false, id);
}

s32 PS4_SYSV_ABI sceKernelAioSubmitWriteCommandsMultiple(OrbisKernelAioRWRequest req[], s32 size,
                                                         s32 prio, OrbisKernelAioSubmitId id[]) {
    return SubmitAioCommandsImpl(req, size, /*is_write=*/true, /*multiple=*/true, id);
}

s32 PS4_SYSV_ABI sceKernelAioSetParam(OrbisKernelAioParam* param, u32 prio_mid, u32 prio_high,
                                      u32 enable_split, u32 read_split_size, u32 write_split_size) {
    if (param == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (prio_mid > 0x80 || prio_high > 0x80) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (enable_split == 0) {
        read_split_size = 0;
        write_split_size = 0;
    } else if (enable_split == 1) {
        if (read_split_size == 0 || read_split_size > 0x1000000 || write_split_size == 0 ||
            write_split_size > 0x1000000) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
    } else {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    param->queues[0] = {prio_mid, prio_high, enable_split, read_split_size, write_split_size};
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelAioInitializeParam(OrbisKernelAioParam* param) {
    if (param == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    static constexpr OrbisKernelAioParam DefaultParam = {{
        {0x20, 0x20, 1, 0x100000, 0x100000},
        {0x20, 0x20, 1, 0x100000, 0x100000},
        {0x20, 0x20, 0, 0, 0},
    }};
    *param = DefaultParam;
    return ORBIS_OK;
}

namespace {

constexpr s32 POSIX_AIO_CANCELED = 1;
constexpr s32 POSIX_AIO_NOTCANCELED = 2;
constexpr s32 POSIX_AIO_ALLDONE = 3;

constexpr s32 POSIX_LIO_NOP = 0;
constexpr s32 POSIX_LIO_WRITE = 1;
constexpr s32 POSIX_LIO_READ = 2;
constexpr s32 POSIX_LIO_SYNC = 3;

constexpr s32 POSIX_SIGEV_NONE = 0;
constexpr s32 POSIX_SIGEV_SIGNAL = 1;
constexpr s32 POSIX_SIGEV_KEVENT = 3;
constexpr s32 POSIX_SIGEV_THREAD_ID = 4;
constexpr s32 POSIX_AIO_LISTIO_MAX = 16;

struct PosixAioJob {
    u64 id = 0;
    s32 pid = 0;
    OrbisPosixAiocb* uaiocb = nullptr;
    s32 fd = -1;
    s32 opcode = POSIX_LIO_NOP;
    s64 offset = 0;
    void* buf = nullptr;
    u64 nbytes = 0;
    OrbisKernelSigevent sigevent{};
    bool running = false;
    bool finished = false;
    s64 status = -1;
    s64 error = POSIX_EINPROGRESS;
};

std::mutex g_posix_aio_mutex;
std::condition_variable g_posix_aio_queue_cv;
std::condition_variable g_posix_aio_done_cv;
std::deque<std::shared_ptr<PosixAioJob>> g_posix_aio_queue;
std::vector<std::shared_ptr<PosixAioJob>> g_posix_aio_all;
u64 g_next_posix_aio_id = 1;
bool g_posix_aio_stop = false;

void DeliverPosixAioSigevent(const PosixAioJob& job) {
    const s32 notify = job.sigevent.sigev_notify;
    if (notify == POSIX_SIGEV_KEVENT) {
        if (auto equeue = GetEqueue(job.sigevent.sigev_signo)) {
            equeue->TriggerEvent(reinterpret_cast<uintptr_t>(job.uaiocb),
                                 OrbisKernelEvent::Filter::Aio, nullptr);
        }
        return;
    }
    if (notify == POSIX_SIGEV_SIGNAL) {
        posix_kill(job.pid, job.sigevent.sigev_signo);
        return;
    }
    if (notify == POSIX_SIGEV_THREAD_ID) {
        const s32 target_tid = static_cast<s32>(job.sigevent.spare[0] & 0xffffffffULL);
        auto* thread_state = ThrState::Instance();
        Pthread* target_td = nullptr;
        {
            std::scoped_lock lk{thread_state->thread_list_lock};
            for (Pthread* td : thread_state->threads) {
                if (td != nullptr && td->tid.load(std::memory_order_acquire) == target_tid &&
                    td->GetHostContext() != nullptr &&
                    td->GetHostContext()->owner_proc != nullptr &&
                    td->GetHostContext()->owner_proc->pid == job.pid) {
                    target_td = td;
                    break;
                }
            }
        }
        if (target_td != nullptr) {
            target_td->QueueSignal(job.sigevent.sigev_signo);
            if (!target_td->IsSignalBlocked(job.sigevent.sigev_signo)) {
                target_td->WakeForSignal();
            }
        }
    }
}

void PosixAioWorkerLoop() {
    while (true) {
        std::shared_ptr<PosixAioJob> job;
        {
            std::unique_lock lk{g_posix_aio_mutex};
            g_posix_aio_queue_cv.wait(
                lk, [] { return g_posix_aio_stop || !g_posix_aio_queue.empty(); });
            if (g_posix_aio_stop && g_posix_aio_queue.empty()) {
                return;
            }
            job = std::move(g_posix_aio_queue.front());
            g_posix_aio_queue.pop_front();
            if (job->finished) {
                continue;
            }
            job->running = true;
        }

        s64 status = -1;
        s64 err = 0;
        *__Error() = 0;
        if (job->opcode == POSIX_LIO_READ) {
            status = posix_pread(job->fd, job->buf, job->nbytes, job->offset);
            if (status < 0) {
                err = *__Error();
            }
        } else if (job->opcode == POSIX_LIO_WRITE) {
            status = posix_pwrite(job->fd, job->buf, job->nbytes, job->offset);
            if (status < 0) {
                err = *__Error();
            }
        } else if (job->opcode == POSIX_LIO_SYNC) {
            status = posix_fsync(job->fd);
            if (status < 0) {
                err = *__Error();
            }
        }

        {
            std::scoped_lock lk{g_posix_aio_mutex};
            job->running = false;
            job->finished = true;
            job->status = status;
            job->error = err;
        }
        DeliverPosixAioSigevent(*job);
        g_posix_aio_done_cv.notify_all();
    }
}

struct PosixAioWorkerHost {
    std::thread worker;

    void EnsureStarted() {
        if (!worker.joinable()) {
            g_posix_aio_stop = false;
            worker = std::thread(PosixAioWorkerLoop);
        }
    }

    ~PosixAioWorkerHost() {
        {
            std::scoped_lock lk{g_posix_aio_mutex};
            g_posix_aio_stop = true;
        }
        g_posix_aio_queue_cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }
};

PosixAioWorkerHost g_posix_worker_host;

s32 SubmitPosixAio(OrbisPosixAiocb* iocb, s32 opcode) {
    if (iocb == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }

    iocb->aiocb_private.status = -1;
    iocb->aiocb_private.error = 0;
    iocb->aiocb_private.kernelinfo = reinterpret_cast<void*>(static_cast<intptr_t>(-1));

    const auto& sev = iocb->aio_sigevent;
    if (sev.sigev_notify != POSIX_SIGEV_NONE && sev.sigev_notify != POSIX_SIGEV_SIGNAL &&
        sev.sigev_notify != POSIX_SIGEV_KEVENT && sev.sigev_notify != POSIX_SIGEV_THREAD_ID) {
        iocb->aiocb_private.error = POSIX_EINVAL;
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if ((sev.sigev_notify == POSIX_SIGEV_SIGNAL || sev.sigev_notify == POSIX_SIGEV_THREAD_ID) &&
        (sev.sigev_signo < 1 || sev.sigev_signo > 128)) {
        iocb->aiocb_private.error = POSIX_EINVAL;
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = handles->GetFile(iocb->aio_fildes);
    if (file == nullptr) {
        iocb->aiocb_private.error = POSIX_EBADF;
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (opcode == POSIX_LIO_READ && file->IsWriteOnly()) {
        iocb->aiocb_private.error = POSIX_EBADF;
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (opcode == POSIX_LIO_WRITE && file->IsReadOnly()) {
        iocb->aiocb_private.error = POSIX_EBADF;
        *__Error() = POSIX_EBADF;
        return -1;
    }
    if (opcode == POSIX_LIO_SYNC && file->type != Core::FileSys::FileType::Regular) {
        iocb->aiocb_private.error = POSIX_EINVAL;
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (opcode != POSIX_LIO_SYNC && opcode != POSIX_LIO_NOP &&
        (iocb->aio_offset < 0 || (iocb->aio_nbytes > 0 && iocb->aio_buf == nullptr))) {
        const s32 err = iocb->aio_offset < 0 ? POSIX_EINVAL : POSIX_EFAULT;
        iocb->aiocb_private.error = err;
        *__Error() = err;
        return -1;
    }
    if (opcode == POSIX_LIO_NOP) {
        return 0;
    }

    if (sev.sigev_notify == POSIX_SIGEV_KEVENT) {
        auto equeue = GetEqueue(sev.sigev_signo);
        if (!equeue) {
            iocb->aiocb_private.error = POSIX_EBADF;
            *__Error() = POSIX_EBADF;
            return -1;
        }
        EqueueEvent ev{};
        ev.event.ident = reinterpret_cast<uintptr_t>(iocb);
        ev.event.filter = OrbisKernelEvent::Filter::Aio;
        ev.event.flags = OrbisKernelEvent::Flags::Add | OrbisKernelEvent::Flags::Enable |
                         OrbisKernelEvent::Flags::Flag1;
        ev.event.udata = reinterpret_cast<void*>(sev.sigev_value);
        if (!equeue->AddEvent(ev)) {
            iocb->aiocb_private.error = POSIX_ENOMEM;
            *__Error() = POSIX_ENOMEM;
            return -1;
        }
    }

    auto job = std::make_shared<PosixAioJob>();
    job->pid = Core::CurProc().pid;
    job->uaiocb = iocb;
    job->fd = iocb->aio_fildes;
    job->opcode = opcode;
    job->offset = iocb->aio_offset;
    job->buf = const_cast<void*>(iocb->aio_buf);
    job->nbytes = iocb->aio_nbytes;
    job->sigevent = sev;

    {
        std::scoped_lock lk{g_posix_aio_mutex};
        g_posix_worker_host.EnsureStarted();
        job->id = g_next_posix_aio_id++;
        iocb->aiocb_private.kernelinfo = reinterpret_cast<void*>(static_cast<uintptr_t>(job->id));
        iocb->aiocb_private.error = POSIX_EINPROGRESS;
        g_posix_aio_all.push_back(job);
        g_posix_aio_queue.push_back(job);
    }
    g_posix_aio_queue_cv.notify_one();
    return 0;
}

std::optional<std::chrono::steady_clock::duration> TimespecDuration(
    const OrbisKernelTimespec* timeout, bool& invalid) {
    invalid = false;
    if (timeout == nullptr) {
        return std::nullopt;
    }
    if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1'000'000'000) {
        invalid = true;
        return std::nullopt;
    }
    return std::chrono::seconds(timeout->tv_sec) + std::chrono::nanoseconds(timeout->tv_nsec);
}

} // namespace

s32 PS4_SYSV_ABI posix_aio_read(OrbisPosixAiocb* iocb) {
    return SubmitPosixAio(iocb, POSIX_LIO_READ);
}

s32 PS4_SYSV_ABI posix_aio_write(OrbisPosixAiocb* iocb) {
    return SubmitPosixAio(iocb, POSIX_LIO_WRITE);
}

s32 PS4_SYSV_ABI posix_aio_fsync(s32 op, OrbisPosixAiocb* iocb) {
    if (op != ORBIS_KERNEL_O_SYNC) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return SubmitPosixAio(iocb, POSIX_LIO_SYNC);
}

s64 PS4_SYSV_ABI posix_aio_return(OrbisPosixAiocb* iocb) {
    if (iocb == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    s64 status = -1;
    s64 error = POSIX_EINVAL;
    bool found = false;
    {
        std::scoped_lock lk{g_posix_aio_mutex};
        for (auto it = g_posix_aio_all.begin(); it != g_posix_aio_all.end(); ++it) {
            const auto& job = *it;
            if (job->pid == pid && job->uaiocb == iocb && job->finished) {
                status = job->status;
                error = job->error;
                g_posix_aio_all.erase(it);
                found = true;
                break;
            }
        }
    }
    if (!found) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    iocb->aiocb_private.status = status;
    iocb->aiocb_private.error = error;
    if (error != 0) {
        *__Error() = static_cast<s32>(error);
        return -1;
    }
    return status;
}

s32 PS4_SYSV_ABI posix_aio_error(const OrbisPosixAiocb* iocb) {
    if (iocb == nullptr) {
        return POSIX_EINVAL;
    }
    const s32 pid = Core::CurProc().pid;
    {
        std::scoped_lock lk{g_posix_aio_mutex};
        for (const auto& job : g_posix_aio_all) {
            if (job->pid == pid && job->uaiocb == iocb) {
                return job->finished ? static_cast<s32>(job->error) : POSIX_EINPROGRESS;
            }
        }
    }
    if (iocb->aiocb_private.status == -1 && iocb->aiocb_private.error != 0) {
        return static_cast<s32>(iocb->aiocb_private.error);
    }
    return POSIX_EINVAL;
}

s32 PS4_SYSV_ABI posix_aio_suspend(const OrbisPosixAiocb* const list[], s32 nent,
                                   const OrbisKernelTimespec* timeout) {
    if (nent < 0 || nent > POSIX_AIO_LISTIO_MAX) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    bool invalid = false;
    const auto rel_timeout = TimespecDuration(timeout, invalid);
    if (invalid) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (nent > 0 && list == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (nent == 0) {
        return 0;
    }

    const s32 pid = Core::CurProc().pid;
    const auto ready = [&]() {
        if (IsCurrentProcessTerminating()) {
            return true;
        }
        bool any_tracked = false;
        for (const auto& job : g_posix_aio_all) {
            if (job->pid != pid) {
                continue;
            }
            for (s32 i = 0; i < nent; ++i) {
                if (list[i] == job->uaiocb) {
                    any_tracked = true;
                    if (job->finished) {
                        return true;
                    }
                }
            }
        }
        return !any_tracked;
    };

    std::unique_lock lk{g_posix_aio_mutex};
    bool timed_out = false;
    {
        ScopedSafeSuspend safe_suspend;
        if (rel_timeout) {
            timed_out = !g_posix_aio_done_cv.wait_for(lk, *rel_timeout, ready);
        } else {
            g_posix_aio_done_cv.wait(lk, ready);
        }
    }
    if (IsCurrentProcessTerminating()) {
        *__Error() = POSIX_EINTR;
        return -1;
    }
    if (timed_out) {
        *__Error() = POSIX_EAGAIN;
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_aio_cancel(s32 fd, OrbisPosixAiocb* iocb) {
    auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    if (handles->GetFile(fd) == nullptr) {
        *__Error() = POSIX_EBADF;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    s32 cancelled = 0;
    s32 not_cancelled = 0;
    {
        std::scoped_lock lk{g_posix_aio_mutex};
        for (const auto& job : g_posix_aio_all) {
            if (job->pid != pid || job->fd != fd || (iocb != nullptr && job->uaiocb != iocb) ||
                job->finished) {
                continue;
            }
            if (job->running) {
                ++not_cancelled;
                continue;
            }
            std::erase(g_posix_aio_queue, job);
            job->finished = true;
            job->status = -1;
            job->error = POSIX_ECANCELED;
            ++cancelled;
        }
    }
    if (cancelled > 0) {
        g_posix_aio_done_cv.notify_all();
    }
    if (iocb != nullptr && cancelled > 0) {
        return POSIX_AIO_CANCELED;
    }
    if (not_cancelled > 0) {
        return POSIX_AIO_NOTCANCELED;
    }
    if (cancelled > 0) {
        return POSIX_AIO_CANCELED;
    }
    return POSIX_AIO_ALLDONE;
}

s64 PS4_SYSV_ABI posix_aio_waitcomplete(OrbisPosixAiocb** iocbp,
                                        const OrbisKernelTimespec* timeout) {
    if (iocbp == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    *iocbp = nullptr;
    bool invalid = false;
    const auto rel_timeout = TimespecDuration(timeout, invalid);
    if (invalid) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }

    const s32 pid = Core::CurProc().pid;
    auto find_finished = [&]() {
        return std::find_if(g_posix_aio_all.begin(), g_posix_aio_all.end(),
                            [pid](const auto& job) { return job->pid == pid && job->finished; });
    };

    std::unique_lock lk{g_posix_aio_mutex};
    const auto ready = [&]() {
        return IsCurrentProcessTerminating() || find_finished() != g_posix_aio_all.end();
    };
    bool timed_out = false;
    {
        ScopedSafeSuspend safe_suspend;
        if (rel_timeout) {
            timed_out = !g_posix_aio_done_cv.wait_for(lk, *rel_timeout, ready);
        } else {
            g_posix_aio_done_cv.wait(lk, ready);
        }
    }
    if (IsCurrentProcessTerminating()) {
        *__Error() = POSIX_EINTR;
        return -1;
    }
    auto it = find_finished();
    if (it == g_posix_aio_all.end()) {
        *__Error() = timed_out ? POSIX_EAGAIN : POSIX_EINVAL;
        return -1;
    }
    auto job = std::move(*it);
    g_posix_aio_all.erase(it);
    lk.unlock();

    *iocbp = job->uaiocb;
    if (job->uaiocb != nullptr) {
        job->uaiocb->aiocb_private.status = job->status;
        job->uaiocb->aiocb_private.error = job->error;
    }
    if (job->error != 0) {
        *__Error() = static_cast<s32>(job->error);
        return -1;
    }
    return job->status;
}

void CleanupProcessAio(s32 pid) {
    bool woke_waiters = false;
    {
        std::scoped_lock lk{g_aio_mutex};
        for (s32 id = 1; id < ORBIS_KERNEL_AIO_MAX_QUEUES; ++id) {
            auto& slot = g_slots[id];
            if (!slot.allocated || slot.pid != pid) {
                continue;
            }
            std::erase(g_job_queue, id);
            slot.cancelled = true;
            if (slot.in_flight) {
                slot.allocated = false;
            } else {
                AbortRemainingRequests(slot, 0);
                slot.allocated = false;
                slot.state = ORBIS_KERNEL_ERROR_ESRCH;
                slot.requests.clear();
            }
            woke_waiters = true;
        }
    }
    if (woke_waiters) {
        g_aio_wait_cv.notify_all();
    }

    bool woke_posix_waiters = false;
    {
        std::scoped_lock lk{g_posix_aio_mutex};
        for (auto it = g_posix_aio_all.begin(); it != g_posix_aio_all.end();) {
            const auto& job = *it;
            if (job->pid != pid) {
                ++it;
                continue;
            }
            std::erase(g_posix_aio_queue, job);
            job->finished = true;
            job->status = -1;
            job->error = POSIX_ECANCELED;
            woke_posix_waiters = true;
            it = job->running ? std::next(it) : g_posix_aio_all.erase(it);
        }
    }
    if (woke_posix_waiters) {
        g_posix_aio_done_cv.notify_all();
    }
}

void RegisterAio(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&sceKernelAioCancelRequest>("fR521KIGgb8");
    lib.Export<&sceKernelAioCancelRequests>("3Lca1XBrQdY");
    lib.Export<&sceKernelAioDeleteRequest>("5TgME6AYty4");
    lib.Export<&sceKernelAioDeleteRequests>("Ft3EtsZzAoY");
    lib.Export<&sceKernelAioInitializeImpl>("vYU8P9Td2Zo");
    lib.Export<&sceKernelAioInitializeParam>("nu4a0-arQis");
    lib.Export<&sceKernelAioPollRequest>("2pOuoWoCxdk");
    lib.Export<&sceKernelAioPollRequests>("o7O4z3jwKzo");
    lib.Export<&sceKernelAioSetParam>("9WK-vhNXimw");
    lib.Export<&sceKernelAioSubmitReadCommands>("HgX7+AORI58");
    lib.Export<&sceKernelAioSubmitReadCommandsMultiple>("lXT0m3P-vs4");
    lib.Export<&sceKernelAioSubmitWriteCommands>("XQ8C8y+de+E");
    lib.Export<&sceKernelAioSubmitWriteCommandsMultiple>("xT3Cpz0yh6Y");
    lib.Export<&sceKernelAioWaitRequest>("KOF-oJbQVvc");
    lib.Export<&sceKernelAioWaitRequests>("lgK+oIWkJyA");
}

} // namespace Libraries::Kernel
