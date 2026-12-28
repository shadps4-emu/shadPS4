// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <string_view>
#include <vector>
#include "common/types.h"
#include "core/file_sys/ifile.h"

namespace Core::FileSys {

class MntPoints;

[[nodiscard]] bool HasVirtualPkgVerifyAllowance();
[[nodiscard]] bool ConsumeVirtualPkgVerifyAllowance();
void ClearVirtualPkgVerifyAllowance();
[[nodiscard]] std::vector<u8> BuildVirtualPpbmData(u64 total_size);

void ClearVirtualPkgCache();
[[nodiscard]] bool IsVirtualAppPkgPath(std::string_view guest_path);
[[nodiscard]] bool StatVirtualAppFile(MntPoints& mnt, std::string_view guest_path,
                                      FileStat* out_stat = nullptr);
[[nodiscard]] std::unique_ptr<IFile> OpenVirtualAppFile(MntPoints& mnt, std::string_view guest_path,
                                                        bool writable);

} // namespace Core::FileSys
