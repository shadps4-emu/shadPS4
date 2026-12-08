// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::LibcInternal {
void RegisterlibSceLibcInternalCtype(HleModuleDefinition& module);
} // namespace Libraries::LibcInternal
