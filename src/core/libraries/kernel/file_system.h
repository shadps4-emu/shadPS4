// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "common/types.h"
#include "core/libraries/kernel/time.h"

namespace Libraries {
struct HleModuleDefinition;
}

namespace Libraries::Kernel {

struct Sigset;

constexpr int ORBIS_MAX_PATH = 1024;
constexpr int ORBIS_MAX_NAME = 255;

struct OrbisKernelIovec {
    void* iov_base;
    std::size_t iov_len;
};

struct OrbisKernelStat {
    u32 st_dev;
    u32 st_ino;
    u16 st_mode;
    u16 st_nlink;
    u32 st_uid;
    u32 st_gid;
    u32 st_rdev;
    OrbisKernelTimespec st_atim;
    OrbisKernelTimespec st_mtim;
    OrbisKernelTimespec st_ctim;
    s64 st_size;
    s64 st_blocks;
    u32 st_blksize;
    u32 st_flags;
    u32 st_gen;
    s32 st_lspare;
    OrbisKernelTimespec st_birthtim;
    u32 : (8 / 2) * (16 - static_cast<int>(sizeof(OrbisKernelTimespec)));
    u32 : (8 / 2) * (16 - static_cast<int>(sizeof(OrbisKernelTimespec)));
};

struct OrbisKernelDirent {
    u32 d_fileno;                    /* file number of entry */
    u16 d_reclen;                    /* length of this record */
    u8 d_type;                       /* file type, see below */
    u8 d_namlen;                     /* length of string in d_name */
    char d_name[ORBIS_MAX_NAME + 1]; /* name must be no longer than this */
};

struct OrbisKernelStatfs {
    u32 f_version;
    u32 f_type;
    u64 f_flags;
    u64 f_bsize;
    u64 f_iosize;
    u64 f_blocks;
    u64 f_bfree;
    s64 f_bavail;
    u64 f_files;
    s64 f_ffree;
    u64 f_syncwrites;
    u64 f_asyncwrites;
    u64 f_syncreads;
    u64 f_asyncreads;
    u64 f_spare[10];
    u32 f_namemax;
    u32 f_owner;
    u32 f_fsid[2];
    char f_charspare[80];
    char f_fstypename[16];
    char f_mntfromname[88];
    char f_mntonname[88];
};
static_assert(sizeof(OrbisKernelStatfs) == 472);

// flags for Open
constexpr int ORBIS_KERNEL_O_RDONLY = 0x0000;
constexpr int ORBIS_KERNEL_O_WRONLY = 0x0001;
constexpr int ORBIS_KERNEL_O_RDWR = 0x0002;
constexpr int ORBIS_KERNEL_O_ACCMODE = 0x0003;

constexpr int ORBIS_KERNEL_O_NONBLOCK = 0x0004;
constexpr int ORBIS_KERNEL_O_APPEND = 0x0008;
constexpr int ORBIS_KERNEL_O_FSYNC = 0x0080;
constexpr int ORBIS_KERNEL_O_SYNC = 0x0080;
constexpr int ORBIS_KERNEL_O_CREAT = 0x0200;
constexpr int ORBIS_KERNEL_O_TRUNC = 0x0400;
constexpr int ORBIS_KERNEL_O_EXCL = 0x0800;
constexpr int ORBIS_KERNEL_O_DSYNC = 0x1000;
constexpr int ORBIS_KERNEL_O_DIRECT = 0x00010000;
constexpr int ORBIS_KERNEL_O_DIRECTORY = 0x00020000;
constexpr int ORBIS_KERNEL_O_CLOEXEC = 0x00100000;

// flags for flock
constexpr int ORBIS_KERNEL_LOCK_SH = 0x01;
constexpr int ORBIS_KERNEL_LOCK_EX = 0x02;
constexpr int ORBIS_KERNEL_LOCK_NB = 0x04;
constexpr int ORBIS_KERNEL_LOCK_UN = 0x08;

// flags for access
constexpr int ORBIS_KERNEL_F_OK = 0;
constexpr int ORBIS_KERNEL_X_OK = 1;
constexpr int ORBIS_KERNEL_W_OK = 2;
constexpr int ORBIS_KERNEL_R_OK = 4;

// commands for fcntl
constexpr int ORBIS_KERNEL_F_DUPFD = 0;
constexpr int ORBIS_KERNEL_F_GETFD = 1;
constexpr int ORBIS_KERNEL_F_SETFD = 2;
constexpr int ORBIS_KERNEL_F_GETFL = 3;
constexpr int ORBIS_KERNEL_F_SETFL = 4;
constexpr int ORBIS_KERNEL_F_GETOWN = 5;
constexpr int ORBIS_KERNEL_F_SETOWN = 6;
constexpr int ORBIS_KERNEL_F_OGETLK = 7;
constexpr int ORBIS_KERNEL_F_OSETLK = 8;

// names for pathconf
constexpr s32 ORBIS_PC_LINK_MAX = 1;
constexpr s32 ORBIS_PC_MAX_CANON = 2;
constexpr s32 ORBIS_PC_MAX_INPUT = 3;
constexpr s32 ORBIS_PC_NAME_MAX = 4;
constexpr s32 ORBIS_PC_PATH_MAX = 5;
constexpr s32 ORBIS_PC_PIPE_BUF = 6;
constexpr s32 ORBIS_PC_CHOWN_RESTRICTED = 7;
constexpr s32 ORBIS_PC_NO_TRUNC = 8;
constexpr s32 ORBIS_PC_VDISABLE = 9;
constexpr s32 ORBIS_PC_ALLOC_SIZE_MIN = 10;
constexpr s32 ORBIS_PC_FILESIZEBITS = 11;
constexpr s32 ORBIS_PC_REC_INCR_XFER_SIZE = 12;
constexpr s32 ORBIS_PC_REC_MAX_XFER_SIZE = 13;
constexpr s32 ORBIS_PC_REC_MIN_XFER_SIZE = 14;
constexpr s32 ORBIS_PC_REC_XFER_ALIGN = 15;
constexpr s32 ORBIS_PC_SYMLINK_MAX = 16;
constexpr s32 ORBIS_PC_MIN_HOLE_SIZE = 21;
constexpr s32 ORBIS_PC_ACL_EXTENDED = 59;
constexpr s32 ORBIS_PC_ACL_PATH_MAX = 60;
constexpr s32 ORBIS_PC_CAP_PRESENT = 61;
constexpr s32 ORBIS_PC_INF_PRESENT = 62;
constexpr s32 ORBIS_PC_MAC_PRESENT = 63;
constexpr int ORBIS_KERNEL_F_OSETLKW = 9;
constexpr int ORBIS_KERNEL_F_DUP2FD = 10;
constexpr int ORBIS_KERNEL_F_GETLK = 11;
constexpr int ORBIS_KERNEL_F_SETLK = 12;
constexpr int ORBIS_KERNEL_F_SETLKW = 13;
constexpr int ORBIS_KERNEL_F_READAHEAD = 15;
constexpr int ORBIS_KERNEL_F_RDAHEAD = 16;
constexpr int ORBIS_KERNEL_F_DUPFD_CLOEXEC = 17;
constexpr int ORBIS_KERNEL_F_DUP2FD_CLOEXEC = 18;

// flags for fcntl F_GETFD / F_SETFD
constexpr int ORBIS_KERNEL_FD_CLOEXEC = 1;

// lock types for fcntl
constexpr s16 ORBIS_KERNEL_F_RDLCK = 1;
constexpr s16 ORBIS_KERNEL_F_UNLCK = 2;
constexpr s16 ORBIS_KERNEL_F_WRLCK = 3;

struct OrbisKernelFlock {
    s64 l_start;
    s64 l_len;
    s32 l_pid;
    s16 l_type;
    s16 l_whence;
    s32 l_sysid;
};

struct OrbisPollFd {
    s32 fd;
    s16 events;
    s16 revents;
};

s32 PS4_SYSV_ABI posix_open(const char* path, s32 flags, u16 mode);
s32 PS4_SYSV_ABI posix_openat(s32 fd, const char* path, s32 flags, u16 mode);
s32 PS4_SYSV_ABI posix_creat(const char* path, u16 mode);
s32 PS4_SYSV_ABI posix_pipe(s32 fildes[2]);
s32 PS4_SYSV_ABI posix_close(s32 fd);
s32 PS4_SYSV_ABI posix_fcntl(s32 fd, s32 cmd, s64 arg);
s32 PS4_SYSV_ABI sceKernelFcntl(s32 fd, s32 cmd, s64 arg);
s32 PS4_SYSV_ABI posix_dup(s32 old_fd);
s32 PS4_SYSV_ABI posix_dup2(s32 old_fd, s32 new_fd);
s64 PS4_SYSV_ABI posix_fpathconf(s32 fd, s32 name);
s64 PS4_SYSV_ABI posix_pathconf(const char* path, s32 name);
s32 PS4_SYSV_ABI posix_fstatfs(s32 fd, OrbisKernelStatfs* buf);
s32 PS4_SYSV_ABI posix_statfs(const char* path, OrbisKernelStatfs* buf);
s64 PS4_SYSV_ABI posix_lseek(s32 fd, s64 offset, s32 whence);
s64 PS4_SYSV_ABI posix_read(s32 fd, void* buf, u64 nbytes);
s64 PS4_SYSV_ABI posix_write(s32 fd, const void* buf, u64 nbytes);
s64 PS4_SYSV_ABI posix_readv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt);
s64 PS4_SYSV_ABI posix_writev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt);
s32 PS4_SYSV_ABI posix_stat(const char* path, OrbisKernelStat* sb);
s32 PS4_SYSV_ABI posix_lstat(const char* path, OrbisKernelStat* sb);
s32 PS4_SYSV_ABI posix_fstat(s32 fd, OrbisKernelStat* sb);
s32 PS4_SYSV_ABI posix_access(const char* path, s32 mode);
s64 PS4_SYSV_ABI posix_getdents(s32 fd, char* buf, u64 nbytes);
s32 PS4_SYSV_ABI posix_mkdir(const char* path, u16 mode);
s32 PS4_SYSV_ABI posix_rmdir(const char* path);
s32 PS4_SYSV_ABI posix_rename(const char* from, const char* to);
s32 PS4_SYSV_ABI posix_unlink(const char* path);
s32 PS4_SYSV_ABI posix_chdir(const char* path);
s64 PS4_SYSV_ABI posix_readlink(const char* path, char* buf, size_t bufsiz);
s64 PS4_SYSV_ABI sceKernelWrite(s32 fd, const void* buf, u64 nbytes);
s64 PS4_SYSV_ABI sceKernelRead(s32 fd, void* buf, u64 nbytes);
s64 PS4_SYSV_ABI posix_pread(s32 fd, void* buf, u64 nbytes, s64 offset);
s64 PS4_SYSV_ABI sceKernelPread(s32 fd, void* buf, u64 nbytes, s64 offset);
s64 PS4_SYSV_ABI posix_preadv(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt, s64 offset);
s64 PS4_SYSV_ABI posix_pwrite(s32 fd, void* buf, u64 nbytes, s64 offset);
s64 PS4_SYSV_ABI sceKernelPwrite(s32 fd, void* buf, u64 nbytes, s64 offset);
s64 PS4_SYSV_ABI posix_pwritev(s32 fd, const OrbisKernelIovec* iov, s32 iovcnt, s64 offset);
s32 PS4_SYSV_ABI posix_truncate(const char* path, s64 length);
s32 PS4_SYSV_ABI sceKernelTruncate(const char* path, s64 length);
s32 PS4_SYSV_ABI posix_ftruncate(s32 fd, s64 length);
s32 PS4_SYSV_ABI posix_chmod(const char* path, u32 mode);
s32 PS4_SYSV_ABI sceKernelChmod(const char* path, u32 mode);
s32 PS4_SYSV_ABI posix_fchmod(s32 fd, u32 mode);
s32 PS4_SYSV_ABI sceKernelFchmod(s32 fd, u32 mode);
s32 PS4_SYSV_ABI posix_utimes(const char* path, const OrbisKernelTimeval* times);
s32 PS4_SYSV_ABI sceKernelUtimes(const char* path, const OrbisKernelTimeval* times);
s32 PS4_SYSV_ABI posix_futimes(s32 fd, const OrbisKernelTimeval* times);
s32 PS4_SYSV_ABI sceKernelFutimes(s32 fd, const OrbisKernelTimeval* times);
s32 PS4_SYSV_ABI posix_fsync(s32 fd);
s32 PS4_SYSV_ABI posix_fdatasync(s32 fd);
s32 PS4_SYSV_ABI sceKernelFdatasync(s32 fd);
s32 PS4_SYSV_ABI posix_flock(s32 fd, s32 operation);
s32 PS4_SYSV_ABI sceKernelFlock(s32 fd, s32 operation);
struct GuestFdSet {
    u64 bits[1024 / 64];
};

