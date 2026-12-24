// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/process.h"

namespace Core {

namespace {

constexpr s32 InitialPrimaryPid = 100;
constexpr s32 InitialChildPid = 101;
constexpr s32 PosixWnohang = 1;

std::mutex g_proc_mutex;
s32 g_next_pid = InitialChildPid;
std::unordered_map<s32, std::shared_ptr<Proc>> g_procs_by_pid;

std::shared_ptr<Proc>& PrimaryProcHolder() {
    static std::shared_ptr<Proc> primary = [] {
        auto proc = std::make_shared<Proc>();
        proc->pid = InitialPrimaryPid;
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
    std::scoped_lock lk{g_proc_mutex};
    g_procs_by_pid.erase(pid);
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

void MarkProcExited(s32 pid, s32 exit_code) {
    auto proc = FindProc(pid);
    if (!proc) {
        return;
    }
    {
        std::scoped_lock lk{proc->state_mutex};
        proc->exited = true;
        proc->exit_status = exit_code;
    }
    if (proc->pid != PrimaryProc().pid) {
        proc->terminating.store(true, std::memory_order_release);
    }
    proc->exit_cv.notify_all();
}

s32 ReapChildProc(s32 parent_pid, s32 target_pid, s32 options, s32* status_out) {
    auto matches_target = [&](const std::shared_ptr<Proc>& proc) -> bool {
        if (proc->ppid != parent_pid) {
            return false;
        }
        return target_pid == -1 || target_pid == 0 || proc->pid == target_pid;
    };

    for (;;) {
        std::shared_ptr<Proc> candidate;
        std::shared_ptr<Proc> exited_child;
        {
            std::scoped_lock lk{g_proc_mutex};
            for (const auto& [pid, proc] : g_procs_by_pid) {
                if (!matches_target(proc)) {
                    continue;
                }
                std::scoped_lock slk{proc->state_mutex};
                if (proc->exited) {
                    exited_child = proc;
                    break;
                }
                if (!candidate) {
                    candidate = proc;
                }
            }
            if (exited_child) {
                g_procs_by_pid.erase(exited_child->pid);
            }
        }
        if (exited_child) {
            const s32 reaped_pid = exited_child->pid;
            const s32 reaped_status = (exited_child->exit_status & 0xff) << 8;
            Libraries::Kernel::FinalizeExitedChildProcess(*exited_child);
            if (status_out != nullptr) {
                *status_out = reaped_status;
            }
            return reaped_pid;
        }
        if (!candidate) {
            return -1;
        }
        if ((options & PosixWnohang) != 0) {
            return 0;
        }
        std::unique_lock slk{candidate->state_mutex};
        candidate->exit_cv.wait(slk, [&] { return candidate->exited; });
    }
}

} // namespace Core
