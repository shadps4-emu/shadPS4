// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <span>
#include <thread>
#include <magic_enum/magic_enum.hpp>

#include "common/assert.h"
#include "common/debug.h"
#include "common/logging/log.h"
#include "common/singleton.h"
#include "core/file_sys/fs.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/kernel/file_system.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"
#include "core/net/guest_net.h"

namespace Libraries::Kernel {

extern boost::asio::io_context io_context;
extern void KernelSignalRequest();

static std::mutex kqueues_mutex;
static std::unordered_map<s32, std::shared_ptr<EqueueInternal>> kqueues;
static constexpr auto HrTimerSpinlockThresholdNs = 1200000u;

std::shared_ptr<EqueueInternal> GetEqueue(OrbisKernelEqueue eq) {
    std::scoped_lock lock{kqueues_mutex};
    const auto it = kqueues.find(eq);
    return it != kqueues.end() ? it->second : nullptr;
}

static void HrTimerCallback(OrbisKernelEqueue eq, const OrbisKernelEvent& kevent) {
    if (auto equeue = GetEqueue(eq)) {
        equeue->TriggerEvent(kevent.ident, OrbisKernelEvent::Filter::HrTimer, kevent.udata);
    }
}

static void TimerCallback(OrbisKernelEqueue eq, const OrbisKernelEvent& kevent) {
    if (auto equeue = GetEqueue(eq); equeue && equeue->EventExists(kevent.ident, kevent.filter)) {
        equeue->TriggerEvent(kevent.ident, OrbisKernelEvent::Filter::Timer, kevent.udata);
        if (!(kevent.flags & OrbisKernelEvent::Flags::OneShot)) {
            // Reschedule the event for its next period.
            equeue->ScheduleEvent(kevent.ident, kevent.filter, TimerCallback);
        }
    }
}

// Events are uniquely identified by id and filter.
bool EqueueInternal::AddEvent(EqueueEvent& event) {
    // Save id and filter before event is moved into m_events.
    const u64 id = event.event.ident;
    const auto filter = event.event.filter;

    {
        std::scoped_lock lock{m_mutex};

        // Calculate timer interval
        event.time_added = std::chrono::steady_clock::now();
        if (event.event.filter == OrbisKernelEvent::Filter::Timer) {
            // Set timer interval, this is stored in milliseconds for timers.
            event.timer_interval = std::chrono::milliseconds(event.event.data);
        } else if (event.event.filter == OrbisKernelEvent::Filter::HrTimer) {
            // Retrieve inputted time, this is stored in the bintime format.
            OrbisKernelBintime* time = reinterpret_cast<OrbisKernelBintime*>(event.event.data);

            // Convert the bintime format to a timespec.
            OrbisKernelTimespec ts;
            ts.tv_sec = time->sec;
            ts.tv_nsec = (1000000000 * (time->frac >> 32)) >> 32;

            // Then use the timespec to set the timer interval.
            event.timer_interval = std::chrono::nanoseconds(ts.tv_nsec + ts.tv_sec * 1000000000);
        }

        // Clear input data from event for non-I/O filters.
        if (event.event.filter != OrbisKernelEvent::Filter::Read &&
            event.event.filter != OrbisKernelEvent::Filter::Write &&
            event.event.filter != OrbisKernelEvent::Filter::Vnode) {
            event.event.data = 0;
        }

        // Remove add flag from event
        event.event.flags &= ~OrbisKernelEvent::Flags::Add;

        // Clear flag is appended to most event types internally.
        if (event.event.filter != OrbisKernelEvent::Filter::User &&
            event.event.filter != OrbisKernelEvent::Filter::Read &&
            event.event.filter != OrbisKernelEvent::Filter::Write &&
            event.event.filter != OrbisKernelEvent::Filter::Vnode) {
            event.event.flags |= OrbisKernelEvent::Flags::Clear;
        }

        // First, check if there's already an event with the same id and filter.
        const auto& find_it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
            return ev.event.ident == id && ev.event.filter == filter;
        });
        // If there is a duplicate event, we need to update that instead.
        if (find_it != m_events.cend()) {
            auto& old_event = *find_it;
            old_event.timer_interval = event.timer_interval;
            old_event.event.udata = event.event.udata;
            old_event.event.flags = event.event.flags;
            old_event.event.fflags = event.event.fflags;
            old_event.event.data = event.event.data;
            CheckIoEvent(old_event);
            if (old_event.IsTriggered()) {
                m_cond.notify_one();
            }
            return true;
        }

        // For I/O filters, evaluate initial readiness immediately.
        CheckIoEvent(event);

        const bool is_triggered = event.IsTriggered();
        m_events.emplace_back(std::move(event));

