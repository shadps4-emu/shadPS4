// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <string_view>
#include <vector>
#include "core/file_sys/devices/notification_device.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/threads/pthread.h"

namespace Core::Devices {

namespace {

constexpr size_t MaxChannels = 5;
constexpr size_t MaxQueuedMessages = 64;

struct NotificationChannel {
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<std::vector<u8>> queue;
    size_t reader_count{0};
};

std::array<NotificationChannel, MaxChannels> g_channels;

u32 ParseChannelIndex(const char* path) {
    if (path == nullptr) {
        return 0;
    }
    const std::string_view sv{path};
    if (!sv.empty() && sv.back() >= '0' && sv.back() < static_cast<char>('0' + MaxChannels)) {
        return static_cast<u32>(sv.back() - '0');
    }
    return 0;
}

} // namespace

std::shared_ptr<BaseDevice> NotificationDevice::Create(u32, const char* path, s32 flags, u16) {
    const u32 channel = ParseChannelIndex(path);
    const s32 accmode = flags & Libraries::Kernel::ORBIS_KERNEL_O_ACCMODE;
    const bool is_reader = accmode != Libraries::Kernel::ORBIS_KERNEL_O_WRONLY;
    const bool is_nonblock = (flags & Libraries::Kernel::ORBIS_KERNEL_O_NONBLOCK) != 0;
    return std::make_shared<NotificationDevice>(channel, is_reader, is_nonblock);
}

NotificationDevice::NotificationDevice(u32 channel, bool is_reader, bool is_nonblock)
    : m_channel(channel), m_is_reader(is_reader), m_is_nonblock(is_nonblock) {
    if (m_is_reader) {
        auto& ch = g_channels[m_channel];
        std::scoped_lock lk{ch.mutex};
        ++ch.reader_count;
    }
}

NotificationDevice::~NotificationDevice() {
    Close();
}

void NotificationDevice::Close() {
    if (m_closed.exchange(true)) {
        return;
    }
    auto& ch = g_channels[m_channel];
    {
        std::scoped_lock lk{ch.mutex};
        if (m_is_reader && ch.reader_count > 0) {
            --ch.reader_count;
        }
    }
    ch.cv.notify_all();
}

s64 NotificationDevice::read(void* buf, u64 nbytes) {
    if (buf == nullptr && nbytes > 0) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    auto& ch = g_channels[m_channel];
    std::unique_lock lk{ch.mutex};
    while (ch.queue.empty()) {
        if (m_closed.load()) {
            return 0;
        }
        if (m_is_nonblock) {
            return ORBIS_KERNEL_ERROR_EAGAIN;
        }
        ch.cv.wait_for(lk, std::chrono::milliseconds{50}, [&] {
            return !ch.queue.empty() || m_closed.load() ||
                   Libraries::Kernel::IsCurrentProcessTerminating();
        });
        if (m_closed.load()) {
            return 0;
        }
        if (Libraries::Kernel::IsCurrentProcessTerminating()) {
            lk.unlock();
            Libraries::Kernel::PthreadTestCancel();
            return ORBIS_KERNEL_ERROR_EINTR;
        }
    }
    auto msg = std::move(ch.queue.front());
    ch.queue.pop_front();
    lk.unlock();

    const u64 copy_len = std::min<u64>(nbytes, msg.size());
    if (copy_len > 0) {
        std::memcpy(buf, msg.data(), copy_len);
    }
    return static_cast<s64>(copy_len);
}

s64 NotificationDevice::write(const void* buf, u64 nbytes) {
    if (buf == nullptr && nbytes > 0) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (nbytes == 0) {
        return 0;
    }
    auto& ch = g_channels[m_channel];
    {
        std::scoped_lock lk{ch.mutex};
        // Avoid queuing unboundedly when no VSH reader has opened this channel.
        if (ch.reader_count == 0) {
            return static_cast<s64>(nbytes);
        }
        if (ch.queue.size() >= MaxQueuedMessages) {
            if (m_is_nonblock) {
                return ORBIS_KERNEL_ERROR_EAGAIN;
            }
            ch.queue.pop_front();
        }
        const auto* bytes = static_cast<const u8*>(buf);
        ch.queue.emplace_back(bytes, bytes + nbytes);
    }
    ch.cv.notify_one();
    return static_cast<s64>(nbytes);
}

bool NotificationDevice::IsReadReady() const {
    auto& ch = g_channels[m_channel];
    std::scoped_lock lk{ch.mutex};
    return !ch.queue.empty();
}

} // namespace Core::Devices