s32 PS4_SYSV_ABI posix_poll(OrbisPollFd* fds, u32 nfds, s32 timeout_ms);
s32 PS4_SYSV_ABI posix_select(s32 nfds, GuestFdSet* readfds, GuestFdSet* writefds,
                              GuestFdSet* exceptfds, OrbisKernelTimeval* timeout);
s32 PS4_SYSV_ABI posix_pselect(s32 nfds, void* readfds, void* writefds, void* exceptfds,
                               const OrbisKernelTimespec* timeout, const Sigset* sigmask);
s32 PS4_SYSV_ABI posix_nmount(const OrbisKernelIovec* iov, u32 iovcnt, s32 flags);
s32 PS4_SYSV_ABI posix_mount(const char* type, const char* dir, s32 flags, void* data);
s32 PS4_SYSV_ABI posix_unmount(const char* dir, s32 flags);
s32 PS4_SYSV_ABI posix_symlink(const char* name1, const char* name2);
s32 PS4_SYSV_ABI posix_symlinkat(const char* name1, s32 fd, const char* name2);
s32 PS4_SYSV_ABI posix_link(const char* name1, const char* name2);
s32 PS4_SYSV_ABI posix_linkat(s32 fd1, const char* name1, s32 fd2, const char* name2, s32 flag);
s32 PS4_SYSV_ABI posix_fchdir(s32 fd);
s32 PS4_SYSV_ABI posix_getcwd(char* buf, u32 buflen);
s32 PS4_SYSV_ABI posix_umask(s32 newmask);
s32 PS4_SYSV_ABI posix_chroot(const char* path);
s32 PS4_SYSV_ABI posix_revoke(const char* path);
s32 PS4_SYSV_ABI posix_fchown(s32 fd, u32 uid, u32 gid);
s32 PS4_SYSV_ABI posix_lchown(const char* path, u32 uid, u32 gid);
s32 PS4_SYSV_ABI posix_fchownat(s32 fd, const char* path, u32 uid, u32 gid, s32 flag);
s32 PS4_SYSV_ABI posix_lchmod(const char* path, u32 mode);
s32 PS4_SYSV_ABI posix_fchmodat(s32 fd, const char* path, u32 mode, s32 flag);
s32 PS4_SYSV_ABI posix_chflags(const char* path, u64 flags);
s32 PS4_SYSV_ABI posix_fchflags(s32 fd, u64 flags);
s32 PS4_SYSV_ABI posix_lchflags(const char* path, u64 flags);
s32 PS4_SYSV_ABI posix_lutimes(const char* path, const OrbisKernelTimeval* times);
s32 PS4_SYSV_ABI posix_futimesat(s32 fd, const char* path, const OrbisKernelTimeval* times);
s32 PS4_SYSV_ABI posix_fstatat(s32 fd, const char* path, OrbisKernelStat* sb, s32 flag);
s32 PS4_SYSV_ABI posix_mkdirat(s32 fd, const char* path, u16 mode);
s32 PS4_SYSV_ABI posix_mkfifo(const char* path, u16 mode);
s32 PS4_SYSV_ABI posix_mkfifoat(s32 fd, const char* path, u16 mode);
s32 PS4_SYSV_ABI posix_mknod(const char* path, u16 mode, u32 dev);
s32 PS4_SYSV_ABI posix_mknodat(s32 fd, const char* path, u16 mode, u32 dev);
s32 PS4_SYSV_ABI posix_renameat(s32 oldfd, const char* old_path, s32 newfd, const char* new_path);
s32 PS4_SYSV_ABI posix_unlinkat(s32 fd, const char* path, s32 flag);
s32 PS4_SYSV_ABI posix_getfsstat(OrbisKernelStatfs* buf, s64 bufsize, s32 flags);
s32 PS4_SYSV_ABI posix_sendfile(s32 fd, s32 s, s64 offset, u64 nbytes, const void* hdtr,
                                s64* sbytes, s32 flags);
void PS4_SYSV_ABI posix_sync();
void PS4_SYSV_ABI sceKernelSync();
void WakeProcessFiles(s32 pid);
void CloseOnExecFiles(s32 pid);
void CleanupProcessFiles(s32 pid);
void RegisterFileSystem(HleModuleDefinition& module);

} // namespace Libraries::Kernel
