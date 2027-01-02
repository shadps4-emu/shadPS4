// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <chrono>
#include <sys/types.h>
#include "common/types.h"

namespace Common {
class NativeClock;
}

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Kernel {

struct OrbisKernelTimeval {
    s64 tv_sec;
    s64 tv_usec;
};

struct OrbisKernelTimezone {
    s32 tz_minuteswest;
    s32 tz_dsttime;
};

struct OrbisKernelTimespec {
    s64 tv_sec;
    s64 tv_nsec;

    std::chrono::system_clock::time_point TimePoint() const noexcept {
        using namespace std::chrono;
        const auto duration =
            duration_cast<system_clock::duration>(seconds{tv_sec} + nanoseconds{tv_nsec});
        return system_clock::time_point{duration};
    }
};

struct OrbisTimesec {
    time_t t;
    u32 west_sec;
    u32 dst_sec;
};

constexpr int ORBIS_CLOCK_REALTIME = 0;
constexpr int ORBIS_CLOCK_VIRTUAL = 1;
constexpr int ORBIS_CLOCK_PROF = 2;
constexpr int ORBIS_CLOCK_MONOTONIC = 4;
constexpr int ORBIS_CLOCK_UPTIME = 5;
constexpr int ORBIS_CLOCK_UPTIME_PRECISE = 7;
constexpr int ORBIS_CLOCK_UPTIME_FAST = 8;
constexpr int ORBIS_CLOCK_REALTIME_PRECISE = 9;
constexpr int ORBIS_CLOCK_REALTIME_FAST = 10;
constexpr int ORBIS_CLOCK_MONOTONIC_PRECISE = 11;
constexpr int ORBIS_CLOCK_MONOTONIC_FAST = 12;
constexpr int ORBIS_CLOCK_SECOND = 13;
constexpr int ORBIS_CLOCK_THREAD_CPUTIME_ID = 14;
constexpr int ORBIS_CLOCK_PROCTIME = 15;
constexpr int ORBIS_CLOCK_EXT_NETWORK = 16;
constexpr int ORBIS_CLOCK_EXT_DEBUG_NETWORK = 17;
constexpr int ORBIS_CLOCK_EXT_AD_NETWORK = 18;
constexpr int ORBIS_CLOCK_EXT_RAW_NETWORK = 19;

namespace Dev {
u64& GetInitialPtc();

Common::NativeClock* GetClock();
} // namespace Dev

u64 PS4_SYSV_ABI sceKernelGetTscFrequency();
u64 PS4_SYSV_ABI sceKernelGetCpuFrequency();
u64 PS4_SYSV_ABI sceKernelGetProcessTime();
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter();
u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency();
u64 PS4_SYSV_ABI sceKernelReadTsc();
s32 PS4_SYSV_ABI sceKernelClockGettime(u32 clock_id, OrbisKernelTimespec* tp);
s32 PS4_SYSV_ABI sceKernelGettimezone(OrbisKernelTimezone* tz);
s32 PS4_SYSV_ABI sceKernelConvertLocaltimeToUtc(time_t local_time, s32 isdst_hint, time_t* utc_time,
                                                OrbisTimesec* st, s32* dst_seconds);

s32 PS4_SYSV_ABI sceKernelConvertUtcToLocaltime(time_t time, time_t* local_time, OrbisTimesec* st,
                                                s32* dst_sec);
s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds);
s32 PS4_SYSV_ABI posix_clock_gettime(u32 clock_id, OrbisKernelTimespec* ts);
s32 PS4_SYSV_ABI posix_clock_settime(s32 clock_id, OrbisKernelTimespec* tp);
s32 PS4_SYSV_ABI posix_clock_getres(u32 clock_id, OrbisKernelTimespec* res);
s32 PS4_SYSV_ABI posix_gettimeofday(OrbisKernelTimeval* tp, OrbisKernelTimezone* tz);
s32 PS4_SYSV_ABI posix_nanosleep(const OrbisKernelTimespec* rqtp, OrbisKernelTimespec* rmtp);
struct OrbisKernelRusage {
    OrbisKernelTimeval ru_utime;
    OrbisKernelTimeval ru_stime;
    s64 ru_maxrss;
    s64 ru_ixrss;
    s64 ru_idrss;
    s64 ru_isrss;
    s64 ru_minflt;
    s64 ru_majflt;
    s64 ru_nswap;
    s64 ru_inblock;
    s64 ru_oublock;
    s64 ru_msgsnd;
    s64 ru_msgrcv;
    s64 ru_nsignals;
    s64 ru_nvcsw;
    s64 ru_nivcsw;
};
static_assert(sizeof(OrbisKernelRusage) == 144);

struct TimezoneTransition {
    s64 utc_time;
    s32 offset_seconds;
    s32 dst_seconds;
};
static_assert(sizeof(TimezoneTransition) == 16);

struct OrbisKernelItimerval {
    OrbisKernelTimeval it_interval;
    OrbisKernelTimeval it_value;
};
static_assert(sizeof(OrbisKernelItimerval) == 32);

struct OrbisKernelItimerspec {
    OrbisKernelTimespec it_interval;
    OrbisKernelTimespec it_value;
};
static_assert(sizeof(OrbisKernelItimerspec) == 32);

struct OrbisKernelRlimit {
    s64 rlim_cur;
    s64 rlim_max;
};
static_assert(sizeof(OrbisKernelRlimit) == 16);

s32 PS4_SYSV_ABI posix_settimeofday(OrbisKernelTimeval* _tv, OrbisKernelTimezone* _tz);
s32 PS4_SYSV_ABI sceKernelSettimeofday(OrbisKernelTimeval* _tv, OrbisKernelTimezone* _tz);
s32 PS4_SYSV_ABI sceKernelSetTimezoneInfo(const TimezoneTransition* transitions, s32 count);
s32 PS4_SYSV_ABI posix_getrusage(s32 who, OrbisKernelRusage* ru);
s32 PS4_SYSV_ABI posix_getrlimit(s32 resource, OrbisKernelRlimit* rlp);
s32 PS4_SYSV_ABI posix_setrlimit(s32 resource, const OrbisKernelRlimit* rlp);
s32 PS4_SYSV_ABI posix_getitimer(u32 which, OrbisKernelItimerval* itv);
s32 PS4_SYSV_ABI posix_setitimer(u32 which, const OrbisKernelItimerval* itv,
                                 OrbisKernelItimerval* oitv);
s32 PS4_SYSV_ABI posix_adjtime(const OrbisKernelTimeval* delta, OrbisKernelTimeval* olddelta);
s32 PS4_SYSV_ABI posix_ktimer_create(u32 clock_id, const void* evp, s32* timerid);
s32 PS4_SYSV_ABI posix_ktimer_delete(s32 timerid);
s32 PS4_SYSV_ABI posix_ktimer_settime(s32 timerid, s32 flags, const OrbisKernelItimerspec* value,
                                      OrbisKernelItimerspec* ovalue);
s32 PS4_SYSV_ABI posix_ktimer_gettime(s32 timerid, OrbisKernelItimerspec* value);
s32 PS4_SYSV_ABI posix_ktimer_getoverrun(s32 timerid);

void RegisterTime(HleModuleDefinition& module);

} // namespace Libraries::Kernel

namespace Core {

void InitializeGuestClock();
u64 GetGuestProcessTime();
u64 ReadGuestTsc();
void SleepGuestHost(u32 microseconds);

} // namespace Core