        if (is_triggered) {
            m_cond.notify_one();
        }
    }

    // Schedule callbacks for timer events
    if (filter == OrbisKernelEvent::Filter::Timer) {
        return this->ScheduleEvent(id, OrbisKernelEvent::Filter::Timer, TimerCallback);
    } else if (filter == OrbisKernelEvent::Filter::HrTimer) {
        return this->ScheduleEvent(id, OrbisKernelEvent::Filter::HrTimer, HrTimerCallback);
    }

    return true;
}

bool EqueueInternal::ScheduleEvent(u64 id, s16 filter,
                                   void (*callback)(OrbisKernelEqueue, const OrbisKernelEvent&)) {
    std::scoped_lock lock{m_mutex};

    const auto& it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
        return ev.event.ident == id && ev.event.filter == filter;
    });
    if (it == m_events.cend()) {
        return false;
    }

    const auto& event = *it;
    ASSERT(event.event.filter == OrbisKernelEvent::Filter::Timer ||
           event.event.filter == OrbisKernelEvent::Filter::HrTimer);

    if (!it->timer) {
        it->timer = std::make_unique<boost::asio::steady_timer>(io_context, event.timer_interval);
    } else {
        // If the timer already exists we are scheduling a reoccurrence after the next period.
        // Set the expiration time to the previous occurrence plus the period.
        it->timer->expires_at(it->timer->expiry() + event.timer_interval);
    }

    it->timer->async_wait([handle = m_handle, event_data = event.event,
                           callback](const boost::system::error_code& ec) {
        if (ec) {
            if (ec != boost::system::errc::operation_canceled) {
                LOG_ERROR(Kernel_Event, "Timer callback error: {}", ec.message());
            } else {
                // Timer was cancelled (removed) before it triggered
                LOG_DEBUG(Kernel_Event, "Timer cancelled");
            }
            return;
        }
        callback(handle, event_data);
    });
    KernelSignalRequest();

    return true;
}

bool EqueueInternal::RemoveEvent(u64 id, s16 filter) {
    bool has_found = false;
    std::scoped_lock lock{m_mutex};

    const auto& it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
        return ev.event.ident == id && ev.event.filter == filter;
    });
    if (it != m_events.cend()) {
        m_events.erase(it);
        has_found = true;
    }
    return has_found;
}

int EqueueInternal::WaitForEvents(OrbisKernelEvent* ev, int num, const OrbisKernelUseconds* timo) {
    if (timo != nullptr && *timo == 0) {
        // Effectively acts as a poll; only events that have already
        // arrived at the time of this function call can be received
        std::scoped_lock lock{m_mutex};
        return m_closing ? -1 : GetTriggeredEvents(ev, num);
    }
    const auto micros = timo ? *timo : 0u;

    if (HasSmallTimer()) {
        // If a small timer is set, just wait for it to expire.
        return WaitForSmallTimer(ev, num, micros);
    }

    int count = 0;

    std::unique_lock lock{m_mutex};
    if (m_closing) {
        return -1;
    }
    if (micros == 0) {
        // Wait indefinitely for events
        ScopedSafeSuspend safe_suspend;
        if (HasPendingIoEvents()) {
            while (!m_closing && (count = GetTriggeredEvents(ev, num)) == 0) {
                m_cond.wait_for(lock, std::chrono::milliseconds(10));
            }
        } else {
            m_cond.wait(lock, [&] {
                count = GetTriggeredEvents(ev, num);
                return m_closing || count != 0;
            });
        }
    } else {
        // Wait up until the timeout value
        ScopedSafeSuspend safe_suspend;
        if (HasPendingIoEvents()) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::microseconds(micros);
            while (!m_closing && (count = GetTriggeredEvents(ev, num)) == 0 &&
                   std::chrono::steady_clock::now() < deadline) {
                const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                    deadline - std::chrono::steady_clock::now());
                const auto slice = std::clamp(remaining, std::chrono::milliseconds(1),
                                              std::chrono::milliseconds(10));
                m_cond.wait_for(lock, slice);
            }
        } else {
            m_cond.wait_for(lock, std::chrono::microseconds(micros), [&] {
                count = GetTriggeredEvents(ev, num);
                return m_closing || count != 0;
            });
        }
    }

    return (m_closing && count == 0) ? -1 : count;
}

