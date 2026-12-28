// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <condition_variable>
#include <list>
#include <mutex>
#include <optional>
#include <thread>

#include "common/assert.h"
#include "common/logging/log.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/ipc.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/libs.h"
#include "pthread.h"

namespace Libraries::Kernel {

constexpr u32 ORBIS_KERNEL_EVF_ATTR_TH_FIFO = 0x01;
constexpr u32 ORBIS_KERNEL_EVF_ATTR_TH_PRIO = 0x02;
constexpr u32 ORBIS_KERNEL_EVF_ATTR_SINGLE = 0x10;
constexpr u32 ORBIS_KERNEL_EVF_ATTR_MULTI = 0x20;
constexpr u32 ORBIS_KERNEL_EVF_ATTR_OPEN = 0x100;

constexpr int ORBIS_KERNEL_EVF_WAITMODE_AND = 0x01;
constexpr int ORBIS_KERNEL_EVF_WAITMODE_OR = 0x02;
constexpr int ORBIS_KERNEL_EVF_WAITMODE_CLEAR_ALL = 0x10;
constexpr int ORBIS_KERNEL_EVF_WAITMODE_CLEAR_PAT = 0x20;

class EventFlagInternal {
public:
    enum class ClearMode { None, All, Bits };
    enum class WaitMode { And, Or };
    enum class ThreadMode { Single, Multi };
    enum class QueueMode { Fifo, ThreadPrio };

    struct Waiter {
        std::condition_variable cv{};

        u64 bits{};
        WaitMode wait_mode{};
        ClearMode clear_mode{};

        u64 result = 0;

        bool ready = false;
        bool canceled = false;
        bool deleted = false;
        bool timed_out = false;

        int priority = 0;
        s32 owner_pid = 0;
    };

    EventFlagInternal(const std::string& name, ThreadMode thread_mode, QueueMode queue_mode,
                      u64 bits)
        : m_name(name), m_thread_mode(thread_mode), m_queue_mode(queue_mode), m_bits(bits) {}

    ~EventFlagInternal() {
        std::unique_lock lock{m_mutex};
        m_deleted = true;

        for (auto* w : m_waiters) {
            w->deleted = true;
            w->cv.notify_one();
        }

        m_destroy_cv.wait(lock, [&] { return m_waiters.empty(); });
    }

    bool ConditionMet(const Waiter& waiter) const {
        return (waiter.wait_mode == WaitMode::And) ? (m_bits & waiter.bits) == waiter.bits
                                                   : (m_bits & waiter.bits) != 0;
    }

    void ApplyClear(const Waiter& waiter) {
        switch (waiter.clear_mode) {
        case ClearMode::None:
            break;
        case ClearMode::All:
            m_bits = 0;
            break;
        case ClearMode::Bits:
            m_bits &= ~waiter.bits;
            break;
        default:
            UNREACHABLE();
        }
    }

    void AddWaiter(Waiter& waiter) {
        if (m_queue_mode == QueueMode::Fifo) {
            m_waiters.push_back(&waiter);
            return;
        }

        auto it = m_waiters.begin();
        while (it != m_waiters.end() && (*it)->priority >= waiter.priority) {
            ++it;
        }
        m_waiters.insert(it, &waiter);
    }

    void RemoveWaiter(Waiter& waiter) {
        m_waiters.remove(&waiter);
        if (m_deleted && m_waiters.empty()) {
            m_destroy_cv.notify_one();
        }
    }

