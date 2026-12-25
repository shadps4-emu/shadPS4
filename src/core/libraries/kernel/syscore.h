// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries::Kernel {

void RegisterSysCoreIpmiServices();
void CleanupProcessSysCoreIpmi(s32 pid);

} // namespace Libraries::Kernel