bool EqueueInternal::TriggerEvent(u64 ident, s16 filter, void* trigger_data) {
    bool has_found = false;
    {
        std::scoped_lock lock{m_mutex};
        for (auto& event : m_events) {
            if (event.event.ident == ident && event.event.filter == filter) {
                if (filter == OrbisKernelEvent::Filter::VideoOut) {
                    event.TriggerDisplay(trigger_data);
                } else if (filter == OrbisKernelEvent::Filter::User) {
                    event.TriggerUser(trigger_data);
                } else if (filter == OrbisKernelEvent::Filter::Timer ||
                           filter == OrbisKernelEvent::Filter::HrTimer) {
                    event.TriggerTimer();
                } else {
                    event.Trigger(trigger_data);
                }
                has_found = true;
            }
        }
    }
    m_cond.notify_one();
    return has_found;
}

int EqueueInternal::GetTriggeredEvents(OrbisKernelEvent* ev, int num) {
    int count = 0;
    for (auto it = m_events.begin(); it != m_events.end();) {
        CheckIoEvent(*it);

        if (it->IsTriggered()) {
            if (ev == nullptr) {
                return -2;
            }
            ev[count++] = it->event;
            if (it->event.filter == OrbisKernelEvent::Filter::VideoOut ||
                (it->event.flags & OrbisKernelEvent::Flags::Clear)) {
                it->Clear();
            }
            if (it->event.flags & OrbisKernelEvent::Flags::OneShot) {
                it = m_events.erase(it);
            } else {
                ++it;
            }

            if (count == num) {
                break;
            }
        } else {
            ++it;
        }
    }

    return count;
}

bool EqueueInternal::CheckIoEvent(EqueueEvent& ev) {
    const auto filter = ev.event.filter;
    if (filter != OrbisKernelEvent::Filter::Read && filter != OrbisKernelEvent::Filter::Write &&
        filter != OrbisKernelEvent::Filter::Vnode) {
        return ev.IsTriggered();
    }

    auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    auto* file = handles->GetFile(static_cast<s32>(ev.event.ident));
    if (!file) {
        ev.TriggerIo(ORBIS_KERNEL_ERROR_EBADF, 0, OrbisKernelEvent::Flags::Error);
        return true;
    }

    if (filter == OrbisKernelEvent::Filter::Read) {
        if (file->type == Core::FileSys::FileType::Regular) {
            if (file->handle) {
                const u64 file_size = file->handle->Size();
                const u64 current_pos = file->handle->Tell();
                if (current_pos < file_size) {
                    ev.TriggerIo(file_size - current_pos);
                } else {
                    ev.TriggerIo(0, 0, OrbisKernelEvent::Flags::Eof);
                }
                return true;
            }
        } else if (file->type == Core::FileSys::FileType::Socket) {
            const auto readable = Core::Net::SocketBytesReadable(static_cast<s32>(ev.event.ident));
            if (readable.error == Core::Net::Host::Error::Ok && readable.value > 0) {
                ev.TriggerIo(static_cast<u64>(readable.value));
                return true;
            }

            Core::Net::SelectEntry entry{
                .id = static_cast<s32>(ev.event.ident),
                .interest = Core::Net::Host::EvIn,
                .ready = 0,
            };
            const auto sel = Core::Net::SocketSelect(std::span(&entry, 1), 0);
            if (sel.error == Core::Net::Host::Error::BadF) {
                ev.TriggerIo(ORBIS_KERNEL_ERROR_EBADF, 0, OrbisKernelEvent::Flags::Error);
                return true;
            }
            if (sel.error == Core::Net::Host::Error::Ok && (entry.ready & Core::Net::Host::EvIn)) {
                const u16 eof_flag =
                    (readable.error == Core::Net::Host::Error::Ok && readable.value == 0)
                        ? OrbisKernelEvent::Flags::Eof
                        : 0;
                ev.TriggerIo(readable.error == Core::Net::Host::Error::Ok
                                 ? static_cast<u64>(readable.value)
                                 : 1,
                             0, eof_flag);
                return true;
            }
        } else if (file->type == Core::FileSys::FileType::Device) {
            if (file->device && file->device->IsReadReady()) {
                ev.TriggerIo(1);
                return true;
            }
        }
    } else if (filter == OrbisKernelEvent::Filter::Write) {
        if (file->type == Core::FileSys::FileType::Regular) {
            ev.TriggerIo(0);
            return true;
        } else if (file->type == Core::FileSys::FileType::Socket) {
            Core::Net::SelectEntry entry{
                .id = static_cast<s32>(ev.event.ident),
                .interest = Core::Net::Host::EvOut,
                .ready = 0,
            };
            const auto sel = Core::Net::SocketSelect(std::span(&entry, 1), 0);
            if (sel.error == Core::Net::Host::Error::BadF) {
                ev.TriggerIo(ORBIS_KERNEL_ERROR_EBADF, 0, OrbisKernelEvent::Flags::Error);
                return true;
            }
            if (sel.error == Core::Net::Host::Error::Ok && (entry.ready & Core::Net::Host::EvOut)) {
                ev.TriggerIo(0);
                return true;
            }
        }
    } else if (filter == OrbisKernelEvent::Filter::Vnode) {
        if (file->type == Core::FileSys::FileType::Regular) {
            ev.TriggerIo(0, ev.event.fflags);
            return true;
        }
    }

    ev.Clear();
    return false;
}

