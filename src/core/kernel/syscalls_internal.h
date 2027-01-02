// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <optional>

#include "common/types.h"

namespace Core {

s32 ParseRelTimespec(VAddr uaddr2, std::optional<std::chrono::nanoseconds>& out);
s32 DispatchUmtxOp(VAddr obj, s32 op, u64 val, VAddr uaddr1, VAddr uaddr2);
void WakeSimpleUmtxKey(VAddr obj);
void WakeProcessUmtxQueues(s32 pid);

} // namespace Core
