// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <limits>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <unordered_map>
#include <unordered_set>
#include <fmt/format.h>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/sha1.h"
#include "common/singleton.h"
#include "core/aerolib/aerolib.h"
#include "core/aerolib/stubs.h"
#include "core/devtools/widget/module_list.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/libs.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"
#include "core/memory/dynlib.h"
#include "core/memory/kernel.h"
#include "core/memory/self.h"
#include "core/tls.h"

namespace Core {

struct SymDef {
    LibraryInfo* object{};
    const elf_symbol* symbol{};
};

LibraryInfo::~LibraryInfo() {
    UnloadSelfFromMemory(*this);
    while (auto* entry = dldags.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* entry = dagmembers.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* entry = lib_modules.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* entry = lib_table.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* entry = needed.unlink_after(nullptr)) {
        delete entry;
    }
}

namespace {

constexpr s32 InitialPrimaryPid = 100;
constexpr s32 InitialChildPid = 101;
constexpr s32 PosixWnohang = 1;

std::mutex g_proc_mutex;
s32 g_next_pid = InitialChildPid;
std::unordered_map<s32, std::shared_ptr<Proc>> g_procs_by_pid;
Proc* g_primary_proc_ptr = nullptr;
thread_local Proc* g_tls_cur_proc = nullptr;

std::shared_ptr<Proc>& PrimaryProcHolder() {
    static std::shared_ptr<Proc> primary = [] {
        auto proc = std::make_shared<Proc>();
        proc->pid = InitialPrimaryPid;
        g_primary_proc_ptr = proc.get();
        std::scoped_lock lk{g_proc_mutex};
        g_procs_by_pid.emplace(proc->pid, proc);
        return proc;
    }();
    return primary;
}

} // namespace

Proc& PrimaryProc() {
    return *PrimaryProcHolder();
}

Proc& CurProc() {
    if (g_tls_cur_proc != nullptr) {
        return *g_tls_cur_proc;
    }
    return PrimaryProc();
}

Proc* TryCurProc() {
    return g_tls_cur_proc != nullptr ? g_tls_cur_proc : g_primary_proc_ptr;
}

void SetCurProc(Proc* proc) {
    g_tls_cur_proc = proc;
}

ScopedCurProc::ScopedCurProc(Proc* next) : prev_{g_tls_cur_proc} {
    g_tls_cur_proc = next;
}

ScopedCurProc::~ScopedCurProc() {
    g_tls_cur_proc = prev_;
}

std::shared_ptr<Proc> CreateProc(s32 ppid, s32 app_id, s32 process_type, std::string name) {
    PrimaryProcHolder();
    auto proc = std::make_shared<Proc>();
    std::scoped_lock lk{g_proc_mutex};
    while (g_next_pid == InitialPrimaryPid || g_procs_by_pid.contains(g_next_pid)) {
        ++g_next_pid;
        if (g_next_pid >= 100000) {
            g_next_pid = InitialChildPid;
        }
    }
    proc->pid = g_next_pid++;
    proc->ppid = ppid;
    proc->app_id = app_id;
    proc->process_type = process_type;
    if (!name.empty()) {
        proc->process_name = std::move(name);
    }
    g_procs_by_pid.emplace(proc->pid, proc);
    return proc;
}

std::shared_ptr<Proc> FindProc(s32 pid) {
    PrimaryProcHolder();
    std::scoped_lock lk{g_proc_mutex};
    const auto it = g_procs_by_pid.find(pid);
    return it != g_procs_by_pid.end() ? it->second : nullptr;
}

std::shared_ptr<Proc> FindProcByAppId(s32 app_id) {
    PrimaryProcHolder();
    std::scoped_lock lk{g_proc_mutex};
    for (const auto& [pid, proc] : g_procs_by_pid) {
        if (proc->app_id == app_id) {
            return proc;
        }
    }
    return nullptr;
}

std::vector<std::shared_ptr<Proc>> ListProcs() {
    PrimaryProcHolder();
    std::scoped_lock lk{g_proc_mutex};
    std::vector<std::shared_ptr<Proc>> result;
    result.reserve(g_procs_by_pid.size());
    for (const auto& [pid, proc] : g_procs_by_pid) {
        result.push_back(proc);
    }
    return result;
}

void MarkProcExited(s32 pid, s32 exit_code) {
    auto proc = FindProc(pid);
    if (!proc) {
        return;
    }
    {
        std::scoped_lock lk{proc->state_mutex};
        proc->exited = true;
        proc->exit_status = exit_code;
    }
    proc->exit_cv.notify_all();
}

s32 ReapChildProc(s32 parent_pid, s32 target_pid, s32 options, s32* status_out) {
    auto matches_target = [&](const std::shared_ptr<Proc>& proc) -> bool {
        if (proc->ppid != parent_pid) {
            return false;
        }
        return target_pid == -1 || target_pid == 0 || proc->pid == target_pid;
    };

    for (;;) {
        std::shared_ptr<Proc> candidate;
        std::shared_ptr<Proc> exited_child;
        {
            std::scoped_lock lk{g_proc_mutex};
            for (const auto& [pid, proc] : g_procs_by_pid) {
                if (!matches_target(proc)) {
                    continue;
                }
                std::scoped_lock slk{proc->state_mutex};
                if (proc->exited) {
                    exited_child = proc;
                    break;
                }
                if (!candidate) {
                    candidate = proc;
                }
            }
            if (exited_child) {
                g_procs_by_pid.erase(exited_child->pid);
            }
        }
        if (exited_child) {
            if (status_out != nullptr) {
                *status_out = (exited_child->exit_status & 0xff) << 8;
            }
            return exited_child->pid;
        }
        if (!candidate) {
            return -1;
        }
        if ((options & PosixWnohang) != 0) {
            return 0;
        }
        std::unique_lock slk{candidate->state_mutex};
        candidate->exit_cv.wait(slk, [&] { return candidate->exited; });
    }
}

DynlibsInfo::DynlibsInfo() : p_vmspace{Memory::Instance()} {}

DynlibsInfo::~DynlibsInfo() {
    while (auto* entry = list_global.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* entry = list_main.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* obj = objects.unlink_after(nullptr)) {
        ObjFree(obj);
    }
}

LibraryInfo* DynlibsInfo::FindObjByHandleLocked(s32 handle) {
    const auto obj = std::ranges::find(objects, handle, &LibraryInfo::id);
    return obj == objects.end() ? nullptr : &*obj;
}

LibraryInfo* DynlibsInfo::FindObjByHandle(s32 handle) {
    std::shared_lock lock{sx_bind};
    return FindObjByHandleLocked(handle);
}

OrbisProcParam* DynlibsInfo::GetProcParam() {
    std::shared_lock lock{sx_bind};
    return libprogram ? libprogram->GetProcParam<OrbisProcParam*>() : nullptr;
}

void DynlibsInfo::SetHeapApi(void* funcs[]) {
    std::scoped_lock lock{sx_bind};
    heap_api = reinterpret_cast<AppHeapAPI>(funcs);
}

LibraryInfo* DynlibsInfo::FindObjByPath(const std::filesystem::path& path) {
    const auto obj = std::ranges::find(objects, path, &LibraryInfo::lib_path);
    return obj == objects.end() ? nullptr : &*obj;
}

DynlibsInfo::PendingObject DynlibsInfo::ObjNew(const std::filesystem::path& path, s32 handle,
                                               bool is_dynamic) {
    PendingObject obj{new LibraryInfo{}};
    obj->lib_path = path;
    obj->name = path.filename().string();
    obj->name.copy(obj->info.name.data(), obj->info.name.size() - 1);
    obj->id = handle;
    obj->is_dynamic = is_dynamic;
    obj->memory = p_vmspace;
    return obj;
}

void DynlibsInfo::ObjFree(LibraryInfo* obj) {
    delete obj;
}

LibraryInfo* DynlibsInfo::LinkObject(PendingObject obj) {
    auto* lib = obj.release();
    objects.push_back(*lib);
    ++obj_count;
    dags_dirty = true;
    Devtools::Widget::ModuleList::AddModule(lib->name, lib->lib_path);
    return lib;
}

namespace {

bool IsSystemLibVfsPath(std::string_view p) {
    const char* sandbox_word = Libraries::Kernel::sceKernelGetFsSandboxRandomWord();
    const std::string sandbox_prefix = (sandbox_word != nullptr && sandbox_word[0] != '\0')
                                           ? fmt::format("/{}/", sandbox_word)
                                           : std::string{};
    for (const std::string_view root :
         {std::string_view{"/system/"}, std::string_view{"/system_ex/"}, std::string_view{"/sys/"},
          std::string_view{sandbox_prefix}}) {
        if (root.empty() || !p.starts_with(root)) {
            continue;
        }
        const auto rel = p.substr(root.size());
        for (const std::string_view subdir :
             {"common/lib/", "priv/lib/", "common_ex/lib/", "priv_ex/lib/"}) {
            if (rel.starts_with(subdir)) {
                return true;
            }
        }
    }
    return false;
}

} // namespace

bool LibraryInfo::IsSystemLib() const {
    if (is_sysmodule) {
        return true;
    }
    auto system_path = EmulatorSettings.GetSysModulesDir().lexically_normal();
    if (!system_path.empty() && system_path.filename().empty()) {
        system_path = system_path.parent_path();
    }
    const auto sys_str = system_path.generic_string();
    const auto lib_str = lib_path.lexically_normal().generic_string();
    if (!sys_str.empty() &&
        (lib_str == sys_str || (lib_str.starts_with(sys_str) && lib_str.size() > sys_str.size() &&
                                lib_str[sys_str.size()] == '/'))) {
        return true;
    }
    return IsSystemLibVfsPath(lib_str);
}

std::filesystem::path DynlibsInfo::ResolveModulePath(const std::filesystem::path& path) const {
    auto* mnt = Common::Singleton<FileSys::MntPoints>::Instance();
    const std::string raw = path.generic_string();
    if (raw.empty()) {
        return path;
    }

    auto exists_in_vfs_or_host = [&](const std::filesystem::path& candidate) -> bool {
        const std::string c = candidate.generic_string();
        if (!c.empty() && c.front() == '/') {
            return mnt->Exists(c) || std::filesystem::exists(candidate);
        }
        return std::filesystem::exists(candidate);
    };

    if (raw.front() == '/') {
        if (exists_in_vfs_or_host(path)) {
            return path;
        }
        if (IsSystemLibVfsPath(raw)) {
            const auto sys_candidate = EmulatorSettings.GetSysModulesDir() / path.filename();
            if (std::filesystem::exists(sys_candidate)) {
                return sys_candidate;
            }
        }
        return path;
    }

    if (!raw.contains('/')) {
        for (const std::string_view dir : {"/app0/sce_module", "/app0"}) {
            const std::filesystem::path candidate = std::filesystem::path{dir} / path;
            if (exists_in_vfs_or_host(candidate)) {
                return candidate;
            }
        }
        const auto sys_candidate = EmulatorSettings.GetSysModulesDir() / path;
        if (std::filesystem::exists(sys_candidate)) {
            return sys_candidate;
        }
        if (is_system_proc &&
            (path == "libSceNpCommon.prx" || path == "libSceNpManager.prx" ||
             path == "libSceUserService.prx" || path == "libSceLoginMgrServer.prx")) {
            auto sprx_candidate = sys_candidate;
            sprx_candidate.replace_extension(".sprx");
            if (std::filesystem::exists(sprx_candidate)) {
                return sprx_candidate;
            }
        }
    }
    return path;
}

s32 DynlibsInfo::AllocateHandle(bool is_dynamic) {
    if (!is_dynamic && !FindObjByHandleLocked(0)) {
        return 0;
    }
    while (next_dynamic_handle == 0 || next_dynamic_handle == LibKernelHandle ||
           FindObjByHandleLocked(next_dynamic_handle) != nullptr) {
        ++next_dynamic_handle;
        if (next_dynamic_handle > 0x70000000) {
            next_dynamic_handle = 2;
        }
    }
    return next_dynamic_handle++;
}

static s32 DynlibInitializePltGotEach(const LibraryInfo& obj) {
    const auto& rel = obj.rel_data;
    const auto within = [](VAddr address, VAddr start, u64 size) {
        return size >= sizeof(u64) && address >= start && address - start <= size - sizeof(u64);
    };
    for (size_t i = 0; i < rel.jmp_relocation_table_size / sizeof(elf_relocation); ++i) {
        const auto& entry = rel.jmp_relocation_table[i];
        const auto where = obj.relocbase + entry.rel_offset;
        if (entry.GetType() != R_X86_64_JUMP_SLOT || where < obj.relocbase ||
            (!within(where, obj.data_addr, obj.data_size) &&
             !within(where, obj.relro_addr, obj.relro_size))) {
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }
    return 0;
}

LibraryInfo* DynlibsInfo::DoLoadObject(const std::filesystem::path& path, s32 handle,
                                       bool is_dynamic, s32& error, bool is_sysmodule) {
    const u32 max_modules = MaxModulesExtended;
    if (obj_count >= max_modules) {
        error = ORBIS_KERNEL_ERROR_ENOMEM;
        return nullptr;
    }
    auto obj = ObjNew(path, handle, is_dynamic);
    obj->is_sysmodule = is_sysmodule;
    error = SelfLoadSharedObject(*obj, is_dynamic);
    if (error != 0) {
        return nullptr;
    }
    error = DigestDynamic(*obj);
    if (error != 0) {
        return nullptr;
    }
    error = DynlibInitializePltGotEach(*obj);
    if (error != 0) {
        return nullptr;
    }
    if (const auto* param = obj->GetProcParam<OrbisProcParam*>(); param && param->size < 0x18) {
        error = ORBIS_KERNEL_ERROR_ENOEXEC;
        return nullptr;
    }
    if (obj->sdk_version != 0 && (obj->sdk_version & 0xffff0000U) > 0x14000000U) {
        error = ORBIS_KERNEL_ERROR_ESDKVERSION;
        return nullptr;
    }
    if (obj->tls.image_size != 0) {
        obj->tls.modid = ++tls_max;
        tls_objects.emplace(obj->tls.modid, obj.get());
        ++tls_generation;
    }
    return LinkObject(std::move(obj));
}

s32 DynlibsInfo::ProcInitializeStep1(const std::filesystem::path& path) {
    std::scoped_lock lock{sx_bind};
    if (libprogram || pending_exec) {
        return ORBIS_KERNEL_ERROR_EBUSY;
    }
    auto obj = ObjNew(path, 0, false);
    if (const auto error = SelfLoadSharedObject(*obj, false); error != 0) {
        return error;
    }
    pending_exec = std::move(obj);
    return 0;
}

s32 DynlibsInfo::ProcInitializeStep2() {
    std::scoped_lock lock{sx_bind};
    if (!pending_exec || libprogram) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto obj = std::move(pending_exec);
    if (const auto error = DigestDynamic(*obj); error != 0) {
        return error;
    }
    if (const auto error = DynlibInitializePltGotEach(*obj); error != 0) {
        return error;
    }
    if (obj->tls.image_size != 0) {
        obj->tls.modid = ++tls_max;
        tls_objects.emplace(obj->tls.modid, obj.get());
        ++tls_generation;
    }
    sym_zero.st_info = STB_GLOBAL << 4;
    sym_zero.st_value = 0 - obj->relocbase;
    libprogram = LinkObject(std::move(obj));
    list_main.push_back(*new ObjListEntry{}).obj = libprogram;
    return 0;
}

LibraryInfo* DynlibsInfo::ProcInitializeStep3(const std::filesystem::path& path) {
    std::scoped_lock lock{sx_bind};
    s32 error;
    auto* obj = DoLoadObject(path, AllocateHandle(true), true, error);
    if (obj) {
        list_main.push_back(*new ObjListEntry{}).obj = obj;
    }
    return obj;
}

static void RefDag(LibraryInfo& root) {
    for (const auto& member : root.dagmembers) {
        ++member.obj->ref_count;
    }
}

s32 DynlibsInfo::LoadPrx(const std::filesystem::path& path, LibraryInfo*& obj, bool& needs_init,
                         bool is_sysmodule) {
    std::unique_lock lock{sx_bind};
    const auto resolved_path = ResolveModulePath(path);
    obj = FindObjByPath(resolved_path);
    while (obj && obj->is_initializing) {
        init_cv.wait(lock);
        obj = FindObjByPath(resolved_path);
    }
    needs_init = obj == nullptr;
    if (!obj) {
        s32 error;
        obj = DoLoadObject(resolved_path, AllocateHandle(true), true, error, is_sysmodule);
        if (!obj) {
            return error;
        }
        obj->is_initializing = true;
        list_global.push_back(*new ObjListEntry{}).obj = obj;

        std::unordered_set<std::string> loading;
        loading.insert(resolved_path.generic_string());
        lock.unlock();
        LoadDependencies(*obj, loading);
        lock.lock();

        LoadNeededSharedObjects();
        RelocateObject(obj);
    } else {
        LoadNeededSharedObjects();
    }
    RefDag(*obj);
    return 0;
}

void DynlibsInfo::LoadDependencies(LibraryInfo& obj, std::unordered_set<std::string>& loading) {
    std::vector<std::string> needed_names;
    {
        std::shared_lock lock{sx_bind};
        for (const auto& needed : obj.needed) {
            if (!needed.name.empty()) {
                needed_names.emplace_back(needed.name);
            }
        }
    }
    auto* mnt = Common::Singleton<FileSys::MntPoints>::Instance();
    for (const auto& needed_name : needed_names) {
        const auto dep_path = ResolveModulePath(needed_name);
        if (dep_path.filename() == "libSceComposite.sprx" && Libraries::IsCompositeHleEnabled()) {
            continue;
        }
        const std::string dep_key = dep_path.generic_string();
        if (loading.contains(dep_key)) {
            continue;
        }
        {
            std::unique_lock lock{sx_bind};
            if (auto* existing = FindObjByPath(dep_path)) {
                ++existing->ref_count;
                obj.dependencies.push_back(existing->id);
                continue;
            }
        }
        const bool can_open =
            (!dep_key.empty() && dep_key.front() == '/' && mnt->Exists(dep_key)) ||
            std::filesystem::exists(dep_path);
        if (!can_open) {
            continue;
        }
        loading.insert(dep_key);
        const s32 dep_handle = LoadStartModule(dep_path, 0, nullptr, nullptr);
        loading.erase(dep_key);
        if (dep_handle > 0) {
            std::scoped_lock lock{sx_bind};
            obj.dependencies.push_back(dep_handle);
        }
    }
}

s32 DynlibsInfo::LoadStartModule(const std::filesystem::path& path, u64 args, const void* argp,
                                 int* result, s32* out_error, bool is_sysmodule, u32 flags) {
    const auto set_err = [out_error](s32 err) {
        if (out_error) {
            *out_error = err;
        }
    };
    LibraryInfo* obj = nullptr;
    bool needs_init = false;
    if (const auto error = LoadPrx(path, obj, needs_init, is_sysmodule); error != 0) {
        LOG_ERROR(Core_Linker, "Failed to load {}: {:#x}", path.string(), error);
        set_err(error);
        return -1;
    }
    if (needs_init) {
        const auto status = obj->CallInit(args, argp, Dlsym(obj->id, "BaOKcng8g88"));
        if (result) {
            *result = status;
        }
        s32 sdk_ver = 0;
        Libraries::Kernel::sceKernelGetCompiledSdkVersion(&sdk_ver);
        if (status < 0 && sdk_ver >= 0x02000000) {
            obj->CallFini(0, nullptr, Dlsym(obj->id, "KpDMrPHvt3Q"));
            std::vector<s32> deps;
            {
                std::scoped_lock lock{sx_bind};
                obj->is_initializing = false;
                UnloadObjLocked(*obj, deps);
            }
            init_cv.notify_all();
            for (const s32 dep : deps) {
                StopUnloadModule(dep, 0, nullptr, nullptr);
            }
            const bool sysmodule_flag = is_sysmodule || (flags & 0x10000) != 0;
            const s32 ret_err =
                (!sysmodule_flag && sdk_ver < static_cast<s32>(Common::ElfInfo::FW_1150))
                    ? ORBIS_KERNEL_ERROR_EINVAL
                    : ORBIS_KERNEL_ERROR_ESTART;
            set_err(ret_err);
            return -1;
        }
        {
            std::scoped_lock lock{sx_bind};
            obj->is_initializing = false;
        }
        init_cv.notify_all();
    }
    set_err(ORBIS_OK);
    return obj->id;
}

s32 DynlibsInfo::StopUnloadModule(s32 handle, u64 args, const void* argp, int* result) {
    if (handle == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    LibraryInfo* obj = nullptr;
    {
        std::scoped_lock lock{sx_bind};
        obj = FindObjByHandleLocked(handle);
        if (!obj) {
            return ORBIS_KERNEL_ERROR_ESRCH;
        }
        if (obj->ref_count <= 1) {
            for (const auto& other : objects) {
                if (&other != obj && std::ranges::contains(other.dependencies, handle)) {
                    return ORBIS_KERNEL_ERROR_EBUSY;
                }
            }
        }
        if (obj->ref_count > 0 && --obj->ref_count > 0) {
            return ORBIS_OK;
        }
    }

    const s32 stop_ret = obj->CallFini(args, argp, Dlsym(obj->id, "KpDMrPHvt3Q"));
    if (result) {
        *result = stop_ret;
    }

    std::vector<s32> deps;
    {
        std::scoped_lock lock{sx_bind};
        UnloadObjLocked(*obj, deps);
    }
    for (const s32 dep : deps) {
        StopUnloadModule(dep, 0, nullptr, nullptr);
    }
    return ORBIS_OK;
}

void DynlibsInfo::UnloadObjLocked(LibraryInfo& obj, std::vector<s32>& deps_to_release) {
    ChangeRelroProtectionAll(MemoryProt::CpuRead | MemoryProt::CpuWrite);
    UnlinkRelocationsLocked(obj);
    ChangeRelroProtectionAll(MemoryProt::CpuRead);
    deps_to_release = std::move(obj.dependencies);
    if (obj.tls.modid != 0) {
        tls_objects.erase(obj.tls.modid);
        ++tls_generation;
    }
    auto unlink_from = [&](ForwardList<ObjListEntry>& list) {
        ObjListEntry* prev = nullptr;
        for (auto it = list.begin(); it != list.end();) {
            ObjListEntry* cur = &*it;
            ++it;
            if (cur->obj == &obj) {
                delete list.unlink_after(prev);
            } else {
                prev = cur;
            }
        }
    };
    unlink_from(list_global);
    unlink_from(list_main);
    for (auto& other : objects) {
        if (&other != &obj) {
            unlink_from(other.dagmembers);
            unlink_from(other.dldags);
            for (auto& needed : other.needed) {
                if (needed.obj == &obj) {
                    needed.obj = nullptr;
                }
            }
        }
    }
    objects.remove(obj);
    if (obj_count > 0) {
        --obj_count;
    }
    dags_dirty = true;
    ObjFree(&obj);
}

LibraryInfo* DynlibsInfo::GetLibByAddr(VAddr address, u32 flags) {
    std::shared_lock lk{sx_bind};
    for (auto& entry : objects) {
        if (entry.ContainsSegmentAddress(address, flags)) {
            return &entry;
        }
    }
    return nullptr;
}

s32 DynlibsInfo::FindByGuestOrBaseName(std::string_view name) {
    std::shared_lock lk{sx_bind};
    if (name.empty()) {
        return -1;
    }
    const std::filesystem::path query_path{name};
    const auto query_base = query_path.filename().string();
    for (const auto& entry : objects) {
        if (entry.lib_path == query_path || entry.name == name || entry.name == query_base) {
            return entry.id;
        }
    }
    return -1;
}

s32 DynlibsInfo::FindHandleByPath(const std::filesystem::path& path) {
    std::shared_lock lk{sx_bind};
    const auto* obj = FindObjByPath(ResolveModulePath(path));
    return obj ? obj->id : -1;
}

void* DynlibsInfo::Dlsym(s32 handle, std::string_view name) {
    std::scoped_lock lk{sx_bind};
    if (name.empty()) {
        return nullptr;
    }
    if (handle == LibKernelHandle) {
        const auto nid = LibraryInfo::ConvertRawSymbolStrToBase64(name);
        for (const auto& rec : hle_symbols.GetSymbols()) {
            if (rec.symbol.library == "libkernel" &&
                (rec.symbol.name == nid || rec.symbol.nidName == name || rec.symbol.name == name)) {
                return reinterpret_cast<void*>(rec.virtual_address);
            }
        }
        return nullptr;
    }
    auto* object = FindObjByHandleLocked(handle);
    if (!object) {
        return nullptr;
    }
    LoadNeededSharedObjects();
    return DoDlsym(*object, name);
}

static void InitDag(LibraryInfo& root) {
    auto& members = root.dagmembers;
    std::unordered_set<LibraryInfo*> visited{&root};
    members.push_back(*new ObjListEntry{}).obj = &root;
    for (const auto& member : members) {
        member.obj->dldags.push_back(*new ObjListEntry{}).obj = &root;
        for (const auto& needed : member.obj->needed) {
            if (needed.obj && visited.insert(needed.obj).second) {
                members.push_back(*new ObjListEntry{}).obj = needed.obj;
            }
        }
    }
}

void DynlibsInfo::LoadNeededSharedObjects() {
    if (!dags_dirty) {
        return;
    }
    std::unordered_map<std::string_view, LibraryInfo*> names;
    for (auto& object : objects) {
        names.try_emplace(object.name, &object);
        for (const std::string_view alias : {std::string_view{object.rel_data.filename},
                                             std::string_view{object.rel_data.soname}}) {
            if (!alias.empty()) {
                names.try_emplace(alias, &object);
            }
        }
        while (auto* entry = object.dagmembers.unlink_after(nullptr)) {
            delete entry;
        }
        while (auto* entry = object.dldags.unlink_after(nullptr)) {
            delete entry;
        }
    }

    for (auto& object : objects) {
        for (auto& needed : object.needed) {
            const auto it = names.find(needed.name);
            needed.obj = it == names.end() ? nullptr : it->second;
        }
    }

    for (auto& root : objects) {
        InitDag(root);
    }
    dags_dirty = false;
}

void DynlibsInfo::LoadRelocate(bool startup) {
    std::scoped_lock lk{sx_bind};
    if (startup) {
        LoadNeededSharedObjects();
        for (const auto& entry : list_main) {
            auto* obj = entry.obj;
            RefDag(*obj);
            if (obj->tls.image_size != 0) {
                tls_static_space = Common::AlignUp(tls_static_space + obj->tls.image_size,
                                                   std::max<size_t>(obj->tls.align, 1));
                obj->tls.offset = tls_static_space;
            }
        }
        tls_static_space = Common::AlignUp(tls_static_space, 0x20);
    }
    RelocateObject(libprogram);
}

namespace {
thread_local bool s_suppress_stub_log = false;
}

void DynlibsInfo::RelocateObject(LibraryInfo* root) {
    if (!root) {
        return;
    }
    LoadNeededSharedObjects();

    const bool prev_suppress = s_suppress_stub_log;
    for (int pass = 0; pass < 2; ++pass) {
        s_suppress_stub_log = (pass == 1) && (root != libprogram);
        for (auto& entry : objects) {
            if ((pass == 0) != (&entry == root)) {
                continue;
            }
            const bool full = (&entry == root) || !entry.relocated;
            if (!full && entry.unresolved_relocs.empty()) {
                continue;
            }
            if (entry.relro_addr != 0 && entry.relro_size != 0) {
                const auto error = p_vmspace->GetVmMap().Protect(
                    p_vmspace->GetDmemManager(), entry.relro_addr,
                    entry.relro_addr + entry.relro_size, MemoryProt::CpuRead | MemoryProt::CpuWrite,
                    false);
                if (error != 0) {
                    LOG_ERROR(Core_Linker, "Could not change RELRO protection for {}: {:#x}",
                              entry.name, error);
                    continue;
                }
            }
            if (full) {
                RelocateOneObject(entry);
            } else {
                std::vector<u32> pending;
                pending.swap(entry.unresolved_relocs);
                const auto& rel = entry.rel_data;
                const u32 num_non_plt =
                    static_cast<u32>(rel.relocation_table_size / sizeof(elf_relocation));
                for (const u32 index : pending) {
                    const auto& rela = index < num_non_plt
                                           ? rel.relocation_table[index]
                                           : rel.jmp_relocation_table[index - num_non_plt];
                    RelocEntry(entry, rela, index);
                    if (!entry.TestReloBit(index)) {
                        entry.unresolved_relocs.push_back(index);
                    }
                }
            }
            if (entry.relro_addr != 0 && entry.relro_size != 0) {
                const auto error = p_vmspace->GetVmMap().Protect(
                    p_vmspace->GetDmemManager(), entry.relro_addr,
                    entry.relro_addr + entry.relro_size, MemoryProt::CpuRead, false);
                if (error != 0) {
                    LOG_ERROR(Core_Linker, "Could not change RELRO protection for {}: {:#x}",
                              entry.name, error);
                }
            }
        }
    }
    s_suppress_stub_log = prev_suppress;
}

s32 DynlibsInfo::ChangeRelroProtectionAll(MemoryProt protection) {
    for (auto& entry : objects) {
        auto* object = &entry;
        if (object->relro_addr != 0 && object->relro_size != 0) {
            const auto error = p_vmspace->GetVmMap().Protect(
                p_vmspace->GetDmemManager(), object->relro_addr,
                object->relro_addr + object->relro_size, protection, false);
            if (error != 0) {
                LOG_ERROR(Core_Linker, "Could not change RELRO protection for {}: {:#x}",
                          object->name, error);
                return error;
            }
        }
    }
    return 0;
}

void DynlibsInfo::RelocNonPlt(LibraryInfo& obj) {
    const auto& rel = obj.rel_data;
    for (u32 i = 0; i < rel.relocation_table_size / sizeof(elf_relocation); ++i) {
        RelocEntry(obj, rel.relocation_table[i], i);
        if (!obj.TestReloBit(i)) {
            obj.unresolved_relocs.push_back(i);
        }
    }
}

void DynlibsInfo::RelocJmpSlots(LibraryInfo& obj) {
    const auto& rel = obj.rel_data;
    const u32 offset = rel.relocation_table_size / sizeof(elf_relocation);
    for (u32 i = 0; i < rel.jmp_relocation_table_size / sizeof(elf_relocation); ++i) {
        if (rel.jmp_relocation_table[i].GetType() != R_X86_64_JUMP_SLOT) {
            LOG_ERROR(Core_Linker, "Invalid PLT relocation {} in {}", i, obj.name);
            continue;
        }
        RelocEntry(obj, rel.jmp_relocation_table[i], offset + i);
        if (!obj.TestReloBit(offset + i)) {
            obj.unresolved_relocs.push_back(offset + i);
        }
    }
}

void DynlibsInfo::RelocateOneObject(LibraryInfo& obj) {
    obj.unresolved_relocs.clear();
    RelocNonPlt(obj);
    RelocJmpSlots(obj);
    obj.relocated = true;
}

static std::optional<u16> DecodeId(std::string_view encoded) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    if (encoded.size() > 3) {
        return std::nullopt;
    }
    u32 id{};
    for (const char ch : encoded) {
        const auto digit = alphabet.find(ch);
        if (digit == alphabet.npos) {
            return std::nullopt;
        }
        id = (id << 6) | static_cast<u32>(digit);
    }
    if (id > std::numeric_limits<u16>::max()) {
        return std::nullopt;
    }
    return static_cast<u16>(id);
}

struct SymbolName {
    std::string_view nid;
    std::string_view library;
    std::string_view module;
    u16 library_version{};
    bool mangled{};
};

static std::optional<SymbolName> ParseSymbolName(const LibraryInfo& obj, std::string_view name) {
    if (name.empty()) {
        return std::nullopt;
    }
    const auto lib_pos = name.find('#');
    if (lib_pos == name.npos) {
        return SymbolName{.nid = name};
    }
    const auto mod_pos = name.find('#', lib_pos + 1);
    if (mod_pos == name.npos) {
        return std::nullopt;
    }
    const auto lib_id = DecodeId(name.substr(lib_pos + 1, mod_pos - lib_pos - 1));
    const auto mod_id = DecodeId(name.substr(mod_pos + 1));
    if (!lib_id || !mod_id) {
        return std::nullopt;
    }
    const auto* library = obj.GetSubLib(*lib_id);
    const auto* module = obj.GetSubModule(*mod_id);
    if (!library || !module) {
        return std::nullopt;
    }
    const auto library_name = obj.ObjGetStr(library->name_offset);
    const auto module_name = obj.ObjGetStr(module->name_offset);
    if (!library_name.data() || !module_name.data()) {
        return std::nullopt;
    }
    return SymbolName{name.substr(0, lib_pos), library_name, module_name, library->version, true};
}

enum class SymLookMode {
    Relocation,
    Dlsym,
    DlsymByAnyLibrary,
};

struct SymLook {
    LibraryInfo* refobj;
    LibraryInfo* skip_obj{};
    std::string_view name;
    std::string_view library;
    std::string_view module;
    bool mangled{};
    SymLookMode mode{SymLookMode::Relocation};
    u32 hash{};
    std::optional<u32> alternate_hash;
    SymDef def;
};

static u32 ElfHash(const SymLook& req, bool name_has_separator = false) {
    u32 hash{};
    const auto hash_string = [&](std::string_view text) {
        for (const unsigned char ch : text) {
            hash = (hash << 4) + ch;
            const u32 high = hash & 0xf0000000;
            hash = (hash ^ (high >> 24)) & ~high;
        }
    };
    hash_string(req.name);
    if (name_has_separator) {
        hash_string("#");
    }
    if (req.mangled) {
        hash_string("#");
        hash_string(req.library);
        hash_string("#");
        hash_string(req.module);
    }
    return hash;
}

static void InitSymLookHash(SymLook& req, bool hash_nid_separator = false) {
    req.hash = ElfHash(req, hash_nid_separator);
    if (req.mode == SymLookMode::Relocation && req.mangled) {
        req.alternate_hash = ElfHash(req, !hash_nid_separator);
    }
}

static const elf_symbol* SymLookObj(const SymLook& req, LibraryInfo& obj) {
    const bool dlsym = req.mode != SymLookMode::Relocation;
    const bool any_library = req.mode == SymLookMode::DlsymByAnyLibrary;
    if (req.mangled && !any_library) {
        const auto has_export = [&](const auto& list, std::string_view name) {
            return std::ranges::any_of(list, [&](const LibraryEntry& entry) {
                return entry.exported && obj.ObjGetStr(entry.name_offset) == name;
            });
        };
        if (!has_export(obj.lib_table, req.library) || !has_export(obj.lib_modules, req.module)) {
            return nullptr;
        }
    }
    const auto matches = [&](const elf_symbol& sym) {
        const auto visibility = sym.GetVisibility();
        const auto type = sym.GetType();
        if (sym.st_shndx == 0 || (sym.GetBind() != STB_GLOBAL && sym.GetBind() != STB_WEAK) ||
            (type > STT_FUN && type != STT_TLS && type != STT_SCE) || (dlsym && type == STT_TLS) ||
            ((dlsym || &obj != req.refobj) &&
             (visibility == STV_HIDDEN || visibility == STV_INTERNAL))) {
            return false;
        }

        const auto raw_name = obj.ObjGetStr(sym.st_name);
        if (raw_name.substr(0, raw_name.find('#')) != req.name) {
            return false;
        }
        if (any_library) {
            return true;
        }
        const auto name = ParseSymbolName(obj, raw_name);
        return name && name->mangled == req.mangled && name->library == req.library &&
               name->module == req.module;
    };

    const auto& rel = obj.rel_data;
    const auto symbols =
        std::span(rel.symbol_table, rel.symbol_table_total_size / sizeof(elf_symbol));
    const elf_symbol* weak = nullptr;
    const auto consider = [&](const elf_symbol& symbol) {
        if (!matches(symbol)) {
            return false;
        }
        if (symbol.GetBind() != STB_WEAK) {
            return true;
        }
        if (!weak) {
            weak = &symbol;
        }
        return false;
    };

    if (rel.nbuckets != 0) {
        const auto* buckets = static_cast<const u8*>(rel.hash_table) + 2 * sizeof(u32);
        const auto* chains = buckets + rel.nbuckets * sizeof(u32);
        const auto read = [](const u8* table, u32 index) {
            u32 value;
            std::memcpy(&value, table + index * sizeof(u32), sizeof(value));
            return value;
        };
        const auto lookup_bucket = [&](u32 bucket) -> const elf_symbol* {
            u32 index = read(buckets, bucket);
            for (u32 visited = 0;
                 index && index < rel.nchains && index < symbols.size() && visited < rel.nchains;
                 ++visited, index = read(chains, index)) {
                if (consider(symbols[index])) {
                    return &symbols[index];
                }
            }
            return nullptr;
        };

        const auto bucket = req.hash % rel.nbuckets;
        if (const auto* symbol = lookup_bucket(bucket)) {
            return symbol;
        }
        if (req.alternate_hash) {
            const auto alternate = *req.alternate_hash % rel.nbuckets;
            if (alternate != bucket) {
                if (const auto* symbol = lookup_bucket(alternate)) {
                    return symbol;
                }
            }
        }
        if (!any_library) {
            return weak;
        }
    }

    for (const auto& symbol : symbols) {
        if (consider(symbol)) {
            return &symbol;
        }
    }
    return weak;
}

using DoneList = std::unordered_set<LibraryInfo*>;

static bool SymLookList(SymLook& req, const ForwardList<ObjListEntry>& scope, DoneList& done) {
    for (const auto& entry : scope) {
        auto* obj = entry.obj;
        if (obj == req.skip_obj || !done.insert(obj).second) {
            continue;
        }
        const auto* sym = SymLookObj(req, *obj);
        if (sym && (sym->GetBind() != STB_WEAK || !req.def.symbol)) {
            req.def = {obj, sym};
            if (sym->GetBind() != STB_WEAK) {
                return true;
            }
        }
    }
    return false;
}

bool DynlibsInfo::SymLookGlobal(SymLook& req, DoneList& done) {
    if (SymLookList(req, list_main, done)) {
        return true;
    }
    for (const auto& root : list_global) {
        if (SymLookList(req, root.obj->dagmembers, done)) {
            return true;
        }
    }
    return false;
}

static void* SymLookAddress(const SymDef& def) {
    if (!def.symbol) {
        return nullptr;
    }
    const auto base = def.symbol->st_shndx == SHN_ABS ? 0 : def.object->GetRelocBase();
    return reinterpret_cast<void*>(base + def.symbol->st_value);
}

void* DynlibsInfo::DoDlsym(LibraryInfo& object, std::string_view name) {
    if (name.empty()) {
        return nullptr;
    }
    const auto* param = libprogram ? libprogram->GetProcParam<OrbisProcParam*>() : nullptr;
    const bool fw_500 =
        param &&
        param->size >= offsetof(OrbisProcParam, sdk_version) + sizeof(param->sdk_version) &&
        param->sdk_version >= Common::ElfInfo::FW_500;
    const auto search = [&](SymLook& req) {
        InitSymLookHash(req, req.mangled && fw_500);
        DoneList done;
        if (&object == libprogram) {
            SymLookGlobal(req, done);
        } else {
            SymLookList(req, object.dagmembers, done);
        }
        return SymLookAddress(req.def);
    };

    const auto encoded = LibraryInfo::ConvertRawSymbolStrToBase64(name);
    const auto* module = object.GetSubModule(0);
    const auto module_name = module ? object.ObjGetStr(module->name_offset) : std::string_view{};
    SymLook named{
        .refobj = &object,
        .name = encoded,
        .library = module_name,
        .module = module_name,
        .mangled = !module_name.empty(),
        .mode = SymLookMode::Dlsym,
    };
    if (auto* address = search(named)) {
        return address;
    }

    SymLook by_nid{
        .refobj = &object,
        .name = name,
        .library = module_name,
        .module = module_name,
        .mangled = !module_name.empty(),
        .mode = SymLookMode::Dlsym,
    };
    if (auto* address = search(by_nid)) {
        return address;
    }

    for (const auto nid : {std::string_view(encoded), name}) {
        SymLook compatibility{
            .refobj = &object,
            .name = nid,
            .mode = SymLookMode::DlsymByAnyLibrary,
        };
        if (auto* address = search(compatibility)) {
            return address;
        }
    }
    return nullptr;
}

SymDef DynlibsInfo::SymLookDefault(SymLook& req) {
    const auto* param = libprogram ? libprogram->GetProcParam<OrbisProcParam*>() : nullptr;
    const bool hash_nid_separator =
        req.mangled && param &&
        param->size >= offsetof(OrbisProcParam, sdk_version) + sizeof(param->sdk_version) &&
        param->sdk_version >= Common::ElfInfo::FW_500;
    InitSymLookHash(req, hash_nid_separator);
    DoneList done;
    if (!SymLookGlobal(req, done)) {
        for (const auto& root : req.refobj->dldags) {
            if (SymLookList(req, root.obj->dagmembers, done)) {
                break;
            }
        }
    }
    return req.def;
}

SymDef DynlibsInfo::FindSymDef(LibraryInfo& obj, const elf_symbol& ref, std::string_view name,
                               bool skip_self) {
    const auto visibility = ref.GetVisibility();
    if (!skip_self &&
        (ref.GetBind() == STB_LOCAL || (ref.st_shndx != 0 && visibility != STV_DEFAULT))) {
        return {&obj, &ref};
    }
    const auto miss = ref.GetBind() == STB_WEAK ? SymDef{libprogram, &sym_zero} : SymDef{};
    const auto parsed = ParseSymbolName(obj, name);
    if (!parsed) {
        return miss;
    }
    SymLook req{
        .refobj = &obj,
        .skip_obj = skip_self ? &obj : nullptr,
        .name = parsed->nid,
        .library = parsed->library,
        .module = parsed->module,
        .mangled = parsed->mangled,
    };
    const auto result = SymLookDefault(req);
    return result.symbol ? result : miss;
}

s32 DynlibsInfo::RelocateTextOrDataSegment(const LibraryInfo& obj, const void* src, VAddr dst,
                                           size_t size) const {
    const bool text_relocation = obj.rel_data.textrel && dst >= obj.mapbase &&
                                 size <= obj.text_size && dst - obj.mapbase <= obj.text_size - size;
    if (text_relocation) {
        const auto* param = libprogram ? libprogram->GetProcParam<OrbisProcParam*>() : nullptr;
        if (param &&
            param->size >= offsetof(OrbisProcParam, sdk_version) + sizeof(param->sdk_version) &&
            param->sdk_version >= Common::ElfInfo::FW_170) {
            LOG_ERROR(Core_Linker, "Text relocation prohibited in {} at {:#x}", obj.name, dst);
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }

    auto& memory = *p_vmspace;
    VAddr mapping_end{};
    u32 prot{};
    if (const auto error = memory.QueryProtection(dst, nullptr, &mapping_end, &prot);
        error != ORBIS_OK) {
        return error;
    }
    if (dst >= mapping_end || size > mapping_end - dst) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    const auto original_prot = static_cast<MemoryProt>(prot);
    if (True(original_prot & MemoryProt::CpuWrite)) {
        std::memcpy(reinterpret_cast<void*>(dst), src, size);
        return ORBIS_OK;
    }
    if (!text_relocation) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (const auto error = memory.Protect(dst, size, original_prot | MemoryProt::CpuWrite);
        error != ORBIS_OK) {
        return error;
    }
    std::memcpy(reinterpret_cast<void*>(dst), src, size);
    return memory.Protect(dst, size, original_prot);
}

void DynlibsInfo::RelocEntry(LibraryInfo& object, const elf_relocation& rela, u32 index) {
    if (object.TestReloBit(index)) {
        return;
    }
    const auto type = rela.GetType();
    const auto offset = rela.rel_offset;
    const auto base = object.GetRelocBase();
    const auto where = base + offset;
    const auto addend = rela.rel_addend;
    const auto width =
        type == R_X86_64_PC32 || type == R_X86_64_DTPOFF32 || type == R_X86_64_TPOFF32
            ? sizeof(u32)
            : sizeof(u64);

    if (type == R_X86_64_NONE) {
        object.SetReloBit(index);
        return;
    }
    const auto& headers = object.elf.GetProgramHeader();
    const auto contains = [offset, width](const elf_program_header& header) {
        return (header.p_type == PT_LOAD || header.p_type == PT_SCE_RELRO) &&
               header.p_memsz >= width && offset >= header.p_vaddr &&
               offset - header.p_vaddr <= header.p_memsz - width;
    };
    if (!std::ranges::any_of(headers, contains)) {
        LOG_ERROR(Core_Linker, "Relocation outside mapped segments in {} at {:#x}", object.name,
                  offset);
        return;
    }

    u64 value{};
    bool resolved = true;
    if (type == R_X86_64_RELATIVE) {
        value = base + addend;
    } else {
        const auto symbol_index = rela.GetSymbol();
        const auto& dynamic = object.rel_data;
        if (!dynamic.symbol_table ||
            symbol_index >= dynamic.symbol_table_total_size / sizeof(elf_symbol)) {
            LOG_ERROR(Core_Linker, "Invalid relocation symbol {} in {}", symbol_index, object.name);
            return;
        }

        const auto& ref = dynamic.symbol_table[symbol_index];
        const auto name = object.ObjGetStr(ref.st_name);
        auto def = FindSymDef(object, ref, name, type == R_X86_64_COPY);
        if (def.symbol == &sym_zero) {
            def = {};
        }

        u64 address{};
        if (def.symbol) {
            address = def.symbol->st_value;
            if (def.symbol->st_shndx != SHN_ABS) {
                address += def.object->GetRelocBase();
            }
        } else if (type == R_X86_64_64 || type == R_X86_64_PC32 || type == R_X86_64_GLOB_DAT ||
                   type == R_X86_64_JUMP_SLOT || type == R_X86_64_COPY) {
            Loader::SymbolType symbol_type = Loader::SymbolType::NoType;
            if (ref.GetType() == STT_FUN) {
                symbol_type = Loader::SymbolType::Function;
            } else if (ref.GetType() == STT_OBJECT) {
                symbol_type = Loader::SymbolType::Object;
            }
            Loader::SymbolRecord fallback{};
            resolved =
                ResolveHleSymbol(name, symbol_type, object, fallback, ref.GetBind() != STB_WEAK);
            address = fallback.virtual_address;
            if (!resolved && ref.GetBind() != STB_WEAK && address == 0) {
                return;
            }
        } else if (ref.GetBind() != STB_WEAK) {
            LOG_ERROR(Core_Linker, "Unresolved relocation symbol {} in {}", name, object.name);
            return;
        }

        if (type == R_X86_64_COPY) {
            if (address != 0 && ref.st_size != 0) {
                if (const auto error = RelocateTextOrDataSegment(
                        object, reinterpret_cast<const void*>(address), where, ref.st_size);
                    error != ORBIS_OK) {
                    LOG_ERROR(Core_Linker, "Copy relocation failed in {} at {:#x}: {:#x}",
                              object.name, where, error);
                    return;
                }
            }
            if (resolved) {
                object.SetReloBit(index);
            }
            return;
        }

        switch (type) {
        case R_X86_64_64:
        case R_X86_64_JUMP_SLOT:
            value = address + addend;
            break;
        case R_X86_64_PC32:
            value = (address != 0) ? (address + addend - where) : 0;
            break;
        case R_X86_64_GLOB_DAT:
            value = address;
            break;
        case R_X86_64_DTPMOD64:
            value = def.object ? def.object->tls.modid : 0;
            break;
        case R_X86_64_DTPOFF64:
        case R_X86_64_DTPOFF32:
            value = (def.symbol ? def.symbol->st_value : 0) + addend;
            break;
        case R_X86_64_TPOFF64:
        case R_X86_64_TPOFF32:
            if (def.object && def.object->tls.offset == 0) {
                LOG_ERROR(Core_Linker, "Static TLS unavailable for {}", def.object->name);
                return;
            }
            value = def.symbol ? def.symbol->st_value - def.object->tls.offset + addend : addend;
            break;
        default:
            LOG_ERROR(Core_Linker, "Unsupported relocation type {} in {}", type, object.name);
            return;
        }
    }

    switch (type) {
    case R_X86_64_64:
    case R_X86_64_PC32:
    case R_X86_64_GLOB_DAT:
    case R_X86_64_JUMP_SLOT:
    case R_X86_64_RELATIVE:
        if (const auto error = RelocateTextOrDataSegment(object, &value, where, width);
            error != ORBIS_OK) {
            LOG_ERROR(Core_Linker, "Relocation write failed in {} at {:#x}: {:#x}", object.name,
                      where, error);
            return;
        }
        break;
    default:
        std::memcpy(reinterpret_cast<void*>(where), &value, width);
        break;
    }
    if (resolved) {
        object.SetReloBit(index);
    }
}

bool DynlibsInfo::ShouldSkipHleSymbol(std::string_view module) const {
    if (!is_system_proc) {
        return false;
    }
    const auto& sys_dir = EmulatorSettings.GetSysModulesDir();
    if (module == "libSceNpCommon" || module == "libSceNpManager") {
        return std::filesystem::exists(sys_dir / "libSceNpCommon.sprx") &&
               std::filesystem::exists(sys_dir / "libSceNpManager.sprx");
    }
    if (module == "libSceUserService") {
        return std::filesystem::exists(sys_dir / "libSceUserService.sprx");
    }
    if (module == "libSceLoginMgrServer") {
        return std::filesystem::exists(sys_dir / "libSceLoginMgrServer.sprx");
    }
    return false;
}

bool DynlibsInfo::ResolveHleSymbol(std::string_view name, Loader::SymbolType sym_type,
                                   LibraryInfo& object, Loader::SymbolRecord& result,
                                   bool allow_stub) {
    const auto parsed = ParseSymbolName(object, name);
    if (!parsed || !parsed->mangled) {
        return false;
    }

    Loader::SymbolResolver sr{};
    sr.name = parsed->nid;
    sr.library = parsed->library;
    sr.library_version = parsed->library_version;
    sr.module = parsed->module;
    sr.type = sym_type;

    const auto* record = ShouldSkipHleSymbol(sr.module) ? nullptr : hle_symbols.FindSymbol(sr);
    if (record) {
        result = *record;
        Core::Devtools::Widget::ModuleList::AddModule(sr.library);
        return true;
    }

    if (!allow_stub) {
        return false;
    }

    const auto aeronid = AeroLib::FindByNid(sr.name.c_str());
    if (sym_type == Loader::SymbolType::Object) {
        result.symbol.nidName = aeronid ? aeronid->name : "Unknown object";
        result.virtual_address = 0;
    } else if (aeronid) {
        result.symbol.nidName = aeronid->name;
        result.virtual_address = AeroLib::GetStub(aeronid->nid);
    } else {
        result.virtual_address = AeroLib::GetStub(sr.name.c_str());
        result.symbol.nidName = "Unknown !!!";
    }
    if (sr.library != "libc" && sr.library != "libSceFios2") {
        if (!s_suppress_stub_log) {
            LOG_WARNING(Core_Linker, "Stub resolved {} as {} (lib: {}, mod: {})", sr.name,
                        result.symbol.nidName, sr.library, sr.module);
        }
    } else {
        if (sr.library == "libc" && result.symbol.nidName == "Need_sceLibc") {
            Libraries::SysModule::g_need_scelibc = true;
        }
        if (sr.library == "libSceFios2" && result.symbol.nidName == "sceFiosInitialize") {
            Libraries::SysModule::g_need_fios2 = true;
        }
    }
    return false;
}

void DynlibsInfo::UnlinkRelocationsLocked(const LibraryInfo& target) {
    const auto target_exports_sym = [&](const SymLook& req) {
        const auto* sym = SymLookObj(req, const_cast<LibraryInfo&>(target));
        return sym != nullptr;
    };

    for (auto& other : objects) {
        if (&other == &target || !other.rel_data.symbol_table || !other.rel_data.str_table) {
            continue;
        }
        const auto& rel = other.rel_data;
        const u32 num_relocs = static_cast<u32>(rel.relocation_table_size / sizeof(elf_relocation));
        const u32 num_jmp_relocs =
            static_cast<u32>(rel.jmp_relocation_table_size / sizeof(elf_relocation));
        const u32 num_syms = static_cast<u32>(rel.symbol_table_total_size / sizeof(elf_symbol));

        const auto process = [&](const elf_relocation& r, u32 bit_idx, u32 slot_idx,
                                 bool is_jmp_rel) {
            if (!other.TestReloBit(bit_idx)) {
                return;
            }
            const u32 sym_idx = r.GetSymbol();
            if (sym_idx >= num_syms) {
                return;
            }
            const auto& ref = rel.symbol_table[sym_idx];
            const u8 bind = ref.GetBind();
            if ((bind != STB_GLOBAL && bind != STB_WEAK) || ref.st_shndx != 0) {
                return;
            }
            const auto parsed = ParseSymbolName(other, other.ObjGetStr(ref.st_name));
            if (!parsed || !parsed->mangled) {
                return;
            }
            Loader::SymbolResolver sr{};
            sr.name = parsed->nid;
            sr.library = parsed->library;
            sr.library_version = parsed->library_version;
            sr.module = parsed->module;
            if (ref.GetType() == STT_FUN) {
                sr.type = Loader::SymbolType::Function;
            } else if (ref.GetType() == STT_OBJECT) {
                sr.type = Loader::SymbolType::Object;
            } else {
                sr.type = Loader::SymbolType::NoType;
            }
            if (!ShouldSkipHleSymbol(sr.module) && hle_symbols.FindSymbol(sr) != nullptr) {
                return;
            }
            SymLook req{
                .refobj = &other,
                .name = parsed->nid,
                .library = parsed->library,
                .module = parsed->module,
                .mangled = true,
            };
            const auto* param = libprogram ? libprogram->GetProcParam<OrbisProcParam*>() : nullptr;
            const bool hash_nid_separator =
                param &&
                param->size >= offsetof(OrbisProcParam, sdk_version) + sizeof(param->sdk_version) &&
                param->sdk_version >= Common::ElfInfo::FW_500;
            InitSymLookHash(req, hash_nid_separator);
            if (!target_exports_sym(req)) {
                return;
            }

            const VAddr where = other.relocbase + r.rel_offset;
            const auto rel_type = r.GetType();
            if (is_jmp_rel) {
                if (rel_type == R_X86_64_JUMP_SLOT) {
                    const u64 stub_slot = 0xeffffffe00000000ULL | static_cast<u64>(slot_idx);
                    std::memcpy(reinterpret_cast<void*>(where), &stub_slot, sizeof(u64));
                    other.ClearReloBit(bit_idx);
                    other.unresolved_relocs.push_back(bit_idx);
                }
                return;
            }
            switch (rel_type) {
            case R_X86_64_64:
            case R_X86_64_GLOB_DAT:
            case R_X86_64_TPOFF64: {
                constexpr u64 UnlinkedAddr = 0x840000000ULL;
                std::memcpy(reinterpret_cast<void*>(where), &UnlinkedAddr, sizeof(u64));
                other.ClearReloBit(bit_idx);
                other.unresolved_relocs.push_back(bit_idx);
                break;
            }
            case R_X86_64_PC32: {
                constexpr u32 UnlinkedAddr32 = 0x40000000U;
                std::memcpy(reinterpret_cast<void*>(where), &UnlinkedAddr32, sizeof(u32));
                other.ClearReloBit(bit_idx);
                other.unresolved_relocs.push_back(bit_idx);
                break;
            }
            case R_X86_64_DTPMOD64:
            case R_X86_64_DTPOFF64: {
                constexpr u64 Zero = 0;
                std::memcpy(reinterpret_cast<void*>(where), &Zero, sizeof(u64));
                other.ClearReloBit(bit_idx);
                other.unresolved_relocs.push_back(bit_idx);
                break;
            }
            default:
                break;
            }
        };

        for (u32 i = 0; i < num_relocs; ++i) {
            process(rel.relocation_table[i], i, i, false);
        }
        for (u32 i = 0; i < num_jmp_relocs; ++i) {
            process(rel.jmp_relocation_table[i], num_relocs + i, i, true);
        }
    }
}

void DynlibsInfo::AllocateDtv(Tcb& tcb) {
    std::scoped_lock lk{sx_bind};
    auto* dtv = new DtvEntry[tls_max + 2]{};
    dtv[0].counter = tls_generation;
    dtv[1].counter = tls_max;
    auto* tls_end = reinterpret_cast<u8*>(&tcb);
    for (const auto& entry : list_main) {
        const auto& tls = entry.obj->tls;
        if (tls.image_size != 0 && tls.offset != 0) {
            auto* dest = tls_end - tls.offset;
            if (tls.init_image_size > 0 && tls.image_virtual_addr != 0) {
                std::memcpy(dest, reinterpret_cast<const void*>(tls.image_virtual_addr),
                            tls.init_image_size);
            }
            dtv[tls.modid + 1].pointer = dest;
        }
    }
    tcb.tcb_dtv = dtv;
}

void* DynlibsInfo::AllocateTls(bool is_primary) {
    static constexpr size_t TcbSize = 0x40;
    static constexpr size_t TlsAllocAlign = 0x20;
    const size_t total_tls_size = Common::AlignUp(tls_static_space, TlsAllocAlign) + TcbSize;

    static constexpr VAddr KernelAllocBase = 0x881000000ULL;
    void* addr_out{reinterpret_cast<void*>(KernelAllocBase)};
    if (is_primary) {
        const size_t tls_aligned = Common::AlignUp(total_tls_size, 16_KB);
        const int ret = Libraries::Kernel::sceKernelMapNamedFlexibleMemory(
            reinterpret_cast<VAddr*>(&addr_out), tls_aligned, 3, 0, "SceKernelPrimaryTcbTls");
        ASSERT_MSG(ret == 0, "Unable to allocate TLS+TCB for the primary thread");
        primary_tls_base = addr_out;
    } else {
        if (heap_api && heap_api->heap_malloc) {
            addr_out = heap_api->heap_malloc(total_tls_size);
        } else {
            addr_out = std::malloc(total_tls_size);
        }
    }
    return addr_out;
}

void DynlibsInfo::FreeTls(void* pointer) {
    if (!pointer || pointer == primary_tls_base) {
        return;
    }
    if (heap_api && heap_api->heap_free) {
        heap_api->heap_free(pointer);
    } else {
        std::free(pointer);
    }
}

void* DynlibsInfo::TlsGetAddr(u64 module_index, u64 offset) {
    std::scoped_lock lk{sx_bind};
    auto* tcb = GetTcbBase();
    auto* dtv_table = tcb->tcb_dtv;
    if (dtv_table[0].counter != tls_generation) {
        const u32 old_num_dtvs = static_cast<u32>(dtv_table[1].counter);
        const u32 new_num_dtvs = std::max(old_num_dtvs, tls_max);
        auto* new_dtv_table = new DtvEntry[new_num_dtvs + 2]{};
        const u8* tcb_ptr = reinterpret_cast<const u8*>(tcb);
        const u8* tls_base = tcb_ptr - tls_static_space;
        for (u32 i = 1; i <= old_num_dtvs; ++i) {
            u8* ptr = dtv_table[i + 1].pointer;
            if (!ptr) {
                continue;
            }
            if (i <= tls_max && tls_objects.contains(i)) {
                new_dtv_table[i + 1].pointer = ptr;
            } else if (ptr < tls_base || ptr >= tcb_ptr) {
                FreeTls(ptr);
            }
        }
        new_dtv_table[0].counter = tls_generation;
        new_dtv_table[1].counter = new_num_dtvs;
        delete[] dtv_table;

        tcb->tcb_dtv = new_dtv_table;
        dtv_table = new_dtv_table;
    }

    const auto mod_it = tls_objects.find(static_cast<u32>(module_index));
    if (module_index == 0 || mod_it == tls_objects.end() || module_index > dtv_table[1].counter) {
        return nullptr;
    }

    u8* addr = dtv_table[module_index + 1].pointer;
    const auto* module = mod_it->second;
    if (!addr) {
        const size_t alloc_size = std::max<size_t>(1, module->tls.image_size);
        u8* dest{};
        if (heap_api && heap_api->heap_malloc) {
            dest = reinterpret_cast<u8*>(heap_api->heap_malloc(alloc_size));
        } else {
            dest = reinterpret_cast<u8*>(std::malloc(alloc_size));
        }
        const u32 init_image_size = module->tls.init_image_size;
        if (init_image_size > 0 && module->tls.image_virtual_addr != 0) {
            std::memcpy(dest, reinterpret_cast<const void*>(module->tls.image_virtual_addr),
                        init_image_size);
        }
        if (alloc_size > init_image_size) {
            std::memset(dest + init_image_size, 0, alloc_size - init_image_size);
        }
        dtv_table[module_index + 1].pointer = dest;
        addr = dest;
    }
    return addr + offset;
}

static void DumpSymbols(const LibraryInfo& obj, const std::filesystem::path& directory) {
    using Common::FS::FileAccessMode;
    using Common::FS::FileType;
    Common::FS::IOFile imports{directory / "imports.txt", FileAccessMode::Create,
                               FileType::TextFile};
    Common::FS::IOFile exports{directory / "exports.txt", FileAccessMode::Create,
                               FileType::TextFile};
    const auto& rel = obj.rel_data;
    const auto symbols =
        std::span(rel.symbol_table, rel.symbol_table_total_size / sizeof(elf_symbol));
    for (const auto& sym : symbols) {
        const auto bind = sym.GetBind();
        const auto type = sym.GetType();
        if ((bind != STB_GLOBAL && bind != STB_WEAK) || (type != STT_FUN && type != STT_OBJECT)) {
            continue;
        }
        const auto name = ParseSymbolName(obj, obj.ObjGetStr(sym.st_name));
        if (!name || !name->mangled) {
            continue;
        }

        const auto* aerolib_name = AeroLib::FindByNid(std::string(name->nid).c_str());
        const auto addr = sym.st_value ? obj.relocbase + sym.st_value : 0;
        auto& output = sym.st_value ? exports : imports;
        output.WriteString(fmt::format("0x{:<20x} {:<16} {:<60} {:<30} {:<2} {:<30} {:<10}\n", addr,
                                       name->nid, aerolib_name ? aerolib_name->name : "UNK",
                                       name->library, name->library_version, name->module,
                                       type == STT_FUN ? "Function" : "Object"));
    }
}

void DynlibsInfo::DebugDump() {
    const auto& log_dir = Common::FS::GetUserPath(Common::FS::PathType::LogDir);
    const std::filesystem::path debug(log_dir / "debugdump");
    std::filesystem::create_directory(debug);
    for (auto& entry : objects) {
        auto* module = &entry;
        auto& elf = module->elf;
        const std::filesystem::path filepath(debug / module->lib_path.stem());
        std::filesystem::create_directory(filepath);
        DumpSymbols(*module, filepath);
        if (elf.IsSelfFile()) {
            elf.SelfHeaderDebugDump(filepath / "selfHeader.txt");
            elf.SelfSegHeaderDebugDump(filepath / "selfSegHeaders.txt");
        }
        elf.ElfHeaderDebugDump(filepath / "elfHeader.txt");
        elf.PHeaderDebugDump(filepath / "elfPHeaders.txt");
    }
}

using EntryFunc = PS4_SYSV_ABI int (*)(size_t args, const void* argp, void* param);

std::string LibraryInfo::ConvertRawSymbolStrToBase64(std::string_view symbol) {
    static constexpr std::array<u8, 16> Salt = {0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1,
                                                0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30};
    std::vector<u8> input(symbol.size() + Salt.size());
    std::memcpy(input.data(), symbol.data(), symbol.size());
    std::memcpy(input.data() + symbol.size(), Salt.data(), Salt.size());

    sha1::SHA1::digest8_t hash;
    sha1::SHA1 sha;
    sha.processBytes(input.data(), input.size());
    sha.getDigestBytes(hash);

    u64 digest;
    std::memcpy(&digest, hash, sizeof(digest));

    static constexpr std::string_view codes =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string dst(11, '\0');

    for (int i = 0; i < 10; i++) {
        dst[i] = codes[(digest >> (58 - i * 6)) & 0x3f];
    }
    dst[10] = codes[(digest & 0xf) * 4];
    return dst;
}

s32 LibraryInfo::CallInit(u64 args, const void* argp, void* param) {
    LOG_INFO(Core_Linker, "Module started : {}", name);
    is_started = true;
    VAddr addr = rel_data.has_init ? rel_data.init_virtual_addr + GetRelocBase() : 0;
    if (addr == 0) {
        auto& dl = CurProc().p_dynlib;
        if (void* start = dl.Dlsym(id, "BaOKcng8g88")) {
            addr = reinterpret_cast<VAddr>(start);
        }
    }
    if (addr == 0) {
        return 0;
    }
    return reinterpret_cast<EntryFunc>(addr)(args, argp, param);
}

s32 LibraryInfo::CallFini(u64 args, const void* argp, void* param) {
    if (!is_started) {
        return 0;
    }
    is_started = false;
    VAddr addr = rel_data.has_fini ? rel_data.fini_virtual_addr + GetRelocBase() : 0;
    if (addr == 0) {
        auto& dl = CurProc().p_dynlib;
        if (void* stop = dl.Dlsym(id, "KpDMrPHvt3Q")) {
            addr = reinterpret_cast<VAddr>(stop);
        }
    }
    if (addr == 0) {
        return 0;
    }
    return reinterpret_cast<EntryFunc>(addr)(args, argp, param);
}

bool LibraryInfo::ContainsSegmentAddress(VAddr addr, u32 flags) const {
    const auto& segs = (ex_segment_count > 0) ? ex_segments : info.segments;
    const u32 count = (ex_segment_count > 0) ? ex_segment_count : info.num_segments;
    if (count == 0) {
        return false;
    }
    const auto in_seg = [addr](const OrbisKernelModuleSegmentInfo& s) {
        return s.size != 0 && addr >= s.address && addr - s.address < s.size;
    };
    if (flags == 1) {
        return in_seg(segs[0]);
    }
    if (flags == 2) {
        for (u32 i = 1; i < count; ++i) {
            if (in_seg(segs[i])) {
                return true;
            }
        }
        return false;
    }
    for (u32 i = 0; i < count; ++i) {
        if (in_seg(segs[i])) {
            return true;
        }
    }
    return false;
}

s32 DigestDynamic(LibraryInfo& obj) {
    auto& rel_data = obj.rel_data;
    auto& info = obj.info;
    auto& sce_dynlib_data = obj.sce_dynlib_data;
    const auto& dynamic = obj.dynamic;
    const auto entries = std::span(reinterpret_cast<const elf_dynamic*>(dynamic.data()),
                                   dynamic.size() / sizeof(elf_dynamic));
    const auto end = std::ranges::find(entries, DT_NULL, &elf_dynamic::d_tag);
    if (!dynamic.empty() && (dynamic.size() % sizeof(elf_dynamic) || end == entries.end())) {
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    for (auto dyn = entries.begin(); dyn != end; ++dyn) {
        if (dyn->d_tag == DT_SCE_STRTAB && dyn->d_un.d_ptr < sce_dynlib_data.size()) {
            rel_data.str_table = reinterpret_cast<char*>(sce_dynlib_data.data() + dyn->d_un.d_ptr);
        } else if (dyn->d_tag == DT_SCE_STRSZ) {
            rel_data.str_table_size = dyn->d_un.d_val;
        }
    }
    if (rel_data.str_table &&
        rel_data.str_table_size >
            sce_dynlib_data.size() -
                (reinterpret_cast<const u8*>(rel_data.str_table) - sce_dynlib_data.data())) {
        rel_data.str_table = nullptr;
    }

    for (auto dyn = entries.begin(); dyn != end; ++dyn) {
        switch (dyn->d_tag) {
        case DT_SCE_HASH: // Offset of the hash table.
            if (dyn->d_un.d_ptr < sce_dynlib_data.size()) {
                rel_data.hash_table = sce_dynlib_data.data() + dyn->d_un.d_ptr;
            }
            break;
        case DT_SCE_HASHSZ: // Size of the hash table
            rel_data.hash_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_STRTAB:
        case DT_SCE_STRSZ:
            break;
        case DT_SCE_SYMTAB: // Offset of the symbol table.
            rel_data.symbol_table =
                dyn->d_un.d_ptr < sce_dynlib_data.size()
                    ? reinterpret_cast<elf_symbol*>(sce_dynlib_data.data() + dyn->d_un.d_ptr)
                    : nullptr;
            break;
        case DT_SCE_SYMTABSZ: // Size of the symbol table.
            rel_data.symbol_table_total_size = dyn->d_un.d_val;
            break;
        case DT_INIT:
            rel_data.has_init = true;
            rel_data.init_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_FINI:
            rel_data.has_fini = true;
            rel_data.fini_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_SCE_PLTGOT: // Offset of the global offset table.
            rel_data.pltgot_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_SCE_JMPREL: // Offset of the table containing jump slots.
            rel_data.jmp_relocation_table =
                dyn->d_un.d_ptr < sce_dynlib_data.size()
                    ? reinterpret_cast<elf_relocation*>(sce_dynlib_data.data() + dyn->d_un.d_ptr)
                    : nullptr;
            break;
        case DT_SCE_PLTRELSZ: // Size of the global offset table.
            rel_data.jmp_relocation_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_PLTREL: // The type of relocations in the relocation table. Should be DT_RELA
            rel_data.jmp_relocation_type = dyn->d_un.d_val;
            if (rel_data.jmp_relocation_type != DT_RELA) {
                LOG_WARNING(Core_Linker, "DT_SCE_PLTREL is NOT DT_RELA should check!");
            }
            break;
        case DT_SCE_RELA: // Offset of the relocation table.
            rel_data.relocation_table =
                dyn->d_un.d_ptr < sce_dynlib_data.size()
                    ? reinterpret_cast<elf_relocation*>(sce_dynlib_data.data() + dyn->d_un.d_ptr)
                    : nullptr;
            break;
        case DT_SCE_RELASZ: // Size of the relocation table.
            rel_data.relocation_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_RELAENT: // The size of relocation table entries.
            rel_data.relocation_table_entries_size = dyn->d_un.d_val;
            if (rel_data.relocation_table_entries_size != 0x18) {
                LOG_WARNING(Core_Linker, "DT_SCE_RELAENT is NOT 0x18 should check!");
            }
            break;
        case DT_INIT_ARRAY: // Address of the array of pointers to initialization functions
            rel_data.init_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_FINI_ARRAY: // Address of the array of pointers to termination functions
            rel_data.fini_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_INIT_ARRAYSZ: // Size in bytes of the array of initialization functions
            rel_data.init_array_size = dyn->d_un.d_val;
            break;
        case DT_FINI_ARRAYSZ: // Size in bytes of the array of terminationfunctions
            rel_data.fini_array_size = dyn->d_un.d_val;
            break;
        case DT_PREINIT_ARRAY: // Address of the array of pointers to pre - initialization functions
            rel_data.preinit_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_PREINIT_ARRAYSZ: // Size in bytes of the array of pre - initialization functions
            rel_data.preinit_array_size = dyn->d_un.d_val;
            break;
        case DT_SCE_SYMENT: // The size of symbol table entries
            rel_data.symbol_table_entries_size = dyn->d_un.d_val;
            if (rel_data.symbol_table_entries_size != 0x18) {
                LOG_WARNING(Core_Linker, "DT_SCE_SYMENT is NOT 0x18 should check!");
            }
            break;
        case DT_DEBUG:
            rel_data.debug = dyn->d_un.d_val;
            break;
        case DT_TEXTREL:
            rel_data.textrel = true;
            break;
        case DT_FLAGS: {
            constexpr u64 DF_TEXTREL = 0x04;
            rel_data.flags = dyn->d_un.d_val;
            if (rel_data.flags & DF_TEXTREL) {
                rel_data.textrel = true;
            }
            break;
        }
        case DT_NEEDED: {
            const auto name = obj.ObjGetStr(dyn->d_un.d_val);
            if (!name.empty()) {
                obj.needed.push_back(*new NeededEntry{}).name = name;
            }
            break;
        }
        case DT_SCE_MODULE_INFO:
        case DT_SCE_NEEDED_MODULE:
        case DT_SCE_EXPORT_LIB:
        case DT_SCE_IMPORT_LIB: {
            const bool is_module =
                dyn->d_tag == DT_SCE_MODULE_INFO || dyn->d_tag == DT_SCE_NEEDED_MODULE;
            auto& list = is_module ? obj.lib_modules : obj.lib_table;
            auto& entry = list.push_back(*new LibraryEntry{});
            const auto value = dyn->d_un.d_val;
            entry.name_offset = static_cast<u32>(value);
            entry.version = static_cast<u16>(value >> 32);
            entry.id = static_cast<u16>(value >> 48);
            entry.exported = dyn->d_tag == DT_SCE_EXPORT_LIB || dyn->d_tag == DT_SCE_MODULE_INFO;
            if (dyn->d_tag == DT_SCE_MODULE_INFO && (obj.is_dynamic || obj.name != "eboot.bin")) {
                std::string full_name(obj.ObjGetStr(entry.name_offset));
                full_name += ".sprx";
                obj.info.name.fill(0);
                full_name.copy(obj.info.name.data(), obj.info.name.size() - 1);
            }
            break;
        }
        case DT_SCE_FINGERPRINT: {
            LOG_INFO(Core_Linker, "DT_SCE_FINGERPRINT value = {:#018x}", dyn->d_un.d_val);
            const auto offset = dyn->d_un.d_ptr;
            if (offset <= sce_dynlib_data.size() &&
                info.fingerprint.size() <= sce_dynlib_data.size() - offset) {
                std::memcpy(info.fingerprint.data(), sce_dynlib_data.data() + offset,
                            info.fingerprint.size());
            }
            break;
        }
        case DT_SCE_MODULE_ATTR:
        case DT_SCE_EXPORT_LIB_ATTR:
        case DT_SCE_IMPORT_LIB_ATTR: {
            auto& list = dyn->d_tag == DT_SCE_MODULE_ATTR ? obj.lib_modules : obj.lib_table;
            const auto value = dyn->d_un.d_val;
            const auto entry =
                std::ranges::find(list, static_cast<u16>(value >> 48), &LibraryEntry::id);
            if (entry == list.end()) {
                LOG_ERROR(Core_Linker, "Unknown entry ID {} for dynamic attribute {:#x} in {}",
                          value >> 48, dyn->d_tag, obj.name);
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            entry->attr = static_cast<u16>(value);
            break;
        }
        case DT_SONAME:
            rel_data.soname = obj.ObjGetStr(dyn->d_un.d_val);
            break;
        case DT_SCE_ORIGINAL_FILENAME:
            rel_data.filename = obj.ObjGetStr(dyn->d_un.d_val);
            break;
        default:
            LOG_INFO(Core_Linker, "unsupported dynamic tag ..........: {:#018x}", dyn->d_tag);
        }
    }
    const auto contains_table = [&sce_dynlib_data](const void* table, u64 size) {
        return size == 0 ||
               (table && size <= sce_dynlib_data.size() -
                                     (static_cast<const u8*>(table) - sce_dynlib_data.data()));
    };
    if (!contains_table(rel_data.str_table, rel_data.str_table_size) ||
        !contains_table(rel_data.symbol_table, rel_data.symbol_table_total_size) ||
        !contains_table(rel_data.relocation_table, rel_data.relocation_table_size) ||
        !contains_table(rel_data.jmp_relocation_table, rel_data.jmp_relocation_table_size) ||
        !contains_table(rel_data.hash_table, rel_data.hash_table_size) ||
        rel_data.symbol_table_total_size % sizeof(elf_symbol) ||
        rel_data.relocation_table_size % sizeof(elf_relocation) ||
        rel_data.jmp_relocation_table_size % sizeof(elf_relocation) ||
        (rel_data.jmp_relocation_table_size && rel_data.jmp_relocation_type != DT_RELA)) {
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    if (rel_data.hash_table_size >= 2 * sizeof(u32)) {
        u32 counts[2];
        std::memcpy(counts, rel_data.hash_table, sizeof(counts));
        if ((u64(counts[0]) + counts[1] + 2) * sizeof(u32) <= rel_data.hash_table_size) {
            rel_data.nbuckets = counts[0];
            rel_data.nchains = counts[1];
        }
    }
    const u32 relabits_num = rel_data.relocation_table_size / sizeof(elf_relocation) +
                             rel_data.jmp_relocation_table_size / sizeof(elf_relocation);
    obj.relo_bits_process.resize((relabits_num + 63) / 64);
    return 0;
}

std::string_view LibraryInfo::ObjGetStr(u64 offset) const {
    if (!rel_data.str_table || offset >= rel_data.str_table_size) {
        return {};
    }
    const char* begin = rel_data.str_table + offset;
    const auto* end =
        static_cast<const char*>(std::memchr(begin, 0, rel_data.str_table_size - offset));
    return end ? std::string_view(begin, end) : std::string_view{};
}

OrbisKernelModuleInfoEx LibraryInfo::GetModuleInfoEx() const {
    const u32 count = (ex_segment_count > 0) ? ex_segment_count : info.num_segments;
    return OrbisKernelModuleInfoEx{
        .name = info.name,
        .id = id,
        .tls_index = tls.modid,
        .tls_init_addr = tls.image_virtual_addr,
        .tls_init_size = tls.init_image_size,
        .tls_size = tls.image_size,
        .tls_offset = tls.offset,
        .tls_align = tls.align,
        .init_proc_addr = rel_data.has_init ? relocbase + rel_data.init_virtual_addr : 0,
        .fini_proc_addr = rel_data.has_fini ? relocbase + rel_data.fini_virtual_addr : 0,
        .eh_frame_hdr_addr = relocbase + eh_frame_hdr_addr,
        .eh_frame_addr = relocbase + eh_frame_addr,
        .eh_frame_hdr_size = eh_frame_hdr_size,
        .eh_frame_size = eh_frame_size,
        .segments = (ex_segment_count > 0) ? ex_segments : info.segments,
        .segment_count = count,
        .ref_count = ref_count,
    };
}

const LibraryEntry* LibraryInfo::GetSubModule(u16 id) const {
    const auto entry = std::ranges::find(lib_modules, id, &LibraryEntry::id);
    return entry == lib_modules.end() ? nullptr : &*entry;
}

const LibraryEntry* LibraryInfo::GetSubLib(u16 id) const {
    const auto entry = std::ranges::find(lib_table, id, &LibraryEntry::id);
    return entry == lib_table.end() ? nullptr : &*entry;
}

} // namespace Core
