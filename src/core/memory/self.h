// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <vector>
#include "common/types.h"

namespace Core {

struct DynlibsInfo;
struct LibraryInfo;
struct Proc;

s32 SelfLoadSharedObject(LibraryInfo& obj, bool is_dynamic);
void UnloadSelfFromMemory(LibraryInfo& obj);
void ExecSelfImgact(Proc& p, const std::vector<std::string>& args);

} // namespace Core
