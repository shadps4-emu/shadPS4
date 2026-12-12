// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <type_traits>

#include "common/scope_exit.h"
#include "common/types.h"
#include "core/libraries/kernel/orbis_error.h"

namespace Core {

/// Return address of the most recent guest call into an HLE function on this thread.
inline thread_local VAddr g_guest_caller_address{};
inline thread_local VAddr g_host_import_target{};
inline std::atomic<u32> g_active_hle_import_overrides{0};

inline std::atomic<VAddr (*)(const VAddr*) noexcept> g_lookup_hle_import_override{nullptr};

inline VAddr ResolveHleImportTarget(VAddr* slot) noexcept {
    if (g_active_hle_import_overrides.load(std::memory_order_acquire) != 0) [[unlikely]] {
        const auto lookup = g_lookup_hle_import_override.load(std::memory_order_relaxed);
        if (const VAddr override_target = lookup(slot); override_target != 0) {
            return override_target;
        }
    }
    return std::atomic_ref{*slot}.load(std::memory_order_relaxed);
}

template <auto f, bool posix_to_orbis = false>
struct HostCallWrapperImpl;

template <class ReturnType, class... Args, PS4_SYSV_ABI ReturnType (*func)(Args...),
          bool posix_to_orbis>
struct HostCallWrapperImpl<func, posix_to_orbis> {
    static ReturnType PS4_SYSV_ABI wrap(Args... args) {
        const VAddr previous_caller = g_guest_caller_address;
        if (g_host_import_target != reinterpret_cast<VAddr>(&wrap)) {
            g_guest_caller_address = reinterpret_cast<VAddr>(__builtin_return_address(0));
        }
        SCOPE_EXIT {
            g_guest_caller_address = previous_caller;
        };

        if constexpr (std::is_void_v<ReturnType>) {
            func(args...);
        } else {
            const ReturnType result = func(args...);
            if constexpr (posix_to_orbis) {
                static_assert(std::is_integral_v<ReturnType>,
                              "POSIX-to-Orbis conversion requires an integer result");
                if (result != 0) {
                    return static_cast<ReturnType>(static_cast<u32>(result) +
                                                   ORBIS_KERNEL_ERROR_UNKNOWN);
                }
            }
            return result;
        }
    }
};

} // namespace Core

template <auto function, bool posix_to_orbis = false>
u64 HleFunctionAddress() {
    using Wrapper = Core::HostCallWrapperImpl<function, posix_to_orbis>;
    return reinterpret_cast<u64>(&Wrapper::wrap);
}
