// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <filesystem>

#include "common/types.h"
#include "core/kernel/errno.h"

namespace Core {

struct ExecveImage;
struct LibraryInfo;
struct Proc;
class MemoryManager;

void Elf64GetEhFrameInfo(VAddr header, u64 header_size, VAddr relocbase, VAddr text_start,
                         VAddr text_end, VAddr& frame_addr, u32& frame_size);
KernelError SelfLoadSharedObject(LibraryInfo& obj, bool wire = false);
void SelfUnloadImage(MemoryManager& memory, VAddr image_base, u64 mapsize);
KernelError ExecSelfImgact(Proc& process, const std::filesystem::path& path, ExecveImage& image);

} // namespace Core
