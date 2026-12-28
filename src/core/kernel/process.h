// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "common/elf_info.h"
#include "common/types.h"
#include "core/file_format/psf.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/libs.h"

namespace Core {

struct SysmoduleState {
    s32 handle{-1};
    s32 is_loaded{0};
    bool is_stubbed{false};
};

struct Proc {
    s32 pid{100};
    s32 ppid{38};
    s32 app_id{0x60000001};
    s32 process_type{0};
    u64 auth_id{0};
    u32 compiled_sdk_version{0};
    std::string process_name{"eboot.bin"};
    std::string cusa_name{};
    std::string sandbox_root{};
    std::string cwd{"/"};
    u32 umask{022};
    bool cred_initialized{false};
    u32 uid{0};
    u32 euid{0};
    u32 suid{0};
    u32 gid{0};
    u32 egid{0};
    u32 sgid{0};
    s32 pgid{0};
    s32 sid{0};
    s32 nice_prio{0};
    std::string login_name{"root"};
    std::vector<u32> groups{};
    bool cap_mode{false};
    s32 app_state{0};
    s32 parent_socket_fd{-1};
    bool owns_download_mount{false};
    s32 has_param_sfo{1};
    PSF param_sfo;
    Common::PSFAttributes psf_attributes{};
    u32 firmware_ver{0};
    bool has_psf_metadata{false};
    bool has_custom_app_info{false};
    std::optional<u64> direct_memory_size;
    std::optional<u64> flexible_memory_size;
    std::array<u8, 0x48> raw_app_info{};
    void PS4_SYSV_ABI (*thread_dtor)(){};
    std::array<Libraries::Kernel::Sigaction, 128> posix_actions{};
    std::array<Libraries::Kernel::OrbisKernelExceptionHandler, 128> sce_exception_handlers{};
    DynlibsInfo p_dynlib{this};
    Libraries::HleModuleRegistry hle_modules;
    Core::NativeThread main_thread;
    VAddr initial_stack_start{};
    u64 initial_stack_size{};
    s32 guest_argc{};
    const char** guest_argv{};
    const char** guest_environ{};
    const char* guest_progname{""};
    s32(PS4_SYSV_ABI* thread_atexit_count)(s32) {};
    void(PS4_SYSV_ABI* thread_atexit_report)(s32){};
    s32 neo_mode{-1};
    std::recursive_mutex sysmodules_call_mutex;
    std::mutex sysmodules_mutex;
    std::unordered_map<u32, SysmoduleState> sysmodules;
    s32 next_sysmodule_stub_handle{100};
    std::mutex state_mutex;
    bool need_scelibc{false};
    bool need_fios2{false};
    bool discmap_preloaded{false};
    bool is_primary_process{true};
    bool exited{false};
    std::atomic<bool> terminating{false};
    std::atomic<bool> resources_cleaned{false};
    s32 exit_status{0};
};

Proc& PrimaryProc();
Proc& CurProc();
inline std::atomic<Proc*> g_primary_proc_ptr{nullptr};
inline thread_local Proc* g_tls_cur_proc = nullptr;

inline Proc* TryCurProc() {
    return g_tls_cur_proc != nullptr ? g_tls_cur_proc
                                     : g_primary_proc_ptr.load(std::memory_order_acquire);
}
void SetCurProc(Proc* proc);

class ScopedCurProc {
public:
    explicit ScopedCurProc(Proc* next);
    ~ScopedCurProc();
    ScopedCurProc(const ScopedCurProc&) = delete;
    ScopedCurProc& operator=(const ScopedCurProc&) = delete;

private:
    Proc* prev_;
};

std::shared_ptr<Proc> CreateProc(s32 ppid, s32 app_id, s32 process_type, std::string name,
                                 bool is_primary_process);
std::shared_ptr<Proc> FindProc(s32 pid);
std::shared_ptr<Proc> FindProcByAppId(s32 app_id);
void EraseProc(s32 pid);
std::vector<std::shared_ptr<Proc>> ListProcs();
void MarkProcExited(s32 pid, s32 exit_code, s32 term_sig = 0);
void WakeProcWaiters();
s32 ReapChildProc(s32 parent_pid, s32 target_pid, s32 options, s32* status_out,
                  s32* out_errno = nullptr);

} // namespace Core