bool EqueueInternal::HasPendingIoEvents() {
    return std::ranges::any_of(m_events, [](const auto& e) {
        return (e.event.filter == OrbisKernelEvent::Filter::Read ||
                e.event.filter == OrbisKernelEvent::Filter::Write);
    });
}

bool EqueueInternal::AddSmallTimer(EqueueEvent& ev) {
    // Retrieve inputted time, this is stored in the bintime format
    OrbisKernelBintime* time = reinterpret_cast<OrbisKernelBintime*>(ev.event.data);
    OrbisKernelTimespec ts;
    ts.tv_sec = time->sec;
    ts.tv_nsec = ((1000000000 * (time->frac >> 32)) >> 32);

    // Create the small timer
    SmallTimer st;
    st.event = ev.event;
    st.added = std::chrono::steady_clock::now();
    st.interval = std::chrono::nanoseconds(ts.tv_nsec + ts.tv_sec * 1000000000);
    {
        std::scoped_lock lock{m_mutex};
        m_small_timers[st.event.ident] = std::move(st);
    }
    return true;
}

int EqueueInternal::WaitForSmallTimer(OrbisKernelEvent* ev, int num, u32 micros) {
    ASSERT(num >= 1);

    auto curr_clock = std::chrono::steady_clock::now();
    const auto wait_end_us = (micros == 0) ? std::chrono::steady_clock::time_point::max()
                                           : curr_clock + std::chrono::microseconds{micros};
    int count = 0;
    do {
        curr_clock = std::chrono::steady_clock::now();
        {
            std::scoped_lock lock{m_mutex};
            for (auto it = m_small_timers.begin(); it != m_small_timers.end() && count < num;) {
                const SmallTimer& st = it->second;

                if (curr_clock - st.added >= st.interval) {
                    if (ev == nullptr) {
                        return -2;
                    }
                    ev[count++] = st.event;
                    it = m_small_timers.erase(it);
                } else {
                    ++it;
                }
            }

            if (m_closing)
                return -1;
            if (count > 0)
                return count;
        }
        {
            ScopedSafeSuspend safe_suspend;
            std::this_thread::yield();
        }
    } while (curr_clock < wait_end_us);

    return 0;
}

void EqueueInternal::Close() {
    {
        std::scoped_lock lock{m_mutex};
        m_closing = true;
    }
    m_cond.notify_all();
}

bool EqueueInternal::EventExists(u64 id, s16 filter) {
    std::scoped_lock lock{m_mutex};

    const auto& it = std::ranges::find_if(m_events, [id, filter](auto& ev) {
        return ev.event.ident == id && ev.event.filter == filter;
    });

    return it != m_events.cend();
}

s32 PS4_SYSV_ABI posix_kqueue() {
    // Reserve a file handle for the kqueue
    auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    s32 kqueue_handle = handles->CreateHandle();
    auto* kqueue_file = handles->GetFile(kqueue_handle);
    kqueue_file->type = Core::FileSys::FileType::Equeue;

    // Plenty of equeue logic uses names to identify queues.
    // Create a unique name for the queue we create.
    char name[32];
    memset(name, 0, sizeof(name));
    snprintf(name, sizeof(name), "kqueue%i", kqueue_handle);

    // Create the queue
    {
        std::scoped_lock lock{kqueues_mutex};
        const auto* cur_proc = Core::TryCurProc();
        kqueues[kqueue_handle] =
            std::make_shared<EqueueInternal>(kqueue_handle, name, cur_proc ? cur_proc->pid : 0);
    }
    LOG_INFO(Kernel_Event, "kqueue created with name {}", name);

    // Return handle.
    return kqueue_handle;
}

// Helper method to detect supported filters.
// We don't want to allow adding events we don't handle properly.
bool SupportedEqueueFilter(OrbisKernelEvent::Filter filter) {
    return filter == OrbisKernelEvent::Filter::GraphicsCore ||
           filter == OrbisKernelEvent::Filter::HrTimer ||
           filter == OrbisKernelEvent::Filter::Timer || filter == OrbisKernelEvent::Filter::User ||
           filter == OrbisKernelEvent::Filter::VideoOut ||
           filter == OrbisKernelEvent::Filter::Aio || filter == OrbisKernelEvent::Filter::Read ||
           filter == OrbisKernelEvent::Filter::Write || filter == OrbisKernelEvent::Filter::Vnode;
}

