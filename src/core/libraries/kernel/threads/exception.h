// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "exception_codes.h"

#ifndef _WIN32
#include <sys/signal.h>
#endif

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Kernel {

struct OrbisKernelTimespec;

using OrbisKernelExceptionHandler = PS4_SYSV_ABI void (*)(int, void*);
struct OrbisKernelExceptionHandlerStack {
    void* ss_sp;
    u64 ss_size;
    u32 ss_flags;
};

struct Mcontext {
    u64 mc_onstack;
    u64 mc_rdi;
    u64 mc_rsi;
    u64 mc_rdx;
    u64 mc_rcx;
    u64 mc_r8;
    u64 mc_r9;
    u64 mc_rax;
    u64 mc_rbx;
    u64 mc_rbp;
    u64 mc_r10;
    u64 mc_r11;
    u64 mc_r12;
    u64 mc_r13;
    u64 mc_r14;
    u64 mc_r15;
    int mc_trapno;
    u16 mc_fs;
    u16 mc_gs;
    u64 mc_addr;
    int mc_flags;
    u16 mc_es;
    u16 mc_ds;
    u64 mc_err;
    u64 mc_rip;
    u64 mc_cs;
    u64 mc_rflags;
    u64 mc_rsp;
    u64 mc_ss;
    u64 mc_len;
    u64 mc_fpformat;
    u64 mc_ownedfp;
    u64 mc_lbrfrom;
    u64 mc_lbrto;
    u64 mc_aux1;
    u64 mc_aux2;
    u64 mc_fpstate[104];
    u64 mc_fsbase;
    u64 mc_gsbase;
    u64 mc_spare[6];
};

struct ExStack {
    void* ss_sp;
    std::size_t ss_size;
    int ss_flags;
    int _align;
};

struct Sigset {
    u32 bits[4];
};

union Sigval {
    /* Members as suggested by Annex C of POSIX 1003.1b. */
    int sival_int;
    void* sival_ptr;
    /* 6.0 compatibility */
    int sigval_int;
    void* sigval_ptr;
};

struct Siginfo {
    s32 _si_signo; /* signal number */
    s32 _si_errno; /* errno association */
    /*
     * Cause of signal, one of the SI_ macros or signal-specific
     * values, i.e. one of the FPE_... values for SIGFPE.  This
     * value is equivalent to the second argument to an old-style
     * FreeBSD signal handler.
     */
    s32 _si_code;           /* signal code */
    s32 _si_pid;            /* sending process */
    u32 _si_uid;            /* sender's ruid */
    s32 _si_status;         /* exit value */
    void* _si_addr;         /* faulting instruction */
    union Sigval _si_value; /* signal value */
    union {
        struct {
            s32 _trapno; /* machine specific trap code */
        } _fault;
        struct {
            s32 _timerid;
            s32 _overrun;
        } _timer;
        struct {
            s32 _mqd;
        } _mesgq;
        struct {
            s64 _band; /* band event for SIGPOLL */
        } _poll;       /* was this ever used ? */
        struct {
            s64 __spare1__;
            s32 __spare2__[7];
        } __spare__;
    } _reason;
};

struct Ucontext {
    struct Sigset uc_sigmask;
    int field1_0x10[12];
    Mcontext uc_mcontext;
    Ucontext* uc_link;
    ExStack uc_stack;
    int uc_flags;
    int __spare[4];
    int field7_0x4f4[3];

    Ucontext() = default;
#ifndef _WIN32
    explicit Ucontext(siginfo_t const* inf, ucontext_t* raw_context);
#else
    explicit Ucontext(PCONTEXT context);
#endif
    void SyncHostFromGuest();
};
static_assert(sizeof(Ucontext) == 0x500, "Ucontext size must match PS4 ABI (0x500 bytes)");

using SigHandler = void PS4_SYSV_ABI (*)(int);

struct Sigaction {
    union {
        void PS4_SYSV_ABI (*handler)(int);
        void PS4_SYSV_ABI (*sigaction)(int, struct Siginfo*, Ucontext*);
    } __sigaction_handler;
    int sa_flags;
    Sigset sa_mask;
};

s32 NativeToOrbisSignal(s32 s);

s32 PS4_SYSV_ABI posix_sigaltstack(const OrbisKernelExceptionHandlerStack* ss,
                                   OrbisKernelExceptionHandlerStack* old_ss);
s32 PS4_SYSV_ABI posix_sigaction(s32 sig, Sigaction* act, Sigaction* oact);
s32 SysSigaction(s32 sig, const Sigaction* act, Sigaction* oact);
s32 PS4_SYSV_ABI posix_pthread_sigmask(s32 how, const Sigset* set, Sigset* oset);
s32 PS4_SYSV_ABI posix_sigprocmask(s32 how, const Sigset* set, Sigset* oset);
s32 PS4_SYSV_ABI posix_sigpending(Sigset* set);
s32 PS4_SYSV_ABI posix_sigsuspend(const Sigset* sigmask);
s32 PS4_SYSV_ABI posix_sigwait(const Sigset* set, s32* sig);
s32 PS4_SYSV_ABI posix_sigwaitinfo(const Sigset* set, Siginfo* info);
s32 PS4_SYSV_ABI posix_sigtimedwait(const Sigset* set, Siginfo* info,
                                    const OrbisKernelTimespec* timeout);
s32 PS4_SYSV_ABI posix_sigemptyset(Sigset* s);
s32 PS4_SYSV_ABI posix_sigfillset(Sigset* s);
s32 PS4_SYSV_ABI posix_sigaddset(Sigset* s, s32 sig);
s32 PS4_SYSV_ABI posix_sigdelset(Sigset* s, s32 sig);
s32 PS4_SYSV_ABI posix_sigismember(Sigset const* s, s32 sig);
bool PS4_SYSV_ABI posix_sigisemptyset(Sigset* s);

void RegisterException(HleModuleDefinition& module);

} // namespace Libraries::Kernel
