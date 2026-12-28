// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/kernel/process.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"

namespace Core {

namespace {

constexpr s32 InitialPrimaryPid = 100;
constexpr s32 InitialChildPid = 101;
constexpr s32 PosixWnohang = 0x1;
constexpr s32 PosixWuntraced = 0x2;
constexpr s32 PosixWcontinued = 0x4;
constexpr s32 PosixWnowait = 0x8;
constexpr s32 PosixWlinuxclone = static_cast<s32>(0x80000000);
constexpr s32 ValidWaitOptions =
    PosixWnohang | PosixWuntraced | PosixWcontinued | PosixWnowait | PosixWlinuxclone;

std::mutex g_proc_mutex;
std::condition_variable g_proc_cv;
s32 g_next_pid = InitialChildPid;
std::unordered_map<s32, std::shared_ptr<Proc>> g_procs_by_pid;

std::shared_ptr<Proc>& PrimaryProcHolder() {
    static std::shared_ptr<Proc> primary = [] {
        auto proc = std::make_shared<Proc>();
        proc->pid = InitialPrimaryPid;
        proc->pgid = InitialPrimaryPid;
        proc->sid = InitialPrimaryPid;
        std::scoped_lock lk{g_proc_mutex};
        g_procs_by_pid.emplace(proc->pid, proc);
        g_primary_proc_ptr.store(proc.get(), std::memory_order_release);
        return proc;
    }();
    return primary;
}

} // namespace

Proc& PrimaryProc() {
    return *PrimaryProcHolder();
}

Proc& CurProc() {
    if (g_tls_cur_proc != nullptr) {
        return *g_tls_cur_proc;
    }
    return PrimaryProc();
}

void SetCurProc(Proc* proc) {
    g_tls_cur_proc = proc;
}

ScopedCurProc::ScopedCurProc(Proc* next) : prev_{g_tls_cur_proc} {
    g_tls_cur_proc = next;
}

ScopedCurProc::~ScopedCurProc() {
    g_tls_cur_proc = prev_;
}

std::shared_ptr<Proc> CreateProc(s32 ppid, s32 app_id, s32 process_type, std::string name,
                                 bool is_primary_process) {
    PrimaryProcHolder();
    auto proc = std::make_shared<Proc>();
    std::scoped_lock lk{g_proc_mutex};
    while (g_next_pid == InitialPrimaryPid || g_procs_by_pid.contains(g_next_pid)) {
        ++g_next_pid;
        if (g_next_pid >= 100000) {
            g_next_pid = InitialChildPid;
        }
    }
    proc->pid = g_next_pid++;
    proc->ppid = ppid;
    proc->app_id = app_id;
    proc->process_type = process_type;
    proc->is_primary_process = is_primary_process;
    if (const auto parent_it = g_procs_by_pid.find(ppid); parent_it != g_procs_by_pid.end()) {
        proc->pgid = parent_it->second->pgid != 0 ? parent_it->second->pgid : ppid;
        proc->sid = parent_it->second->sid != 0 ? parent_it->second->sid : ppid;
    } else {
        proc->pgid = proc->pid;
        proc->sid = proc->pid;
    }
    if (!name.empty()) {
        proc->process_name = std::move(name);
    }
    g_procs_by_pid.emplace(proc->pid, proc);
    return proc;
}

std::shared_ptr<Proc> FindProc(s32 pid) {
    PrimaryProcHolder();
    std::scoped_lock lk{g_proc_mutex};
    const auto it = g_procs_by_pid.find(pid);
    return it != g_procs_by_pid.end() ? it->second : nullptr;
}

std::shared_ptr<Proc> FindProcByAppId(s32 app_id) {
    PrimaryProcHolder();
    std::scoped_lock lk{g_proc_mutex};
    std::shared_ptr<Proc> live_child;
    std::shared_ptr<Proc> exited_primary;
    std::shared_ptr<Proc> exited_child;
    for (const auto& [pid, proc] : g_procs_by_pid) {
        if (proc->app_id != app_id) {
            continue;
        }
        if (!proc->exited) {
            if (proc->is_primary_process) {
                return proc;
            }
            if (!live_child) {
                live_child = proc;
            }
        } else if (proc->is_primary_process) {
            if (!exited_primary) {
                exited_primary = proc;
            }
        } else if (!exited_child) {
            exited_child = proc;
        }
    }
    if (live_child) {
        return live_child;
    }
    return exited_primary ? exited_primary : exited_child;
}

void EraseProc(s32 pid) {
    if (pid == InitialPrimaryPid) {
        return;
    }
    {
        std::scoped_lock lk{g_proc_mutex};
        g_procs_by_pid.erase(pid);
    }
    g_proc_cv.notify_all();
}

std::vector<std::shared_ptr<Proc>> ListProcs() {
    PrimaryProcHolder();
    std::scoped_lock lk{g_proc_mutex};
    std::vector<std::shared_ptr<Proc>> result;
    result.reserve(g_procs_by_pid.size());
    for (const auto& [pid, proc] : g_procs_by_pid) {
        result.push_back(proc);
    }
    return result;
}

void MarkProcExited(s32 pid, s32 exit_code, s32 term_sig) {
    const s32 encoded_status = term_sig != 0 ? (term_sig & 0x7f) : ((exit_code & 0xff) << 8);
    std::vector<std::shared_ptr<Proc>> orphan_zombies;
    {
        std::scoped_lock lk{g_proc_mutex};
        const auto it = g_procs_by_pid.find(pid);
        if (it == g_procs_by_pid.end()) {
            return;
        }
        const auto& proc = it->second;
        {
            std::scoped_lock slk{proc->state_mutex};
            proc->exited = true;
            proc->exit_status = encoded_status;
        }
        if (proc->pid != InitialPrimaryPid) {
            proc->terminating.store(true, std::memory_order_release);
        }
        for (auto child_it = g_procs_by_pid.begin(); child_it != g_procs_by_pid.end();) {
            auto& child = child_it->second;
            if (child->pid != pid && child->ppid == pid) {
                child->ppid = InitialPrimaryPid;
                if (child->exited) {
                    orphan_zombies.push_back(child);
                    child_it = g_procs_by_pid.erase(child_it);
                    continue;
                }
            }
            ++child_it;
        }
    }
    for (const auto& zombie : orphan_zombies) {
        Libraries::Kernel::FinalizeExitedChildProcess(*zombie);
    }
    g_proc_cv.notify_all();
}

void WakeProcWaiters() {
    g_proc_cv.notify_all();
}

s32 ReapChildProc(s32 parent_pid, s32 target_pid, s32 options, s32* status_out, s32* out_errno) {
    if ((options & ~ValidWaitOptions) != 0) {
        if (out_errno != nullptr) {
            *out_errno = POSIX_EINVAL;
        }
        return -1;
    }

    std::unique_lock lk{g_proc_mutex};
    std::shared_ptr<Proc> parent_proc;
    if (const auto pit = g_procs_by_pid.find(parent_pid); pit != g_procs_by_pid.end()) {
        parent_proc = pit->second;
    }
    const s32 parent_pgid =
        (parent_proc && parent_proc->pgid != 0) ? parent_proc->pgid : parent_pid;
    const s32 match_pid = target_pid == 0 ? -parent_pgid : target_pid;

    const auto matches_target = [&](const std::shared_ptr<Proc>& proc) -> bool {
        if (proc->ppid != parent_pid) {
            return false;
        }
        if (match_pid == -1) {
            return true;
        }
        if (match_pid > 0) {
            return proc->pid == match_pid;
        }
        const s32 child_pgid = proc->pgid != 0 ? proc->pgid : proc->pid;
        return child_pgid == -match_pid;
    };

    for (;;) {
        bool has_candidate = false;
        std::shared_ptr<Proc> exited_child;
        s32 reaped_status = 0;

        for (const auto& [pid, proc] : g_procs_by_pid) {
            if (!matches_target(proc)) {
                continue;
            }
            has_candidate = true;
            std::scoped_lock slk{proc->state_mutex};
            if (proc->exited) {
                exited_child = proc;
                reaped_status = proc->exit_status;
                break;
            }
        }

        if (exited_child) {
            const s32 reaped_pid = exited_child->pid;
            const bool keep_zombie = (options & PosixWnowait) != 0;
            if (!keep_zombie) {
                g_procs_by_pid.erase(reaped_pid);
            }
            lk.unlock();
            if (!keep_zombie) {
                Libraries::Kernel::FinalizeExitedChildProcess(*exited_child);
            }
            if (status_out != nullptr) {
                *status_out = reaped_status;
            }
            return reaped_pid;
        }

        if (!has_candidate) {
            if (out_errno != nullptr) {
                *out_errno = POSIX_ECHILD;
            }
            return -1;
        }

        if ((options & PosixWnohang) != 0) {
            return 0;
        }

        if (parent_proc && parent_proc->terminating.load(std::memory_order_acquire)) {
            if (out_errno != nullptr) {
                *out_errno = POSIX_EINTR;
            }
            return -1;
        }

        g_proc_cv.wait(lk);
    }
}

} // namespace Core
