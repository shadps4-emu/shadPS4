// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class ExtStorageDevice final : public BaseDevice {
public:
    enum class Kind : u8 {
        Xpt,
        Pass,
        RawDisk,
        CryptDisk,
    };

    static std::shared_ptr<BaseDevice> Create(u32 handle, const char* path, s32 flags, u16 mode);
    static bool IsDecrypted();
    static void SetDecrypted(bool decrypted);

    explicit ExtStorageDevice(Kind kind);
    ~ExtStorageDevice() override = default;

    KernelError ioctl(u32 cmd, void* args) override;
    s32 fstat(Libraries::Kernel::OrbisKernelStat* sb) override;
    s64 preadv(const Libraries::Kernel::OrbisKernelIovec* iov, s32 iovcnt, s64 offset) override;
    s64 pwritev(const Libraries::Kernel::OrbisKernelIovec* iov, s32 iovcnt, s64 offset) override;

private:
    Kind m_kind;
};

} // namespace Core::Devices
