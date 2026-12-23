// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <atomic>
#include <memory>
#include "core/file_sys/devices/base_device.h"

namespace Core::Devices {

class NotificationDevice final : public BaseDevice {
public:
    static std::shared_ptr<BaseDevice> Create(u32 handle, const char* path, s32 flags, u16 mode);

    NotificationDevice(u32 channel, bool is_reader, bool is_nonblock);
    ~NotificationDevice() override;

    s64 read(void* buf, u64 nbytes) override;
    s64 write(const void* buf, u64 nbytes) override;
    bool IsReadReady() const override;
    void Close() override;

private:
    u32 m_channel;
    bool m_is_reader;
    bool m_is_nonblock;
    std::atomic<bool> m_closed{false};
};

} // namespace Core::Devices
