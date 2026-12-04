// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::UsbStorage {
std::filesystem::path GetUsbMountPath(u32 device_id = 0);
void RegisterLib(HleModuleDefinition& module);
} // namespace Libraries::UsbStorage
