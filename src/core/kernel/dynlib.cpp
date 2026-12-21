// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <system_error>
#include <fmt/format.h>
#include "common/alignment.h"
#include "common/elf_info.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/signal_context.h"
#include "common/singleton.h"
#include "core/aerolib/aerolib.h"
#include "core/devtools/widget/module_list.h"
#include "core/emulator_settings.h"
#include "core/file_sys/fs.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/kernel.h"
#include "core/kernel/nid.h"
#include "core/kernel/self.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"
#include "core/signals.h"

namespace Core {

static constexpr u32 DynlibsInfoLegacySdk = 1U << 5;
static constexpr u64 LazyPltMarkerPrefix = 0xefe0000000000000ULL;
static constexpr u64 LazyPltMarkerMask = 0xfff0000000000000ULL;

static constexpr u64 MakeLazyPltMarker(u32 lazy_plt_id, u32 plt_index) noexcept {
    return LazyPltMarkerPrefix | (static_cast<u64>(lazy_plt_id & 0xfffffU) << 32) | plt_index;
}
static std::once_flag lazy_plt_handler_once;
static std::mutex sx_subr_dynlib;
static List<RelData> g_rel_data;

struct SymDef {
    LibraryInfo* object{};
    const elf_symbol* symbol{};
};

LibraryInfo::~LibraryInfo() {
    ReleasePerFileInfoObj(*this);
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
    while (auto* entry = names.unlink_after(nullptr)) {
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

std::shared_ptr<Proc>& PrimaryProcHolder() {
    static std::shared_ptr<Proc> primary = [] {
        auto proc = std::make_shared<Proc>();
        proc->pid = InitialPrimaryPid;
        std::scoped_lock lk{g_proc_mutex};
        g_procs_by_pid.emplace(proc->pid, proc);
        g_primary_proc_ptr.store(proc.get(), std::memory_order_release);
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

void SetCurProc(Proc* proc) {
    g_tls_cur_proc = proc;
}

ScopedCurProc::ScopedCurProc(Proc* next) : prev_{g_tls_cur_proc} {
    g_tls_cur_proc = next;
}

ScopedCurProc::~ScopedCurProc() {
    g_tls_cur_proc = prev_;
}

std::shared_ptr<Proc> CreateProc(s32 ppid, s32 app_id, s32 process_type, std::string name,
                                 bool is_primary_process) {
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
    proc->is_primary_process = is_primary_process;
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

void EraseProc(s32 pid) {
    if (pid == InitialPrimaryPid) {
        return;
    }
    std::scoped_lock lk{g_proc_mutex};
    g_procs_by_pid.erase(pid);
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
    if (proc->pid != PrimaryProc().pid) {
        proc->terminating.store(true, std::memory_order_release);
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
            const s32 reaped_pid = exited_child->pid;
            const s32 reaped_status = (exited_child->exit_status & 0xff) << 8;
            Libraries::Kernel::FinalizeExitedChildProcess(*exited_child);
            if (status_out != nullptr) {
                *status_out = reaped_status;
            }
            return reaped_pid;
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

DynlibsInfo::DynlibsInfo(Proc* owner) : p_vmspace{Memory::Instance()}, owner_proc{owner} {}

DynlibsInfo::~DynlibsInfo() {
    StopUnloadAll();
}

void DynlibsInfo::StopUnloadAll() {
    std::scoped_lock lock{sx_bind};
    pending_exec.reset();
    libprogram = nullptr;
    libkernel = nullptr;
    libc_internal = nullptr;
    obj_count = 0;
    next_handle = 1;
    next_lazy_plt_id = 1;
    tls_max = 0;
    tls_static_space = 0;
    tls_last_offset = 0;
    tls_last_size = 0;
    tls_static_size = 0;
    primary_tls_base = nullptr;
    host_tls_allocs.clear();
    tls_generation.store(1, std::memory_order_relaxed);
    ClearHleImportOverrides();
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

LibraryInfo* DynlibsInfo::FindObjByHandleLocked(s32 handle) const {
    const auto obj = std::ranges::find(objects, handle, &LibraryInfo::id);
    return obj == objects.end() ? nullptr : &*obj;
}

LibraryInfo* DynlibsInfo::FindObjByHandle(s32 handle) {
    std::shared_lock lock{sx_bind};
    return FindObjByHandleLocked(handle);
}

void DynlibsInfo::SetHeapApi(void* funcs[]) {
    std::scoped_lock lock{sx_bind};
    heap_api = reinterpret_cast<AppHeapAPI>(funcs);
}

static std::string_view Basename(std::string_view path) {
    if (const auto pos = path.rfind('/'); pos != std::string_view::npos) {
        return path.substr(pos + 1);
    }
    if (const auto pos = path.rfind('\\'); pos != std::string_view::npos) {
        return path.substr(pos + 1);
    }
    return path;
}

static std::string_view ModuleStem(std::string_view path) {
    auto name = Basename(path);
    if (name.ends_with(".sprx")) {
        name.remove_suffix(5);
    } else if (name.ends_with(".prx")) {
        name.remove_suffix(4);
    }
    return name;
}

static std::string_view Dirname(std::string_view path) {
    const auto pos = path.find_last_of("/\\");
    return pos == std::string_view::npos ? std::string_view{} : path.substr(0, pos);
}

LibraryInfo* DynlibsInfo::FindObjByPath(std::string_view path) const {
    const auto requested_name = Basename(path);
    const auto obj = std::ranges::find_if(objects, [&](const LibraryInfo& candidate) {
        return candidate.lib_path == path ||
               std::ranges::any_of(candidate.names, [&](const NameEntry& entry) {
                   return entry.name == path || entry.name == requested_name;
               });
    });
    return obj == objects.end() ? nullptr : &*obj;
}

s32 DynlibsInfo::AllocHandle() {
    return next_handle++;
}

DynlibsInfo::PendingObject DynlibsInfo::ObjNew(std::string_view path) {
    PendingObject obj{new LibraryInfo{}};
    obj->lib_path = std::string{path};
    obj->name = std::string{Basename(path)};
    obj->id = 0;
    obj->lazy_plt_id = next_lazy_plt_id++;
    if (next_lazy_plt_id > 0xfffffU) {
        next_lazy_plt_id = 1;
    }
    obj->memory = p_vmspace;
    return obj;
}

void DynlibsInfo::FreeObject(LibraryInfo* obj) {
    ReleasePerFileInfoObj(*obj);
    if (obj->hle_definition) {
        obj->hle_definition->imports_bound = false;
    }
    if (obj->hle_metadata_addr != 0 && obj->hle_metadata_size != 0 && obj->memory) {
        obj->memory->UnmapMemory(obj->hle_metadata_addr, obj->hle_metadata_size);
    }
    if (obj->image_base != 0 && obj->memory) {
        SelfUnloadImage(*obj->memory, obj->image_base, obj->mapsize);
    }
    delete obj;
}

void DynlibsInfo::ObjFree(LibraryInfo* obj) {
    if (True(obj->rtld_flags & RtldFlags::TlsDone) && obj->tls.offset == tls_last_offset) {
        tls_last_offset = obj->tls.offset - obj->tls.image_size;
        tls_last_size = 0;
    }
    FreeObject(obj);
}

LibraryInfo* DynlibsInfo::LinkObject(PendingObject obj) {
    auto* lib = obj.release();
    objects.push_back(*lib);
    ++obj_count;
    return lib;
}

static void RemoveFromObjList(Stailq<ObjListEntry>& list, const LibraryInfo* target) {
    ObjListEntry* previous = nullptr;
    for (auto& entry : list) {
        if (entry.obj == target) {
            delete list.unlink_after(previous);
            return;
        }
        previous = &entry;
    }
}

void DynlibsInfo::UnlinkObject(LibraryInfo& obj) {
    if (obj.ref_count != 0) {
        return;
    }
    RemoveFromObjList(list_global, &obj);
    for (auto& member : obj.dagmembers) {
        RemoveFromObjList(member.obj->dldags, &obj);
        if (member.obj != &obj) {
            UnlinkObject(*member.obj);
        }
    }
}

void DynlibsInfo::UnloadObject(LibraryInfo& root) {
    ASSERT_MSG(root.ref_count == 0, "Unloading a library with no refs");
    UnlinkObject(root);
    LibraryInfo* previous = objects.front();
    if (!previous) {
        return;
    }
    for (auto* lib = previous->next; lib != nullptr;) {
        auto* next = lib->next;
        if (lib->ref_count == 0) {
            if (lib->image_base != 0 && lib->memory) {
                SelfUnloadImage(*lib->memory, lib->image_base, lib->mapsize);
                lib->image_base = 0;
            }
            RemoveFromObjList(list_main, lib);
            objects.unlink_after(previous);
            --obj_count;
            ObjFree(lib);
        } else {
            previous = lib;
        }
        lib = next;
    }
}

static KernelError DynlibInitializePltGotEach(const LibraryInfo& obj) {
    if (!obj.rel_data) {
        return KernelError::Ok;
    }
    const auto& rel = *obj.rel_data;
    const auto within = [](VAddr address, VAddr start, u64 size) {
        return size >= sizeof(u64) && address >= start && address - start <= size - sizeof(u64);
    };
    if (obj.relro_addr != 0 && obj.relro_size != 0) {
        if (!obj.memory) {
            return KernelError::Fault;
        }
        if (const auto error =
                obj.memory->Protect(obj.relro_addr, obj.relro_size, MemoryProt::CpuReadWrite);
            error != KernelError::Ok) {
            LOG_ERROR(Core_Linker, "failed to make RELRO segment writable.");
            return error;
        }
    }

    KernelError error = KernelError::Ok;
    if (rel.jmp_relocation_table_size != 0 && rel.jmp_relocation_table != nullptr) {
        const size_t count = rel.jmp_relocation_table_size / sizeof(elf_relocation);
        for (size_t i = 0; i < count; ++i) {
            const auto& entry = rel.jmp_relocation_table[i];
            if (entry.rel_offset > std::numeric_limits<VAddr>::max() - obj.relocbase) {
                error = KernelError::NoExec;
                break;
            }
            const auto where = obj.relocbase + entry.rel_offset;
            if (!within(where, obj.data_addr, obj.data_size) &&
                (obj.relro_addr == 0 || !within(where, obj.relro_addr, obj.relro_size))) {
                error = KernelError::NoExec;
                break;
            }
            const u64 lazy_binding_value = MakeLazyPltMarker(obj.lazy_plt_id, static_cast<u32>(i));
            std::memcpy(reinterpret_cast<void*>(where), &lazy_binding_value,
                        sizeof(lazy_binding_value));
        }
    }

    if (obj.relro_addr != 0 && obj.relro_size != 0) {
        if (obj.memory->Protect(obj.relro_addr, obj.relro_size, MemoryProt::CpuRead) !=
            KernelError::Ok) {
            LOG_ERROR(Core_Linker, "failed to make RELRO segment read-only.");
        }
    }
    return error;
}

static void AllocateReloBits(LibraryInfo& obj) {
    if (!obj.rel_data) {
        return;
    }
    const auto& rel = *obj.rel_data;
    const u32 relocation_count = static_cast<u32>(
        (rel.relocation_table_size + rel.jmp_relocation_table_size) / sizeof(elf_relocation));
    obj.relo_bits_process.resize((relocation_count + 63) / 64);
}

LibraryInfo* DynlibsInfo::DoLoadObject(std::string_view requested_path,
                                       std::string_view resolved_path, KernelError& error,
                                       bool wire) {
    auto obj = ObjNew(resolved_path);
    error = SelfLoadSharedObject(*obj, wire);
    if (error != KernelError::Ok) {
        return nullptr;
    }
    auto add_name = [&obj](std::string_view name) {
        if (!name.empty() && !std::ranges::contains(obj->names, name, &NameEntry::name)) {
            obj->names.push_back(*new NameEntry{}).name = std::string{name};
        }
    };
    add_name(Basename(requested_path));
    add_name(Basename(resolved_path));
    if (obj->tls.image_size == 0) {
        obj->tls.modid = 0;
    } else {
        u32 candidate = 1;
        while (candidate <= tls_max &&
               std::ranges::any_of(objects, [candidate](const LibraryInfo& loaded) {
                   return loaded.tls.modid == candidate;
               })) {
            ++candidate;
        }
        if (candidate > tls_max) {
            tls_max = candidate;
        }
        obj->tls.modid = candidate;
    }
    error = DigestDynamic(*obj);
    if (error != KernelError::Ok) {
        LOG_ERROR(Core_Linker, "DigestDynamic failed rv={}", error);
        return nullptr;
    }
    error = DynlibInitializePltGotEach(*obj);
    if (error != KernelError::Ok) {
        LOG_ERROR(Core_Linker, "DynlibInitializePltGotEach failed rv={}", error);
        return nullptr;
    }
    if (obj->textrel) {
        LOG_ERROR(Core_Linker, "{} has impure text", obj->lib_path);
        error = KernelError::Inval;
        return nullptr;
    }
    AllocateReloBits(*obj);
    return LinkObject(std::move(obj));
}

void DynlibsInfo::DiscardExecObject() {
    std::scoped_lock lock{sx_bind};
    if (pending_exec && libprogram == pending_exec.get()) {
        libprogram = nullptr;
    }
    pending_exec.reset();
}

void DynlibsInfo::AbortExec() {
    std::scoped_lock lock{sx_bind};
    while (auto* entry = list_global.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* entry = list_main.unlink_after(nullptr)) {
        delete entry;
    }
    while (auto* object = objects.unlink_after(nullptr)) {
        if (object->hle_definition) {
            object->hle_definition->imports_bound = false;
        }
        ObjFree(object);
    }
    pending_exec.reset();
    libprogram = libkernel = libc_internal = nullptr;
    sym_zero = {};
    obj_count = sdk_version = bits = 0;
    next_handle = 1;
    next_lazy_plt_id = 1;
    tls_max = 0;
    tls_last_offset = tls_last_size = tls_static_size = tls_static_space = 0;
    primary_tls_base = nullptr;
    host_tls_allocs.clear();
    tls_generation.store(1, std::memory_order_relaxed);
    ClearHleImportOverrides();
    if (!owner_proc || owner_proc == &PrimaryProc()) {
        p_vmspace->SetSdkVersion(0);
    }
}

KernelError DynlibsInfo::ProcInitializeStep1(ExecImageParams& image, LibraryInfo*& object) {
    object = nullptr;
    std::call_once(lazy_plt_handler_once, [] {
        Signals::Instance()->RegisterAccessViolationHandler(
            +[](void* context, void*) { return CurProc().p_dynlib.ResolveLazyPlt(context); }, 1);
    });
    std::scoped_lock lock{sx_bind};
    if (libprogram || pending_exec || image.lib_path.empty()) {
        return KernelError::Inval;
    }

    auto lib = ObjNew(image.lib_path);
    lib->elf = std::move(image.elf);
    lib->image_base = std::exchange(image.image_base, 0);
    lib->mapsize = image.mapsize;
    lib->relocbase = image.relocbase;
    lib->mapbase = image.mapbase;
    lib->text_size = image.text_size;
    lib->data_addr = image.data_addr;
    lib->data_size = image.data_size;
    lib->proc_param_virtual_addr = image.proc_param_virtual_addr;
    lib->proc_param_size = image.proc_param_size;
    lib->module_param_virtual_addr = image.module_param_virtual_addr;
    lib->module_param_size = image.module_param_size;
    lib->interpreter_path = std::move(image.interpreter_path);
    lib->eh_frame_hdr_addr = image.eh_frame_hdr_addr;
    lib->eh_frame_hdr_size = image.eh_frame_hdr_size;
    if (lib->eh_frame_hdr_addr != 0 && lib->eh_frame_hdr_size != 0) {
        Elf64GetEhFrameInfo(lib->eh_frame_hdr_addr, lib->eh_frame_hdr_size, 0, lib->mapbase,
                            lib->mapbase + lib->text_size, lib->eh_frame_addr, lib->eh_frame_size);
    }
    lib->tls = image.tls;
    lib->tls.modid = 1;
    lib->relro_addr = image.relro_addr;
    lib->relro_size = image.relro_size;
    lib->info = image.info;
    lib->rtld_flags |= RtldFlags::MainProgram;

    pending_exec = std::move(lib);
    libprogram = pending_exec.get();
    const auto headers = libprogram->elf.GetProgramHeader();
    const bool has_dynamic =
        std::ranges::any_of(headers, [](const auto& phdr) { return phdr.p_type == PT_DYNAMIC; });
    if (has_dynamic) {
        if (const auto error = AcquirePerFileInfoObj(*libprogram); error != KernelError::Ok) {
            libprogram = nullptr;
            pending_exec.reset();
            return error;
        }
    } else {
        const auto dynlib_phdr =
            std::ranges::find(headers, PT_SCE_DYNLIBDATA, &elf_program_header::p_type);
        if (dynlib_phdr != headers.end() &&
            dynlib_phdr->p_filesz >= libprogram->info.fingerprint.size()) {
            libprogram->elf.TryLoadSegment(
                std::bit_cast<VAddr>(libprogram->info.fingerprint.data()), dynlib_phdr->p_offset,
                libprogram->info.fingerprint.size());
        }
    }
    tls_max = std::max(tls_max, 1u);
    object = libprogram;
    return KernelError::Ok;
}

KernelError DynlibsInfo::ProcInitializeStep2() {
    std::scoped_lock lock{sx_bind};
    if (!pending_exec || libprogram != pending_exec.get()) {
        return KernelError::Inval;
    }
    auto* obj = pending_exec.get();
    if (obj->IsDynamic()) {
        if (const auto error = DigestDynamic(*obj); error != KernelError::Ok) {
            return error;
        }
        obj->rtld_flags |= RtldFlags::InitList;
        sym_zero.st_info = STB_GLOBAL << 4;
        sym_zero.st_value = 0 - obj->relocbase;
        AllocateReloBits(*obj);
    }
    libprogram = LinkObject(std::move(pending_exec));
    return KernelError::Ok;
}

void DynlibsInfo::CopyExecutableSdkVersion() {
    std::scoped_lock lock{sx_bind};
    if (!libprogram) {
        return;
    }
    constexpr auto sdk_offset = offsetof(OrbisProcParam, sdk_version);
    sdk_version = 0;
    if (libprogram->proc_param_virtual_addr &&
        libprogram->proc_param_size >= sdk_offset + sizeof(sdk_version)) {
        std::memcpy(&sdk_version,
                    reinterpret_cast<const void*>(libprogram->proc_param_virtual_addr + sdk_offset),
                    sizeof(sdk_version));
    }
    if (!owner_proc || owner_proc == &PrimaryProc()) {
        libprogram->memory->SetSdkVersion(sdk_version);
    }
}

KernelError DynlibsInfo::ProcInitializeStep3(const Libraries::HleModuleRegistry& hle_modules,
                                             VAddr& entry_addr) {
    if (sdk_version < Common::ElfInfo::FW_500) {
        bits |= DynlibsInfoLegacySdk;
    }
    if (!libprogram->IsDynamic()) {
        return KernelError::Ok;
    }
    list_main.push_back(*new ObjListEntry{}).obj = libprogram;

    const auto load_module = [&](std::string_view name, KernelError& error,
                                 bool allow_lle) -> LibraryInfo* {
        error = KernelError::Ok;
        LibraryInfo* object = nullptr;
        if (allow_lle) {
            std::scoped_lock lock{sx_bind};
            PreloadFlags flags = PreloadFlags::SkipCallerDir;
            if (!is_system_proc &&
                p_vmspace->GetVmMap().GetProcessBudget() == BudgetPtype::BigApp) {
                flags |= PreloadFlags::Wire;
            }
            object = PreloadPrxModules("/system/common/lib/" + std::string{name}, libprogram, flags,
                                       false, error);
            if (!object && error != KernelError::NoEnt) {
                return nullptr;
            }
        }
        if (!object) {
            const auto* definition = hle_modules.FindModule(name);
            if (!definition) {
                error = KernelError::NoEnt;
                return nullptr;
            }
            std::scoped_lock lock{sx_bind};
            object = CreateHleModule(*definition, error);
            if (!object) {
                return nullptr;
            }
        }
        if (!std::ranges::contains(list_main, object, &ObjListEntry::obj)) {
            list_main.push_back(*new ObjListEntry{}).obj = object;
        }
        return object;
    };

    KernelError error{};
    libkernel = load_module("libkernel.sprx", error, false);
    if (!libkernel) {
        return error;
    }
    libc_internal = load_module("libSceLibcInternal.sprx", error, true);
    if (!libc_internal) {
        return error;
    }

    if (!libkernel->is_hle) {
        entry_addr = libkernel->GetEntryAddr();
    }

    LoadCustomModules();

    {
        std::scoped_lock lock{sx_bind};
        for (const auto& entry : list_main) {
            if (const KernelError error = BindHleImports(entry.obj->hle_definition);
                error != KernelError::Ok) {
                return error;
            }
            ++entry.obj->ref_count;
            if (entry.obj->dagmembers.begin() == entry.obj->dagmembers.end()) {
                entry.obj->dagmembers.push_back(*new ObjListEntry{}).obj = entry.obj;
            }
            if (entry.obj->dldags.begin() == entry.obj->dldags.end()) {
                entry.obj->dldags.push_back(*new ObjListEntry{}).obj = entry.obj;
            }
            entry.obj->rtld_flags |= RtldFlags::DagInited;
            if (const auto error = DynlibInitializePltGotEach(*entry.obj);
                error != KernelError::Ok) {
                return error;
            }
        }
        for (auto& obj : objects) {
            if (&obj != libprogram && obj.id == 0) {
                obj.id = AllocHandle();
            }
        }
    }
    for (const auto& entry : list_main) {
        Devtools::Widget::ModuleList::AddModule(entry.obj->name, entry.obj->lib_path);
    }
    return KernelError::Ok;
}

void DynlibsInfo::LoadCustomModules() {
    const auto* proc = TryCurProc();
    const std::string_view title_id = (proc != nullptr && !proc->cusa_name.empty())
                                          ? std::string_view{proc->cusa_name}
                                          : Common::ElfInfo::Instance().GameSerial();
    if (title_id.empty()) {
        return;
    }
    const auto custom_module_directory =
        Common::FS::GetUserPath(Common::FS::PathType::CustomModulesDir) / title_id;
    std::error_code filesystem_error;
    std::filesystem::create_directories(custom_module_directory, filesystem_error);
    if (filesystem_error) {
        LOG_ERROR(Core_Linker, "Failed to create custom module directory {}: {}",
                  custom_module_directory.string(), filesystem_error.message());
    } else {
        auto* mounts = Common::Singleton<FileSys::MntPoints>::Instance();
        mounts->Mount(custom_module_directory, "/custom_modules");
        const std::filesystem::directory_iterator end;
        for (std::filesystem::directory_iterator entries{custom_module_directory, filesystem_error};
             !filesystem_error && entries != end; entries.increment(filesystem_error)) {
            const auto entry = *entries;
            if (!entry.is_regular_file(filesystem_error) || filesystem_error) {
                filesystem_error.clear();
                continue;
            }

            const std::string guest_path = "/custom_modules/" + entry.path().filename().string();
            KernelError preload_error{};
            LibraryInfo* object = nullptr;
            {
                std::scoped_lock lock{sx_bind};
                object = PreloadPrxModules(guest_path, libprogram, PreloadFlags::None, false,
                                           preload_error);
                if (object && !std::ranges::contains(list_main, object, &ObjListEntry::obj)) {
                    list_main.push_back(*new ObjListEntry{}).obj = object;
                }
            }
            if (!object) {
                LOG_ERROR(Core_Linker, "Failed to preload custom module {}: {}",
                          entry.path().string(), preload_error);
            } else {
                LOG_INFO(Core_Linker, "Preloaded custom module: {}", entry.path().string());
            }
        }
        if (filesystem_error) {
            LOG_ERROR(Core_Linker, "Failed to enumerate custom module directory {}: {}",
                      custom_module_directory.string(), filesystem_error.message());
        }
    }
}

void DynlibsInfo::InitDag(LibraryInfo& root, u32 object_count) {
    if (True(root.rtld_flags & RtldFlags::DagInited)) {
        return;
    }
    auto donelist = std::make_unique_for_overwrite<LibraryInfo*[]>(std::max(object_count, 1u));
    root.dldags.push_back(*new ObjListEntry{}).obj = &root;
    root.dagmembers.push_back(*new ObjListEntry{}).obj = &root;
    u32 count_nz{};
    if (object_count != 0) {
        donelist[count_nz++] = &root;
    }
    for (const auto& member : root.dagmembers) {
        for (const auto& needed : member.obj->needed) {
            if (!needed.obj) {
                continue;
            }
            bool found{};
            for (u32 i = 0; i < count_nz; ++i) {
                if (donelist[i] == needed.obj) {
                    found = true;
                    break;
                }
            }
            if (found) {
                continue;
            }
            if (count_nz < object_count) {
                donelist[count_nz++] = needed.obj;
            }
            needed.obj->dldags.push_back(*new ObjListEntry{}).obj = &root;
            root.dagmembers.push_back(*new ObjListEntry{}).obj = needed.obj;
        }
    }
    root.rtld_flags |= RtldFlags::DagInited;
}

void DynlibsInfo::RefDag(LibraryInfo& root) {
    ASSERT_MSG(True(root.rtld_flags & RtldFlags::DagInited), "DAG is not initialized");
    for (const auto& member : root.dagmembers) {
        ++member.obj->ref_count;
    }
}

void DynlibsInfo::UnrefDag(LibraryInfo& root) {
    ASSERT_MSG(True(root.rtld_flags & RtldFlags::DagInited), "DAG is not initialized");
    for (const auto& member : root.dagmembers) {
        if (member.obj->ref_count > 0) {
            --member.obj->ref_count;
        }
    }
}

void DynlibsInfo::SetLoadPrxFlags(LibraryInfo& object, u32 flags) {
    object.rtld_flags &= ~(RtldFlags::JumpSlotsDone | RtldFlags::OnFiniList);
    if (flags & 0x20000) {
        object.rtld_flags |= RtldFlags::JumpSlotsDone;
    }
    if (flags & 0x40000) {
        object.rtld_flags |= RtldFlags::OnFiniList;
    }
}

static bool IsSystemModulePath(std::string_view module_path) {
    const auto sandbox = std::string{"/"} + Libraries::Kernel::sceKernelGetFsSandboxRandomWord();
    return module_path.starts_with("/system/") || module_path.starts_with("/system_ex/") ||
           module_path.starts_with("/sys/") || module_path.starts_with(sandbox + "/common/lib/") ||
           module_path.starts_with(sandbox + "/priv/lib/") ||
           module_path.starts_with(sandbox + "/common_ex/lib/") ||
           module_path.starts_with(sandbox + "/priv_ex/lib/");
}

LibraryInfo* DynlibsInfo::PreloadPrxModules(std::string_view requested_path, LibraryInfo* caller,
                                            PreloadFlags flags, bool relative, KernelError& error) {
    const bool absolute = requested_path.starts_with('/');
    const bool has_directory = requested_path.contains('/');
    const auto requested_name = Basename(requested_path);

    if (!relative) {
        const auto existing = std::ranges::find_if(objects, [&](const LibraryInfo& object) {
            return &object != libprogram &&
                   std::ranges::contains(object.names, requested_name, &NameEntry::name);
        });
        if (existing != objects.end()) {
            error = KernelError::Ok;
            return &*existing;
        }
    }
    if (!absolute && sdk_version >= Common::ElfInfo::FW_400) {
        const bool is_web_core = libprogram && libprogram->name.contains("web_core.elf");
        const bool web_core_allowed =
            is_web_core &&
            (requested_path == "libScePigletv2VSH.sprx" || requested_path == "libSceSysCore.sprx" ||
             requested_path == "libSceVideoCoreServerInterface.sprx");
        const bool system_prx_allowed =
            is_system_proc &&
            (requested_path == "libSceAppInstUtil.prx" || requested_path == "libSceRegMgr.prx" ||
             requested_path == "libSceNpCommon.prx" || requested_path == "libSceNpManager.prx" ||
             requested_path == "libSceUserService.prx" ||
             requested_path == "libSceLoginMgrServer.prx" || requested_path == "libSceIme.prx" ||
             requested_path == "libSceImeDialog.prx");
        if (!web_core_allowed && !system_prx_allowed) {
            error = KernelError::NoEnt;
            return nullptr;
        }
    }

    std::string resolved_path;
    auto* mounts = Common::Singleton<FileSys::MntPoints>::Instance();
    bool need_system_search = !has_directory;
    bool resolved_exists = false;
    if (has_directory) {
        std::error_code ec;
        const bool direct_exists =
            (requested_path.starts_with('/') && mounts->Exists(requested_path)) ||
            std::filesystem::is_regular_file(requested_path, ec);
        if (direct_exists || !IsSystemModulePath(requested_path)) {
            resolved_path = requested_path;
            resolved_exists = direct_exists;
        } else {
            need_system_search = true;
        }
    }
    if (need_system_search) {
        const std::string_view search_name = requested_name;
        const auto try_path = [&](std::string_view candidate) {
            static constexpr size_t PathMax = 0x400;
            if (candidate.size() >= PathMax || !mounts->Exists(candidate)) {
                return false;
            }
            resolved_path = candidate;
            return true;
        };

        bool found = false;
        if (!has_directory && False(flags & PreloadFlags::SkipCallerDir)) {
            found = try_path(fmt::format("{}/{}", Dirname(caller->lib_path), search_name));
        }
        if (!found) {
            found = try_path(fmt::format("/system/priv/lib/{}", search_name));
        }
        if (!found) {
            found = try_path(fmt::format("/system/common/lib/{}", search_name));
        }
        if (!found) {
            found = try_path(fmt::format("/system_ex/priv_ex/lib/{}", search_name));
        }
        if (!found) {
            found = try_path(fmt::format("/system_ex/common_ex/lib/{}", search_name));
        }
        if (!found && (is_system_proc || IsSystemModulePath(requested_path)) &&
            search_name.ends_with(".prx")) {
            const std::string_view stem = search_name.substr(0, search_name.size() - 4);
            found = try_path(fmt::format("/system/priv/lib/{}.sprx", stem)) ||
                    try_path(fmt::format("/system/common/lib/{}.sprx", stem)) ||
                    try_path(fmt::format("/system_ex/priv_ex/lib/{}.sprx", stem)) ||
                    try_path(fmt::format("/system_ex/common_ex/lib/{}.sprx", stem));
        }
        if (!found) {
            std::error_code ec;
            const auto& sys_dir = EmulatorSettings.GetSysModulesDir();
            const auto rel = std::filesystem::path(search_name).filename();
            const auto candidate = sys_dir / rel;
            if (!rel.empty() && std::filesystem::is_regular_file(candidate, ec)) {
                resolved_path = candidate.generic_string();
                found = true;
            } else if ((is_system_proc || IsSystemModulePath(requested_path)) &&
                       search_name.ends_with(".prx")) {
                const auto sprx_candidate =
                    sys_dir /
                    (std::string{search_name.substr(0, search_name.size() - 4)} + ".sprx");
                if (std::filesystem::is_regular_file(sprx_candidate, ec)) {
                    resolved_path = sprx_candidate.generic_string();
                    found = true;
                }
            }
        }
        if (!found) {
            error = KernelError::NoEnt;
            return nullptr;
        }
        resolved_exists = true;
    }

    const auto resolve_host_path = [mounts](std::string_view path) -> std::filesystem::path {
        if (path.starts_with('/')) {
            if (const auto host = mounts->GetHostPath(path); !host.empty()) {
                return host;
            }
        }
        return std::filesystem::path{path};
    };
    const std::filesystem::path resolved_host =
        resolved_exists ? resolve_host_path(resolved_path) : std::filesystem::path{};

    // Match by exact resolved path or equivalent existing host file so aliased mounts
    // (/sys/* vs /system/*) reuse the loaded image while missing /app0/ probes still fail.
    const auto existing = std::ranges::find_if(objects, [&](const LibraryInfo& candidate) {
        if (&candidate == libprogram) {
            return false;
        }
        if (candidate.lib_path == resolved_path) {
            return true;
        }
        if (!resolved_exists || candidate.is_hle || resolved_host.empty()) {
            return false;
        }
        const auto candidate_host = resolve_host_path(candidate.lib_path);
        if (candidate_host.empty()) {
            return false;
        }
        if (candidate_host == resolved_host) {
            return true;
        }
        std::error_code eq_ec;
        return std::filesystem::equivalent(candidate_host, resolved_host, eq_ec);
    });
    if (existing != objects.end()) {
        error = KernelError::Ok;
        return &*existing;
    }

    const bool wire = True(flags & PreloadFlags::Wire);
    return DoLoadObject(requested_path, resolved_path, error, wire);
}

KernelError DynlibsInfo::LoadPrx(std::string_view path, LibraryInfo*& obj, u32 flags) {
    const auto exact = std::ranges::find_if(objects, [&](const LibraryInfo& object) {
        return &object != libprogram && object.lib_path == path;
    });
    obj = exact == objects.end() ? nullptr : &*exact;
    if (!obj) {
        KernelError error{};
        PreloadFlags preload_flags = PreloadFlags::DlOpen;
        if ((flags & 1U) != 0) {
            preload_flags |= PreloadFlags::Wire;
        }
        if ((flags & (1U << 16)) != 0) {
            preload_flags |= PreloadFlags::SkipCallerDir;
        }
        const bool relative = path.contains('/');
        obj = PreloadPrxModules(path, libprogram, preload_flags, relative, error);
        if (!obj) {
            return error;
        }
    }

    if (!std::ranges::contains(list_global, obj, &ObjListEntry::obj)) {
        list_global.push_back(*new ObjListEntry{}).obj = obj;
    }

    if (obj->ref_count == 0) {
        SetLoadPrxFlags(*obj, flags);
        LinkNeededObjectsLocked();
        InitDag(*obj, obj_count);
        RefDag(*obj);
        if (const auto relocate_error = RelocateObject(obj); relocate_error != KernelError::Ok) {
            UnrefDag(*obj);
            if (obj->ref_count == 0) {
                UnloadObject(*obj);
            }
            obj = nullptr;
            return relocate_error;
        }
        Devtools::Widget::ModuleList::AddModule(obj->name, obj->lib_path);
    } else {
        RefDag(*obj);
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::UnlinkNonPltRelocEach(LibraryInfo& obj, LibraryInfo& root) {
    if (!obj.rel_data) {
        return KernelError::Ok;
    }
    const auto& rel = *obj.rel_data;
    if (!rel.relocation_table || rel.relocation_table_size == 0) {
        return KernelError::Ok;
    }
    const auto base = obj.GetRelocBase();
    const u32 count = static_cast<u32>(rel.relocation_table_size / sizeof(elf_relocation));
    for (u32 i = 0; i < count; ++i) {
        if (!obj.TestReloBit(i)) {
            continue;
        }
        const auto& rela = rel.relocation_table[i];
        const auto def = FindSymDef(obj, rela.GetSymbol(), false);
        if (!def.symbol || def.object != &root) {
            continue;
        }

        const auto type = rela.GetType();
        const auto where = base + rela.rel_offset;
        u64 value{};
        size_t width{};
        switch (type) {
        case R_X86_64_NONE:
            continue;
        case R_X86_64_64:
        case R_X86_64_GLOB_DAT:
        case R_X86_64_RELATIVE:
        case R_X86_64_TPOFF64:
            value = 0x840000000ULL;
            width = sizeof(u64);
            break;
        case R_X86_64_PC32:
        case R_X86_64_TPOFF32:
            value = 0x40000000U;
            width = sizeof(u32);
            break;
        case R_X86_64_COPY:
            if (False(obj.rtld_flags & RtldFlags::MainProgram)) {
                LOG_ERROR(Core_Linker, "Unexpected R_X86_64_COPY relocation in {}", obj.name);
                return KernelError::NoExec;
            }
            continue;
        case R_X86_64_DTPMOD64:
        case R_X86_64_DTPOFF64:
            value = 0;
            width = sizeof(u64);
            break;
        case R_X86_64_DTPOFF32:
            value = 0;
            width = sizeof(u32);
            break;
        default:
            LOG_ERROR(Core_Linker, "Unsupported relocation type {} in non-PLT unlink for {}", type,
                      obj.name);
            return KernelError::NoExec;
        }
        if (const auto error = RelocateTextOrDataSegment(obj, &value, where, width);
            error != KernelError::Ok) {
            LOG_ERROR(Core_Linker, "Non-PLT unlink write failed in {} at {:#x}: {:#x}", obj.name,
                      where, error);
            return error;
        }
        obj.ClearReloBit(i);
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::UnlinkPltRelocEach(LibraryInfo& obj, LibraryInfo& root) {
    if (!obj.rel_data) {
        return KernelError::Ok;
    }
    const auto& rel = *obj.rel_data;
    if (!rel.jmp_relocation_table || rel.jmp_relocation_table_size == 0) {
        return KernelError::Ok;
    }
    const auto base = obj.GetRelocBase();
    const u32 rela_count = static_cast<u32>(rel.relocation_table_size / sizeof(elf_relocation));
    const u32 plt_count = static_cast<u32>(rel.jmp_relocation_table_size / sizeof(elf_relocation));
    for (u32 i = 0; i < plt_count; ++i) {
        if (!obj.TestReloBit(rela_count + i)) {
            continue;
        }
        const auto& rela = rel.jmp_relocation_table[i];
        if (rela.GetType() != R_X86_64_JUMP_SLOT) {
            LOG_ERROR(Core_Linker, "Unexpected PLT relocation type {} in {}", rela.GetType(),
                      obj.name);
            return KernelError::NoExec;
        }
        const auto def = FindSymDef(obj, rela.GetSymbol(), true);
        if (!def.symbol || def.object != &root) {
            continue;
        }

        const auto where = base + rela.rel_offset;
        const u64 lazy_binding_value = MakeLazyPltMarker(obj.lazy_plt_id, i);
        if (const auto error =
                RelocateTextOrDataSegment(obj, &lazy_binding_value, where, sizeof(u64));
            error != KernelError::Ok) {
            LOG_ERROR(Core_Linker, "PLT unlink write failed in {} at {:#x}: {:#x}", obj.name, where,
                      error);
            return error;
        }
        obj.ClearReloBit(rela_count + i);
    }
    return KernelError::Ok;
}

void DynlibsInfo::UnlinkImportedSymbols(LibraryInfo& root) {
    const auto* root_module = root.GetSubModule(0);
    if (!root_module) {
        return;
    }
    const auto root_module_name = root.ObjGetStr(root_module->name_offset);
    if (root_module_name.empty()) {
        return;
    }

    if (ChangeRelroProtectionAll(MemoryProt::CpuRead | MemoryProt::CpuWrite) != KernelError::Ok) {
        return;
    }
    for (auto& entry : objects) {
        if (&entry == &root || entry.is_hle || !entry.rel_data) {
            continue;
        }
        const bool imports_root =
            std::ranges::any_of(entry.lib_modules, [&](const LibraryEntry& mod) {
                return mod.id != 0 && entry.ObjGetStr(mod.name_offset) == root_module_name;
            });
        if (!imports_root) {
            continue;
        }
        if (UnlinkNonPltRelocEach(entry, root) != KernelError::Ok ||
            UnlinkPltRelocEach(entry, root) != KernelError::Ok) {
            break;
        }
    }
    ChangeRelroProtectionAll(MemoryProt::CpuRead);
}

KernelError DynlibsInfo::UnloadPrx(s32 handle) {
    std::scoped_lock lk{sx_bind};
    auto* root = FindObjByHandleLocked(handle);
    if (!root) {
        return KernelError::Srch;
    }
    const u32 ref_count = root->ref_count;
    if (ref_count == 0) {
        LOG_ERROR(Core_Linker, "Invalid shared object handle {:#x}", root->id);
        return KernelError::Srch;
    }
    UnrefDag(*root);
    if (ref_count != 1) {
        return KernelError::Ok;
    }
    UnlinkImportedSymbols(*root);
    UnloadObject(*root);
    return KernelError::Ok;
}

LibraryInfo* DynlibsInfo::GetLibByAddr(VAddr address, u32 segment_flags) {
    std::shared_lock lk{sx_bind};
    for (auto& entry : objects) {
        auto* module = &entry;
        const bool in_text = (segment_flags & 1) != 0 && address >= module->mapbase &&
                             address - module->mapbase < module->text_size;
        const bool in_data = (segment_flags & 2) != 0 && address >= module->data_addr &&
                             address - module->data_addr < module->data_size;
        const bool in_relro = (segment_flags & 4) != 0 && address >= module->relro_addr &&
                              address - module->relro_addr < module->relro_size;
        if (in_text || in_data || in_relro) {
            return module;
        }
    }
    return nullptr;
}

void* DynlibsInfo::Dlsym(s32 handle, std::string_view name, bool encoded) {
    std::scoped_lock lk{sx_bind};
    auto* object = FindObjByHandleLocked(handle);
    if (!object) {
        return nullptr;
    }
    return DoDlsym(*object, name, encoded);
}

void DynlibsInfo::LinkNeededObjectsLocked() {
    auto find_loaded_by_name = [&](std::string_view name) -> LibraryInfo* {
        const auto req_base = Basename(name);
        const auto req_stem = ModuleStem(name);
        for (auto& obj : objects) {
            if (obj.lib_path == name || Basename(obj.lib_path) == req_base) {
                return &obj;
            }
            for (const auto& alias : obj.names) {
                if (alias.name == req_base || alias.name == req_stem) {
                    return &obj;
                }
            }
        }
        return nullptr;
    };
    for (auto& obj : objects) {
        for (auto& needed_entry : obj.needed) {
            if (!needed_entry.obj && !needed_entry.name.empty()) {
                needed_entry.obj = find_loaded_by_name(needed_entry.name);
            }
        }
    }
}

void DynlibsInfo::RefreshNeededAndDag(LibraryInfo& root) {
    std::scoped_lock lock{sx_bind};
    LinkNeededObjectsLocked();
    if (True(root.rtld_flags & RtldFlags::DagInited)) {
        UnrefDag(root);
        for (auto& member : root.dagmembers) {
            RemoveFromObjList(member.obj->dldags, &root);
        }
        while (auto* entry = root.dagmembers.unlink_after(nullptr)) {
            delete entry;
        }
        root.rtld_flags &= ~RtldFlags::DagInited;
    }
    InitDag(root, obj_count);
    RefDag(root);
}

bool DynlibsInfo::HasLoadedModule(std::string_view name) {
    std::shared_lock lock{sx_bind};
    if (FindObjByPath(name) != nullptr) {
        return true;
    }
    const auto stem = ModuleStem(name);
    return FindObjByPath(stem) != nullptr ||
           FindObjByPath(std::string{stem} + ".sprx") != nullptr ||
           FindObjByPath(std::string{stem} + ".prx") != nullptr;
}

KernelError DynlibsInfo::LoadNeededSharedObjects() {
    LinkNeededObjectsLocked();
    for (auto& obj : objects) {
        InitDag(obj, obj_count);
        RefDag(obj);
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::AssignStaticTls(LibraryInfo& object) {
    auto& tls = object.tls;
    if (True(object.rtld_flags & RtldFlags::TlsDone)) {
        return KernelError::Ok;
    }

    if (tls.image_size != 0) {
        u64 tls_size = tls.image_size - 1;
        if (tls.modid != 1) {
            if (tls_size > std::numeric_limits<u64>::max() - tls_last_offset) {
                return KernelError::NoExec;
            }
            tls_size += tls_last_offset;
        }
        if (tls_size > std::numeric_limits<u64>::max() - tls.align) {
            return KernelError::NoExec;
        }
        const u64 offset = (u64{0} - tls.align) & (tls_size + tls.align);
        if (tls_static_space != 0 && offset > tls_static_space) {
            return KernelError::Ok;
        }
        if (offset > std::numeric_limits<u32>::max()) {
            return KernelError::NoExec;
        }
        tls.offset = static_cast<u32>(offset);
        tls_last_offset = offset;
        tls_last_size = tls.image_size;
        tls_static_size = std::max(tls_static_size, static_cast<size_t>(offset));
    }

    object.rtld_flags |= RtldFlags::TlsDone;
    return KernelError::Ok;
}

KernelError DynlibsInfo::LoadRelocate() {
    for (const auto& entry : list_main) {
        if (const auto error = AssignStaticTls(*entry.obj); error != KernelError::Ok) {
            return error;
        }
    }
    const auto error = RelocateObject(libprogram);
    if (error != KernelError::Ok) {
        LOG_ERROR(Core_Linker, "Relocation failed: {:#x}", error);
    }
    return error;
}

KernelError DynlibsInfo::RelocateObject(LibraryInfo* root) {
    if (!root) {
        return KernelError::Ok;
    }
    KernelError error = ChangeRelroProtectionAll(MemoryProt::CpuRead | MemoryProt::CpuWrite);
    if (error == KernelError::Ok) {
        const bool relocate_jmp_slots = False(root->rtld_flags & RtldFlags::JumpSlotsDone);
        error = RelocateOneObject(*root, relocate_jmp_slots);
        if (error == KernelError::Ok) {
            for (auto& entry : objects) {
                auto* object = &entry;
                if (object != root &&
                    (error = RelocateOneObject(*object, relocate_jmp_slots)) != KernelError::Ok) {
                    break;
                }
            }
        }
        ChangeRelroProtectionAll(MemoryProt::CpuRead);
    }
    return error;
}

KernelError DynlibsInfo::ChangeRelroProtectionAll(MemoryProt protection) {
    KernelError first_error = KernelError::Ok;
    for (auto& entry : objects) {
        auto* object = &entry;
        if (object->relro_addr != 0 && object->relro_size != 0) {
            const auto error = p_vmspace->GetVmMap().Protect(
                p_vmspace->GetDmemManager(), object->relro_addr,
                object->relro_addr + object->relro_size, protection, false);
            if (error != KernelError::Ok) {
                LOG_ERROR(Core_Linker, "Could not change RELRO protection for {}: {}", object->name,
                          error);
                if (first_error == KernelError::Ok) {
                    first_error = error;
                }
            }
        }
    }
    return first_error;
}

KernelError DynlibsInfo::RelocNonPlt(LibraryInfo& obj) {
    if (!obj.rel_data) {
        return KernelError::Ok;
    }
    const auto& rel = *obj.rel_data;
    if (rel.relocation_table_size == 0 || !rel.relocation_table) {
        return KernelError::Ok;
    }
    std::vector<SymDef> cache(rel.symbol_table_total_size / sizeof(elf_symbol));
    for (u32 i = 0; i < rel.relocation_table_size / sizeof(elf_relocation); ++i) {
        if (const auto error = RelocEntry(obj, rel.relocation_table[i], i, cache);
            error != KernelError::Ok) {
            return error;
        }
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::RelocJmpSlots(LibraryInfo& obj) {
    if (!obj.rel_data) {
        return KernelError::Ok;
    }
    const auto& rel = *obj.rel_data;
    if (rel.jmp_relocation_table_size == 0 || !rel.jmp_relocation_table) {
        return KernelError::Ok;
    }
    std::vector<SymDef> cache(rel.symbol_table_total_size / sizeof(elf_symbol));
    for (u32 i = 0; i < rel.jmp_relocation_table_size / sizeof(elf_relocation); ++i) {
        if (const auto error = RelocJmpSlot(obj, i, false, cache); error != KernelError::Ok) {
            return error;
        }
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::RelocJmpSlot(LibraryInfo& object, u32 index, bool from_fault,
                                      std::span<SymDef> cache) {
    if (!object.rel_data) {
        return from_fault ? KernelError::NoExec : KernelError::Ok;
    }
    const auto& rel = *object.rel_data;
    if (!rel.jmp_relocation_table ||
        index >= rel.jmp_relocation_table_size / sizeof(elf_relocation)) {
        return from_fault ? KernelError::NoExec : KernelError::Ok;
    }
    const u64 relocation_index = rel.relocation_table_size / sizeof(elf_relocation) + index;
    if (relocation_index > std::numeric_limits<u32>::max() ||
        relocation_index / 64 >= object.relo_bits_process.size()) {
        return KernelError::NoExec;
    }
    const auto count = static_cast<u32>(relocation_index);
    if (object.TestReloBit(count)) {
        return KernelError::Ok;
    }

    const auto& rela = rel.jmp_relocation_table[index];
    if (rela.GetType() != R_X86_64_JUMP_SLOT) {
        LOG_ERROR(Core_Linker, "Invalid PLT relocation {} in {}", index, object.name);
        return KernelError::NoExec;
    }

    const auto symbol_index = rela.GetSymbol();
    const auto definition = FindSymDef(object, symbol_index, true, cache);

    u64 data{};
    bool mark_relocation_done = true;
    if (definition.symbol && definition.object) {
        if (from_fault && False(object.rtld_flags & RtldFlags::JumpSlotsDone) &&
            False(definition.object->rtld_flags & RtldFlags::JumpSlotsDone)) {
            return KernelError::NoExec;
        }
        if (definition.symbol->GetVisibility() == STV_HIDDEN && definition.object != &object) {
            return from_fault ? KernelError::NoExec : KernelError::Ok;
        }
        data = definition.object->GetRelocBase() + rela.rel_addend + definition.symbol->st_value;
    } else {
        mark_relocation_done = ResolveStub(object, symbol_index, data);
        if (!mark_relocation_done && data == 0) {
            return from_fault ? KernelError::NoExec : KernelError::Ok;
        }
        data += rela.rel_addend;
    }

    const auto where = object.GetRelocBase() + rela.rel_offset;
    if (const auto error = RelocateTextOrDataSegment(object, &data, where, sizeof(u64));
        error != KernelError::Ok) {
        LOG_ERROR(Core_Linker, "PLT relocation write failed in {} at {:#x}: {:#x}", object.name,
                  where, error);
        return error;
    }
    if (mark_relocation_done) {
        object.SetReloBit(count);
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::RelocateOneObject(LibraryInfo& obj, bool relocate_jmp_slots) {
    if (const auto error = RelocNonPlt(obj); error != KernelError::Ok) {
        return error;
    }
    return relocate_jmp_slots ? RelocJmpSlots(obj) : KernelError::Ok;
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

struct SymLook {
    LibraryInfo* refobj;
    std::string_view name;
    std::string_view library;
    std::string_view module;
    bool mangled{};
    u32 hash{};
    bool in_plt{};
    std::optional<u16> library_version;
    std::optional<u8> symbol_type;
    SymDef def;
};

static u32 ElfHash(const SymLook& req) {
    u32 hash{};
    const auto hash_string = [&](std::string_view text) {
        for (const unsigned char ch : text) {
            hash = (hash << 4) + ch;
            const u32 high = hash & 0xf0000000;
            hash = (hash ^ (high >> 24)) & ~high;
        }
    };
    hash_string(req.name);
    if (!req.mangled && !req.library.empty() && !req.module.empty()) {
        hash_string("#");
        hash_string(req.library);
        hash_string("#");
        hash_string(req.module);
    }
    return hash;
}

static void InitSymLookHash(SymLook& req) {
    req.hash = ElfHash(req);
}

static const elf_symbol* SymLookObj(const SymLook& req, LibraryInfo& obj) {
    const auto matches = [&](const elf_symbol& sym) {
        const auto type = sym.GetType();
        if ((req.symbol_type && type != *req.symbol_type) ||
            (type > STT_FUN && type != STT_TLS && type != STT_SCE) ||
            (type != STT_TLS && sym.st_value == 0) ||
            (sym.st_shndx == 0 && (type != STT_FUN || req.in_plt))) {
            return false;
        }

        const auto raw_name = obj.ObjGetStr(sym.st_name);
        const auto name = ParseSymbolName(obj, raw_name);
        if (req.mangled) {
            if (!name || !name->mangled) {
                return raw_name == req.name;
            }
            const size_t library_offset = name->nid.size() + 1;
            const size_t module_offset = library_offset + name->library.size() + 1;
            return req.name.size() == module_offset + name->module.size() &&
                   req.name.substr(0, name->nid.size()) == name->nid &&
                   req.name[name->nid.size()] == '#' &&
                   req.name.substr(library_offset, name->library.size()) == name->library &&
                   req.name[library_offset + name->library.size()] == '#' &&
                   req.name.substr(module_offset) == name->module;
        }
        if (raw_name.substr(0, raw_name.find('#')) != req.name) {
            return false;
        }
        const bool has_lib_mod = !req.library.empty() && !req.module.empty();
        return name && name->mangled == has_lib_mod && name->library == req.library &&
               name->module == req.module &&
               (!req.library_version || name->library_version == *req.library_version);
    };

    if (!obj.rel_data) {
        return nullptr;
    }
    const auto& rel = *obj.rel_data;
    const auto symbols =
        std::span(rel.symbol_table, rel.symbol_table_total_size / sizeof(elf_symbol));
    if (rel.nbuckets == 0 || !rel.hash_table) {
        return nullptr;
    }

    const auto* buckets = static_cast<const u8*>(rel.hash_table) + 2 * sizeof(u32);
    const auto* chains = buckets + rel.nbuckets * sizeof(u32);
    const auto read = [](const u8* table, u32 index) {
        u32 value;
        std::memcpy(&value, table + index * sizeof(u32), sizeof(value));
        return value;
    };

    u32 index = read(buckets, req.hash % rel.nbuckets);
    for (u32 visited = 0;
         index && index < rel.nchains && index < symbols.size() && visited < rel.nchains;
         ++visited, index = read(chains, index)) {
        if (matches(symbols[index])) {
            return &symbols[index];
        }
    }
    return nullptr;
}

bool DynlibsInfo::LookupHleImportSymbol(std::string_view nid, std::string_view library,
                                        std::string_view module, u16 version, u8 symbol_type,
                                        VAddr& out_addr, LibraryInfo** out_provider) {
    SymLook request{
        .refobj = nullptr,
        .name = nid,
        .library = library,
        .module = module,
        .in_plt = true,
        .library_version = version,
        .symbol_type = symbol_type,
    };
    InitSymLookHash(request);
    const elf_symbol* weak = nullptr;
    LibraryInfo* weak_provider = nullptr;
    for (auto& provider : objects) {
        if (module == "libkernel" && &provider != libkernel) {
            continue;
        }
        if (const auto* symbol = SymLookObj(request, provider)) {
            if (symbol->GetBind() != STB_WEAK) {
                out_addr = provider.GetRelocBase() + symbol->st_value;
                if (out_provider) {
                    *out_provider = &provider;
                }
                return true;
            }
            if (!weak) {
                weak = symbol;
                weak_provider = &provider;
            }
        }
    }
    if (weak) {
        out_addr = weak_provider->GetRelocBase() + weak->st_value;
        if (out_provider) {
            *out_provider = weak_provider;
        }
        return true;
    }
    return false;
}

bool DynlibsInfo::ParseMangledSymbol(const LibraryInfo& obj, std::string_view name,
                                     std::string_view& nid, std::string_view& library,
                                     std::string_view& module) {
    const auto parsed = ParseSymbolName(obj, name);
    if (!parsed || !parsed->mangled) {
        return false;
    }
    nid = parsed->nid;
    library = parsed->library;
    module = parsed->module;
    return true;
}

struct DoneList {
    explicit DoneList(u32 capacity)
        : storage{std::make_unique_for_overwrite<LibraryInfo*[]>(capacity)}, objs{storage.get()},
          num_alloc{capacity} {}

    bool ContainsOrAppend(LibraryInfo* object) {
        for (u32 i = 0; i < num_used; ++i) {
            if (objs[i] == object) {
                return true;
            }
        }
        if (num_used < num_alloc) {
            objs[num_used++] = object;
        }
        return false;
    }

    std::unique_ptr<LibraryInfo*[]> storage;
    LibraryInfo** objs{};
    u32 num_alloc{};
    u32 num_used{};
};

static bool SymLookList(SymLook& req, const Stailq<ObjListEntry>& scope, DoneList& done) {
    std::string_view modname;
    if (!req.mangled) {
        modname = req.module;
    } else if (const auto pos = req.name.rfind('#'); pos != req.name.npos) {
        modname = req.name.substr(pos + 1);
    }

    for (const auto& entry : scope) {
        auto* obj = entry.obj;
        if (done.ContainsOrAppend(obj)) {
            continue;
        }

        if (!modname.empty()) {
            const auto* module = obj->GetSubModule(0);
            if (!module || obj->ObjGetStr(module->name_offset) != modname) {
                continue;
            }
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
    return req.def.symbol != nullptr;
}

void* DynlibsInfo::DoDlsym(LibraryInfo& object, std::string_view name, bool encoded,
                           std::string_view libname) {
    if (name.empty()) {
        return nullptr;
    }
    const auto search = [&](SymLook& req) -> void* {
        InitSymLookHash(req);
        DoneList done{obj_count};
        if (True(object.rtld_flags & RtldFlags::MainProgram)) {
            SymLookGlobal(req, done);
        } else {
            SymLookList(req, object.dagmembers, done);
        }
        if (!req.def.symbol) {
            return nullptr;
        }
        return reinterpret_cast<void*>(req.def.object->GetRelocBase() + req.def.symbol->st_value);
    };

    if (encoded) {
        SymLook req{.refobj = &object, .name = name};
        InitSymLookHash(req);
        const auto* sym = SymLookObj(req, object);
        if (!sym) {
            return nullptr;
        }
        return reinterpret_cast<void*>(object.GetRelocBase() + sym->st_value);
    }

    const auto nid = Kernel::ComputeNidString(name);
    const auto* module = object.GetSubModule(0);
    const auto module_name = module ? object.ObjGetStr(module->name_offset) : std::string_view{};
    const auto library_name = libname.empty() ? module_name : libname;
    SymLook named{
        .refobj = &object,
        .name = nid,
        .library = library_name,
        .module = module_name,
        .in_plt = false,
    };
    return search(named);
}

SymDef DynlibsInfo::SymLookDefault(SymLook& req) {
    DoneList done{obj_count};
    SymLookGlobal(req, done);
    for (const auto& root : req.refobj->dldags) {
        if (req.def.symbol && req.def.symbol->GetBind() != STB_WEAK) {
            break;
        }
        SymLookList(req, root.obj->dagmembers, done);
    }
    return req.def;
}

SymDef DynlibsInfo::FindSymDef(LibraryInfo& obj, u32 symnum, bool in_plt, std::span<SymDef> cache) {
    if (!obj.rel_data) {
        return {};
    }
    const auto& rel = *obj.rel_data;
    if (!rel.symbol_table || symnum >= rel.symbol_table_total_size / sizeof(elf_symbol)) {
        return {};
    }
    if (symnum < cache.size() && cache[symnum].symbol != nullptr) {
        return cache[symnum];
    }
    const auto& ref = rel.symbol_table[symnum];
    const auto name = obj.ObjGetStr(ref.st_name);
    if (ref.GetBind() == STB_LOCAL) {
        const SymDef local{&obj, &ref};
        if (symnum < cache.size()) {
            cache[symnum] = local;
        }
        return local;
    }
    if (ref.GetType() == STT_SECTION) {
        LOG_ERROR(Core_Linker, "Bogus symbol table entry in {}", obj.name);
        return {};
    }
    const auto miss = ref.GetBind() == STB_WEAK ? SymDef{libprogram, &sym_zero} : SymDef{};
    const auto parsed = ParseSymbolName(obj, name);
    std::string expanded_name;
    SymLook req{
        .refobj = &obj,
        .in_plt = in_plt,
    };
    if (bits & DynlibsInfoLegacySdk) {
        // Before SDK 5 find_symdef hashes the NID and resolves the encoded
        // library/module IDs through this objects import tables.
        req.name = parsed ? parsed->nid : name.substr(0, name.find('#'));
        if (parsed && parsed->mangled) {
            req.library = parsed->library;
            req.module = parsed->module;
        }
    } else {
        // SDK 5+ expands the encoded IDs to their names before hashing and
        // asks symlook_obj to compare expanded mangled names.
        req.mangled = true;
        if (parsed && parsed->mangled) {
            expanded_name.reserve(parsed->nid.size() + parsed->library.size() +
                                  parsed->module.size() + 2);
            expanded_name.append(parsed->nid);
            expanded_name.push_back('#');
            expanded_name.append(parsed->library);
            expanded_name.push_back('#');
            expanded_name.append(parsed->module);
            req.name = expanded_name;
        } else {
            req.name = name;
        }
    }
    InitSymLookHash(req);
    const auto result = SymLookDefault(req);
    const auto resolved = result.symbol ? result : miss;
    if (resolved.symbol && symnum < cache.size()) {
        cache[symnum] = resolved;
    }
    return resolved;
}

KernelError DynlibsInfo::RelocateTextOrDataSegment(const LibraryInfo& obj, const void* src,
                                                   VAddr dst, size_t size) const {
    const bool text_relocation = obj.textrel && dst >= obj.mapbase && size <= obj.text_size &&
                                 dst - obj.mapbase <= obj.text_size - size;
    if (text_relocation && sdk_version >= Common::ElfInfo::FW_170) {
        LOG_ERROR(Core_Linker, "Text relocation prohibited in {} at {:#x}", obj.name, dst);
        return KernelError::NoExec;
    }

    auto& memory = *p_vmspace;
    VAddr mapping_end{};
    u32 prot{};
    if (const auto error = memory.QueryProtection(dst, nullptr, &mapping_end, &prot);
        error != KernelError::Ok) {
        return error;
    }
    if (dst >= mapping_end || size > mapping_end - dst) {
        return KernelError::Fault;
    }
    const auto original_prot = static_cast<MemoryProt>(prot);
    if (True(original_prot & MemoryProt::CpuWrite)) {
        std::memcpy(reinterpret_cast<void*>(dst), src, size);
        return KernelError::Ok;
    }
    if (!text_relocation) {
        return KernelError::Fault;
    }
    if (const auto error = memory.Protect(dst, size, original_prot | MemoryProt::CpuWrite);
        error != KernelError::Ok) {
        return error;
    }
    std::memcpy(reinterpret_cast<void*>(dst), src, size);
    return memory.Protect(dst, size, original_prot);
}

KernelError DynlibsInfo::RelocEntry(LibraryInfo& object, const elf_relocation& rela, u32 index,
                                    std::span<SymDef> cache) {
    if (object.TestReloBit(index)) {
        return KernelError::Ok;
    }
    const auto type = rela.GetType();
    size_t width{};
    switch (type) {
    case R_X86_64_NONE:
        return KernelError::Ok;
    case R_X86_64_COPY:
        if (False(object.rtld_flags & RtldFlags::MainProgram)) {
            return KernelError::Ok;
        }
        LOG_ERROR(Core_Linker, "Unexpected COPY relocation in {}", object.name);
        return KernelError::NoExec;
    case R_X86_64_64:
    case R_X86_64_GLOB_DAT:
    case R_X86_64_RELATIVE:
    case R_X86_64_DTPMOD64:
    case R_X86_64_DTPOFF64:
    case R_X86_64_TPOFF64:
        width = sizeof(u64);
        break;
    case R_X86_64_PC32:
    case R_X86_64_DTPOFF32:
    case R_X86_64_TPOFF32:
        width = sizeof(u32);
        break;
    default:
        LOG_ERROR(Core_Linker, "Unsupported relocation type {} in {}", type, object.name);
        return KernelError::NoExec;
    }

    const auto offset = rela.rel_offset;
    const auto base = object.GetRelocBase();
    const auto where = base + offset;
    const auto addend = rela.rel_addend;

    const auto within_where = [where, width](VAddr start, u64 size) {
        return start != 0 && size >= width && where >= start && where - start <= size - width;
    };
    if (!within_where(object.mapbase, object.text_size) &&
        !within_where(object.data_addr, object.data_size) &&
        !within_where(object.relro_addr, object.relro_size)) {
        LOG_ERROR(Core_Linker, "Relocation outside mapped segments in {} at {:#x}", object.name,
                  where);
        return KernelError::NoExec;
    }

    u64 previous{};
    if (type == R_X86_64_DTPMOD64 || type == R_X86_64_DTPOFF64 || type == R_X86_64_DTPOFF32) {
        VAddr mapping_end{};
        u32 prot{};
        if (const auto error = p_vmspace->QueryProtection(where, nullptr, &mapping_end, &prot);
            error != KernelError::Ok || where >= mapping_end || width > mapping_end - where ||
            !True(static_cast<MemoryProt>(prot) & MemoryProt::CpuRead)) {
            LOG_ERROR(Core_Linker, "Relocation read failed in {} at {:#x}", object.name, where);
            return KernelError::NoExec;
        }
        std::memcpy(&previous, reinterpret_cast<const void*>(where), width);
    }

    u64 value{};
    bool mark_relocation_done = true;
    if (type == R_X86_64_RELATIVE) {
        value = base + addend;
    } else {
        const auto symbol_index = rela.GetSymbol();
        auto def = FindSymDef(object, symbol_index, false, cache);
        u64 address{};
        if (def.symbol) {
            address = def.object->GetRelocBase() + def.symbol->st_value;
        } else if (type == R_X86_64_64 || type == R_X86_64_PC32 || type == R_X86_64_GLOB_DAT) {
            mark_relocation_done = ResolveStub(object, symbol_index, address);
        } else {
            return KernelError::Ok;
        }

        if (!def.symbol && !mark_relocation_done && address == 0) {
            return KernelError::Ok;
        }

        const auto in_object = [](const LibraryInfo& target, u64 address) {
            const auto in_range = [address](VAddr start, u64 size) {
                return size != 0 && address >= start && address - start <= size;
            };
            return in_range(target.mapbase, target.text_size) ||
                   in_range(target.data_addr, target.data_size) ||
                   in_range(target.relro_addr, target.relro_size);
        };

        switch (type) {
        case R_X86_64_64:
            value = address + addend;
            break;
        case R_X86_64_PC32:
            value = address + addend - where;
            break;
        case R_X86_64_GLOB_DAT:
            value = address;
            break;
        case R_X86_64_DTPMOD64:
            value = previous + (def.object ? def.object->tls.modid : 0);
            break;
        case R_X86_64_DTPOFF64:
        case R_X86_64_DTPOFF32:
            value = previous + (def.symbol ? def.symbol->st_value : 0) + addend;
            break;
        case R_X86_64_TPOFF64:
        case R_X86_64_TPOFF32:
            if (def.object) {
                if (const auto error = AssignStaticTls(*def.object); error != KernelError::Ok) {
                    return error;
                }
                if (False(def.object->rtld_flags & RtldFlags::TlsDone)) {
                    LOG_ERROR(Core_Linker, "No space for static TLS in {}", def.object->name);
                    return KernelError::NoExec;
                }
            }
            value = def.symbol ? def.symbol->st_value - def.object->tls.offset + addend : addend;
            break;
        default:
            LOG_ERROR(Core_Linker, "Unsupported relocation type {} in {}", type, object.name);
            return KernelError::NoExec;
        }

        const auto resolved_address =
            type == R_X86_64_PC32 ? where + static_cast<s32>(value) : value;
        if (def.symbol && def.symbol != &sym_zero && !def.object->is_hle &&
            (type == R_X86_64_64 || type == R_X86_64_PC32 || type == R_X86_64_GLOB_DAT) &&
            !in_object(*def.object, resolved_address)) {
            LOG_ERROR(Core_Linker, "Relocation target outside {} in {}", def.object->name,
                      object.name);
            return KernelError::NoExec;
        }
    }

    if (type == R_X86_64_RELATIVE) {
        const auto in_range = [value](VAddr start, u64 size) {
            return size != 0 && value >= start && value - start <= size;
        };
        if (!in_range(object.mapbase, object.text_size) &&
            !in_range(object.data_addr, object.data_size) &&
            !in_range(object.relro_addr, object.relro_size)) {
            LOG_ERROR(Core_Linker, "Relative relocation target outside {}", object.name);
            return KernelError::NoExec;
        }
    }

    if (const auto error = RelocateTextOrDataSegment(object, &value, where, width);
        error != KernelError::Ok) {
        LOG_ERROR(Core_Linker, "Relocation write failed in {} at {:#x}: {:#x}", object.name, where,
                  error);
        return KernelError::NoExec;
    }
    if (mark_relocation_done) {
        object.SetReloBit(index);
    }
    return KernelError::Ok;
}

bool DynlibsInfo::ResolveLazyPlt(void* context) {
    if (!context) {
        return false;
    }
    const auto instruction_address = reinterpret_cast<VAddr>(Common::GetRip(context));
    if (instruction_address == 0) {
        return false;
    }

    auto slot_bounds_ok = [](const LibraryInfo& object, VAddr slot_address, bool& in_relro) {
        const bool in_data = slot_address >= object.data_addr && object.data_size >= sizeof(u64) &&
                             slot_address - object.data_addr <= object.data_size - sizeof(u64);
        in_relro = object.relro_addr != 0 && object.relro_size >= sizeof(u64) &&
                   slot_address >= object.relro_addr &&
                   slot_address - object.relro_addr <= object.relro_size - sizeof(u64);
        return in_data || in_relro;
    };

    auto resolve_slot = [&](LibraryInfo& object, u32 plt_index, VAddr slot_address, bool in_relro,
                            bool update_rip) -> bool {
        if (in_relro && (!object.memory ||
                         object.memory->Protect(object.relro_addr, object.relro_size,
                                                MemoryProt::CpuReadWrite) != KernelError::Ok)) {
            return false;
        }

        const KernelError error = RelocJmpSlot(object, plt_index, true);
        const KernelError protect_error =
            in_relro
                ? object.memory->Protect(object.relro_addr, object.relro_size, MemoryProt::CpuRead)
                : KernelError::Ok;
        if (error != KernelError::Ok || protect_error != KernelError::Ok) {
            LOG_ERROR(Core_Linker, "Lazy PLT resolution failed for {} index {}: {}", object.name,
                      plt_index, error != KernelError::Ok ? error : protect_error);
            return false;
        }

        if (!update_rip) {
            return true;
        }
        u64 resolved_target{};
        std::memcpy(&resolved_target, reinterpret_cast<const void*>(slot_address),
                    sizeof(resolved_target));
        if (resolved_target == 0 || (resolved_target & LazyPltMarkerMask) == LazyPltMarkerPrefix) {
            return false;
        }
        Common::SetRip(context, reinterpret_cast<void*>(resolved_target));
        return true;
    };

    std::scoped_lock lock{sx_bind};
    // Rosetta 2 branches to the non-canonical PLT marker with RIP set to the marker itself.
    if ((instruction_address & LazyPltMarkerMask) == LazyPltMarkerPrefix) {
        const u32 marker_id = static_cast<u32>((instruction_address >> 32) & 0xfffffU);
        const u32 plt_index = static_cast<u32>(instruction_address);
        LibraryInfo* resolved_race_object{};
        VAddr resolved_race_slot{};
        for (auto& object : objects) {
            if ((object.lazy_plt_id & 0xfffffU) != marker_id || !object.rel_data) {
                continue;
            }
            const auto& rel = *object.rel_data;
            if (!rel.jmp_relocation_table ||
                plt_index >= rel.jmp_relocation_table_size / sizeof(elf_relocation)) {
                continue;
            }
            const auto& rela = rel.jmp_relocation_table[plt_index];
            if (rela.GetType() != R_X86_64_JUMP_SLOT ||
                rela.rel_offset > std::numeric_limits<VAddr>::max() - object.relocbase) {
                continue;
            }
            const VAddr slot_address = object.relocbase + rela.rel_offset;
            bool in_relro = false;
            if (!slot_bounds_ok(object, slot_address, in_relro)) {
                continue;
            }
            u64 current_slot{};
            std::memcpy(&current_slot, reinterpret_cast<const void*>(slot_address),
                        sizeof(current_slot));
            if (current_slot == instruction_address) {
                return resolve_slot(object, plt_index, slot_address, in_relro, true);
            }
            if (current_slot != 0 && (current_slot & LazyPltMarkerMask) != LazyPltMarkerPrefix &&
                !resolved_race_object) {
                resolved_race_object = &object;
                resolved_race_slot = current_slot;
            }
        }
        if (resolved_race_object) {
            Common::SetRip(context, reinterpret_cast<void*>(resolved_race_slot));
            return true;
        }
        return false;
    }

    if (instruction_address > std::numeric_limits<VAddr>::max() - 6) {
        return false;
    }

    const auto caller = std::ranges::find_if(objects, [&](const LibraryInfo& object) {
        return instruction_address >= object.mapbase &&
               instruction_address - object.mapbase < object.text_size;
    });
    if (caller == objects.end()) {
        return false;
    }

    std::array<u8, 6> instruction{};
    std::memcpy(instruction.data(), reinterpret_cast<const void*>(instruction_address),
                instruction.size());
    if (instruction[0] != 0xff || instruction[1] != 0x25) {
        return false;
    }
    s32 displacement{};
    std::memcpy(&displacement, instruction.data() + 2, sizeof(displacement));
    const s64 slot_signed =
        static_cast<s64>(instruction_address + instruction.size()) + static_cast<s64>(displacement);
    if (slot_signed < 0) {
        return false;
    }
    const auto slot_address = static_cast<VAddr>(slot_signed);

    auto& object = *caller;
    if (!object.rel_data) {
        return false;
    }
    const auto& rel = *object.rel_data;
    bool in_relro = false;
    if (!slot_bounds_ok(object, slot_address, in_relro) || !rel.jmp_relocation_table) {
        return false;
    }

    u64 marker{};
    std::memcpy(&marker, reinterpret_cast<const void*>(slot_address), sizeof(marker));
    if ((marker & LazyPltMarkerMask) != LazyPltMarkerPrefix) {
        return marker != 0;
    }
    const auto plt_index = static_cast<u32>(marker);
    if (plt_index >= rel.jmp_relocation_table_size / sizeof(elf_relocation)) {
        return false;
    }
    const auto& rela = rel.jmp_relocation_table[plt_index];
    if (rela.GetType() != R_X86_64_JUMP_SLOT ||
        rela.rel_offset > std::numeric_limits<VAddr>::max() - object.relocbase ||
        object.relocbase + rela.rel_offset != slot_address) {
        return false;
    }

    return resolve_slot(object, plt_index, slot_address, in_relro, false);
}

static void DumpSymbols(const LibraryInfo& obj, const std::filesystem::path& directory) {
    using Common::FS::FileAccessMode;
    using Common::FS::FileType;
    Common::FS::IOFile imports{directory / "imports.txt", FileAccessMode::Create,
                               FileType::TextFile};
    Common::FS::IOFile exports{directory / "exports.txt", FileAccessMode::Create,
                               FileType::TextFile};
    if (!obj.rel_data) {
        return;
    }
    const auto& rel = *obj.rel_data;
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
        const std::filesystem::path filepath(debug /
                                             std::filesystem::path{module->lib_path}.stem());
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

KernelError AcquirePerFileInfoObj(LibraryInfo& obj) {
    std::string rel_key = obj.lib_path;
    if (!rel_key.empty() && rel_key.front() == '/') {
        auto* mounts = Common::Singleton<FileSys::MntPoints>::Instance();
        if (const auto host = mounts->GetHostPath(rel_key); !host.empty()) {
            rel_key = host.generic_string();
        }
    }
    std::scoped_lock lock{sx_subr_dynlib};
    if (!rel_key.empty()) {
        for (auto& entry : g_rel_data) {
            if (entry.file_path == rel_key) {
                ++entry.refs;
                obj.rel_data = &entry;
                return KernelError::Ok;
            }
        }
    }

    auto rel_owner = std::make_unique<RelData>();
    auto& rel = *rel_owner;
    rel.file_path = std::move(rel_key);

    for (const auto& phdr : obj.elf.GetProgramHeader()) {
        if (phdr.p_type == PT_DYNAMIC && phdr.p_filesz != 0) {
            rel.dynamic.resize(phdr.p_filesz);
            if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(rel.dynamic.data()), phdr.p_offset,
                                        phdr.p_filesz)) {
                return KernelError::Io;
            }
        } else if (phdr.p_type == PT_SCE_DYNLIBDATA && phdr.p_filesz != 0) {
            rel.sce_dynlib_data.resize(phdr.p_filesz);
            if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(rel.sce_dynlib_data.data()),
                                        phdr.p_offset, phdr.p_filesz)) {
                return KernelError::Io;
            }
        } else if (phdr.p_type == PT_SCE_COMMENT && phdr.p_filesz != 0) {
            rel.comment.resize(phdr.p_filesz);
            if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(rel.comment.data()), phdr.p_offset,
                                        phdr.p_filesz)) {
                LOG_WARNING(Core_Linker, "failed to load PT_SCE_COMMENT segment of {}. Ignored",
                            obj.lib_path);
                rel.comment.clear();
            }
        }
    }

    const auto& dynlib = rel.sce_dynlib_data;
    const auto& dynamic = rel.dynamic;
    if (dynamic.empty()) {
        return KernelError::Ok;
    }

    constexpr s64 DtPltrelsz = 2;
    constexpr s64 DtPltgot = 3;
    constexpr s64 DtHash = 4;
    constexpr s64 DtStrtab = 5;
    constexpr s64 DtSymtab = 6;
    constexpr s64 DtRela = 7;
    constexpr s64 DtRelasz = 8;
    constexpr s64 DtRelaent = 9;
    constexpr s64 DtStrsz = 10;
    constexpr s64 DtSyment = 11;
    constexpr s64 DtRpath = 15;
    constexpr s64 DtSymbolic = 16;
    constexpr s64 DtRel = 17;
    constexpr s64 DtRelsz = 18;
    constexpr s64 DtRelent = 19;
    constexpr s64 DtPltrel = 20;
    constexpr s64 DtJmprel = 23;
    constexpr s64 DtBindNow = 24;
    constexpr s64 DtRunpath = 29;
    constexpr s64 DtEncoding = 31;
    constexpr s64 DtRelacount = 0x6ffffff9;
    constexpr s64 DtFlags1 = 0x6ffffffb;
    constexpr s64 DtSceIdtabentsz = 0x60000005;

    if (dynamic.size() % sizeof(elf_dynamic)) {
        return KernelError::NoExec;
    }
    const auto entries = std::span(reinterpret_cast<const elf_dynamic*>(dynamic.data()),
                                   dynamic.size() / sizeof(elf_dynamic));
    const auto end = std::ranges::find(entries, DT_NULL, &elf_dynamic::d_tag);

    const auto range_valid = [&dynlib](u64 offset, u64 size) {
        return offset <= dynlib.size() && size <= dynlib.size() - offset;
    };
    const auto data_at = [&dynlib, &range_valid](u64 offset) -> const u8* {
        return range_valid(offset, 1) ? dynlib.data() + offset : nullptr;
    };

    std::optional<u64> strtab_offset;
    std::optional<u64> hash_offset;
    std::optional<u64> symtab_offset;
    std::optional<u64> rela_offset;
    std::optional<u64> jmprel_offset;
    bool has_strtab{};
    bool has_strsz{};
    bool has_hash_size{};
    bool has_symtab_size{};
    bool has_module_info{};
    bool has_original_filename{};
    bool has_fingerprint{};
    bool has_hash{};
    bool has_pltgot{};
    bool has_jmprel{};
    bool has_pltrel{};
    bool has_pltrelsz{};
    bool has_rela{};
    bool has_relasz{};
    bool has_relaent{};
    bool has_symtab{};
    bool has_syment{};

    for (auto dyn = entries.begin(); dyn != end; ++dyn) {
        const u64 value = dyn->d_un.d_val;
        switch (dyn->d_tag) {
        case DT_SCE_HASH:
            hash_offset = value;
            rel.hash_table = data_at(value);
            has_hash = true;
            break;
        case DT_SCE_HASHSZ:
            rel.hash_table_size = value;
            has_hash_size = true;
            break;
        case DT_SCE_STRTAB:
            strtab_offset = value;
            rel.str_table = reinterpret_cast<const char*>(data_at(value));
            has_strtab = true;
            break;
        case DT_SCE_STRSZ:
        case DtStrsz:
            rel.str_table_size = value;
            has_strsz = true;
            break;
        case DT_SCE_SYMTAB:
            symtab_offset = value;
            rel.symbol_table = reinterpret_cast<const elf_symbol*>(data_at(value));
            has_symtab = true;
            break;
        case DT_SCE_SYMTABSZ:
            rel.symbol_table_total_size = value;
            has_symtab_size = true;
            break;
        case DT_SCE_PLTGOT:
            has_pltgot = true;
            break;
        case DT_SCE_JMPREL:
            jmprel_offset = value;
            rel.jmp_relocation_table = reinterpret_cast<const elf_relocation*>(data_at(value));
            has_jmprel = true;
            break;
        case DT_SCE_PLTRELSZ:
        case DtPltrelsz:
            rel.jmp_relocation_table_size = value;
            has_pltrelsz = true;
            break;
        case DT_SCE_PLTREL:
        case DtPltrel:
            rel.jmp_relocation_type = value;
            if (value != DT_RELA) {
                return KernelError::Inval;
            }
            has_pltrel = true;
            break;
        case DT_SCE_RELA:
            rela_offset = value;
            rel.relocation_table = reinterpret_cast<const elf_relocation*>(data_at(value));
            has_rela = true;
            break;
        case DT_SCE_RELASZ:
        case DtRelasz:
            rel.relocation_table_size = value;
            has_relasz = true;
            break;
        case DT_SCE_RELAENT:
        case DtRelaent:
            rel.relocation_table_entries_size = value;
            if (value != sizeof(elf_relocation)) {
                return KernelError::Inval;
            }
            has_relaent = true;
            break;
        case DT_SCE_SYMENT:
        case DtSyment:
            rel.symbol_table_entries_size = value;
            if (value != sizeof(elf_symbol)) {
                return KernelError::Inval;
            }
            has_syment = true;
            break;
        case DT_SCE_MODULE_INFO:
            has_module_info = true;
            break;
        case DT_SCE_ORIGINAL_FILENAME:
            has_original_filename = true;
            break;
        case DT_SCE_FINGERPRINT:
            has_fingerprint = true;
            break;
        case DT_SCE_NEEDED_MODULE:
        case DT_SCE_MODULE_ATTR:
        case DT_SCE_EXPORT_LIB:
        case DT_SCE_IMPORT_LIB:
        case DT_SCE_EXPORT_LIB_ATTR:
        case DT_SCE_IMPORT_LIB_ATTR:
        case DT_NEEDED:
        case DT_INIT:
        case DT_FINI:
        case DT_SONAME:
        case DtSymbolic:
        case DT_DEBUG:
        case DT_TEXTREL:
        case DT_INIT_ARRAY:
        case DT_FINI_ARRAY:
        case DT_INIT_ARRAYSZ:
        case DT_FINI_ARRAYSZ:
        case DT_FLAGS:
        case DT_PREINIT_ARRAY:
        case DT_PREINIT_ARRAYSZ:
        case DtRelacount:
        case DtFlags1:
        case DtSceIdtabentsz:
            break;
        case DtHash:
        case DtStrtab:
        case DtSymtab:
        case DtRela:
        case DtJmprel:
        case DtRel:
        case DtRelsz:
        case DtRelent:
            return KernelError::Inval;
        case DtPltgot:
        case DtRpath:
        case DtBindNow:
        case DtRunpath:
        case DtEncoding:
        default:
            return KernelError::NoExec;
        }
    }

    if (!has_hash_size || !has_symtab_size) {
        return KernelError::Inval;
    }
    if ((obj.elf.IsSharedLib() && (!has_original_filename || !has_module_info)) ||
        !has_fingerprint || !has_hash || !has_pltgot || !has_jmprel || !has_pltrel ||
        !has_pltrelsz || !has_rela || !has_relasz || !has_relaent || !has_strtab || !has_strsz ||
        !has_symtab || !has_syment) {
        return KernelError::NoExec;
    }
    if (rel.jmp_relocation_table_size % sizeof(elf_relocation) ||
        rel.relocation_table_size % sizeof(elf_relocation)) {
        return KernelError::Inval;
    }
    if (!strtab_offset || !hash_offset || !symtab_offset || !rela_offset || !jmprel_offset ||
        !range_valid(*strtab_offset, rel.str_table_size) || *strtab_offset == dynlib.size() ||
        !range_valid(*hash_offset, rel.hash_table_size) ||
        !range_valid(*symtab_offset, rel.symbol_table_total_size) ||
        !range_valid(*rela_offset, rel.relocation_table_size) ||
        !range_valid(*jmprel_offset, rel.jmp_relocation_table_size) ||
        rel.symbol_table_total_size % sizeof(elf_symbol) || rel.hash_table_size < 2 * sizeof(u32)) {
        return KernelError::NoExec;
    }

    u32 counts[2];
    std::memcpy(counts, rel.hash_table, sizeof(counts));
    if ((u64{counts[0]} + counts[1] + 2) * sizeof(u32) > rel.hash_table_size) {
        return KernelError::Inval;
    }
    rel.nbuckets = counts[0];
    rel.nchains = counts[1];

    rel.refs = 1;
    obj.rel_data = &g_rel_data.push_front(*rel_owner.release());
    return KernelError::Ok;
}

void ReleasePerFileInfoObj(LibraryInfo& obj) {
    if (!obj.rel_data) {
        return;
    }
    if (obj.rel_data->refs == 0) {
        delete obj.rel_data;
        obj.rel_data = nullptr;
        return;
    }
    std::scoped_lock lock{sx_subr_dynlib};
    auto* entry = obj.rel_data;
    obj.rel_data = nullptr;
    if (--entry->refs == 0) {
        List<RelData>::remove(*entry);
        delete entry;
    }
}

KernelError DigestDynamic(LibraryInfo& obj) {
    if (!obj.rel_data || obj.rel_data->dynamic.empty()) {
        return KernelError::Ok;
    }
    const auto& rel = *obj.rel_data;
    auto& info = obj.info;
    const auto& dynlib = rel.sce_dynlib_data;
    const auto& dynamic = rel.dynamic;

    if (dynamic.size() % sizeof(elf_dynamic) || !rel.str_table) {
        return KernelError::NoExec;
    }
    const auto entries = std::span(reinterpret_cast<const elf_dynamic*>(dynamic.data()),
                                   dynamic.size() / sizeof(elf_dynamic));
    const auto end = std::ranges::find(entries, DT_NULL, &elf_dynamic::d_tag);

    constexpr u64 DfSymbolic = 0x2;
    constexpr u64 DfTextrel = 0x4;
    constexpr u64 DfBindNow = 0x8;
    std::optional<u64> soname_offset;
    std::optional<u64> fingerprint_offset;

    for (auto dyn = entries.begin(); dyn != end; ++dyn) {
        const u64 value = dyn->d_un.d_val;
        switch (dyn->d_tag) {
        case DT_INIT:
        case DT_FINI: {
            const VAddr address = obj.relocbase + value;
            if (address < obj.mapbase || address + sizeof(u64) > obj.mapbase + obj.text_size) {
                return KernelError::NoExec;
            }
            if (dyn->d_tag == DT_INIT) {
                obj.init_proc_addr = address;
            } else {
                obj.fini_proc_addr = address;
            }
            break;
        }
        case DT_PLTGOT:
        case DT_SCE_PLTGOT: {
            const VAddr address = obj.relocbase + value;
            obj.pltgot = address;
            const bool in_data =
                address >= obj.data_addr && address + sizeof(u64) <= obj.data_addr + obj.data_size;
            const bool in_relro = obj.relro_addr && obj.relro_size && address >= obj.relro_addr &&
                                  address + sizeof(u64) <= obj.relro_addr + obj.relro_size;
            if (!in_data && !in_relro) {
                return KernelError::NoExec;
            }
            break;
        }
        case DT_TEXTREL:
            obj.textrel = true;
            break;
        case DT_FLAGS:
            if (value & DfSymbolic) {
                LOG_ERROR(Core_Linker, "DF_SYMBOLIC is obsolete.");
                return KernelError::NoExec;
            }
            if (value & DfTextrel) {
                obj.textrel = true;
            }
            if (value & DfBindNow) {
                LOG_ERROR(Core_Linker, "DF_BINDNOW is obsolete.");
                return KernelError::NoExec;
            }
            break;
        case DT_FLAGS_1:
            if (value & 0x40) {
                LOG_ERROR(Core_Linker, "DF_1_NOOPEN is obsolete.");
                return KernelError::NoExec;
            }
            if (value & 0x1) {
                LOG_ERROR(Core_Linker, "DF_1_BIND_NOW is obsolete.");
                return KernelError::NoExec;
            }
            if (value & 0x8) {
                LOG_ERROR(Core_Linker, "DF_1_NODELETE is obsolete.");
                return KernelError::NoExec;
            }
            if (value & 0x10) {
                LOG_ERROR(Core_Linker, "DF_1_LOADFLTR is obsolete.");
                return KernelError::NoExec;
            }
            break;
        case DT_NEEDED: {
            const auto name = obj.ObjGetStr(value);
            if (!name.data()) {
                return KernelError::Inval;
            }
            obj.needed.push_back(*new NeededEntry{}).name = name;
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
            entry.name_offset = static_cast<u32>(value);
            entry.version = static_cast<u16>(value >> 32);
            entry.id = static_cast<u16>(value >> 48);
            entry.exported = dyn->d_tag == DT_SCE_EXPORT_LIB;
            if (dyn->d_tag == DT_SCE_MODULE_INFO) {
                const auto module_name = obj.ObjGetStr(entry.name_offset);
                if (!module_name.data()) {
                    return KernelError::Inval;
                }
                std::string full_name(module_name);
                full_name += ".sprx";
                info.name.fill(0);
                full_name.copy(info.name.data(), info.name.size() - 1);
            }
            break;
        }
        case DT_SCE_MODULE_ATTR:
        case DT_SCE_EXPORT_LIB_ATTR:
        case DT_SCE_IMPORT_LIB_ATTR: {
            auto& list = dyn->d_tag == DT_SCE_MODULE_ATTR ? obj.lib_modules : obj.lib_table;
            const auto entry =
                std::ranges::find(list, static_cast<u16>(value >> 48), &LibraryEntry::id);
            if (entry == list.end()) {
                LOG_ERROR(Core_Linker, "Unknown entry ID {} for dynamic attribute {:#x} in {}",
                          value >> 48, dyn->d_tag, obj.name);
                return KernelError::Inval;
            }
            entry->attr = static_cast<u16>(value);
            break;
        }
        case DT_SCE_FINGERPRINT:
            if (value > dynlib.size() || info.fingerprint.size() > dynlib.size() - value) {
                return KernelError::NoExec;
            }
            fingerprint_offset = value;
            break;
        case DT_SCE_ORIGINAL_FILENAME: {
            const auto filename = obj.ObjGetStr(value);
            if (!filename.data()) {
                return KernelError::Inval;
            }
            obj.original_filename.assign(filename);
            break;
        }
        case DT_SONAME:
            soname_offset = value;
            break;
        case DT_SCE_HASH:
        case DT_SCE_HASHSZ:
        case DT_SCE_STRTAB:
        case DT_SCE_STRSZ:
        case DT_SCE_SYMTAB:
        case DT_SCE_SYMTABSZ:
        case DT_SCE_JMPREL:
        case DT_SCE_PLTREL:
        case DT_SCE_PLTRELSZ:
        case DT_SCE_RELA:
        case DT_SCE_RELASZ:
        case DT_SCE_RELAENT:
        case DT_SCE_SYMENT:
        case DT_PLTRELSZ:
        case DT_HASH:
        case DT_STRTAB:
        case DT_SYMTAB:
        case DT_RELA:
        case DT_RELASZ:
        case DT_RELAENT:
        case DT_STRSZ:
        case DT_SYMENT:
        case DT_PLTREL:
        case DT_DEBUG:
        case DT_JMPREL:
        case DT_INIT_ARRAY:
        case DT_FINI_ARRAY:
        case DT_INIT_ARRAYSZ:
        case DT_FINI_ARRAYSZ:
        case DT_PREINIT_ARRAY:
        case DT_PREINIT_ARRAYSZ:
        case DT_RELACOUNT:
            break;
        case DT_SCE_IDTABENTSZ:
            if (value != sizeof(u64)) {
                LOG_ERROR(Core_Linker, "Unsupported value in DT_SCE_IDTABENTSZ in {}.",
                          obj.lib_path);
                return KernelError::Inval;
            }
            break;
        case DT_SYMBOLIC:
            LOG_ERROR(Core_Linker, "DT_SYMBOLIC is obsolete.");
            return KernelError::NoExec;
        default:
            LOG_ERROR(Core_Linker, "Unsupported DT tag {:#x} found in {}", dyn->d_tag,
                      obj.lib_path);
            return KernelError::NoExec;
        }
    }

    if (fingerprint_offset) {
        std::memcpy(info.fingerprint.data(), dynlib.data() + *fingerprint_offset,
                    info.fingerprint.size());
    } else if (dynlib.size() >= info.fingerprint.size()) {
        std::memcpy(info.fingerprint.data(), dynlib.data(), info.fingerprint.size());
    } else {
        info.fingerprint.fill(0);
    }

    if (soname_offset) {
        const auto soname = obj.ObjGetStr(*soname_offset);
        if (!soname.data()) {
            return KernelError::Inval;
        }
        obj.soname.assign(soname);
        obj.names.push_back(*new NameEntry{}).name.assign(soname);
    }

    return KernelError::Ok;
}

std::string_view LibraryInfo::ObjGetStr(u64 offset) const {
    if (!rel_data || !rel_data->str_table || offset >= rel_data->str_table_size) {
        LOG_ERROR(Core_Linker, "offset={:#x} is out of range of string table of {}.", offset,
                  lib_path);
        return {};
    }
    return rel_data->str_table + offset;
}

const LibraryEntry* LibraryInfo::GetSubModule(u16 id) const {
    const auto entry = std::ranges::find(lib_modules, id, &LibraryEntry::id);
    return entry == lib_modules.end() ? nullptr : &*entry;
}

const LibraryEntry* LibraryInfo::GetSubLib(u16 id) const {
    const auto entry = std::ranges::find(lib_table, id, &LibraryEntry::id);
    return entry == lib_table.end() ? nullptr : &*entry;
}

static KernelError CopyoutModuleHandleList(Proc& process, s32* handles, u64 capacity, u64* count,
                                           bool include_system) {
    auto& dl = process.p_dynlib;
    std::vector<s32> loaded;
    {
        std::scoped_lock lock{dl.sx_bind};
        if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
            return KernelError::Perm;
        }
        if (include_system && dl.obj_count > capacity) {
            return KernelError::NoMem;
        }
        loaded.reserve(dl.obj_count);
        for (const auto& object : dl.objects) {
            if (include_system || !object.IsSystemLib()) {
                if (loaded.size() >= capacity) {
                    return KernelError::NoMem;
                }
                loaded.push_back(object.id);
            }
        }
    }
    if (!loaded.empty()) {
        if (!handles) {
            return KernelError::Fault;
        }
        std::ranges::copy(loaded, handles);
    }
    if (!count) {
        return KernelError::Fault;
    }
    *count = loaded.size();
    return KernelError::Ok;
}

KernelError SysDynlibGetList(Proc& process, s32* handles, u64 capacity, u64* count) {
    return CopyoutModuleHandleList(process, handles, capacity, count, true);
}

KernelError SysDynlibGetList2(Proc& process, s32* handles, u64 capacity, u64* count) {
    return CopyoutModuleHandleList(process, handles, capacity, count, false);
}

KernelError SysDynlibGetProcParam(Proc& process, VAddr* address, u64* size) {
    auto& dl = process.p_dynlib;
    std::scoped_lock lock{dl.sx_bind};
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    if (!address) {
        return KernelError::Fault;
    }
    *address = dl.libprogram->proc_param_virtual_addr;
    if (!size) {
        return KernelError::Fault;
    }
    *size = dl.libprogram->proc_param_size;
    return KernelError::Ok;
}

KernelError SysDynlibDlsym(Proc& process, s32 handle, const char* symbol, void** address) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    if (!symbol) {
        return KernelError::Fault;
    }

    std::array<char, 0xa00> name;
    size_t length = 0;
    for (; length < name.size(); ++length) {
        name[length] = symbol[length];
        if (name[length] == '\0') {
            break;
        }
    }
    if (length == name.size()) {
        return KernelError::NameTooLong;
    }

    const std::string_view query{name.data(), length};
    const auto* caller = dl.GetLibByAddr(g_guest_caller_address, 1);
    const auto* target = dl.FindObjByHandle(handle);
    if (!target) {
        return KernelError::Srch;
    }
    const bool from_libkernel = caller && caller == dl.libkernel;
    constexpr auto protected_objects = RtldFlags::System | RtldFlags::AppModule;
    if (caller && !from_libkernel && dl.sdk_version >= Common::ElfInfo::FW_400 &&
        False(caller->rtld_flags & protected_objects) &&
        True(target->rtld_flags & protected_objects)) {
        return KernelError::Srch;
    }
    const bool encoded = from_libkernel && (query == "BaOKcng8g88" || query == "KpDMrPHvt3Q");
    auto* result = dl.Dlsym(handle, query, encoded);
    LOG_DEBUG(Lib_Kernel, "handle = {}, symbol = '{}', resolved = {}", handle, query,
              fmt::ptr(result));
    if (!result) {
        return KernelError::Srch;
    }
    if (!address) {
        return KernelError::Fault;
    }
    *address = result;
    return KernelError::Ok;
}

KernelError SysDynlibLoadPrx(Proc& process, const char* path, u32 flags, s32* handle) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    if ((flags & 0xfff8ffff) != 0) {
        return KernelError::Inval;
    }
    if (!path) {
        return KernelError::Fault;
    }

    constexpr size_t MaxPath = 0x400;
    const size_t length = strnlen(path, MaxPath);
    if (length == MaxPath) {
        return KernelError::NameTooLong;
    }
    if (!handle) {
        return KernelError::Fault;
    }

    LOG_INFO(Kernel_Sce, "path = {}, flags = {:#x}", path, flags);

    std::string module_path{path, length};
    const std::string filename{Basename(module_path)};
    const bool is_system = IsSystemModulePath(module_path);
    bool allow_lle = !is_system;

    if (is_system) {
        const std::string_view game_serial =
            process.cusa_name.empty() ? std::string_view{Common::ElfInfo::Instance().GameSerial()}
                                      : std::string_view{process.cusa_name};
        if (!game_serial.empty()) {
            const std::string override_guest_path =
                fmt::format("/system/common/lib/{}/{}", game_serial, filename);
            auto* mounts = Common::Singleton<FileSys::MntPoints>::Instance();
            if (mounts->Exists(override_guest_path)) {
                module_path = override_guest_path;
                allow_lle = true;
            }
        }
        allow_lle |=
            filename.ends_with(".dll.sprx") || Libraries::IsSystemModuleLleAllowed(filename);
        if (process.process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM &&
            (!Libraries::IsHleLibraryModule(filename) || filename == "libSceNpCommon.sprx" ||
             filename == "libSceNpManager.sprx" || filename == "libSceUserService.sprx" ||
             filename == "libSceLoginMgrServer.sprx" || filename == "libSceIme.sprx" ||
             filename == "libSceImeDialog.sprx")) {
            allow_lle = true;
        }
    }

    LibraryInfo* object{};
    const u32 load_flags =
        flags |
        (!dl.is_system_proc && dl.p_vmspace->GetVmMap().GetProcessBudget() == BudgetPtype::BigApp
             ? 1U
             : 0U);
    KernelError error = KernelError::NoEnt;
    if (allow_lle) {
        std::scoped_lock lock{dl.sx_bind};
        error = dl.LoadPrx(module_path, object, load_flags);
        if (error == KernelError::Ok) {
            if (object->ref_count < 2 && object->id == 0) {
                object->id = dl.AllocHandle();
            }
            *handle = object->id;
            return KernelError::Ok;
        }
    }
    if (error == KernelError::NoEnt &&
        (is_system || module_path.starts_with('/') || dl.sdk_version < Common::ElfInfo::FW_400 ||
         Libraries::IsSystemModuleLleAllowed(filename))) {
        if (const auto* definition =
                Libraries::FindOrRegisterHleModule(process.hle_modules, filename)) {
            if (is_system && allow_lle) {
                LOG_INFO(Loader, "Can't load {}, switching to HLE", filename);
            }
            return SysDynlibLoadHle(process, *definition, handle, flags);
        }
    }
    return error;
}

KernelError SysDynlibUnloadPrx(Proc& process, s32 handle) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    return dl.UnloadPrx(handle);
}

KernelError SysDynlibLoadHle(Proc& process, const Libraries::HleModuleDefinition& definition,
                             s32* handle, u32 flags) {
    if (!handle) {
        return KernelError::Fault;
    }
    if (definition.name.empty() || definition.libraries.empty()) {
        return KernelError::Inval;
    }

    LibraryInfo* object{};
    const KernelError error = process.p_dynlib.LoadHleModule(definition, object, flags);
    if (error != KernelError::Ok) {
        return error;
    }
    *handle = object->id;
    return KernelError::Ok;
}

KernelError SysDynlibGetObjMember(Proc& process, s32 handle, u32 member, VAddr* value) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Inval;
    }
    std::scoped_lock lock{dl.sx_bind};
    const auto object_it = std::ranges::find(dl.objects, handle, &LibraryInfo::id);
    if (object_it == dl.objects.end()) {
        return KernelError::Srch;
    }
    auto* object = &*object_it;

    VAddr result{};
    switch (member) {
    case 1:
        result = False(object->rtld_flags & RtldFlags::OnFiniList) ? object->init_proc_addr : 0;
        break;
    case 2:
        result = False(object->rtld_flags & RtldFlags::OnFiniList) ? object->fini_proc_addr : 0;
        break;
    case 3:
        result = object->eh_frame_hdr_addr;
        break;
    case 4:
        result = object->eh_frame_addr;
        break;
    case 7:
        result = object->tls.image_virtual_addr;
        break;
    case 8:
        result = object->module_param_virtual_addr;
        break;
    default:
        return KernelError::Inval;
    }
    if (!value) {
        return KernelError::Fault;
    }
    *value = result;
    return KernelError::Ok;
}

static void CopyModuleName(const LibraryInfo& object,
                           std::array<char, SCE_DBG_MAX_NAME_LENGTH>& name) {
    const std::string_view path = object.lib_path;
    const char separator = path.starts_with("/host/") ? '\\' : '/';
    const auto separator_pos = path.rfind(separator);
    const std::string_view basename =
        path.substr(separator_pos == std::string_view::npos ? 0 : separator_pos + 1);
    std::memcpy(name.data(), basename.data(), std::min(basename.size(), name.size() - 1));
}

static KernelError KernDynlibGetInfo(Proc& process, s32 handle, u32 flags,
                                     OrbisKernelModuleInfo* info) {
    auto& dl = process.p_dynlib;
    std::scoped_lock lock{dl.sx_bind};
    const auto object = std::ranges::find(dl.objects, handle, &LibraryInfo::id);
    if (object == dl.objects.end()) {
        return KernelError::Srch;
    }
    if ((flags & 1) == 0 && object->IsSystemLib()) {
        return KernelError::Perm;
    }

    OrbisKernelModuleInfo result{};
    result.st_size = 0;
    CopyModuleName(*object, result.name);
    result.fingerprint = object->info.fingerprint;
    if ((dl.bits & DynlibsInfoHideSegments) == 0) {
        result.segments[0] = {object->mapbase, static_cast<s32>(object->text_size), 5};
        result.segments[1] = {object->data_addr, static_cast<s32>(object->data_size), 3};
        result.num_segments = 2;
        if (object->relro_addr && object->relro_size) {
            result.segments[2] = {object->relro_addr, static_cast<s32>(object->relro_size), 1};
            result.num_segments = 3;
        }
    }
    *info = result;
    return KernelError::Ok;
}

KernelError SysDynlibGetInfo(Proc& process, s32 handle, OrbisKernelModuleInfo* info) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    if (!info) {
        return KernelError::Fault;
    }
    if (info->st_size != sizeof(OrbisKernelModuleInfo)) {
        return KernelError::Inval;
    }

    const KernelError error = KernDynlibGetInfo(process, handle, 1, info);
    if (error != KernelError::Ok) {
        return KernelError::Srch;
    }
    info->st_size = 0;
    return KernelError::Ok;
}

KernelError SysDynlibGetInfo2(Proc& process, s32 handle, OrbisKernelModuleInfo* info) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    if (!info) {
        return KernelError::Fault;
    }
    if (info->st_size != sizeof(OrbisKernelModuleInfo)) {
        return KernelError::Inval;
    }

    const u64 size = info->st_size;
    if (const KernelError error = KernDynlibGetInfo(process, handle, 0, info);
        error != KernelError::Ok) {
        return error;
    }
    info->st_size = size;
    return KernelError::Ok;
}

KernelError SysDynlibGetInfoEx(Proc& process, s32 handle, u32 flags,
                               OrbisKernelModuleInfoEx* info) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return KernelError::Perm;
    }
    if (!info) {
        return KernelError::Fault;
    }
    if (info->st_size != sizeof(OrbisKernelModuleInfoEx)) {
        return KernelError::Inval;
    }

    std::scoped_lock lock{dl.sx_bind};
    const auto object_it = std::ranges::find(dl.objects, handle, &LibraryInfo::id);
    if (object_it == dl.objects.end()) {
        return KernelError::Srch;
    }
    auto* object = &*object_it;

    OrbisKernelModuleInfoEx result{};
    result.st_size = 0;

    if ((flags & 2) == 0 || (!object->IsSystemLib() && (dl.bits & DynlibsInfoHideInfoEx) == 0)) {
        CopyModuleName(*object, result.name);
    }

    result.id = object->id;
    result.tls_index = object->tls.modid & 0xffff;
    if ((flags & 1) != 0) {
        result.tls_index |= (object->IsSystemLib() ? 1u : 0u) << 16;
        result.tls_index |= (True(object->rtld_flags & RtldFlags::MainProgram) ? 1u : 0u) << 17;
    }

    result.tls_init_addr = object->tls.image_virtual_addr;
    result.tls_init_size = object->tls.init_image_size;
    result.tls_size = object->tls.image_size;
    result.tls_offset = object->tls.offset;
    result.tls_align = object->tls.align;
    result.eh_frame_hdr_addr = object->eh_frame_hdr_addr;
    result.eh_frame_addr = object->eh_frame_addr;
    result.eh_frame_hdr_size = object->eh_frame_hdr_size;
    result.eh_frame_size = object->eh_frame_size;
    result.ref_count = object->ref_count;

    if ((dl.bits & DynlibsInfoHideInfoEx) == 0) {
        if (False(object->rtld_flags & RtldFlags::OnFiniList)) {
            result.init_proc_addr = object->init_proc_addr;
            result.fini_proc_addr = object->fini_proc_addr;
        }
        result.segments[0] = {object->mapbase, static_cast<s32>(object->text_size), 5};
        result.segments[1] = {object->data_addr, static_cast<s32>(object->data_size), 3};
        result.segment_count = 2;
    }

    *info = result;
    return KernelError::Ok;
}

KernelError SysDynlibDoCopyRelocations(Proc& process) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        LOG_ERROR(Lib_Kernel, "This is not a dynamically linked program");
        return KernelError::Perm;
    }

    std::scoped_lock lock{dl.sx_bind};
    const auto& rel = *dl.libprogram->rel_data;
    if (rel.relocation_table_size != 0 && rel.relocation_table) {
        const size_t count = rel.relocation_table_size / sizeof(elf_relocation);
        for (size_t i = 0; i < count; ++i) {
            if (rel.relocation_table[i].GetType() != R_X86_64_COPY) {
                continue;
            }
            LOG_ERROR(Lib_Kernel, "R_X86_64_COPY found in {}", dl.libprogram->name);
            return KernelError::Inval;
        }
    }
    return KernelError::Ok;
}

KernelError SysGetProcTypeInfo(Proc& process, void* info) {
    struct ProcTypeInfo {
        u64 size;
        s32 ptype;
        u32 pflags;
    };
    static_assert(sizeof(ProcTypeInfo) == 0x10);

    auto& memory = *process.p_dynlib.p_vmspace;
    u64 size{};
    std::memcpy(&size, info, sizeof(size));
    if (size != sizeof(ProcTypeInfo)) {
        return KernelError::Inval;
    }

    ProcTypeInfo result{.size = size, .ptype = -1, .pflags = 0};
    if (process.process_type == Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_SYSTEM) {
        result.ptype = 2;
    } else if (&process != &PrimaryProc()) {
        result.ptype = process.process_type;
    } else {
        switch (memory.GetVmMap().GetProcessBudget()) {
        case BudgetPtype::BigApp:
            result.ptype = 0;
            break;
        case BudgetPtype::System:
            result.ptype = 2;
            break;
        case BudgetPtype::Invalid:
            break;
        }
    }
    std::memcpy(info, &result, sizeof(result));
    return KernelError::Ok;
}

static KernelError DmemProcessRelocated(Proc& process) {
    if (&process != &PrimaryProc() &&
        process.process_type != Libraries::Kernel::ORBIS_KERNEL_PROCESS_TYPE_BIG_APP) {
        return KernelError::Ok;
    }
    auto& dl = process.p_dynlib;
    auto& memory = *dl.p_vmspace;
    const auto& executable = *dl.libprogram;
    u64 flexible_size = ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE;
    bool use_extended_memory_1 = true;
    bool use_extended_memory_2 = true;
    OrbisProcParam proc_param{};
    if (executable.proc_param_virtual_addr) {
        std::memcpy(&proc_param, reinterpret_cast<const void*>(executable.proc_param_virtual_addr),
                    std::min<u64>(executable.proc_param_size, sizeof(proc_param)));
        if (proc_param.size < sizeof(proc_param)) {
            std::memset(reinterpret_cast<u8*>(&proc_param) + proc_param.size, 0,
                        sizeof(proc_param) - proc_param.size);
        }
        if (proc_param.magic != OrbisProcParam::Magic) {
            return KernelError::NoExec;
        }
    }
    if (proc_param.mem_param) {
        const auto address = reinterpret_cast<VAddr>(proc_param.mem_param);
        u64 size{};
        OrbisKernelMemParam mem_param{};
        std::memcpy(&size, reinterpret_cast<const void*>(address), sizeof(size));
        if (size == ~u64{0}) {
            return KernelError::Acces;
        }
        std::memcpy(&mem_param, reinterpret_cast<const void*>(address),
                    std::min<u64>(size, sizeof(mem_param)));
        if (mem_param.flexible_memory_size) {
            u64 requested_size{};
            std::memcpy(&requested_size, mem_param.flexible_memory_size, sizeof(requested_size));
            if (requested_size != ~u64{0}) {
                if (requested_size >
                        ORBIS_KERNEL_FLEXIBLE_MEMORY_SIZE - ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE ||
                    (requested_size & (GUEST_PAGE_SIZE - 1)) != 0) {
                    return KernelError::Inval;
                }
                flexible_size = ORBIS_KERNEL_FLEXIBLE_MEMORY_BASE + requested_size;
            }
        }
        if (dl.sdk_version < Common::ElfInfo::FW_500) {
            const auto enabled = [&](const u8* ptr) {
                if (!ptr) {
                    return false;
                }
                u8 value{};
                std::memcpy(&value, ptr, sizeof(value));
                return value == 1;
            };
            use_extended_memory_1 = enabled(mem_param.extended_memory_1);
            use_extended_memory_2 = enabled(mem_param.extended_memory_2);
        }
    }
    return memory.SetupMemoryRegions(process, flexible_size, use_extended_memory_1,
                                     use_extended_memory_2);
}

KernelError SysDynlibProcessNeededAndRelocate(Proc& process) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        LOG_ERROR(Lib_Kernel, "This is not a dynamically linked program");
        return KernelError::Inval;
    }

    KernelError error = KernelError::Ok;
    {
        std::scoped_lock lk{dl.sx_bind};
        error = dl.LoadNeededSharedObjects();
        if (error == KernelError::Ok) {
            error = dl.LoadRelocate();
        }
    }
    if (error != KernelError::Ok) {
        return error;
    }
    return DmemProcessRelocated(process);
}

} // namespace Core
