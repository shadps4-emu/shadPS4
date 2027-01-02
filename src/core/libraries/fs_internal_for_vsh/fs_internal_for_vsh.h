// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::FsInternalForVsh {

s32 PS4_SYSV_ABI sceFsCheckFormat(s32 fd, void* buf, u64 buf_size, u32* out_format);
s32 PS4_SYSV_ABI sceFsExternalStorageVerifyMetadata(const char* dev_path, s32 unit, u32 flags,
                                                    u64* out_id);
s32 PS4_SYSV_ABI sceFsExternalStorageGetRawDevice(const char* crypt_dev, char* out_raw,
                                                  u64 out_size);
s32 PS4_SYSV_ABI sceFsExternalStorageDeconfigure(const char* crypt_dev, s32 flags);
s32 PS4_SYSV_ABI sceFsUfsCheckCleanFlag(const char* dev_path);
s32 PS4_SYSV_ABI sceFsGetDeviceSectorsize(s32 fd);
s64 PS4_SYSV_ABI sceFsDeviceAlignedPread(u64 sector_size, s32 fd, void* buf, u64 size, s64 offset);
s64 PS4_SYSV_ABI sceFsDeviceAlignedPwrite(u64 sector_size, s32 fd, const void* buf, u64 size,
                                          s64 offset);

struct OrbisFsMountGamePkgOpt {
    const char* pkg_path;
    const char* patch_pkg_path;
    u64 pfs_offset;
    u64 pfs_size;
    u32 flags_low;
    u32 reserved0;
    const void* playgo_info;
    u8 key_info[0x10];
    u8 mount_flags;
    u8 reserved1[3];
    u32 extra_flags;
    const char* budget_id;
};
static_assert(sizeof(OrbisFsMountGamePkgOpt) == 0x50);

s32 PS4_SYSV_ABI sceFsInitMountGamePkgOpt(OrbisFsMountGamePkgOpt* opt);
s32 PS4_SYSV_ABI sceFsMountGamePkg(const OrbisFsMountGamePkgOpt* opt, const char* mount_point,
                                   const void* eekpfs, u32 unk1, u32 unk2);
s32 PS4_SYSV_ABI sceFsInitUmountGamePkgOpt(u32* opt);
s32 PS4_SYSV_ABI sceFsUmountGamePkg(const u32* opt, const char* mount_point, u32 unk, u8 flag);
s32 PS4_SYSV_ABI sceFsISSchedMapStat(void** out_addr, u64* out_size);
s32 PS4_SYSV_ABI sceFsISSchedUnmapStat(void* addr);

void RegisterLib(HleModuleDefinition& module);

} // namespace Libraries::FsInternalForVsh
