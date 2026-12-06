// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <string>
#include <string_view>
#include <vector>
#include "common/types.h"

namespace Core::Loader {
class SymbolsResolver;
}

namespace Libraries::Kernel {

static constexpr u64 ORBIS_DBG_MAX_NAME_LENGTH = 256;

struct OrbisModuleInfoForUnwind {
    u64 st_size;
    std::array<char, ORBIS_DBG_MAX_NAME_LENGTH> name;
    VAddr eh_frame_hdr_addr;
    VAddr eh_frame_addr;
    u64 eh_frame_size;
    VAddr seg0_addr;
    u64 seg0_size;
};

s32 PS4_SYSV_ABI sceKernelIsNeoMode();

s32 PS4_SYSV_ABI sceKernelHasNeoMode();

s32 PS4_SYSV_ABI sceKernelIsAuthenticNeo();

s32 PS4_SYSV_ABI sceKernelSwitchToNeoMode(u32 flags);

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver);

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPid(s32 pid, u64* ver);

s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersionByPath(const char* path, s32* ver);

s32 PS4_SYSV_ABI sceKernelInternalMemoryGetModuleSegmentInfo(u64* seg_info);

s32 PS4_SYSV_ABI sceKernelLoadStartModule(const char* moduleFileName, u64 args, const void* argp,
                                          u32 flags, const void* pOpt, s32* pRes);

s32 PS4_SYSV_ABI sceKernelLoadStartModuleInternalForMono(const char* moduleFileName, u64 args,
                                                         const void* argp, u32 flags,
                                                         const void* pOpt, s32* pRes);

s32 PS4_SYSV_ABI sceKernelGetModuleInfoForUnwind(VAddr addr, s32 flags,
                                                 OrbisModuleInfoForUnwind* info);

s32 PS4_SYSV_ABI sceKernelStopUnloadModule(s32 handle, u64 args, const void* argp, u32 flags,
                                           const void* pOpt, s32* pRes);

s32 PS4_SYSV_ABI exit(s32 status);

s32 SpawnGuestProcess(const std::string& guest_path, const std::vector<std::string>& args,
                      s32 app_id, s32 process_type, s32* out_pid,
                      std::string_view sandbox_root = {});

void RegisterProcess(Core::Loader::SymbolsResolver* sym);

} // namespace Libraries::Kernel
