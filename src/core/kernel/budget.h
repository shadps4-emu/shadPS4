// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <mutex>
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

    void SetMlockLimit(BudgetPtype ptype, u64 limit) {
        std::scoped_lock lock{mutex};
        mlock_limit[static_cast<u8>(ptype)] = limit;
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

    KernelError ReserveWire(BudgetPtype ptype, u64 size) {
        if (ptype == BudgetPtype::Invalid) {
            return KernelError::Ok;
        }
        std::scoped_lock lock{mutex};
        const u8 idx = static_cast<u8>(ptype);
        if (mlock_limit[idx] < mlock_used[idx] || mlock_limit[idx] - mlock_used[idx] < size) {
            return KernelError::NoMem;
        }
        mlock_used[idx] += size;
        return KernelError::Ok;
    }

    void ReleaseWire(BudgetPtype ptype, u64 size) {
        if (ptype == BudgetPtype::Invalid) {
            return;
        }
        std::scoped_lock lock{mutex};
        const u8 idx = static_cast<u8>(ptype);
        mlock_used[idx] = (size <= mlock_used[idx]) ? mlock_used[idx] - size : 0;
    }
};

} // namespace Core