// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include "common/types.h"

namespace Core {

std::array<u8, 16> GetPersistentOpenPsId();
std::array<u8, 16> GetPersistentDevKitIdPs(bool is_neo);

} // namespace Core
