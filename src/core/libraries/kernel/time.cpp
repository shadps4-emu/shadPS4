// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <limits>
#include <mutex>
#include <optional>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/assert.h"
#include "common/native_clock.h"
#include "common/thread.h"
#include "core/cpu_patches.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/posix_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/libs.h"

#ifdef _WIN64
#include <psapi.h>
#include <windows.h>
#include "common/ntapi.h"
#else
#if defined(__APPLE__) || defined(__FreeBSD__)
#include <date/tz.h>
#endif
#include <ctime>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace Libraries::Kernel {

static u64 initial_ptc;
static u64 initial_host_uptime;
static std::chrono::system_clock::time_point network_boottime;
static std::chrono::steady_clock::time_point initial_uptime;
static std::unique_ptr<Common::NativeClock> clock;

static std::mutex timezone_mutex;
static std::vector<TimezoneTransition> timezone_transitions;
static std::mutex g_rlimit_mutex;
static std::unordered_map<s32, std::array<std::optional<OrbisKernelRlimit>, 15>> g_proc_rlimits;

static std::optional<TimezoneTransition> GetTimezoneTransition(s64 utc_time) {
    std::scoped_lock lock{timezone_mutex};
    if (timezone_transitions.empty()) {
        return std::nullopt;
    }

    const auto next =
        std::ranges::upper_bound(timezone_transitions, utc_time, {}, &TimezoneTransition::utc_time);
    return next == timezone_transitions.begin() ? *next : *std::prev(next);
}

