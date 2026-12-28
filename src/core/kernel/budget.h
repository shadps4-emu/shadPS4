// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <mutex>
#include <unordered_map>
#include "common/types.h"
#include "core/kernel/errno.h"

namespace Core {

constexpr u64 ORBIS_SYSTEM_MALLOC_LIMIT = 0xee800000ULL;
constexpr u64 ORBIS_SYSTEM_MLOCK_LIMIT = 0x30000000ULL;
constexpr u64 ORBIS_SYSTEM_MLOCK_LIMIT_DEV = 0x36e00000ULL;

enum class BudgetPtype : u8 {
    Invalid = 0,
    BigApp = 1,
    System = 2,
};

enum class VmContainer : u8 {
    System = 0,
    Game = 1,
};

struct BudgetState {
    mutable std::mutex mutex;
    std::array<u64, 3> mlock_used{};
    std::array<u64, 3> mlock_limit{};
    std::array<u64, 3> dmem_used{};
    std::array<u64, 3> dmem_limit{};
    std::array<u64, 3> malloc_limit{};
    std::unordered_map<s32, u64> mlock_used_by_pid;
    std::unordered_map<s32, u64> mlock_limit_by_pid;

    void SetMlockLimit(BudgetPtype ptype, u64 limit) {
        std::scoped_lock lock{mutex};
        mlock_limit[static_cast<u8>(ptype)] = limit;
    }

    void SetProcessMlockLimit(s32 pid, u64 limit) {
        if (pid == 0) {
            return;
        }
        std::scoped_lock lock{mutex};
        mlock_limit_by_pid[pid] = limit;
    }

    void ClearProcessMlock(s32 pid) {
        if (pid == 0) {
            return;
        }
        std::scoped_lock lock{mutex};
        mlock_used_by_pid.erase(pid);
        mlock_limit_by_pid.erase(pid);
    }

    void SetDmemLimit(BudgetPtype ptype, u64 limit) {
        std::scoped_lock lock{mutex};
        dmem_limit[static_cast<u8>(ptype)] = limit;
    }

    void SetMallocLimit(BudgetPtype ptype, u64 limit) {
        std::scoped_lock lock{mutex};
        malloc_limit[static_cast<u8>(ptype)] = limit;
    }

    u64 GetMlockLimit(BudgetPtype ptype) const {
        std::scoped_lock lock{mutex};
        return mlock_limit[static_cast<u8>(ptype)];
    }

    u64 GetMlockUsed(BudgetPtype ptype) const {
        std::scoped_lock lock{mutex};
        return mlock_used[static_cast<u8>(ptype)];
    }

    u64 GetAvailableMlock(BudgetPtype ptype) const {
        std::scoped_lock lock{mutex};
        const u8 idx = static_cast<u8>(ptype);
        return mlock_limit[idx] > mlock_used[idx] ? mlock_limit[idx] - mlock_used[idx] : 0;
    }

    u64 GetAvailableProcessMlock(s32 pid, BudgetPtype ptype) const {
        std::scoped_lock lock{mutex};
        const u8 idx = static_cast<u8>(ptype);
        const u64 global_avail =
            mlock_limit[idx] > mlock_used[idx] ? mlock_limit[idx] - mlock_used[idx] : 0;
        if (pid != 0 && ptype == BudgetPtype::BigApp) {
            if (const auto limit_it = mlock_limit_by_pid.find(pid);
                limit_it != mlock_limit_by_pid.end()) {
                const auto used_it = mlock_used_by_pid.find(pid);
                const u64 used = used_it != mlock_used_by_pid.end() ? used_it->second : 0;
                const u64 proc_avail = limit_it->second > used ? limit_it->second - used : 0;
                return std::min(global_avail, proc_avail);
            }
        }
        return global_avail;
    }

    KernelError ReserveWire(BudgetPtype ptype, u64 size, s32 owner_pid = 0) {
        if (ptype == BudgetPtype::Invalid) {
            return KernelError::Ok;
        }
        std::scoped_lock lock{mutex};
        const u8 idx = static_cast<u8>(ptype);
        if (mlock_limit[idx] < mlock_used[idx] || mlock_limit[idx] - mlock_used[idx] < size) {
            return KernelError::NoMem;
        }
        if (owner_pid != 0 && ptype == BudgetPtype::BigApp) {
            if (const auto limit_it = mlock_limit_by_pid.find(owner_pid);
                limit_it != mlock_limit_by_pid.end()) {
                const u64 used = mlock_used_by_pid[owner_pid];
                if (limit_it->second < used || limit_it->second - used < size) {
                    return KernelError::NoMem;
                }
            }
            mlock_used_by_pid[owner_pid] += size;
        }
        mlock_used[idx] += size;
        return KernelError::Ok;
    }

    void ReleaseWire(BudgetPtype ptype, u64 size, s32 owner_pid = 0) {
        if (ptype == BudgetPtype::Invalid) {
            return;
        }
        std::scoped_lock lock{mutex};
        const u8 idx = static_cast<u8>(ptype);
        mlock_used[idx] = (size <= mlock_used[idx]) ? mlock_used[idx] - size : 0;
        if (owner_pid != 0 && ptype == BudgetPtype::BigApp) {
            if (auto it = mlock_used_by_pid.find(owner_pid); it != mlock_used_by_pid.end()) {
                it->second = (size <= it->second) ? it->second - size : 0;
            }
        }
    }
};

} // namespace Core