// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries::Kernel {

void RegisterSysCoreIpmiServices();
void CleanupProcessSysCoreIpmi(s32 pid);
void NotifySysCoreProcessExit(s32 pid, s32 app_id, bool is_app_exit);

} // namespace Libraries::Kernel