s32 PS4_SYSV_ABI sceKernelSetTimezoneInfo(const TimezoneTransition* transitions, s32 count) {
    constexpr s32 MaxTransitions = 300;
    if (count < 1 || count > MaxTransitions) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    const auto start = reinterpret_cast<VAddr>(transitions);
    const auto size = sizeof(TimezoneTransition) * static_cast<size_t>(count);
    if (!transitions || start > std::numeric_limits<VAddr>::max() - size) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    const auto end = start + size;
    auto* memory = Core::Memory::Instance();
    for (VAddr address = start; address < end;) {
        VAddr region_end{};
        u32 protection{};
        if (memory->QueryProtection(address, nullptr, &region_end, &protection) !=
                Core::KernelError::Ok ||
            (protection & static_cast<u32>(Core::MemoryProt::CpuRead)) == 0) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        address = region_end;
    }

    std::vector<TimezoneTransition> updated(transitions, transitions + count);
    if (!std::ranges::is_sorted(updated, {}, &TimezoneTransition::utc_time)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    std::scoped_lock lock{timezone_mutex};
    timezone_transitions.swap(updated);
    return ORBIS_OK;
}

u64 PS4_SYSV_ABI sceKernelGetTscFrequency() {
    u64 freq = 0;
    size_t size = sizeof(freq);
    if (posix_sysctlbyname("machdep.tsc_freq", &freq, &size, nullptr, 0) == 0 && freq != 0) {
        return freq;
    }
    return sceKernelIsNeoMode() ? 2'133'000'000ULL : 1'594'000'000ULL;
}

u64 PS4_SYSV_ABI sceKernelGetCpuFrequency() {
    s32 mhz = 0;
    size_t size = sizeof(mhz);
    if (posix_sysctlbyname("dev.cpu.0.freq", &mhz, &size, nullptr, 0) == 0 && mhz > 0) {
        return static_cast<u64>(mhz) * 1'000'000ULL;
    }
    return sceKernelIsNeoMode() ? 2'133'000'000ULL : 1'594'000'000ULL;
}

u64 PS4_SYSV_ABI sceKernelGetProcessTime() {
    return Core::GetGuestProcessTime();
}

u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter() {
    return sceKernelReadTsc() - initial_ptc;
}

u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency() {
    return sceKernelGetTscFrequency();
}

u64 PS4_SYSV_ABI sceKernelReadTsc() {
    return Core::ReadGuestTsc();
}

static s32 posix_nanosleep_impl(const OrbisKernelTimespec* rqtp, OrbisKernelTimespec* rmtp,
                                const bool interruptible) {
    if (!rqtp || rqtp->tv_sec < 0 || rqtp->tv_nsec < 0 || rqtp->tv_nsec >= 1'000'000'000) {
        SetPosixErrno(EINVAL);
        return -1;
    }
    const auto* proc = Core::TryCurProc();
    const std::atomic<bool>* stop_flag = proc != nullptr ? &proc->terminating : nullptr;
    if (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire)) {
        if (g_curthread != nullptr) {
            PthreadTestCancel();
        }
        if (rmtp) {
            rmtp->tv_sec = rqtp->tv_sec;
            rmtp->tv_nsec = rqtp->tv_nsec;
        }
        SetPosixErrno(EINTR);
        return -1;
    }
    const auto duration = std::chrono::nanoseconds(rqtp->tv_sec * 1'000'000'000 + rqtp->tv_nsec);
    std::chrono::nanoseconds remain{};
    bool uninterrupted = false;
    {
        ScopedSafeSuspend safe_suspend;
        uninterrupted = Common::AccurateSleep(duration, &remain, interruptible, stop_flag);
    }
    if (rmtp) {
        rmtp->tv_sec = remain.count() / 1'000'000'000;
        rmtp->tv_nsec = remain.count() % 1'000'000'000;
    }
    if (!uninterrupted) {
        if (stop_flag != nullptr && stop_flag->load(std::memory_order_acquire) &&
            g_curthread != nullptr) {
            PthreadTestCancel();
        }
        SetPosixErrno(EINTR);
        return -1;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_nanosleep(const OrbisKernelTimespec* rqtp, OrbisKernelTimespec* rmtp) {
    return posix_nanosleep_impl(rqtp, rmtp, true);
}

s32 PS4_SYSV_ABI sceKernelNanosleep(const OrbisKernelTimespec* rqtp, OrbisKernelTimespec* rmtp) {
    if (const auto ret = posix_nanosleep_impl(rqtp, rmtp, false); ret < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_usleep(u32 microseconds) {
    const OrbisKernelTimespec ts = {
        .tv_sec = microseconds / 1'000'000,
        .tv_nsec = (microseconds % 1'000'000) * 1'000,
    };
    return posix_nanosleep(&ts, nullptr);
}

s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds) {
    const OrbisKernelTimespec ts = {
        .tv_sec = microseconds / 1'000'000,
        .tv_nsec = (microseconds % 1'000'000) * 1'000,
    };
    return sceKernelNanosleep(&ts, nullptr);
}

u32 PS4_SYSV_ABI posix_sleep(u32 seconds) {
    const OrbisKernelTimespec ts = {
        .tv_sec = seconds,
        .tv_nsec = 0,
    };
    OrbisKernelTimespec rm;
    if (const auto ret = posix_nanosleep(&ts, &rm); ret < 0) {
        return *__Error() == POSIX_EINTR ? rm.tv_sec + (rm.tv_nsec == 0 ? 0 : 1) : seconds;
    }
    return 0;
}

s32 PS4_SYSV_ABI sceKernelSleep(u32 seconds) {
    return sceKernelUsleep(seconds * 1'000'000);
}

s32 PS4_SYSV_ABI posix_clock_gettime(u32 clock_id, OrbisKernelTimespec* ts) {
    if (ts == nullptr) {
        SetPosixErrno(EFAULT);
        return -1;
    }

    if (clock_id == ORBIS_CLOCK_PROCTIME) {
        const auto us = sceKernelGetProcessTime();
        ts->tv_sec = static_cast<s64>(us / 1'000'000);
        ts->tv_nsec = static_cast<s64>((us % 1'000'000) * 1000);
        return 0;
    }
    if (clock_id == ORBIS_CLOCK_EXT_NETWORK || clock_id == ORBIS_CLOCK_EXT_DEBUG_NETWORK ||
        clock_id == ORBIS_CLOCK_EXT_AD_NETWORK || clock_id == ORBIS_CLOCK_EXT_RAW_NETWORK) {
        const auto current_time =
            network_boottime + (std::chrono::steady_clock::now() - initial_uptime);
        const auto epoch_ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(current_time.time_since_epoch())
                .count();

        ts->tv_sec = epoch_ns / 1'000'000'000;
        ts->tv_nsec = epoch_ns % 1'000'000'000;
        return 0;
    }

#ifdef _WIN32
    static const auto FileTimeTo100Ns = [](FILETIME& ft) { return *reinterpret_cast<u64*>(&ft); };
    switch (clock_id) {
    case ORBIS_CLOCK_REALTIME:
    case ORBIS_CLOCK_REALTIME_PRECISE: {
        FILETIME ft;
        GetSystemTimePreciseAsFileTime(&ft);
        static constexpr u64 DeltaEpochIn100ns = 116444736000000000ULL;
        const u64 ns = FileTimeTo100Ns(ft) - DeltaEpochIn100ns;
        ts->tv_sec = ns / 10'000'000;
        ts->tv_nsec = (ns % 10'000'000) * 100;
        return 0;
    }
    case ORBIS_CLOCK_SECOND:
    case ORBIS_CLOCK_REALTIME_FAST: {
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        static constexpr u64 DeltaEpochIn100ns = 116444736000000000ULL;
        const u64 ns = FileTimeTo100Ns(ft) - DeltaEpochIn100ns;
        ts->tv_sec = ns / 10'000'000;
        ts->tv_nsec = (ns % 10'000'000) * 100;
        return 0;
    }
    case ORBIS_CLOCK_UPTIME:
    case ORBIS_CLOCK_UPTIME_PRECISE:
    case ORBIS_CLOCK_MONOTONIC:
    case ORBIS_CLOCK_MONOTONIC_PRECISE:
    case ORBIS_CLOCK_UPTIME_FAST:
    case ORBIS_CLOCK_MONOTONIC_FAST: {
        static LARGE_INTEGER pf = [] {
            LARGE_INTEGER res{};
            QueryPerformanceFrequency(&res);
            return res;
        }();

        LARGE_INTEGER pc{};
        if (!QueryPerformanceCounter(&pc)) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        ts->tv_sec = pc.QuadPart / pf.QuadPart;
        ts->tv_nsec = ((pc.QuadPart % pf.QuadPart) * 1000'000'000) / pf.QuadPart;
        return 0;
    }
    case ORBIS_CLOCK_THREAD_CPUTIME_ID: {
        FILETIME ct, et, kt, ut;
        if (!GetThreadTimes(GetCurrentThread(), &ct, &et, &kt, &ut)) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        const u64 ns = FileTimeTo100Ns(ut) + FileTimeTo100Ns(kt);
        ts->tv_sec = ns / 10'000'000;
        ts->tv_nsec = (ns % 10'000'000) * 100;
        return 0;
    }
    case ORBIS_CLOCK_VIRTUAL: {
        FILETIME ct, et, kt, ut;
        if (!GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        const u64 ns = FileTimeTo100Ns(ut);
        ts->tv_sec = ns / 10'000'000;
        ts->tv_nsec = (ns % 10'000'000) * 100;
        return 0;
    }
    case ORBIS_CLOCK_PROF: {
        FILETIME ct, et, kt, ut;
        if (!GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        const u64 ns = FileTimeTo100Ns(kt);
        ts->tv_sec = ns / 10'000'000;
        ts->tv_nsec = (ns % 10'000'000) * 100;
        return 0;
    }
    default:
        SetPosixErrno(EFAULT);
        return -1;
    }
#else
    clockid_t pclock_id;
    switch (clock_id) {
    case ORBIS_CLOCK_REALTIME:
    case ORBIS_CLOCK_REALTIME_PRECISE:
        pclock_id = CLOCK_REALTIME;
        break;
    case ORBIS_CLOCK_SECOND:
    case ORBIS_CLOCK_REALTIME_FAST:
#ifdef CLOCK_REALTIME_COARSE
        pclock_id = CLOCK_REALTIME_COARSE;
#else
        pclock_id = CLOCK_REALTIME;
#endif
        break;
    case ORBIS_CLOCK_UPTIME:
    case ORBIS_CLOCK_UPTIME_PRECISE:
    case ORBIS_CLOCK_MONOTONIC:
    case ORBIS_CLOCK_MONOTONIC_PRECISE:
        pclock_id = CLOCK_MONOTONIC;
        break;
    case ORBIS_CLOCK_UPTIME_FAST:
    case ORBIS_CLOCK_MONOTONIC_FAST:
#ifdef CLOCK_MONOTONIC_COARSE
        pclock_id = CLOCK_MONOTONIC_COARSE;
#else
        pclock_id = CLOCK_MONOTONIC;
#endif
        break;
    case ORBIS_CLOCK_THREAD_CPUTIME_ID:
        pclock_id = CLOCK_THREAD_CPUTIME_ID;
        break;
    case ORBIS_CLOCK_VIRTUAL: {
        rusage ru;
        const auto res = getrusage(RUSAGE_SELF, &ru);
        if (res < 0) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        ts->tv_sec = ru.ru_utime.tv_sec;
        ts->tv_nsec = ru.ru_utime.tv_usec * 1000;
        return 0;
    }
    case ORBIS_CLOCK_PROF: {
        rusage ru;
        const auto res = getrusage(RUSAGE_SELF, &ru);
        if (res < 0) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        ts->tv_sec = ru.ru_stime.tv_sec;
        ts->tv_nsec = ru.ru_stime.tv_usec * 1000;
        return 0;
    }
    default:
        SetPosixErrno(EFAULT);
        return -1;
    }

    timespec t{};
    const auto result = clock_gettime(pclock_id, &t);
    ts->tv_sec = t.tv_sec;
    ts->tv_nsec = t.tv_nsec;
    if (result < 0) {
        SetPosixErrno(errno);
        return -1;
    }
    return 0;
#endif
}

s32 PS4_SYSV_ABI sceKernelClockGettime(const u32 clock_id, OrbisKernelTimespec* ts) {
    if (const auto ret = posix_clock_gettime(clock_id, ts); ret < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_clock_getres(u32 clock_id, OrbisKernelTimespec* res) {
    if (res == nullptr) {
        SetPosixErrno(EFAULT);
        return -1;
    }

    if (clock_id == ORBIS_CLOCK_EXT_NETWORK || clock_id == ORBIS_CLOCK_EXT_DEBUG_NETWORK ||
        clock_id == ORBIS_CLOCK_EXT_AD_NETWORK || clock_id == ORBIS_CLOCK_EXT_RAW_NETWORK) {
        res->tv_sec = 0;
        res->tv_nsec = 1;
        return 0;
    }

#ifdef _WIN32
    switch (clock_id) {
    case ORBIS_CLOCK_SECOND:
    case ORBIS_CLOCK_REALTIME_FAST: {
        DWORD timeAdjustment;
        DWORD timeIncrement;
        BOOL isTimeAdjustmentDisabled;
        if (!GetSystemTimeAdjustment(&timeAdjustment, &timeIncrement, &isTimeAdjustmentDisabled)) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        res->tv_sec = 0;
        res->tv_nsec = timeIncrement * 100;
        return 0;
    }
    case ORBIS_CLOCK_REALTIME:
    case ORBIS_CLOCK_REALTIME_PRECISE:
    case ORBIS_CLOCK_UPTIME:
    case ORBIS_CLOCK_UPTIME_PRECISE:
    case ORBIS_CLOCK_MONOTONIC:
    case ORBIS_CLOCK_MONOTONIC_PRECISE:
    case ORBIS_CLOCK_UPTIME_FAST:
    case ORBIS_CLOCK_MONOTONIC_FAST: {
        LARGE_INTEGER pf;
        if (!QueryPerformanceFrequency(&pf)) {
            SetPosixErrno(EFAULT);
            return -1;
        }
        res->tv_sec = 0;
        res->tv_nsec =
            std::max(static_cast<s32>((1000000000 + (pf.QuadPart >> 1)) / pf.QuadPart), 1);
        return 0;
    }
    default:
        UNREACHABLE();
    }
#else
    clockid_t pclock_id;
    switch (clock_id) {
    case ORBIS_CLOCK_REALTIME:
    case ORBIS_CLOCK_REALTIME_PRECISE:
        pclock_id = CLOCK_REALTIME;
        break;
    case ORBIS_CLOCK_SECOND:
    case ORBIS_CLOCK_REALTIME_FAST:
#ifdef CLOCK_REALTIME_COARSE
        pclock_id = CLOCK_REALTIME_COARSE;
#else
        pclock_id = CLOCK_REALTIME;
#endif
        break;
    case ORBIS_CLOCK_UPTIME:
    case ORBIS_CLOCK_UPTIME_PRECISE:
    case ORBIS_CLOCK_MONOTONIC:
    case ORBIS_CLOCK_MONOTONIC_PRECISE:
        pclock_id = CLOCK_MONOTONIC;
        break;
    case ORBIS_CLOCK_UPTIME_FAST:
    case ORBIS_CLOCK_MONOTONIC_FAST:
#ifdef CLOCK_MONOTONIC_COARSE
        pclock_id = CLOCK_MONOTONIC_COARSE;
#else
        pclock_id = CLOCK_MONOTONIC;
#endif
        break;
    default:
        UNREACHABLE();
    }

    timespec t{};
    const auto result = clock_getres(pclock_id, &t);
    res->tv_sec = t.tv_sec;
    res->tv_nsec = t.tv_nsec;
    if (result < 0) {
        SetPosixErrno(errno);
        return -1;
    }
    return 0;
#endif
}

s32 PS4_SYSV_ABI sceKernelClockGetres(const u32 clock_id, OrbisKernelTimespec* res) {
    if (const auto ret = posix_clock_getres(clock_id, res); ret < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_gettimeofday(OrbisKernelTimeval* tp, OrbisKernelTimezone* tz) {
#ifdef _WIN64
    if (tp) {
        FILETIME filetime;
        GetSystemTimePreciseAsFileTime(&filetime);

        constexpr u64 UNIX_TIME_START = 0x295E9648864000;
        constexpr u64 TICKS_PER_SECOND = 1000000;

        u64 ticks = filetime.dwHighDateTime;
        ticks <<= 32;
        ticks |= filetime.dwLowDateTime;
        ticks /= 10;
        ticks -= UNIX_TIME_START;

        tp->tv_sec = ticks / TICKS_PER_SECOND;
        tp->tv_usec = ticks % TICKS_PER_SECOND;
    }
    if (tz) {
        time_t t = 0;
        time(&t);
        if (const auto transition = GetTimezoneTransition(t)) {
            tz->tz_minuteswest = transition->offset_seconds / 60;
            tz->tz_dsttime = transition->dst_seconds / 60;
            return 0;
        }
        static int tzflag = 0;
        if (!tzflag) {
            _tzset();
            tzflag++;
        }
        struct tm tm_val;
        localtime_s(&tm_val, &t);
        tz->tz_minuteswest = -static_cast<s32>(_timezone / 60);
        tz->tz_dsttime = (tm_val.tm_isdst > 0) ? 60 : 0;
    }
    return 0;
#else
    timeval tv{};
    const auto ret = gettimeofday(&tv, nullptr);
    if (ret < 0) {
        SetPosixErrno(errno);
        return -1;
    }
    if (tp) {
        tp->tv_sec = tv.tv_sec;
        tp->tv_usec = tv.tv_usec;
    }
    if (tz) {
        time_t t = tv.tv_sec;
        if (const auto transition = GetTimezoneTransition(t)) {
            tz->tz_minuteswest = transition->offset_seconds / 60;
            tz->tz_dsttime = transition->dst_seconds / 60;
            return 0;
        }
        struct tm tm_val;
        localtime_r(&t, &tm_val);
        s32 is_dst = (tm_val.tm_isdst > 0) ? 1 : 0;
        s32 dst_sec_val = is_dst ? 3600 : 0;
        s32 standard_offset_sec = static_cast<s32>(tm_val.tm_gmtoff) - dst_sec_val;
        tz->tz_minuteswest = standard_offset_sec / 60;
        tz->tz_dsttime = dst_sec_val / 60;
    }
    return 0;
#endif
}

s32 PS4_SYSV_ABI sceKernelGettimeofday(OrbisKernelTimeval* tp) {
    if (const auto ret = posix_gettimeofday(tp, nullptr); ret < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelGettimezone(OrbisKernelTimezone* tz) {
    if (const auto ret = posix_gettimeofday(nullptr, tz); ret < 0) {
        return ErrnoToSceKernelError(*__Error());
    }
    return ORBIS_OK;
}

namespace {

constexpr s32 DstSeconds = 3600;

struct ZoneInfo {
    s32 offset_sec;
    s32 dst_sec;
};

bool QueryZone(time_t utc, ZoneInfo& zone) {
    tm tm_val{};
#ifdef _WIN32
    if (localtime_s(&tm_val, &utc) != 0) {
        return false;
    }
    _tzset();
    zone.dst_sec = tm_val.tm_isdst > 0 ? DstSeconds : 0;
    zone.offset_sec = -static_cast<s32>(_timezone);
#else
    if (localtime_r(&utc, &tm_val) == nullptr) {
        return false;
    }
    zone.dst_sec = tm_val.tm_isdst > 0 ? DstSeconds : 0;
    zone.offset_sec = static_cast<s32>(tm_val.tm_gmtoff) - zone.dst_sec;
#endif
    return true;
}

ZoneInfo ZoneAtUtc(time_t utc) {
    if (const auto transition = GetTimezoneTransition(utc)) {
        return {transition->offset_seconds, transition->dst_seconds};
    }
    ZoneInfo zone{};
    if (QueryZone(utc, zone)) {
        return zone;
    }
    if (QueryZone(time(nullptr), zone)) {
        zone.dst_sec = 0;
        return zone;
    }
    return {};
}

} // namespace

s32 PS4_SYSV_ABI sceKernelConvertLocaltimeToUtc(time_t local_time, s32 isdst_hint, time_t* utc_time,
                                                OrbisTimesec* st, s32* dst_seconds) {
    const time_t utc_standard = local_time - ZoneAtUtc(local_time).offset_sec;
    const time_t utc_dst = utc_standard - DstSeconds;
    const bool standard_valid = ZoneAtUtc(utc_standard).dst_sec == 0;
    const bool dst_valid = ZoneAtUtc(utc_dst).dst_sec != 0;

    bool use_dst = false;
    if (standard_valid && dst_valid) {
        use_dst = isdst_hint > 0;
    } else if (dst_valid) {
        use_dst = true;
    }

    const time_t utc = use_dst ? utc_dst : utc_standard;
    const ZoneInfo zone = ZoneAtUtc(utc);
    if (utc_time != nullptr) {
        *utc_time = utc;
    }
    if (st != nullptr) {
        st->t = utc;
        st->west_sec = zone.offset_sec;
        st->dst_sec = zone.dst_sec;
    }
    if (dst_seconds != nullptr) {
        *dst_seconds = zone.dst_sec;
    }
    return ORBIS_OK;
}

namespace Dev {
u64& GetInitialPtc() {
    return initial_ptc;
}

Common::NativeClock* GetClock() {
    return clock.get();
}

} // namespace Dev

s32 PS4_SYSV_ABI sceKernelConvertUtcToLocaltime(time_t time, time_t* local_time,
                                                struct OrbisTimesec* st, s32* dst_sec) {
    LOG_TRACE(Kernel, "Called");
    const ZoneInfo zone = ZoneAtUtc(time);

    if (local_time != nullptr) {
        *local_time = time + zone.offset_sec + zone.dst_sec;
    }

    if (st != nullptr) {
        st->t = time;
        st->west_sec = zone.offset_sec;
        st->dst_sec = zone.dst_sec;
    }

    if (dst_sec != nullptr) {
        *dst_sec = zone.dst_sec;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_clock_settime(s32 clock_id, OrbisKernelTimespec* tp) {
    LOG_ERROR(Lib_Kernel, "(STUBBED) called, clock_id: {}", clock_id);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI posix_settimeofday(OrbisKernelTimeval* _tv, OrbisKernelTimezone* _tz) {
    LOG_ERROR(Lib_Kernel, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceKernelSettimeofday(OrbisKernelTimeval* _tv, OrbisKernelTimezone* _tz) {
    s32 ret = posix_settimeofday(_tv, _tz);
    if (ret < 0) {
        return ErrnoToSceKernelError(ret);
    }
    return ret;
}

s32 PS4_SYSV_ABI posix_getrusage(s32 who, OrbisKernelRusage* ru) {
    if (ru == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (who != 0 && who != -1 && who != 1) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::memset(ru, 0, sizeof(*ru));
#ifdef _WIN64
    const auto to_tv = [](const FILETIME& ft) -> OrbisKernelTimeval {
        ULARGE_INTEGER uli;
        uli.LowPart = ft.dwLowDateTime;
        uli.HighPart = ft.dwHighDateTime;
        const u64 us = uli.QuadPart / 10;
        return {static_cast<s64>(us / 1'000'000), static_cast<s64>(us % 1'000'000)};
    };
    FILETIME ct{}, et{}, kt{}, ut{};
    if (who == 1) {
        if (GetThreadTimes(GetCurrentThread(), &ct, &et, &kt, &ut)) {
            ru->ru_utime = to_tv(ut);
            ru->ru_stime = to_tv(kt);
        }
    } else if (who == 0) {
        if (GetProcessTimes(GetCurrentProcess(), &ct, &et, &kt, &ut)) {
            ru->ru_utime = to_tv(ut);
            ru->ru_stime = to_tv(kt);
        }
        PROCESS_MEMORY_COUNTERS pmc{};
        if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
            ru->ru_maxrss = static_cast<s64>(pmc.WorkingSetSize / 1024);
        }
    }
#else
    if (who == 1) {
#ifdef RUSAGE_THREAD
        struct rusage host_ru{};
        if (::getrusage(RUSAGE_THREAD, &host_ru) != 0) {
            SetPosixErrno(errno);
            return -1;
        }
        ru->ru_utime = {host_ru.ru_utime.tv_sec, host_ru.ru_utime.tv_usec};
        ru->ru_stime = {host_ru.ru_stime.tv_sec, host_ru.ru_stime.tv_usec};
        ru->ru_maxrss = static_cast<s64>(host_ru.ru_maxrss);
        ru->ru_minflt = host_ru.ru_minflt;
        ru->ru_majflt = host_ru.ru_majflt;
        ru->ru_inblock = host_ru.ru_inblock;
        ru->ru_oublock = host_ru.ru_oublock;
        ru->ru_nvcsw = host_ru.ru_nvcsw;
        ru->ru_nivcsw = host_ru.ru_nivcsw;
#elif defined(CLOCK_THREAD_CPUTIME_ID)
        struct timespec ts{};
        if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0) {
            ru->ru_utime = {ts.tv_sec, ts.tv_nsec / 1'000};
        }
#endif
        return 0;
    }
    struct rusage host_ru{};
    const int host_who = (who == 0) ? RUSAGE_SELF : RUSAGE_CHILDREN;
    if (::getrusage(host_who, &host_ru) != 0) {
        SetPosixErrno(errno);
        return -1;
    }
    ru->ru_utime = {host_ru.ru_utime.tv_sec, host_ru.ru_utime.tv_usec};
    ru->ru_stime = {host_ru.ru_stime.tv_sec, host_ru.ru_stime.tv_usec};
#ifdef __APPLE__
    ru->ru_maxrss = static_cast<s64>(host_ru.ru_maxrss / 1024);
#else
    ru->ru_maxrss = static_cast<s64>(host_ru.ru_maxrss);
#endif
    ru->ru_minflt = host_ru.ru_minflt;
    ru->ru_majflt = host_ru.ru_majflt;
    ru->ru_inblock = host_ru.ru_inblock;
    ru->ru_oublock = host_ru.ru_oublock;
    ru->ru_nvcsw = host_ru.ru_nvcsw;
    ru->ru_nivcsw = host_ru.ru_nivcsw;
#endif
    return 0;
}

constexpr s32 ORBIS_RLIMIT_CPU = 0;
constexpr s32 ORBIS_RLIMIT_FSIZE = 1;
constexpr s32 ORBIS_RLIMIT_DATA = 2;
constexpr s32 ORBIS_RLIMIT_STACK = 3;
constexpr s32 ORBIS_RLIMIT_CORE = 4;
constexpr s32 ORBIS_RLIMIT_RSS = 5;
constexpr s32 ORBIS_RLIMIT_MEMLOCK = 6;
constexpr s32 ORBIS_RLIMIT_NPROC = 7;
constexpr s32 ORBIS_RLIMIT_NOFILE = 8;
constexpr s32 ORBIS_RLIMIT_SBSIZE = 9;
constexpr s32 ORBIS_RLIMIT_AS = 10;
constexpr s32 ORBIS_RLIMIT_NPTS = 11;
constexpr s32 ORBIS_RLIMIT_SWAP = 12;
constexpr s32 ORBIS_RLIMIT_KQUEUES = 13;
constexpr s32 ORBIS_RLIMIT_UMTXP = 14;
constexpr s32 ORBIS_RLIM_NLIMITS = 15;
constexpr s64 ORBIS_RLIM_INFINITY = 0x7fffffffffffffffLL;

s32 PS4_SYSV_ABI posix_getrlimit(s32 resource, OrbisKernelRlimit* rlp) {
    if (rlp == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (resource < 0 || resource >= ORBIS_RLIM_NLIMITS) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    {
        std::scoped_lock lk{g_rlimit_mutex};
        if (const auto it = g_proc_rlimits.find(Core::CurProc().pid); it != g_proc_rlimits.end()) {
            if (it->second[resource].has_value()) {
                *rlp = *it->second[resource];
                return 0;
            }
        }
    }
    if (resource == ORBIS_RLIMIT_STACK) {
        rlp->rlim_cur = 2_MB;
        rlp->rlim_max = 2_MB;
        return 0;
    }
    if (resource == ORBIS_RLIMIT_NOFILE) {
        rlp->rlim_cur = 8192;
        rlp->rlim_max = 8192;
        return 0;
    }
#ifndef _WIN64
    auto map_host_rlimit = [](s32 res, int& host_res) -> bool {
        switch (res) {
        case ORBIS_RLIMIT_CPU:
            host_res = RLIMIT_CPU;
            return true;
        case ORBIS_RLIMIT_FSIZE:
            host_res = RLIMIT_FSIZE;
            return true;
        case ORBIS_RLIMIT_DATA:
            host_res = RLIMIT_DATA;
            return true;
        case ORBIS_RLIMIT_STACK:
            host_res = RLIMIT_STACK;
            return true;
        case ORBIS_RLIMIT_CORE:
            host_res = RLIMIT_CORE;
            return true;
#ifdef RLIMIT_RSS
        case ORBIS_RLIMIT_RSS:
            host_res = RLIMIT_RSS;
            return true;
#endif
#ifdef RLIMIT_MEMLOCK
        case ORBIS_RLIMIT_MEMLOCK:
            host_res = RLIMIT_MEMLOCK;
            return true;
#endif
#ifdef RLIMIT_NPROC
        case ORBIS_RLIMIT_NPROC:
            host_res = RLIMIT_NPROC;
            return true;
#endif
        case ORBIS_RLIMIT_AS:
            host_res = RLIMIT_AS;
            return true;
        default:
            return false;
        }
    };
    int host_res{};
    if (map_host_rlimit(resource, host_res)) {
        struct rlimit host_rl{};
        if (::getrlimit(host_res, &host_rl) != 0) {
            SetPosixErrno(errno);
            return -1;
        }
        const auto to_orbis_rlim = [](rlim_t val) -> s64 {
            if (val == RLIM_INFINITY || val > static_cast<rlim_t>(ORBIS_RLIM_INFINITY)) {
                return ORBIS_RLIM_INFINITY;
            }
            return static_cast<s64>(val);
        };
        rlp->rlim_cur = to_orbis_rlim(host_rl.rlim_cur);
        rlp->rlim_max = to_orbis_rlim(host_rl.rlim_max);
        return 0;
    }
#endif
    rlp->rlim_cur = ORBIS_RLIM_INFINITY;
    rlp->rlim_max = ORBIS_RLIM_INFINITY;
    return 0;
}

namespace {

struct ItimerState {
    OrbisKernelTimeval interval{};
    std::chrono::steady_clock::time_point expires_at{};
    bool armed{false};
};

std::mutex g_itimer_mutex;
std::unordered_map<s32, std::array<ItimerState, 3>> g_proc_itimers;

struct KernelTimerEntry {
    s32 pid{0};
    u32 clock_id{0};
    OrbisKernelTimespec interval{};
    std::chrono::steady_clock::time_point expires_at{};
    bool armed{false};
    s32 overrun{0};
};

std::mutex g_ktimer_mutex;
s32 g_next_ktimer_id = 3; // FreeBSD reserves 0..2 for itimer
std::unordered_map<s32, KernelTimerEntry> g_ktimers;

std::chrono::nanoseconds ToDuration(const OrbisKernelTimeval& tv) {
    return std::chrono::seconds{tv.tv_sec} + std::chrono::microseconds{tv.tv_usec};
}

std::chrono::nanoseconds ToDuration(const OrbisKernelTimespec& ts) {
    return std::chrono::seconds{ts.tv_sec} + std::chrono::nanoseconds{ts.tv_nsec};
}

void FillRemaining(const ItimerState& st, std::chrono::steady_clock::time_point now,
                   OrbisKernelItimerval& out) {
    out.it_interval = st.interval;
    if (!st.armed) {
        out.it_value = {0, 0};
        return;
    }
    const auto rem_us =
        std::chrono::duration_cast<std::chrono::microseconds>(st.expires_at - now).count();
    if (rem_us <= 0) {
        out.it_value = {0, 0};
    } else {
        out.it_value = {rem_us / 1'000'000, rem_us % 1'000'000};
    }
}

void FillRemaining(const KernelTimerEntry& kt, std::chrono::steady_clock::time_point now,
                   OrbisKernelItimerspec& out) {
    out.it_interval = kt.interval;
    if (!kt.armed) {
        out.it_value = {0, 0};
        return;
    }
    const auto rem_ns =
        std::chrono::duration_cast<std::chrono::nanoseconds>(kt.expires_at - now).count();
    if (rem_ns <= 0) {
        out.it_value = {0, 0};
    } else {
        out.it_value = {rem_ns / 1'000'000'000, rem_ns % 1'000'000'000};
    }
}

} // namespace

s32 PS4_SYSV_ABI posix_setrlimit(s32 resource, const OrbisKernelRlimit* rlp) {
    if (rlp == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (resource < 0 || resource >= ORBIS_RLIM_NLIMITS || rlp->rlim_cur < 0 || rlp->rlim_max < 0 ||
        rlp->rlim_cur > rlp->rlim_max) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    OrbisKernelRlimit cur{};
    if (posix_getrlimit(resource, &cur) != 0) {
        return -1;
    }
    const auto& proc = Core::CurProc();
    if (proc.euid != 0 && proc.process_type != ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
        rlp->rlim_max > cur.rlim_max) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    std::scoped_lock lk{g_rlimit_mutex};
    g_proc_rlimits[proc.pid][resource] = *rlp;
    return 0;
}

s32 PS4_SYSV_ABI posix_getitimer(u32 which, OrbisKernelItimerval* itv) {
    if (which > 2) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (itv == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk{g_itimer_mutex};
    FillRemaining(g_proc_itimers[pid][which], now, *itv);
    return 0;
}

s32 PS4_SYSV_ABI posix_setitimer(u32 which, const OrbisKernelItimerval* itv,
                                 OrbisKernelItimerval* oitv) {
    if (which > 2) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (itv == nullptr) {
        return oitv != nullptr ? posix_getitimer(which, oitv) : (*__Error() = POSIX_EFAULT, -1);
    }
    if (itv->it_value.tv_sec < 0 || itv->it_value.tv_usec < 0 ||
        itv->it_value.tv_usec >= 1'000'000 || itv->it_interval.tv_sec < 0 ||
        itv->it_interval.tv_usec < 0 || itv->it_interval.tv_usec >= 1'000'000) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk{g_itimer_mutex};
    auto& st = g_proc_itimers[pid][which];
    if (oitv != nullptr) {
        FillRemaining(st, now, *oitv);
    }
    st.interval = itv->it_interval;
    if (itv->it_value.tv_sec == 0 && itv->it_value.tv_usec == 0) {
        st.armed = false;
    } else {
        st.armed = true;
        st.expires_at = now + ToDuration(itv->it_value);
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_adjtime(const OrbisKernelTimeval*, OrbisKernelTimeval* olddelta) {
    const auto& proc = Core::CurProc();
    if (proc.euid != 0 && proc.process_type != ORBIS_KERNEL_PROCESS_TYPE_SYSTEM) {
        *__Error() = POSIX_EPERM;
        return -1;
    }
    if (olddelta != nullptr) {
        *olddelta = {0, 0};
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_ktimer_create(u32 clock_id, const void*, s32* timerid) {
    if (timerid == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    OrbisKernelTimespec dummy{};
    if (posix_clock_gettime(clock_id, &dummy) != 0) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    std::scoped_lock lk{g_ktimer_mutex};
    const s32 id = g_next_ktimer_id++;
    g_ktimers[id] = KernelTimerEntry{
        .pid = Core::CurProc().pid,
        .clock_id = clock_id,
    };
    *timerid = id;
    return 0;
}

s32 PS4_SYSV_ABI posix_ktimer_delete(s32 timerid) {
    if (timerid < 3) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    std::scoped_lock lk{g_ktimer_mutex};
    const auto it = g_ktimers.find(timerid);
    if (it == g_ktimers.end() || it->second.pid != pid) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    g_ktimers.erase(it);
    return 0;
}

s32 PS4_SYSV_ABI posix_ktimer_settime(s32 timerid, s32 flags, const OrbisKernelItimerspec* value,
                                      OrbisKernelItimerspec* ovalue) {
    if (timerid < 3) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (value == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    if (value->it_value.tv_sec < 0 || value->it_value.tv_nsec < 0 ||
        value->it_value.tv_nsec >= 1'000'000'000 || value->it_interval.tv_sec < 0 ||
        value->it_interval.tv_nsec < 0 || value->it_interval.tv_nsec >= 1'000'000'000) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk{g_ktimer_mutex};
    const auto it = g_ktimers.find(timerid);
    if (it == g_ktimers.end() || it->second.pid != pid) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (ovalue != nullptr) {
        FillRemaining(it->second, now, *ovalue);
    }
    it->second.interval = value->it_interval;
    if (value->it_value.tv_sec == 0 && value->it_value.tv_nsec == 0) {
        it->second.armed = false;
    } else if ((flags & 1) != 0) { // TIMER_ABSTIME
        OrbisKernelTimespec cur_ts{};
        posix_clock_gettime(it->second.clock_id, &cur_ts);
        const auto cur_ns = ToDuration(cur_ts);
        const auto target_ns = ToDuration(value->it_value);
        it->second.expires_at =
            now + (target_ns > cur_ns ? (target_ns - cur_ns) : std::chrono::nanoseconds{0});
        it->second.armed = true;
    } else {
        it->second.expires_at = now + ToDuration(value->it_value);
        it->second.armed = true;
    }
    return 0;
}

s32 PS4_SYSV_ABI posix_ktimer_gettime(s32 timerid, OrbisKernelItimerspec* value) {
    if (timerid < 3) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    if (value == nullptr) {
        *__Error() = POSIX_EFAULT;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    const auto now = std::chrono::steady_clock::now();
    std::scoped_lock lk{g_ktimer_mutex};
    const auto it = g_ktimers.find(timerid);
    if (it == g_ktimers.end() || it->second.pid != pid) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    FillRemaining(it->second, now, *value);
    return 0;
}

s32 PS4_SYSV_ABI posix_ktimer_getoverrun(s32 timerid) {
    if (timerid < 3) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    const s32 pid = Core::CurProc().pid;
    std::scoped_lock lk{g_ktimer_mutex};
    const auto it = g_ktimers.find(timerid);
    if (it == g_ktimers.end() || it->second.pid != pid) {
        *__Error() = POSIX_EINVAL;
        return -1;
    }
    return it->second.overrun;
}

void RegisterTime(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libkernel", 1, "libkernel");
    lib.Export<&posix_nanosleep>("NhpspxdjEKU");
    lib.Export<&posix_nanosleep>("yS8U2TGCe1A");
    lib.Export<&posix_usleep>("QcteRwbsnV0");
    lib.Export<&posix_sleep>("0wu33hunNdE");
    lib.Export<&posix_clock_gettime>("lLMT9vJAck0");
    lib.Export<&posix_clock_getres>("smIj7eqzZE8");
    lib.Export<&posix_gettimeofday>("n88vx3C5nW8");
    lib.Export<&posix_getrusage>("hHlZQUnlxSM");
    lib.Export<&posix_getrlimit>("Wh7HbV7JFqc");
    lib.Export<&sceKernelSettimeofday>("ChCOChPU-YM");
    lib.Export<&sceKernelGetProcessTime>("4J2sUJmuHZQ");
    lib.Export<&sceKernelGetProcessTimeCounter>("fgxnMeTNUtY");
    lib.Export<&sceKernelGetProcessTimeCounterFrequency>("BNowx2l588E");
    lib.Export<&sceKernelReadTsc>("-2IRUCO--PM");
    lib.Export<&sceKernelGetTscFrequency>("1j3S3n-tTW4");
    lib.Export<&sceKernelGetCpuFrequency>("iUohlUDiGac");
    lib.Export<&sceKernelNanosleep>("QvsZxomvUHs");
    lib.Export<&sceKernelUsleep>("1jfXLRVzisc");
    lib.Export<&sceKernelSleep>("-ZR+hG7aDHw");
    lib.Export<&sceKernelClockGettime>("QBi7HCK03hw");
    lib.Export<&sceKernelClockGetres>("wRYVA5Zolso");
    lib.Export<&posix_clock_settime>("d7nUj1LOdDU");
    lib.Export<&sceKernelGettimeofday>("ejekcaNQNq0");
    lib.Export<&sceKernelGettimezone>("kOcnerypnQA");
    lib.Export<&sceKernelSetTimezoneInfo>("cxdklXtQcqA");
    lib.Export<&sceKernelConvertLocaltimeToUtc>("0NTHN1NKONI");
    lib.Export<&sceKernelConvertUtcToLocaltime>("-o5uEDpN+oY");
    auto& lib_posix = module.AddLibrary("libScePosix", 1, "libkernel");
    lib_posix.Export<&posix_nanosleep>("NhpspxdjEKU");
    lib_posix.Export<&posix_nanosleep>("yS8U2TGCe1A");
    lib_posix.Export<&posix_usleep>("QcteRwbsnV0");
    lib_posix.Export<&posix_sleep>("0wu33hunNdE");
    lib_posix.Export<&posix_clock_gettime>("lLMT9vJAck0");
    lib_posix.Export<&posix_clock_getres>("smIj7eqzZE8");
    lib_posix.Export<&posix_gettimeofday>("n88vx3C5nW8");
    lib_posix.Export<&posix_getrusage>("hHlZQUnlxSM");
    lib_posix.Export<&posix_getrlimit>("Wh7HbV7JFqc");
    lib_posix.Export<&posix_settimeofday>("VdXIDAbJ3tQ");
    lib_posix.Export<&posix_clock_settime>("d7nUj1LOdDU");
    auto& lib_jvm = module.AddLibrary("libkernel_jvm", 1, "libkernel");
    lib_jvm.Export<&posix_getrlimit>("Wh7HbV7JFqc");
}

} // namespace Libraries::Kernel

namespace Core {

using namespace Libraries::Kernel;

void InitializeGuestClock() {
    static std::once_flag once;
    std::call_once(once, [] {
        Libraries::Kernel::clock = std::make_unique<Common::NativeClock>();
        initial_host_uptime = Libraries::Kernel::clock->GetUptime();
        initial_ptc = ReadGuestTsc();
        network_boottime = std::chrono::system_clock::now();
        initial_uptime = std::chrono::steady_clock::now();
    });
}

u64 GetGuestProcessTime() {
    // TODO: this timer should support suspends, so initial ptc needs to be updated on wake up
    return Libraries::Kernel::clock->GetTimeUS(initial_host_uptime);
}

u64 ReadGuestTsc() {
    return Core::ScaleHostTsc(Libraries::Kernel::clock->GetUptime());
}

void SleepGuestHost(u32 microseconds) {
    Common::AccurateSleep(std::chrono::microseconds(microseconds), nullptr, false);
}

} // namespace Core
