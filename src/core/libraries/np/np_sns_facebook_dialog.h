// SPDX-FileCopyrightText: Copyright 2025 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Np::NpSnsFacebookDialog {

void RegisterLib(HleModuleDefinition& module);
} // namespace Libraries::Np::NpSnsFacebookDialog