s32 PS4_SYSV_ABI posix_kevent(s32 handle, OrbisKernelEvent* changelist, u64 nchanges,
                              OrbisKernelEvent* eventlist, u64 nevents,
                              OrbisKernelTimespec* timeout) {
    LOG_TRACE(Kernel_Event, "called, eq = {}, nchanges = {}, nevents = {}", handle, nchanges,
              nevents);

    // Get the equeue
    auto equeue = GetEqueue(handle);
    if (!equeue) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        *__Error() = POSIX_EBADF;
        return ORBIS_FAIL;
    }

    // First step is to apply all changes in changelist.
    for (u64 i = 0; i < nchanges; i++) {
        auto event = changelist[i];
        if (!SupportedEqueueFilter(event.filter)) {
            LOG_ERROR(Kernel_Event, "Unsupported event filter {}",
                      magic_enum::enum_name(event.filter));
            continue;
        }

        // Check the event flags to determine the appropriate action
        if (event.flags & OrbisKernelEvent::Flags::Add) {
            // The caller is requesting to add an event.
            EqueueEvent internal_event{};
            internal_event.event = event;
            if (!equeue->AddEvent(internal_event)) {
                // Failed to add event, return error.
                *__Error() = POSIX_ENOMEM;
                return ORBIS_FAIL;
            }
        }

        if (event.flags & OrbisKernelEvent::Flags::Delete) {
            // The caller is requesting to remove an event.
            if (!equeue->RemoveEvent(event.ident, event.filter)) {
                // Failed to remove event, return error.
                *__Error() = POSIX_ENOENT;
                return ORBIS_FAIL;
            }
        }

        if (event.filter == OrbisKernelEvent::Filter::User && (event.fflags & 0x1000000)) {
            // For user events, this fflags value indicates we need to trigger the event.
            if (!equeue->TriggerEvent(event.ident, OrbisKernelEvent::Filter::User, event.udata)) {
                *__Error() = POSIX_ENOENT;
                return ORBIS_FAIL;
            }
        } else if (event.fflags != 0 && event.filter != OrbisKernelEvent::Filter::Vnode &&
                   event.filter != OrbisKernelEvent::Filter::Read &&
                   event.filter != OrbisKernelEvent::Filter::Write) {
            // The title is using filter-specific flags. Right now, these are unhandled.
            LOG_ERROR(Kernel_Event, "Unhandled fflags {:#x} for event filter {}", event.fflags,
                      magic_enum::enum_name(event.filter));
            continue;
        }
    }

    // Now we need to wait on the event list.
    s32 count = 0;
    if (nevents > 0) {
        if (timeout != nullptr) {
            OrbisKernelUseconds micros = (timeout->tv_sec * 1000000) + (timeout->tv_nsec / 1000);
            count = equeue->WaitForEvents(eventlist, nevents, &micros);
        } else {
            count = equeue->WaitForEvents(eventlist, nevents, nullptr);
        }
        if (IsCurrentProcessTerminating()) {
            equeue.reset();
            PthreadTestCancel();
        }
        if (count < 0) {
            *__Error() = (count == -2) ? POSIX_EFAULT : POSIX_EBADF;
            return ORBIS_FAIL;
        }
    }
    return count;
}