    int Wait(u64 bits, WaitMode wait_mode, ClearMode clear_mode, u64* result, u32* ptr_micros) {
        std::unique_lock lock{m_mutex};

        if (m_deleted) {
            return ORBIS_KERNEL_ERROR_EACCES;
        }

        if (IsCurrentProcessTerminating()) {
            return ORBIS_KERNEL_ERROR_ECANCELED;
        }

        if (m_thread_mode == ThreadMode::Single && !m_waiters.empty()) {
            return ORBIS_KERNEL_ERROR_EPERM;
        }

        const auto* cur_proc = Core::TryCurProc();
        Waiter waiter{
            .bits = bits,
            .wait_mode = wait_mode,
            .clear_mode = clear_mode,
            .priority = g_curthread->attr.prio,
            .owner_pid = cur_proc ? cur_proc->pid : 0,
        };

        if (ConditionMet(waiter)) {
            if (result)
                *result = m_bits;

            ApplyClear(waiter);
            return ORBIS_OK;
        }

        AddWaiter(waiter);

        u32 timeout = 0;
        bool infinite = ptr_micros == nullptr;

        if (!infinite)
            timeout = *ptr_micros;

        auto wake = [&] {
            return waiter.ready || waiter.canceled || waiter.deleted || waiter.timed_out;
        };

        if (infinite) {
            ScopedSafeSuspend safe_suspend;
            waiter.cv.wait(lock, wake);
        } else {
            ScopedSafeSuspend safe_suspend;
            if (!waiter.cv.wait_for(lock, std::chrono::microseconds(timeout), wake)) {

                RemoveWaiter(waiter);

                if (result)
                    *result = m_bits;

                *ptr_micros = 0;
                return ORBIS_KERNEL_ERROR_ETIMEDOUT;
            }
        }

        RemoveWaiter(waiter);

        if (result)
            *result = waiter.result;

        if (waiter.canceled)
            return ORBIS_KERNEL_ERROR_ECANCELED;

        if (waiter.deleted)
            return ORBIS_KERNEL_ERROR_EACCES;

        if (waiter.timed_out)
            return ORBIS_KERNEL_ERROR_ETIMEDOUT;

        return ORBIS_OK;
    }

    int Poll(u64 bits, WaitMode wait_mode, ClearMode clear_mode, u64* result) {
        u32 micros = 0;
        auto ret = Wait(bits, wait_mode, clear_mode, result, &micros);
        if (ret == ORBIS_KERNEL_ERROR_ETIMEDOUT) {
            // Poll returns EBUSY instead.
            ret = ORBIS_KERNEL_ERROR_EBUSY;
        }
        return ret;
    }

    void Set(u64 bits) {
        std::unique_lock lock{m_mutex};

        m_bits |= bits;

        for (auto it : m_waiters) {
            Waiter* waiter = it;

            if (!ConditionMet(*waiter)) {
                continue;
            }

            waiter->result = m_bits;
            ApplyClear(*waiter);

            waiter->ready = true;
            waiter->cv.notify_one();
        }
    }

    void Clear(u64 bits) {
        std::scoped_lock lock(m_mutex);
        m_bits &= bits;
    }

    void Cancel(u64 pattern, int* num_waiters) {
        std::scoped_lock lock(m_mutex);

        if (num_waiters)
            *num_waiters = static_cast<int>(m_waiters.size());

        m_bits = pattern;

        for (Waiter* waiter : m_waiters) {
            waiter->result = pattern;
            waiter->canceled = true;
            waiter->cv.notify_one();
        }
    }

    void CancelWaitersByPid(s32 pid) {
        std::scoped_lock lock(m_mutex);
        for (Waiter* waiter : m_waiters) {
            if (waiter->owner_pid == pid) {
                waiter->canceled = true;
                waiter->cv.notify_one();
            }
        }
    }

    u64 Bits() const {
        std::scoped_lock lock(m_mutex);
        return m_bits;
    }

private:
    mutable std::mutex m_mutex;

    std::list<Waiter*> m_waiters;
    std::condition_variable m_destroy_cv;

    std::string m_name;

    ThreadMode m_thread_mode;
    QueueMode m_queue_mode;
    bool m_deleted = false;

