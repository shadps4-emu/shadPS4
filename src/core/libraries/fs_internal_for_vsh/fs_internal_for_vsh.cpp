// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <filesystem>
#include <string_view>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/devices/ext_storage_device.h"
#include "core/file_sys/fs.h"
#include "core/libraries/fs_internal_for_vsh/fs_internal_for_vsh.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"

namespace Libraries::FsInternalForVsh {

namespace {

constexpr u32 IOCTL_DIOCGSECTORSIZE = 0x40046480;
constexpr u64 VIRTUAL_EXT_HDD_ID = 1;

} // namespace

s32 PS4_SYSV_ABI sceFsCheckFormat(s32 fd, void* buf, u64 buf_size, u32* out_format) {
    if (out_format == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (buf == nullptr || buf_size < 0x1000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (file->m_guest_name == "/dev/es0.crypt") {
        *out_format = 1;
        return ORBIS_OK;
    }
    *out_format = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsExternalStorageVerifyMetadata(const char* dev_path, s32 unit, u32 flags,
                                                    u64* out_id) {
    if (dev_path == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (unit != -1 && (flags & 1u) == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    if (mnt->GetExternalStoragePaths().empty()) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    const std::string_view path{dev_path};
    if (path != "/dev/da1" && path != "/dev/es0.crypt") {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    if ((flags & 1u) != 0) {
        Core::Devices::ExtStorageDevice::SetDecrypted(true);
    }
    if (out_id != nullptr) {
        *out_id = VIRTUAL_EXT_HDD_ID;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsExternalStorageGetRawDevice(const char* crypt_dev, char* out_raw,
                                                  u64 out_size) {
    if (crypt_dev == nullptr || out_raw == nullptr || out_size < 4) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const std::string_view dev{crypt_dev};
    if (dev != "es0.crypt" && dev != "/dev/es0.crypt") {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    std::memcpy(out_raw, "da1", 4);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsExternalStorageDeconfigure(const char* crypt_dev, s32 flags) {
    if (crypt_dev == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    Core::Devices::ExtStorageDevice::SetDecrypted(false);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsUfsCheckCleanFlag(const char* dev_path) {
    if (dev_path == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const std::string_view path{dev_path};
    if (path == "/dev/es0.crypt") {
        return 1;
    }
    return ORBIS_KERNEL_ERROR_ENOENT;
}

s32 PS4_SYSV_ABI sceFsGetDeviceSectorsize(s32 fd) {
    auto* h = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = h->GetFile(fd);
    if (file == nullptr || file->type != Core::FileSys::FileType::Device || !file->device) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    u32 sector_size = 0;
    const s32 ret = ToOrbisError(file->device->ioctl(IOCTL_DIOCGSECTORSIZE, &sector_size));
    if (ret < 0) {
        return ret;
    }
    if (sector_size == 0 || sector_size > 0x20000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return static_cast<s32>(sector_size);
}

s64 PS4_SYSV_ABI sceFsDeviceAlignedPread(u64 sector_size, s32 fd, void* buf, u64 size, s64 offset) {
    if (sector_size == 0 || sector_size > 0x20000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Kernel::sceKernelPread(fd, buf, size, offset);
}

s64 PS4_SYSV_ABI sceFsDeviceAlignedPwrite(u64 sector_size, s32 fd, const void* buf, u64 size,
                                          s64 offset) {
    if (sector_size == 0 || sector_size > 0x20000) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    return Kernel::sceKernelPwrite(fd, const_cast<void*>(buf), size, offset);
}

s32 PS4_SYSV_ABI sceFsInitMountGamePkgOpt(OrbisFsMountGamePkgOpt* opt) {
    if (opt == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    std::memset(opt, 0, sizeof(*opt));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsMountGamePkg(const OrbisFsMountGamePkgOpt* opt, const char* mount_point,
                                   const void* eekpfs, u32 unk1, u32 unk2) {
    if (opt == nullptr || opt->pkg_path == nullptr || mount_point == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto pkg_path = Core::FileSys::MntPoints::SanitizeGuestPath(opt->pkg_path);
    const auto mp = Core::FileSys::MntPoints::SanitizeGuestPath(mount_point);
    if (!pkg_path || !mp || pkg_path->empty() || mp->empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    std::string_view src_dir{*pkg_path};
    if (src_dir.ends_with("/app.pkg")) {
        src_dir.remove_suffix(8);
    } else if (src_dir.ends_with("/pfs_image.dat")) {
        src_dir.remove_suffix(14);
    } else if (src_dir.ends_with("/ac.pkg")) {
        src_dir.remove_suffix(7);
    } else {
        LOG_WARNING(Kernel_Fs, "sceFsMountGamePkg unsupported pkg_path='{}' -> '{}'", *pkg_path,
                    *mp);
        return ORBIS_KERNEL_ERROR_ENOENT;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    const auto host_dir = mnt->GetHostPath(src_dir);
    std::error_code ec;
    if (host_dir.empty() || !std::filesystem::is_directory(host_dir, ec)) {
        LOG_ERROR(Kernel_Fs, "sceFsMountGamePkg source dir missing for '{}' -> '{}' (host='{}')",
                  *pkg_path, *mp, host_dir.string());
        return ORBIS_KERNEL_ERROR_ENOENT;
    }

    const auto mp_host = mnt->GetHostPath(*mp);
    if (!mp_host.empty()) {
        std::filesystem::create_directories(mp_host, ec);
    }

    mnt->Mount(host_dir, *mp, /*read_only=*/true);
    Core::FileSys::ClearVirtualPkgVerifyAllowance();
    LOG_INFO(Kernel_Fs, "sceFsMountGamePkg '{}' -> '{}' (host='{}', flags={:#x})", *pkg_path, *mp,
             host_dir.string(), opt->mount_flags);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsInitUmountGamePkgOpt(u32* opt) {
    if (opt == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    *opt = 1;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsUmountGamePkg(const u32* opt, const char* mount_point, u32 unk, u8 flag) {
    if (mount_point == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const auto mp = Core::FileSys::MntPoints::SanitizeGuestPath(mount_point);
    if (!mp || mp->empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    mnt->UnmountSubtree(*mp);
    LOG_INFO(Kernel_Fs, "sceFsUmountGamePkg '{}'", *mp);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceFsISSchedMapStat(void** out_addr, u64* out_size) {
    constexpr u64 StatSize = 0xc0;
    const s32 fd = Kernel::posix_open("/dev/gsched_is.ctl", 0, 0);
    if (fd < 0) {
        return Kernel::ErrnoToSceKernelError(*Kernel::__Error());
    }
    const VAddr mapped = Kernel::posix_mmap(0, StatSize, 1, 1, fd, 0);
    const s32 res = mapped == static_cast<VAddr>(-1)
                        ? Kernel::ErrnoToSceKernelError(*Kernel::__Error())
                        : ORBIS_OK;
    if (res == ORBIS_OK) {
        if (out_addr != nullptr) {
            *out_addr = reinterpret_cast<void*>(mapped);
        }
        if (out_size != nullptr) {
            *out_size = StatSize;
        }
    }
    Kernel::posix_close(fd);
    return res;
}

s32 PS4_SYSV_ABI sceFsISSchedUnmapStat(void* addr) {
    return Kernel::sceKernelMunmap(reinterpret_cast<VAddr>(addr), 0xc0);
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceFsInternalForVsh", 1, "libSceFsInternalForVsh");
    lib.Export<&sceFsCheckFormat>("OvTzQTvO2eA");
    lib.Export<&sceFsExternalStorageVerifyMetadata>("y9cCHa8L64A");
    lib.Export<&sceFsExternalStorageGetRawDevice>("n-0NbCX8yFc");
    lib.Export<&sceFsExternalStorageDeconfigure>("gxvn6JGDhBw");
    lib.Export<&sceFsUfsCheckCleanFlag>("fz18fmDwFBM");
    lib.Export<&sceFsGetDeviceSectorsize>("oOq3dgLo2N8");
    lib.Export<&sceFsDeviceAlignedPread>("1b2I4GGnkw4");
    lib.Export<&sceFsDeviceAlignedPwrite>("l6aA787njwE");
    lib.Export<&sceFsInitMountGamePkgOpt>("9MJD0zGyRgA");
    lib.Export<&sceFsMountGamePkg>("FtGP5aXKFQU");
    lib.Export<&sceFsInitUmountGamePkgOpt>("Gp+41FTXklM");
    lib.Export<&sceFsUmountGamePkg>("UQTSykySQ40");
    lib.Export<&sceFsISSchedMapStat>("C6A8S-Hio2M");
    lib.Export<&sceFsISSchedUnmapStat>("TL-B6uOba1A");
}

} // namespace Libraries::FsInternalForVsh