int PS4_SYSV_ABI sceKernelCreateEqueue(OrbisKernelEqueue* eq, const char* name) {
    if (eq == nullptr) {
        LOG_ERROR(Kernel_Event, "Event queue is null!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    if (name == nullptr) {
        LOG_ERROR(Kernel_Event, "Event queue name is null!");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    // Maximum is 32 including null terminator
    static constexpr u64 MaxEventQueueNameSize = 32;
    if (std::strlen(name) >= MaxEventQueueNameSize) {
        LOG_ERROR(Kernel_Event, "Event queue name exceeds 32 bytes!");
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    LOG_INFO(Kernel_Event, "name = {}", name);

    // Reserve a file handle for the kqueue
    auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    OrbisKernelEqueue kqueue_handle = handles->CreateHandle();
    auto* kqueue_file = handles->GetFile(kqueue_handle);
    kqueue_file->type = Core::FileSys::FileType::Equeue;

    // Create the equeue
    {
        std::scoped_lock lock{kqueues_mutex};
        const auto* cur_proc = Core::TryCurProc();
        kqueues[kqueue_handle] =
            std::make_shared<EqueueInternal>(kqueue_handle, name, cur_proc ? cur_proc->pid : 0);
    }
    *eq = kqueue_handle;

    return ORBIS_OK;
}

bool CloseEqueue(OrbisKernelEqueue eq) {
    std::shared_ptr<EqueueInternal> equeue;
    {
        std::scoped_lock lock{kqueues_mutex};
        const auto it = kqueues.find(eq);
        if (it == kqueues.end()) {
            return false;
        }
        equeue = std::move(it->second);
        kqueues.erase(it);
    }

    equeue->Close();
    return true;
}

static void CloseProcessEqueues(s32 pid, bool remove_handles) {
    if (pid == 0) {
        return;
    }
    std::vector<OrbisKernelEqueue> handles_to_close;
    std::vector<std::shared_ptr<EqueueInternal>> closed;
    {
        std::scoped_lock lock{kqueues_mutex};
        for (auto it = kqueues.begin(); it != kqueues.end();) {
            if (it->second && it->second->OwnerPid() == pid) {
                closed.push_back(it->second);
                if (remove_handles) {
                    handles_to_close.push_back(it->first);
                    it = kqueues.erase(it);
                    continue;
                }
            }
            ++it;
        }
    }
    for (auto& equeue : closed) {
        equeue->Close();
    }
    if (remove_handles) {
        auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
        for (const auto eq : handles_to_close) {
            handles->DeleteHandle(eq);
        }
    }
}

void WakeProcessEqueues(s32 pid) {
    CloseProcessEqueues(pid, /*remove_handles=*/false);
}

void CleanupProcessEqueues(s32 pid) {
    CloseProcessEqueues(pid, /*remove_handles=*/true);
}

s32 FstatEqueue(s32 fd, OrbisKernelStat* sb) {
    if (sb == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (!GetEqueue(fd)) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    std::memset(sb, 0, sizeof(OrbisKernelStat));
    sb->st_mode = 0010000u;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteEqueue(OrbisKernelEqueue eq) {
    if (!CloseEqueue(eq)) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    auto* handles = Common::Singleton<Core::FileSys::HandleTable>::Instance();
    handles->DeleteHandle(eq);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelWaitEqueue(OrbisKernelEqueue eq, OrbisKernelEvent* ev, int num, int* out,
                                     OrbisKernelUseconds* timo) {
    HLE_TRACE;
    if (num < 1) {
        if (out != nullptr) {
            *out = 0;
        }
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto equeue = GetEqueue(eq);
    if (!equeue) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        if (out != nullptr) {
            *out = 0;
        }
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    TRACE_HINT(equeue->GetName());
    LOG_TRACE(Kernel_Event, "equeue = {} num = {}", equeue->GetName(), num);

    if (out == nullptr) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    const int count = equeue->WaitForEvents(ev, num, timo);
    if (IsCurrentProcessTerminating()) {
        equeue.reset();
        PthreadTestCancel();
    }
    if (count == -2) {
        *out = 0;
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (count < 0) {
        *out = 0;
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    *out = count;
    if (*out == 0) {
        return ORBIS_KERNEL_ERROR_ETIMEDOUT;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelAddHRTimerEvent(OrbisKernelEqueue eq, int id, OrbisKernelTimespec* ts,
                                          void* udata) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    const auto total_ns = ts->tv_sec * 1000000000 + ts->tv_nsec;

    EqueueEvent event{};
    event.event.ident = id;
    event.event.filter = OrbisKernelEvent::Filter::HrTimer;
    event.event.flags = OrbisKernelEvent::Flags::Add | OrbisKernelEvent::Flags::OneShot;
    event.event.fflags = 0;
    // Data is stored as the address of a OrbisKernelBintime struct.
    OrbisKernelBintime time{ts->tv_sec, ts->tv_nsec * 0x44b82fa09};
    event.event.data = reinterpret_cast<u64>(&time);
    event.event.udata = udata;

    // HR timers cannot be implemented within the existing event queue architecture due to the
    // slowness of the notification mechanism. For instance, a 100us timer will lose its precision
    // as the trigger time drifts by +50-700%, depending on the host PC and workload. To address
    // this issue, we use a spinlock for small waits (which can be adjusted using
    // `HrTimerSpinlockThresholdUs`) and fall back to boost asio timers if the time to tick is
    // large. Even for large delays, we truncate a small portion to complete the wait
    // using the spinlock, prioritizing precision.
    if (total_ns < HrTimerSpinlockThresholdNs) {
        return equeue->AddSmallTimer(event) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
    }

    if (!equeue->AddEvent(event)) {
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteHRTimerEvent(OrbisKernelEqueue eq, int id) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    if (equeue->HasSmallTimer()) {
        return equeue->RemoveSmallTimer(id) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOENT;
    } else {
        return equeue->RemoveEvent(id, OrbisKernelEvent::Filter::HrTimer)
                   ? ORBIS_OK
                   : ORBIS_KERNEL_ERROR_ENOENT;
    }
}

int PS4_SYSV_ABI sceKernelAddTimerEvent(OrbisKernelEqueue eq, int id, OrbisKernelUseconds usec,
                                        void* udata) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueEvent event{};
    event.event.ident = static_cast<u64>(id);
    event.event.filter = OrbisKernelEvent::Filter::Timer;
    event.event.flags = OrbisKernelEvent::Flags::Add;
    event.event.fflags = 0;
    event.event.data = usec / 1000;
    event.event.udata = udata;

    if (!equeue->AddEvent(event)) {
        return ORBIS_KERNEL_ERROR_ENOMEM;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteTimerEvent(OrbisKernelEqueue eq, int id) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    return equeue->RemoveEvent(id, OrbisKernelEvent::Filter::Timer) ? ORBIS_OK
                                                                    : ORBIS_KERNEL_ERROR_ENOENT;
}

int PS4_SYSV_ABI sceKernelAddUserEvent(OrbisKernelEqueue eq, int id) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueEvent event{};
    event.event.ident = id;
    event.event.filter = OrbisKernelEvent::Filter::User;
    event.event.udata = 0;
    event.event.flags = OrbisKernelEvent::Flags::Add;
    event.event.fflags = 0;
    event.event.data = 0;

    return equeue->AddEvent(event) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}

int PS4_SYSV_ABI sceKernelAddUserEventEdge(OrbisKernelEqueue eq, int id) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueEvent event{};
    event.event.ident = id;
    event.event.filter = OrbisKernelEvent::Filter::User;
    event.event.udata = 0;
    event.event.flags = OrbisKernelEvent::Flags::Add | OrbisKernelEvent::Flags::Clear;
    event.event.fflags = 0;
    event.event.data = 0;

    return equeue->AddEvent(event) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}

void* PS4_SYSV_ABI sceKernelGetEventUserData(const OrbisKernelEvent* ev) {
    ASSERT(ev);
    return ev->udata;
}

u64 PS4_SYSV_ABI sceKernelGetEventId(const OrbisKernelEvent* ev) {
    return ev->ident;
}

int PS4_SYSV_ABI sceKernelTriggerUserEvent(OrbisKernelEqueue eq, int id, void* udata) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    if (!equeue->TriggerEvent(id, OrbisKernelEvent::Filter::User, udata)) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteUserEvent(OrbisKernelEqueue eq, int id) {
    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    if (!equeue->RemoveEvent(id, OrbisKernelEvent::Filter::User)) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelGetEventFilter(const OrbisKernelEvent* ev) {
    return ev->filter;
}

u64 PS4_SYSV_ABI sceKernelGetEventData(const OrbisKernelEvent* ev) {
    ASSERT(ev);
    return ev->data;
}

u32 PS4_SYSV_ABI sceKernelGetEventFflags(const OrbisKernelEvent* ev) {
    ASSERT(ev);
    return ev->fflags;
}

int PS4_SYSV_ABI sceKernelGetEventError(const OrbisKernelEvent* ev) {
    ASSERT(ev);
    return ev->fflags != 0 ? static_cast<int>(0x80020000 | ev->fflags) : 0;
}

int PS4_SYSV_ABI sceKernelAddReadEvent(OrbisKernelEqueue eq, int fd, size_t size, void* udata) {
    LOG_DEBUG(Kernel_Event, "called, eq = {}, fd = {}, size = {}, udata = {}", eq, fd, size, udata);
    auto equeue = GetEqueue(eq);
    if (!equeue || fd < 0) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueEvent event{};
    event.event.ident = static_cast<u64>(fd);
    event.event.filter = OrbisKernelEvent::Filter::Read;
    event.event.udata = udata;
    event.event.flags = OrbisKernelEvent::Flags::Add;
    event.event.fflags = (size != 0) ? 1 : 0;
    event.event.data = size;

    return equeue->AddEvent(event) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}

int PS4_SYSV_ABI sceKernelDeleteReadEvent(OrbisKernelEqueue eq, int fd) {
    LOG_DEBUG(Kernel_Event, "called, eq = {}, fd = {}", eq, fd);
    auto equeue = GetEqueue(eq);
    if (!equeue || fd < 0) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    if (!equeue->RemoveEvent(static_cast<u64>(fd), OrbisKernelEvent::Filter::Read)) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelAddWriteEvent(OrbisKernelEqueue eq, int fd, size_t size, void* udata) {
    LOG_DEBUG(Kernel_Event, "called, eq = {}, fd = {}, size = {}, udata = {}", eq, fd, size, udata);
    auto equeue = GetEqueue(eq);
    if (!equeue || fd < 0) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueEvent event{};
    event.event.ident = static_cast<u64>(fd);
    event.event.filter = OrbisKernelEvent::Filter::Write;
    event.event.udata = udata;
    event.event.flags = OrbisKernelEvent::Flags::Add;
    event.event.fflags = (size != 0) ? 1 : 0;
    event.event.data = size;

    return equeue->AddEvent(event) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}

int PS4_SYSV_ABI sceKernelDeleteWriteEvent(OrbisKernelEqueue eq, int fd) {
    LOG_DEBUG(Kernel_Event, "called, eq = {}, fd = {}", eq, fd);
    auto equeue = GetEqueue(eq);
    if (!equeue || fd < 0) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    if (!equeue->RemoveEvent(static_cast<u64>(fd), OrbisKernelEvent::Filter::Write)) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelAddFileEvent(OrbisKernelEqueue eq, int fd, u32 fflags, void* udata) {
    LOG_DEBUG(Kernel_Event, "called, eq = {}, fd = {}, fflags = {:#x}, udata = {}", eq, fd, fflags,
              udata);
    auto equeue = GetEqueue(eq);
    if (!equeue || fd < 0) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }
    if (fflags & 0xffffff90) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    EqueueEvent event{};
    event.event.ident = static_cast<u64>(fd);
    event.event.filter = OrbisKernelEvent::Filter::Vnode;
    event.event.udata = udata;
    event.event.flags = OrbisKernelEvent::Flags::Add;
    event.event.fflags = fflags;
    event.event.data = 0;

    return equeue->AddEvent(event) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ENOMEM;
}

int PS4_SYSV_ABI sceKernelDeleteFileEvent(OrbisKernelEqueue eq, int fd) {
    LOG_DEBUG(Kernel_Event, "called, eq = {}, fd = {}", eq, fd);
    auto equeue = GetEqueue(eq);
    if (!equeue || fd < 0) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    if (!equeue->RemoveEvent(static_cast<u64>(fd), OrbisKernelEvent::Filter::Vnode)) {
        return ORBIS_KERNEL_ERROR_ENOENT;
    }
    return ORBIS_OK;
}

void RegisterEventQueue(HleModuleDefinition& module) {
    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_kqueue>("nh2IFMgKTv8");
    lib_posix.Export<&posix_kevent>("RW-GEfpnsqg");

    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_kqueue>("nh2IFMgKTv8");
    lib.Export<&posix_kevent>("RW-GEfpnsqg");
    lib.Export<&sceKernelCreateEqueue>("D0OdFMjp46I");
    lib.Export<&sceKernelDeleteEqueue>("jpFjmgAC5AE");
    lib.Export<&sceKernelWaitEqueue>("fzyMKs9kim0");
    lib.Export<&sceKernelGetEventUserData>("vz+pg2zdopI");
    lib.Export<&sceKernelAddUserEvent>("4R6-OvI2cEA");
    lib.Export<&sceKernelAddUserEventEdge>("WDszmSbWuDk");
    lib.Export<&sceKernelAddHRTimerEvent>("R74tt43xP6k");
    lib.Export<&sceKernelDeleteHRTimerEvent>("J+LF6LwObXU");
    lib.Export<&sceKernelAddTimerEvent>("57ZK+ODEXWY");
    lib.Export<&sceKernelDeleteTimerEvent>("YWQFUyXIVdU");
    lib.Export<&sceKernelTriggerUserEvent>("F6e0kwo4cnk");
    lib.Export<&sceKernelDeleteUserEvent>("LJDwdSNTnDg");
    lib.Export<&sceKernelAddReadEvent>("VHCS3rCd0PM");
    lib.Export<&sceKernelDeleteReadEvent>("JxJ4tfgKlXA");
    lib.Export<&sceKernelAddWriteEvent>("R-tyYMpYaxY");
    lib.Export<&sceKernelDeleteWriteEvent>("cBGTk8S92XM");
    lib.Export<&sceKernelAddFileEvent>("cG3t15OK4Ow");
    lib.Export<&sceKernelDeleteFileEvent>("UmXngHKB6is");
    lib.Export<&sceKernelGetEventId>("mJ7aghmgvfc");
    lib.Export<&sceKernelGetEventFilter>("23CPPI1tyBY");
    lib.Export<&sceKernelGetEventData>("kwGyyjohI50");
    lib.Export<&sceKernelGetEventFflags>("Q0qr9AyqJSk");
    lib.Export<&sceKernelGetEventError>("Uu-iDFC9aUc");
}

} // namespace Libraries::Kernel
