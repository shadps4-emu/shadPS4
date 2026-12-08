// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string_view>

#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/devices/ext_storage_device.h"
#include "core/file_sys/fs.h"
#include "core/libraries/kernel/file_system.h"

namespace Core::Devices {

namespace {

constexpr u32 IOCTL_DIOCGSECTORSIZE = 0x40046480;
constexpr u32 IOCTL_DIOCGMEDIASIZE = 0x40086481;
constexpr u32 IOCTL_CAMIOCOMMAND_PASS = 0xc4a81602;
constexpr u32 IOCTL_CAMIOCOMMAND_XPT = 0xc4a81603;

constexpr u32 XPT_GDEV_TYPE = 0x002;
constexpr u32 XPT_GDEVLIST = 0x003;
constexpr u32 XPT_PATH_INQ = 0x004;
constexpr u32 XPT_GET_TRAN_SETTINGS = 0x015;
constexpr u32 XPT_SET_TRAN_SETTINGS = 0x016;
constexpr u32 XPT_SCSI_IO = 0x901;

constexpr u32 CAM_REQ_CMP = 0x01;
constexpr u32 CAM_SCSI_STATUS_ERROR_AUTOSNS = 0x8c;
constexpr u32 CAM_GDEVLIST_LAST_DEVICE = 0;
constexpr u32 CAM_GDEVLIST_ERROR = 3;

constexpr u32 SECTOR_SIZE = 512;
constexpr u64 MIN_EXT_HDD_BYTES = 250'000'000'000ULL;
constexpr u64 MAX_EXT_HDD_BYTES = 8ULL << 40;

constexpr u64 META_VERSION_OFFSET = 0x5000;
constexpr u64 META_MOUNTED_OFFSET = 0x6000;
constexpr u32 META_FORMAT_VERSION = 0x07000000;

std::atomic<bool> g_ext_decrypted{false};
std::atomic<bool> g_first_tur_sent{false};
std::atomic<u32> g_ext_hdd_flag{0};

std::mutex g_meta_mtx;
bool g_meta_initialized = false;
std::array<u8, SECTOR_SIZE> g_meta_version_sector{};
std::array<u8, SECTOR_SIZE> g_meta_mounted_sector{};

void EnsureMetadataInitializedLocked() {
    if (g_meta_initialized) {
        return;
    }
    g_meta_version_sector.fill(0);
    g_meta_mounted_sector.fill(0);

    constexpr char VersionMagic[] = "PS4 External Storage Metadata";
    std::memcpy(g_meta_version_sector.data(), VersionMagic, sizeof(VersionMagic));
    std::memcpy(g_meta_version_sector.data() + 0x20, &META_FORMAT_VERSION,
                sizeof(META_FORMAT_VERSION));

    constexpr char MountedMagic[] = "PS4 External Storage Metadata R";
    std::memcpy(g_meta_mounted_sector.data(), MountedMagic, sizeof(MountedMagic));
    constexpr u32 MountedRevision = 3;
    std::memcpy(g_meta_mounted_sector.data() + 0x24, &MountedRevision, sizeof(MountedRevision));
    g_meta_initialized = true;
}

u64 GetExternalStorageMediaBytes() {
    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    u64 total_bytes = 0;
    std::error_code ec;
    for (const auto& path : mnt->GetExternalStoragePaths()) {
        const auto si = std::filesystem::space(path, ec);
        if (!ec && si.capacity != static_cast<std::uintmax_t>(-1)) {
            total_bytes += si.capacity;
        }
    }
    return std::clamp(total_bytes, MIN_EXT_HDD_BYTES, MAX_EXT_HDD_BYTES);
}

void WriteU32(u8* base, size_t offset, u32 val) {
    std::memcpy(base + offset, &val, sizeof(val));
}

void WriteU16(u8* base, size_t offset, u16 val) {
    std::memcpy(base + offset, &val, sizeof(val));
}

u32 ReadU32(const u8* base, size_t offset) {
    u32 val = 0;
    std::memcpy(&val, base + offset, sizeof(val));
    return val;
}

u8* ReadPtr(const u8* base, size_t offset) {
    u8* ptr = nullptr;
    std::memcpy(&ptr, base + offset, sizeof(ptr));
    return ptr;
}

} // namespace

ExtStorageDevice::ExtStorageDevice(Kind kind) : m_kind(kind) {}

std::shared_ptr<BaseDevice> ExtStorageDevice::Create(u32, const char* path, s32, u16) {
    const std::string_view p = path ? std::string_view{path} : std::string_view{};
    if (p.ends_with("/xpt0")) {
        return std::make_shared<ExtStorageDevice>(Kind::Xpt);
    }
    if (p.ends_with("/pass1")) {
        return std::make_shared<ExtStorageDevice>(Kind::Pass);
    }
    if (p.ends_with("/es0.crypt")) {
        return std::make_shared<ExtStorageDevice>(Kind::CryptDisk);
    }
    return std::make_shared<ExtStorageDevice>(Kind::RawDisk);
}

bool ExtStorageDevice::IsDecrypted() {
    return g_ext_decrypted.load(std::memory_order_acquire);
}

void ExtStorageDevice::SetDecrypted(bool decrypted) {
    g_ext_decrypted.store(decrypted, std::memory_order_release);
}

KernelError ExtStorageDevice::ioctl(u32 cmd, void* args) {
    if (args == nullptr) {
        return KernelError::Fault;
    }

    if (m_kind == Kind::RawDisk || m_kind == Kind::CryptDisk) {
        switch (cmd) {
        case IOCTL_DIOCGSECTORSIZE:
            std::memcpy(args, &SECTOR_SIZE, sizeof(SECTOR_SIZE));
            return KernelError::Ok;
        case IOCTL_DIOCGMEDIASIZE: {
            const u64 media_size = GetExternalStorageMediaBytes();
            std::memcpy(args, &media_size, sizeof(media_size));
            return KernelError::Ok;
        }
        default:
            return KernelError::NotTy;
        }
    }

    if (cmd != IOCTL_CAMIOCOMMAND_XPT && cmd != IOCTL_CAMIOCOMMAND_PASS) {
        return KernelError::NotTy;
    }

    auto* ccb = static_cast<u8*>(args);
    const u32 func_code = ReadU32(ccb, 0x50);

    switch (func_code) {
    case XPT_GDEVLIST: {
        if (m_kind == Kind::Xpt) {
            const std::string_view periph{reinterpret_cast<const char*>(ccb + 0xa0),
                                          strnlen(reinterpret_cast<const char*>(ccb + 0xa0), 16)};
            const u32 unit = ReadU32(ccb, 0xb0);
            if (periph != "da" || unit != 1) {
                WriteU32(ccb, 0x54, CAM_REQ_CMP);
                WriteU32(ccb, 0xbc, CAM_GDEVLIST_ERROR);
                return KernelError::Ok;
            }
        }
        std::memset(ccb + 0xa0, 0, 16);
        std::memcpy(ccb + 0xa0, "pass", 5);
        WriteU32(ccb, 0xb0, 1);
        WriteU32(ccb, 0x60, 1);
        WriteU32(ccb, 0x64, 0);
        WriteU32(ccb, 0x68, 0);
        WriteU32(ccb, 0xbc, CAM_GDEVLIST_LAST_DEVICE);
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    }
    case XPT_GDEV_TYPE: {
        std::memset(ccb + 0xa4, 0, 0x100);
        ccb[0xa4] = 0x00; // Direct-access block device (T_DIRECT)
        ccb[0xa6] = 0x05; // SPC-3
        ccb[0xa8] = 31;
        std::memcpy(ccb + 0xac, "shadPS4 ", 8);
        std::memcpy(ccb + 0xb4, "Extended Storage", 16);
        std::memcpy(ccb + 0xc4, "0001", 4);
        constexpr char Serial[] = "SHADPS4EXT000001";
        std::memcpy(ccb + 0x3a4, Serial, sizeof(Serial) - 1);
        ccb[0x4a1] = static_cast<u8>(sizeof(Serial) - 1);
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    }
    case XPT_PATH_INQ: {
        std::memset(ccb + 0xe8, 0, 16);
        std::memcpy(ccb + 0xe8, "umass-sim", 10);
        WriteU32(ccb, 0xf8, 0);
        WriteU32(ccb, 0xfc, 0);
        WriteU32(ccb, 0x118, 0); // No external hub
        WriteU16(ccb, 0x124, 0x0100);
        WriteU16(ccb, 0x126, 0x054c);
        WriteU16(ccb, 0x128, 0x0001);
        ccb[0x12a] = 1; // Direct USB root port
        ccb[0x12b] = 4; // USB_SPEED_SUPER (USB 3.0)
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    }
    case XPT_GET_TRAN_SETTINGS:
        WriteU32(ccb, 0xa4, 1);
        WriteU32(ccb, 0xac, 5);
        WriteU32(ccb, 0xc0, 0x2);
        WriteU32(ccb, 0xc8, g_ext_hdd_flag.load(std::memory_order_acquire) & 1u);
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    case XPT_SET_TRAN_SETTINGS:
        if ((ReadU32(ccb, 0xc0) & 0x2u) != 0) {
            g_ext_hdd_flag.store(ReadU32(ccb, 0xc8) & 1u, std::memory_order_release);
        }
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    case XPT_SCSI_IO: {
        const u8 opcode = ccb[0x1c8];
        u8* data_ptr = ReadPtr(ccb, 0xb0);
        const u32 dxfer_len = ReadU32(ccb, 0xb8);

        if (opcode == 0x00) {
            // SceAutoMounterPolUsb detects USB insertion only when initial TUR returns
            // UNIT ATTENTION (0x06/0x28/0x00) followed by a successful retry TUR.
            if (!g_first_tur_sent.exchange(true, std::memory_order_acq_rel)) {
                WriteU32(ccb, 0x54, CAM_SCSI_STATUS_ERROR_AUTOSNS);
                ccb[0x1bc] = 0x02; // SCSI CHECK CONDITION
                u8* sense = ccb + 0xbc;
                std::memset(sense, 0, 0x20);
                sense[0] = 0x70;
                sense[2] = 0x06;
                sense[7] = 0x0a;
                sense[12] = 0x28;
                sense[13] = 0x00;
                return KernelError::Ok;
            }
            ccb[0x1bc] = 0x00;
            WriteU32(ccb, 0x54, CAM_REQ_CMP);
            return KernelError::Ok;
        }

        if (opcode == 0x12 && data_ptr != nullptr && dxfer_len >= 4) {
            std::memset(data_ptr, 0, dxfer_len);
            const u8 page = ccb[0x1ca];
            data_ptr[1] = page;
            std::string_view text;
            if (page == 0xd0) {
                text = "shadPS4";
            } else if (page == 0xd1) {
                text = "Extended Storage";
            } else if (page == 0x80) {
                text = "SHADPS4EXT000001";
            }
            const size_t copy_len =
                std::min<size_t>(text.size(), static_cast<size_t>(dxfer_len - 4));
            data_ptr[3] = static_cast<u8>(copy_len);
            if (copy_len > 0) {
                std::memcpy(data_ptr + 4, text.data(), copy_len);
            }
            ccb[0x1bc] = 0x00;
            WriteU32(ccb, 0x54, CAM_REQ_CMP);
            return KernelError::Ok;
        }

        if ((opcode == 0x5a || opcode == 0x1a) && data_ptr != nullptr && dxfer_len > 0) {
            std::memset(data_ptr, 0, dxfer_len);
        }
        ccb[0x1bc] = 0x00;
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    }
    default:
        LOG_WARNING(Kernel_Fs, "Unhandled CAM func_code {:#x}", func_code);
        WriteU32(ccb, 0x54, CAM_REQ_CMP);
        return KernelError::Ok;
    }
}

s32 ExtStorageDevice::fstat(Libraries::Kernel::OrbisKernelStat* sb) {
    if (sb == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    sb->st_mode = 0020666u;
    sb->st_nlink = 1;
    sb->st_blksize = 4096;
    return ORBIS_OK;
}

s64 ExtStorageDevice::preadv(const Libraries::Kernel::OrbisKernelIovec* iov, s32 iovcnt,
                             s64 offset) {
    if (m_kind != Kind::RawDisk && m_kind != Kind::CryptDisk) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    std::scoped_lock lock{g_meta_mtx};
    EnsureMetadataInitializedLocked();

    s64 total = 0;
    u64 cur_off = static_cast<u64>(offset);
    for (s32 i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        auto* dst = static_cast<u8*>(iov[i].iov_base);
        const u64 len = iov[i].iov_len;
        std::memset(dst, 0, len);

        auto copy_sector = [&](u64 sector_off, const std::array<u8, SECTOR_SIZE>& sector) {
            const u64 start = std::max(cur_off, sector_off);
            const u64 end = std::min(cur_off + len, sector_off + SECTOR_SIZE);
            if (start < end) {
                std::memcpy(dst + (start - cur_off), sector.data() + (start - sector_off),
                            end - start);
            }
        };
        copy_sector(META_VERSION_OFFSET, g_meta_version_sector);
        copy_sector(META_MOUNTED_OFFSET, g_meta_mounted_sector);

        cur_off += len;
        total += static_cast<s64>(len);
    }
    return total;
}

s64 ExtStorageDevice::pwritev(const Libraries::Kernel::OrbisKernelIovec* iov, s32 iovcnt,
                              s64 offset) {
    if (m_kind != Kind::RawDisk && m_kind != Kind::CryptDisk) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    std::scoped_lock lock{g_meta_mtx};
    EnsureMetadataInitializedLocked();

    s64 total = 0;
    u64 cur_off = static_cast<u64>(offset);
    for (s32 i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_len == 0) {
            continue;
        }
        const auto* src = static_cast<const u8*>(iov[i].iov_base);
        const u64 len = iov[i].iov_len;

        auto write_sector = [&](u64 sector_off, std::array<u8, SECTOR_SIZE>& sector) {
            const u64 start = std::max(cur_off, sector_off);
            const u64 end = std::min(cur_off + len, sector_off + SECTOR_SIZE);
            if (start < end) {
                std::memcpy(sector.data() + (start - sector_off), src + (start - cur_off),
                            end - start);
            }
        };
        write_sector(META_VERSION_OFFSET, g_meta_version_sector);
        write_sector(META_MOUNTED_OFFSET, g_meta_mounted_sector);

        cur_off += len;
        total += static_cast<s64>(len);
    }
    return total;
}

} // namespace Core::Devices
