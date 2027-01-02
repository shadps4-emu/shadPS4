// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>
#include "common/polyfill_thread.h"

namespace Core {

namespace FileSys {
class MntPoints;
}

void InitializeVshEnvironment(const std::filesystem::path& user_dir,
                              const std::filesystem::path& host_system_data_dir,
                              FileSys::MntPoints* mnt, std::jthread& addon_icon_thread);

} // namespace Core