    u64 m_bits = 0;
};

using OrbisKernelUseconds = u32;
using OrbisKernelEventFlag = u64;

static NamedKernelRegistry<EventFlagInternal> g_event_flags{0x100};

struct OrbisKernelEventFlagOptParam {
    size_t size;
};

int PS4_SYSV_ABI sceKernelCreateEventFlag(OrbisKernelEventFlag* ef, const char* pName, u32 attr,
                                          u64 initPattern,
                                          const OrbisKernelEventFlagOptParam* pOptParam) {
    LOG_TRACE(Kernel_Event, "called name = {} attr = {:#x} initPattern = {:#x}",
              pName ? pName : "null", attr, initPattern);
    if (ef == nullptr || pName == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const u32 allowed_mask = ORBIS_KERNEL_EVF_ATTR_TH_FIFO | ORBIS_KERNEL_EVF_ATTR_TH_PRIO |
                             ORBIS_KERNEL_EVF_ATTR_SINGLE | ORBIS_KERNEL_EVF_ATTR_MULTI |
                             ORBIS_KERNEL_EVF_ATTR_OPEN;
    if (pOptParam != nullptr || (attr & ~allowed_mask) != 0 || (attr & 0xfu) > 2 ||
        (attr & 0xf0u) > ORBIS_KERNEL_EVF_ATTR_MULTI) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    if (strlen(pName) >= 32) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    auto thread_mode = EventFlagInternal::ThreadMode::Single;
    auto queue_mode = EventFlagInternal::QueueMode::Fifo;
    switch (attr & 0xfu) {
    case 0x01:
        queue_mode = EventFlagInternal::QueueMode::Fifo;
        break;
    case 0x02:
        queue_mode = EventFlagInternal::QueueMode::ThreadPrio;
        break;
    case 0x00:
        break;
    default:
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    switch (attr & 0xf0u) {
    case 0x10:
        thread_mode = EventFlagInternal::ThreadMode::Single;
        break;
    case 0x20:
        thread_mode = EventFlagInternal::ThreadMode::Multi;
        break;
    case 0x00:
        break;
    default:
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto obj = std::make_shared<EventFlagInternal>(std::string(pName), thread_mode, queue_mode,
                                                   initPattern);
    const auto* cur_proc = Core::TryCurProc();
    *ef = g_event_flags.Create(pName, (attr & ORBIS_KERNEL_EVF_ATTR_OPEN) != 0, obj,
                               cur_proc ? cur_proc->pid : 0);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelDeleteEventFlag(OrbisKernelEventFlag ef) {
    if (!g_event_flags.Delete(ef)) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelOpenEventFlag(OrbisKernelEventFlag* ef, const char* pName) {
    if (ef == nullptr || pName == nullptr) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (std::strlen(pName) >= 32) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    const auto* cur_proc = Core::TryCurProc();
    const u64 handle = g_event_flags.Open(pName, cur_proc ? cur_proc->pid : 0);
    if (handle == 0) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    *ef = handle;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelCloseEventFlag(OrbisKernelEventFlag ef) {
    return g_event_flags.Close(ef) ? ORBIS_OK : ORBIS_KERNEL_ERROR_ESRCH;
}

int PS4_SYSV_ABI sceKernelClearEventFlag(OrbisKernelEventFlag ef, u64 bitPattern) {
    LOG_DEBUG(Kernel_Event, "called");
    auto obj = g_event_flags.Get(ef);
    if (!obj) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    obj->Clear(bitPattern);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelCancelEventFlag(OrbisKernelEventFlag ef, u64 setPattern,
                                          int* pNumWaitThreads) {
    LOG_DEBUG(Kernel_Event, "called");
    auto obj = g_event_flags.Get(ef);
    if (!obj) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    obj->Cancel(setPattern, pNumWaitThreads);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelSetEventFlag(OrbisKernelEventFlag ef, u64 bitPattern) {
    LOG_TRACE(Kernel_Event, "called");
    auto obj = g_event_flags.Get(ef);
    if (!obj) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    obj->Set(bitPattern);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceKernelPollEventFlag(OrbisKernelEventFlag ef, u64 bitPattern, u32 waitMode,
                                        u64* pResultPat) {
    LOG_DEBUG(Kernel_Event, "called bitPattern = {:#x} waitMode = {:#x}", bitPattern, waitMode);

    auto obj = g_event_flags.Get(ef);
    if (!obj) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    if (bitPattern == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto wait = EventFlagInternal::WaitMode::And;
    auto clear = EventFlagInternal::ClearMode::None;
    switch (waitMode & 0xf) {
    case 0x01:
        wait = EventFlagInternal::WaitMode::And;
        break;
    case 0x02:
        wait = EventFlagInternal::WaitMode::Or;
        break;
    default:
        UNREACHABLE();
    }

    switch (waitMode & 0xf0) {
    case 0x00:
        clear = EventFlagInternal::ClearMode::None;
        break;
    case 0x10:
        clear = EventFlagInternal::ClearMode::All;
        break;
    case 0x20:
        clear = EventFlagInternal::ClearMode::Bits;
        break;
    default:
        UNREACHABLE();
    }

    auto result = obj->Poll(bitPattern, wait, clear, pResultPat);

    if (result != ORBIS_OK && result != ORBIS_KERNEL_ERROR_EBUSY) {
        LOG_DEBUG(Kernel_Event, "returned {:#x}", result);
    }

    return result;
}
int PS4_SYSV_ABI sceKernelWaitEventFlag(OrbisKernelEventFlag ef, u64 bitPattern, u32 waitMode,
                                        u64* pResultPat, OrbisKernelUseconds* pTimeout) {
    LOG_DEBUG(Kernel_Event, "called bitPattern = {:#x} waitMode = {:#x}", bitPattern, waitMode);
    auto obj = g_event_flags.Get(ef);
    if (!obj) {
        if (IsCurrentProcessTerminating()) {
            PthreadTestCancel();
        }
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    if (bitPattern == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    auto wait = EventFlagInternal::WaitMode::And;
    auto clear = EventFlagInternal::ClearMode::None;
    switch (waitMode & 0xf) {
    case 0x01:
        wait = EventFlagInternal::WaitMode::And;
        break;
    case 0x02:
        wait = EventFlagInternal::WaitMode::Or;
        break;
    default:
        UNREACHABLE();
    }

    switch (waitMode & 0xf0) {
    case 0x00:
        clear = EventFlagInternal::ClearMode::None;
        break;
    case 0x10:
        clear = EventFlagInternal::ClearMode::All;
        break;
    case 0x20:
        clear = EventFlagInternal::ClearMode::Bits;
        break;
    default:
        UNREACHABLE();
    }

    const int result = obj->Wait(bitPattern, wait, clear, pResultPat, pTimeout);
    if (IsCurrentProcessTerminating()) {
        obj.reset();
        PthreadTestCancel();
    }
    if (result != ORBIS_OK && result != ORBIS_KERNEL_ERROR_ETIMEDOUT) {
        LOG_DEBUG(Kernel_Event, "returned {:#x}", result);
    }

    return result;
}

void WakeProcessEventFlags(s32 pid) {
    g_event_flags.ForEachObject([pid](EventFlagInternal& evf) { evf.CancelWaitersByPid(pid); });
}

void CleanupProcessEventFlags(s32 pid) {
    WakeProcessEventFlags(pid);
    g_event_flags.EraseByPid(pid);
}

std::optional<u64> GetEventFlagBits(const std::string& name) {
    auto obj = g_event_flags.Find(name);
    if (!obj) {
        return std::nullopt;
    }
    return obj->Bits();
}

void RegisterKernelEventFlag(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&sceKernelCancelEventFlag>("PZku4ZrXJqg");
    lib.Export<&sceKernelClearEventFlag>("7uhBFWRAS60");
    lib.Export<&sceKernelCloseEventFlag>("s9-RaxukuzQ");
    lib.Export<&sceKernelCreateEventFlag>("BpFoboUJoZU");
    lib.Export<&sceKernelDeleteEventFlag>("8mql9OcQnd4");
    lib.Export<&sceKernelOpenEventFlag>("1vDaenmJtyA");
    lib.Export<&sceKernelPollEventFlag>("9lvj5DjHZiA");
    lib.Export<&sceKernelSetEventFlag>("IOnSvHzqu6A");
    lib.Export<&sceKernelWaitEventFlag>("JTvBflhYazQ");
}

} // namespace Libraries::Kernel
