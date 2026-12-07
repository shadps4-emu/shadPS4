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
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"
#include "core/signals.h"

namespace Core {

static constexpr u32 DynlibsInfoLegacySdk = 1U << 5;
static constexpr u64 LazyPltMarker = 0xeffffffe00000000ULL;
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

Proc& CurProc() {
    static Proc process;
    return process;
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

LibraryInfo* DynlibsInfo::FindObjByPath(const std::filesystem::path& path) const {
    const auto requested_path = path.string();
    const auto requested_name = path.filename().string();
    const auto obj = std::ranges::find_if(objects, [&](const LibraryInfo& candidate) {
        return candidate.lib_path == path ||
               std::ranges::any_of(candidate.names, [&](const NameEntry& entry) {
                   return entry.name == requested_path || entry.name == requested_name;
               });
    });
    return obj == objects.end() ? nullptr : &*obj;
}

s32 DynlibsInfo::AllocHandle() {
    return next_handle++;
}

DynlibsInfo::PendingObject DynlibsInfo::ObjNew(const std::filesystem::path& path) {
    PendingObject obj{new LibraryInfo{}};
    obj->lib_path = path;
    obj->name = path.filename().string();
    obj->id = 0;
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

static s32 DynlibInitializePltGotEach(const LibraryInfo& obj) {
    if (!obj.rel_data) {
        return ORBIS_OK;
    }
    const auto& rel = *obj.rel_data;
    const auto within = [](VAddr address, VAddr start, u64 size) {
        return size >= sizeof(u64) && address >= start && address - start <= size - sizeof(u64);
    };
    if (obj.relro_addr != 0 && obj.relro_size != 0) {
        if (!obj.memory) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        if (const auto error =
                obj.memory->Protect(obj.relro_addr, obj.relro_size, MemoryProt::CpuReadWrite);
            error != ORBIS_OK) {
            LOG_ERROR(Core_Linker, "failed to make RELRO segment writable.");
            return error;
        }
    }

    s32 error = ORBIS_OK;
    if (rel.jmp_relocation_table_size != 0 && rel.jmp_relocation_table != nullptr) {
        const size_t count = rel.jmp_relocation_table_size / sizeof(elf_relocation);
        for (size_t i = 0; i < count; ++i) {
            const auto& entry = rel.jmp_relocation_table[i];
            if (entry.rel_offset > std::numeric_limits<VAddr>::max() - obj.relocbase) {
                error = ORBIS_KERNEL_ERROR_ENOEXEC;
                break;
            }
            const auto where = obj.relocbase + entry.rel_offset;
            if (!within(where, obj.data_addr, obj.data_size) &&
                (obj.relro_addr == 0 || !within(where, obj.relro_addr, obj.relro_size))) {
                error = ORBIS_KERNEL_ERROR_ENOEXEC;
                break;
            }
            const u64 lazy_binding_value = LazyPltMarker | i;
            std::memcpy(reinterpret_cast<void*>(where), &lazy_binding_value,
                        sizeof(lazy_binding_value));
        }
    }

    if (obj.relro_addr != 0 && obj.relro_size != 0) {
        if (obj.memory->Protect(obj.relro_addr, obj.relro_size, MemoryProt::CpuRead) != ORBIS_OK) {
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

LibraryInfo* DynlibsInfo::DoLoadObject(const std::filesystem::path& requested_path,
                                       const std::filesystem::path& resolved_path, s32& error,
                                       bool wire) {
    auto obj = ObjNew(resolved_path);
    error = SelfLoadSharedObject(*obj, wire);
    if (error != 0) {
        return nullptr;
    }
    auto add_name = [&obj](std::string name) {
        if (!name.empty() && !std::ranges::any_of(obj->names, [&](const NameEntry& entry) {
                return entry.name == name;
            })) {
            obj->names.push_back(*new NameEntry{}).name = std::move(name);
        }
    };
    add_name(requested_path.filename().string());
    add_name(resolved_path.filename().string());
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
    if (error != 0) {
        LOG_ERROR(Core_Linker, "DigestDynamic failed rv={:#x}", error);
        return nullptr;
    }
    error = DynlibInitializePltGotEach(*obj);
    if (error != 0) {
        LOG_ERROR(Core_Linker, "DynlibInitializePltGotEach failed rv={:#x}", error);
        return nullptr;
    }
    if (obj->textrel) {
        LOG_ERROR(Core_Linker, "{} has impure text", obj->lib_path.string());
        error = ORBIS_KERNEL_ERROR_EINVAL;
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
    tls_max = 0;
    tls_last_offset = tls_last_size = tls_static_size = tls_static_space = 0;
    p_vmspace->SetSdkVersion(0);
}

s32 DynlibsInfo::ProcInitializeStep1(ExecImageParams& image, LibraryInfo*& object) {
    object = nullptr;
    std::call_once(lazy_plt_handler_once, [] {
        Signals::Instance()->RegisterAccessViolationHandler(
            +[](void* context, void*) { return CurProc().p_dynlib.ResolveLazyPlt(context); }, 0);
    });
    std::scoped_lock lock{sx_bind};
    if (libprogram || pending_exec || image.lib_path.empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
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
        if (const auto error = AcquirePerFileInfoObj(*libprogram); error != ORBIS_OK) {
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
    return ORBIS_OK;
}

s32 DynlibsInfo::ProcInitializeStep2() {
    std::scoped_lock lock{sx_bind};
    if (!pending_exec || libprogram != pending_exec.get()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    auto* obj = pending_exec.get();
    if (obj->IsDynamic()) {
        if (const auto error = DigestDynamic(*obj); error != ORBIS_OK) {
            return error;
        }
        obj->rtld_flags |= RtldFlags::InitList;
        sym_zero.st_info = STB_GLOBAL << 4;
        sym_zero.st_value = 0 - obj->relocbase;
        AllocateReloBits(*obj);
    }
    libprogram = LinkObject(std::move(pending_exec));
    return 0;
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
    libprogram->memory->SetSdkVersion(sdk_version);
}

s32 DynlibsInfo::ProcInitializeStep3(const Libraries::HleModuleRegistry& hle_modules,
                                     VAddr& entry_addr) {
    if (sdk_version < Common::ElfInfo::FW_500) {
        bits |= DynlibsInfoLegacySdk;
    }
    if (!libprogram->IsDynamic()) {
        return ORBIS_OK;
    }
    list_main.push_back(*new ObjListEntry{}).obj = libprogram;

    const auto load_module = [&](std::string_view name, s32& error,
                                 bool allow_lle) -> LibraryInfo* {
        error = ORBIS_OK;
        LibraryInfo* object = nullptr;
        if (allow_lle) {
            std::scoped_lock lock{sx_bind};
            const u32 flags =
                0x40U |
                (p_vmspace->GetVmMap().GetProcessBudget() == BudgetPtype::BigApp ? 0x20U : 0U);
            object = PreloadPrxModules(EmulatorSettings.GetSysModulesDir() / name, libprogram,
                                       flags, false, error);
            if (!object && error != ORBIS_KERNEL_ERROR_ENOENT) {
                return nullptr;
            }
        }
        if (!object) {
            const auto* definition = hle_modules.FindModule(name);
            if (!definition) {
                error = ORBIS_KERNEL_ERROR_ENOENT;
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

    s32 error{};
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

    for (const auto& entry : list_main) {
        if (const s32 error = BindHleImports(entry.obj->hle_definition); error != ORBIS_OK) {
            return error;
        }
        ++entry.obj->ref_count;
        if (entry.obj->dagmembers.begin() == entry.obj->dagmembers.end()) {
            entry.obj->dagmembers.push_back(*new ObjListEntry{}).obj = entry.obj;
        }
        if (entry.obj->dldags.begin() == entry.obj->dldags.end()) {
            entry.obj->dldags.push_back(*new ObjListEntry{}).obj = entry.obj;
        }
        if (const auto error = DynlibInitializePltGotEach(*entry.obj); error != ORBIS_OK) {
            return error;
        }
    }
    for (auto& obj : objects) {
        if (&obj != libprogram && obj.id == 0) {
            obj.id = AllocHandle();
        }
    }
    for (const auto& entry : list_main) {
        Devtools::Widget::ModuleList::AddModule(entry.obj->name, entry.obj->lib_path);
    }
    return ORBIS_OK;
}

void DynlibsInfo::LoadCustomModules() {
    const std::string_view title_id = Common::ElfInfo::Instance().GameSerial();
    const auto custom_module_directory =
        Common::FS::GetUserPath(Common::FS::PathType::CustomModulesDir) / title_id;
    std::error_code filesystem_error;
    std::filesystem::create_directories(custom_module_directory, filesystem_error);
    if (filesystem_error) {
        LOG_ERROR(Core_Linker, "Failed to create custom module directory {}: {}",
                  custom_module_directory.string(), filesystem_error.message());
    } else {
        const std::filesystem::directory_iterator end;
        for (std::filesystem::directory_iterator entries{custom_module_directory, filesystem_error};
             !filesystem_error && entries != end; entries.increment(filesystem_error)) {
            const auto entry = *entries;
            if (!entry.is_regular_file(filesystem_error) || filesystem_error) {
                filesystem_error.clear();
                continue;
            }

            s32 preload_error{};
            LibraryInfo* object = nullptr;
            {
                std::scoped_lock lock{sx_bind};
                object = PreloadPrxModules(entry.path(), libprogram, 0, false, preload_error);
                if (object &&
                    !std::ranges::any_of(list_main, [object](const ObjListEntry& list_entry) {
                        return list_entry.obj == object;
                    })) {
                    list_main.push_back(*new ObjListEntry{}).obj = object;
                }
            }
            if (!object) {
                LOG_ERROR(Core_Linker, "Failed to preload custom module {}: {:#x}",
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

LibraryInfo* DynlibsInfo::PreloadPrxModules(const std::filesystem::path& requested_path,
                                            LibraryInfo* caller, u32 flags, bool relative,
                                            s32& error) {
    const auto requested = requested_path.generic_string();
    const bool absolute = requested.starts_with('/') || requested_path.is_absolute();
    const bool has_directory = requested.find('/') != std::string::npos;
    const auto requested_name = requested_path.filename().string();

    if (!relative) {
        const auto existing = std::ranges::find_if(objects, [&](const LibraryInfo& object) {
            return &object != libprogram &&
                   std::ranges::any_of(object.names, [&](const NameEntry& entry) {
                       return entry.name == requested_name;
                   });
        });
        if (existing != objects.end()) {
            error = ORBIS_OK;
            return &*existing;
        }
    }
    if (!absolute && sdk_version >= Common::ElfInfo::FW_400) {
        error = ORBIS_KERNEL_ERROR_ENOENT;
        return nullptr;
    }

    constexpr size_t PathMax = 0x400;
    std::array<char, PathMax> resolved_path{};
    if (absolute || has_directory) {
        const auto requested_string = requested_path.string();
        if (requested_string.empty() || requested_string.size() >= resolved_path.size()) {
            error = ORBIS_KERNEL_ERROR_ENOENT;
            return nullptr;
        }
        std::memcpy(resolved_path.data(), requested_string.c_str(), requested_string.size() + 1);
    } else {
        auto* mounts = Common::Singleton<FileSys::MntPoints>::Instance();
        auto try_path = [&](std::string_view candidate) {
            if (candidate.empty() || candidate.size() >= resolved_path.size()) {
                return false;
            }

            const auto host_candidate = mounts->GetHostPath(candidate);
            std::error_code file_error;
            const bool exists = (!host_candidate.empty() &&
                                 std::filesystem::is_regular_file(host_candidate, file_error)) ||
                                mounts->Exists(candidate);
            if (!exists) {
                return false;
            }
            std::memcpy(resolved_path.data(), candidate.data(), candidate.size());
            resolved_path[candidate.size()] = '\0';
            return true;
        };

        bool found = false;
        const bool host_path = (flags & (1U << 6)) != 0;
        if (!host_path && caller && !caller->lib_path.empty()) {
            const auto caller_dir = caller->lib_path.parent_path().generic_string();
            if (!caller_dir.empty()) {
                found = try_path(caller_dir + "/" + requested);
            }
        }
        if (!found) {
            found = try_path("/system/priv/lib/" + requested);
        }
        if (!found) {
            found = try_path("/system/common/lib/" + requested);
        }

        if (!found) {
            error = ORBIS_KERNEL_ERROR_ENOENT;
            return nullptr;
        }
    }

    const bool wire = (flags & (1U << 5)) != 0;
    return DoLoadObject(requested_path, std::filesystem::path{resolved_path.data()}, error, wire);
}

s32 DynlibsInfo::LoadPrx(const std::filesystem::path& path, LibraryInfo*& obj, bool& needs_init,
                         u32 flags) {
    std::scoped_lock lock{sx_bind};
    const auto previous_tls_max = tls_max;
    const auto exact = std::ranges::find_if(objects, [&](const LibraryInfo& object) {
        return &object != libprogram && object.lib_path == path;
    });
    obj = exact == objects.end() ? nullptr : &*exact;
    if (!obj) {
        s32 error{};
        constexpr u32 Wire = 1U << 5;
        constexpr u32 HostPath = 1U << 6;
        const u32 preload_flags =
            2U | ((flags & 1U) ? Wire : 0U) | ((flags & (1U << 16)) ? HostPath : 0U);
        const bool relative = path.generic_string().find('/') != std::string::npos;
        const u32 old_object_count = obj_count;
        obj = PreloadPrxModules(path, libprogram, preload_flags, relative, error);
        if (!obj) {
            return error;
        }
        needs_init = obj_count != old_object_count;
    } else {
        needs_init = false;
    }

    if (obj->id == 0 && obj != libprogram) {
        obj->id = AllocHandle();
    }
    const bool is_global = std::ranges::any_of(
        list_global, [obj](const ObjListEntry& entry) { return entry.obj == obj; });
    if (!is_global) {
        list_global.push_back(*new ObjListEntry{}).obj = obj;
    }

    const bool newly_referenced = obj->ref_count == 0;
    InitDag(*obj, obj_count);
    RefDag(*obj);
    if (newly_referenced) {
        SetLoadPrxFlags(*obj, flags);
        if (const auto relocate_error = RelocateObject(obj); relocate_error != ORBIS_OK) {
            UnrefDag(*obj);
            UnloadObject(*obj);
            obj = nullptr;
            tls_max = previous_tls_max;
            return relocate_error;
        }
    }
    if (needs_init) {
        Devtools::Widget::ModuleList::AddModule(obj->name, obj->lib_path);
    }
    return 0;
}

s32 DynlibsInfo::UnlinkNonPltRelocEach(LibraryInfo& obj, LibraryInfo& root) {
    if (!obj.rel_data) {
        return ORBIS_OK;
    }
    const auto& rel = *obj.rel_data;
    if (!rel.relocation_table || rel.relocation_table_size == 0) {
        return ORBIS_OK;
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
                return ORBIS_KERNEL_ERROR_ENOEXEC;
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
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
        if (const auto error = RelocateTextOrDataSegment(obj, &value, where, width);
            error != ORBIS_OK) {
            LOG_ERROR(Core_Linker, "Non-PLT unlink write failed in {} at {:#x}: {:#x}", obj.name,
                      where, error);
            return error;
        }
        obj.ClearReloBit(i);
    }
    return ORBIS_OK;
}

s32 DynlibsInfo::UnlinkPltRelocEach(LibraryInfo& obj, LibraryInfo& root) {
    if (!obj.rel_data) {
        return ORBIS_OK;
    }
    const auto& rel = *obj.rel_data;
    if (!rel.jmp_relocation_table || rel.jmp_relocation_table_size == 0) {
        return ORBIS_OK;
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
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
        const auto def = FindSymDef(obj, rela.GetSymbol(), true);
        if (!def.symbol || def.object != &root) {
            continue;
        }

        const auto where = base + rela.rel_offset;
        const u64 lazy_binding_value = LazyPltMarker | i;
        if (const auto error =
                RelocateTextOrDataSegment(obj, &lazy_binding_value, where, sizeof(u64));
            error != ORBIS_OK) {
            LOG_ERROR(Core_Linker, "PLT unlink write failed in {} at {:#x}: {:#x}", obj.name, where,
                      error);
            return error;
        }
        obj.ClearReloBit(rela_count + i);
    }
    return ORBIS_OK;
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

    if (ChangeRelroProtectionAll(MemoryProt::CpuRead | MemoryProt::CpuWrite) != ORBIS_OK) {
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
        if (UnlinkNonPltRelocEach(entry, root) != ORBIS_OK ||
            UnlinkPltRelocEach(entry, root) != ORBIS_OK) {
            break;
        }
    }
    ChangeRelroProtectionAll(MemoryProt::CpuRead);
}

s32 DynlibsInfo::UnloadPrx(s32 handle) {
    std::scoped_lock lk{sx_bind};
    auto* root = FindObjByHandleLocked(handle);
    if (!root) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const u32 ref_count = root->ref_count;
    if (ref_count == 0) {
        LOG_ERROR(Core_Linker, "Invalid shared object handle {:#x}", root->id);
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    UnrefDag(*root);
    if (ref_count != 1) {
        return ORBIS_OK;
    }
    UnlinkImportedSymbols(*root);
    UnloadObject(*root);
    return ORBIS_OK;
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

s32 DynlibsInfo::LoadNeededSharedObjects() {
    for (auto& obj : objects) {
        InitDag(obj, obj_count);
        RefDag(obj);
    }
    return ORBIS_OK;
}

s32 DynlibsInfo::AssignStaticTls(LibraryInfo& object) {
    auto& tls = object.tls;
    if (True(object.rtld_flags & RtldFlags::TlsDone)) {
        return ORBIS_OK;
    }

    if (tls.image_size != 0) {
        u64 tls_size = tls.image_size - 1;
        if (tls.modid != 1) {
            if (tls_size > std::numeric_limits<u64>::max() - tls_last_offset) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            tls_size += tls_last_offset;
        }
        if (tls_size > std::numeric_limits<u64>::max() - tls.align) {
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
        const u64 offset = (u64{0} - tls.align) & (tls_size + tls.align);
        if (tls_static_space != 0 && offset > tls_static_space) {
            return ORBIS_OK;
        }
        if (offset > std::numeric_limits<u32>::max()) {
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
        tls.offset = static_cast<u32>(offset);
        tls_last_offset = offset;
        tls_last_size = tls.image_size;
        tls_static_size = std::max(tls_static_size, static_cast<size_t>(offset));
    }

    object.rtld_flags |= RtldFlags::TlsDone;
    return ORBIS_OK;
}

s32 DynlibsInfo::LoadRelocate() {
    for (const auto& entry : list_main) {
        if (const auto error = AssignStaticTls(*entry.obj); error != ORBIS_OK) {
            return error;
        }
    }
    const auto error = RelocateObject(libprogram);
    if (error != ORBIS_OK) {
        LOG_ERROR(Core_Linker, "Relocation failed: {:#x}", error);
    }
    return error;
}

s32 DynlibsInfo::RelocateObject(LibraryInfo* root) {
    if (!root) {
        return ORBIS_OK;
    }
    s32 error = ChangeRelroProtectionAll(MemoryProt::CpuRead | MemoryProt::CpuWrite);
    if (error == ORBIS_OK) {
        const bool relocate_jmp_slots = False(root->rtld_flags & RtldFlags::JumpSlotsDone);
        error = RelocateOneObject(*root, relocate_jmp_slots);
        if (error == ORBIS_OK) {
            for (auto& entry : objects) {
                auto* object = &entry;
                if (object != root &&
                    (error = RelocateOneObject(*object, relocate_jmp_slots)) != ORBIS_OK) {
                    break;
                }
            }
        }
        ChangeRelroProtectionAll(MemoryProt::CpuRead);
    }
    return error;
}

s32 DynlibsInfo::ChangeRelroProtectionAll(MemoryProt protection) {
    s32 first_error = ORBIS_OK;
    for (auto& entry : objects) {
        auto* object = &entry;
        if (object->relro_addr != 0 && object->relro_size != 0) {
            const auto error = p_vmspace->GetVmMap().Protect(
                p_vmspace->GetDmemManager(), object->relro_addr,
                object->relro_addr + object->relro_size, protection, false);
            if (error != 0) {
                LOG_ERROR(Core_Linker, "Could not change RELRO protection for {}: {:#x}",
                          object->name, error);
                if (first_error == ORBIS_OK) {
                    first_error = error;
                }
            }
        }
    }
    return first_error;
}

s32 DynlibsInfo::RelocNonPlt(LibraryInfo& obj) {
    if (!obj.rel_data) {
        return ORBIS_OK;
    }
    const auto& rel = *obj.rel_data;
    if (rel.relocation_table_size == 0 || !rel.relocation_table) {
        return ORBIS_OK;
    }
    std::vector<SymDef> cache(rel.symbol_table_total_size / sizeof(elf_symbol));
    for (u32 i = 0; i < rel.relocation_table_size / sizeof(elf_relocation); ++i) {
        if (const auto error = RelocEntry(obj, rel.relocation_table[i], i, cache);
            error != ORBIS_OK) {
            return error;
        }
    }
    return ORBIS_OK;
}

s32 DynlibsInfo::RelocJmpSlots(LibraryInfo& obj) {
    if (!obj.rel_data) {
        return ORBIS_OK;
    }
    const auto& rel = *obj.rel_data;
    if (rel.jmp_relocation_table_size == 0 || !rel.jmp_relocation_table) {
        return ORBIS_OK;
    }
    std::vector<SymDef> cache(rel.symbol_table_total_size / sizeof(elf_symbol));
    for (u32 i = 0; i < rel.jmp_relocation_table_size / sizeof(elf_relocation); ++i) {
        if (const auto error = RelocJmpSlot(obj, i, false, cache); error != ORBIS_OK) {
            return error;
        }
    }
    return ORBIS_OK;
}

s32 DynlibsInfo::RelocJmpSlot(LibraryInfo& object, u32 index, bool from_fault,
                              std::span<SymDef> cache) {
    if (!object.rel_data) {
        return from_fault ? ORBIS_KERNEL_ERROR_ENOEXEC : ORBIS_OK;
    }
    const auto& rel = *object.rel_data;
    if (!rel.jmp_relocation_table ||
        index >= rel.jmp_relocation_table_size / sizeof(elf_relocation)) {
        return from_fault ? ORBIS_KERNEL_ERROR_ENOEXEC : ORBIS_OK;
    }
    const u64 relocation_index = rel.relocation_table_size / sizeof(elf_relocation) + index;
    if (relocation_index > std::numeric_limits<u32>::max() ||
        relocation_index / 64 >= object.relo_bits_process.size()) {
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    const auto count = static_cast<u32>(relocation_index);
    if (object.TestReloBit(count)) {
        return ORBIS_OK;
    }

    const auto& rela = rel.jmp_relocation_table[index];
    if (rela.GetType() != R_X86_64_JUMP_SLOT) {
        LOG_ERROR(Core_Linker, "Invalid PLT relocation {} in {}", index, object.name);
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }

    const auto symbol_index = rela.GetSymbol();
    const auto definition = FindSymDef(object, symbol_index, true, cache);

    u64 data{};
    bool mark_relocation_done = true;
    if (definition.symbol && definition.object) {
        if (from_fault && False(object.rtld_flags & RtldFlags::JumpSlotsDone) &&
            False(definition.object->rtld_flags & RtldFlags::JumpSlotsDone)) {
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
        if (definition.symbol->GetVisibility() == STV_HIDDEN && definition.object != &object) {
            return from_fault ? ORBIS_KERNEL_ERROR_ENOEXEC : ORBIS_OK;
        }
        data = definition.object->GetRelocBase() + rela.rel_addend + definition.symbol->st_value;
    } else {
        mark_relocation_done = ResolveStub(object, symbol_index, data);
        if (!mark_relocation_done && data == 0) {
            return from_fault ? ORBIS_KERNEL_ERROR_ENOEXEC : ORBIS_OK;
        }
        data += rela.rel_addend;
    }

    const auto where = object.GetRelocBase() + rela.rel_offset;
    if (const auto error = RelocateTextOrDataSegment(object, &data, where, sizeof(u64));
        error != ORBIS_OK) {
        LOG_ERROR(Core_Linker, "PLT relocation write failed in {} at {:#x}: {:#x}", object.name,
                  where, error);
        return error;
    }
    if (mark_relocation_done) {
        object.SetReloBit(count);
    }
    return ORBIS_OK;
}

s32 DynlibsInfo::RelocateOneObject(LibraryInfo& obj, bool relocate_jmp_slots) {
    if (const auto error = RelocNonPlt(obj); error != ORBIS_OK) {
        return error;
    }
    return relocate_jmp_slots ? RelocJmpSlots(obj) : ORBIS_OK;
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
                                        VAddr& out_addr) {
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
        return search(req);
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

s32 DynlibsInfo::RelocateTextOrDataSegment(const LibraryInfo& obj, const void* src, VAddr dst,
                                           size_t size) const {
    const bool text_relocation = obj.textrel && dst >= obj.mapbase && size <= obj.text_size &&
                                 dst - obj.mapbase <= obj.text_size - size;
    if (text_relocation && sdk_version >= Common::ElfInfo::FW_170) {
        LOG_ERROR(Core_Linker, "Text relocation prohibited in {} at {:#x}", obj.name, dst);
        return ORBIS_KERNEL_ERROR_ENOEXEC;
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

s32 DynlibsInfo::RelocEntry(LibraryInfo& object, const elf_relocation& rela, u32 index,
                            std::span<SymDef> cache) {
    if (object.TestReloBit(index)) {
        return ORBIS_OK;
    }
    const auto type = rela.GetType();
    size_t width{};
    switch (type) {
    case R_X86_64_NONE:
        return ORBIS_OK;
    case R_X86_64_COPY:
        if (False(object.rtld_flags & RtldFlags::MainProgram)) {
            return ORBIS_OK;
        }
        LOG_ERROR(Core_Linker, "Unexpected COPY relocation in {}", object.name);
        return ORBIS_KERNEL_ERROR_ENOEXEC;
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
        return ORBIS_KERNEL_ERROR_ENOEXEC;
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
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }

    u64 previous{};
    if (type == R_X86_64_DTPMOD64 || type == R_X86_64_DTPOFF64 || type == R_X86_64_DTPOFF32) {
        VAddr mapping_end{};
        u32 prot{};
        if (const auto error = p_vmspace->QueryProtection(where, nullptr, &mapping_end, &prot);
            error != ORBIS_OK || where >= mapping_end || width > mapping_end - where ||
            !True(static_cast<MemoryProt>(prot) & MemoryProt::CpuRead)) {
            LOG_ERROR(Core_Linker, "Relocation read failed in {} at {:#x}", object.name, where);
            return ORBIS_KERNEL_ERROR_ENOEXEC;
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
            return ORBIS_OK;
        }

        if (!def.symbol && !mark_relocation_done && address == 0) {
            return ORBIS_OK;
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
                if (const auto error = AssignStaticTls(*def.object); error != ORBIS_OK) {
                    return error;
                }
                if (False(def.object->rtld_flags & RtldFlags::TlsDone)) {
                    LOG_ERROR(Core_Linker, "No space for static TLS in {}", def.object->name);
                    return ORBIS_KERNEL_ERROR_ENOEXEC;
                }
            }
            value = def.symbol ? def.symbol->st_value - def.object->tls.offset + addend : addend;
            break;
        default:
            LOG_ERROR(Core_Linker, "Unsupported relocation type {} in {}", type, object.name);
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }

        const auto resolved_address =
            type == R_X86_64_PC32 ? where + static_cast<s32>(value) : value;
        if (def.symbol && def.symbol != &sym_zero && !def.object->is_hle &&
            (type == R_X86_64_64 || type == R_X86_64_PC32 || type == R_X86_64_GLOB_DAT) &&
            !in_object(*def.object, resolved_address)) {
            LOG_ERROR(Core_Linker, "Relocation target outside {} in {}", def.object->name,
                      object.name);
            return ORBIS_KERNEL_ERROR_ENOEXEC;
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
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }

    if (const auto error = RelocateTextOrDataSegment(object, &value, where, width);
        error != ORBIS_OK) {
        LOG_ERROR(Core_Linker, "Relocation write failed in {} at {:#x}: {:#x}", object.name, where,
                  error);
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    if (mark_relocation_done) {
        object.SetReloBit(index);
    }
    return ORBIS_OK;
}

bool DynlibsInfo::ResolveLazyPlt(void* context) {
    if (!context) {
        return false;
    }
    const auto instruction_address = reinterpret_cast<VAddr>(Common::GetRip(context));
    if (instruction_address == 0 || instruction_address > std::numeric_limits<VAddr>::max() - 6) {
        return false;
    }

    std::scoped_lock lock{sx_bind};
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
    const bool in_data = slot_address >= object.data_addr && object.data_size >= sizeof(u64) &&
                         slot_address - object.data_addr <= object.data_size - sizeof(u64);
    const bool in_relro = object.relro_addr != 0 && object.relro_size >= sizeof(u64) &&
                          slot_address >= object.relro_addr &&
                          slot_address - object.relro_addr <= object.relro_size - sizeof(u64);
    if ((!in_data && !in_relro) || !rel.jmp_relocation_table) {
        return false;
    }

    u64 marker{};
    std::memcpy(&marker, reinterpret_cast<const void*>(slot_address), sizeof(marker));
    if ((marker & 0xffffffff00000000ULL) != LazyPltMarker) {
        return std::ranges::any_of(objects, [marker](const LibraryInfo& loaded) {
            return loaded.text_size != 0 && marker >= loaded.mapbase &&
                   marker - loaded.mapbase < loaded.text_size;
        });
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

    if (in_relro &&
        (!object.memory || object.memory->Protect(object.relro_addr, object.relro_size,
                                                  MemoryProt::CpuReadWrite) != ORBIS_OK)) {
        return false;
    }

    const s32 error = RelocJmpSlot(object, plt_index, true);
    const s32 protect_error =
        in_relro ? object.memory->Protect(object.relro_addr, object.relro_size, MemoryProt::CpuRead)
                 : ORBIS_OK;
    if (error != ORBIS_OK || protect_error != ORBIS_OK) {
        LOG_ERROR(Core_Linker, "Lazy PLT resolution failed for {} index {}: {:#x}", object.name,
                  plt_index, error != ORBIS_OK ? error : protect_error);
        return false;
    }

    const u32 relocation_index =
        static_cast<u32>(rel.relocation_table_size / sizeof(elf_relocation)) + plt_index;
    return object.TestReloBit(relocation_index);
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

s32 AcquirePerFileInfoObj(LibraryInfo& obj) {
    std::scoped_lock lock{sx_subr_dynlib};
    if (!obj.lib_path.empty()) {
        for (auto& entry : g_rel_data) {
            if (entry.file_path == obj.lib_path) {
                ++entry.refs;
                obj.rel_data = &entry;
                return ORBIS_OK;
            }
        }
    }

    auto rel_owner = std::make_unique<RelData>();
    auto& rel = *rel_owner;
    rel.file_path = obj.lib_path;

    for (const auto& phdr : obj.elf.GetProgramHeader()) {
        if (phdr.p_type == PT_DYNAMIC && phdr.p_filesz != 0) {
            rel.dynamic.resize(phdr.p_filesz);
            if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(rel.dynamic.data()), phdr.p_offset,
                                        phdr.p_filesz)) {
                return ORBIS_KERNEL_ERROR_EIO;
            }
        } else if (phdr.p_type == PT_SCE_DYNLIBDATA && phdr.p_filesz != 0) {
            rel.sce_dynlib_data.resize(phdr.p_filesz);
            if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(rel.sce_dynlib_data.data()),
                                        phdr.p_offset, phdr.p_filesz)) {
                return ORBIS_KERNEL_ERROR_EIO;
            }
        } else if (phdr.p_type == PT_SCE_COMMENT && phdr.p_filesz != 0) {
            rel.comment.resize(phdr.p_filesz);
            if (!obj.elf.TryLoadSegment(std::bit_cast<VAddr>(rel.comment.data()), phdr.p_offset,
                                        phdr.p_filesz)) {
                LOG_WARNING(Core_Linker, "failed to load PT_SCE_COMMENT segment of {}. Ignored",
                            obj.lib_path.string());
                rel.comment.clear();
            }
        }
    }

    const auto& dynlib = rel.sce_dynlib_data;
    const auto& dynamic = rel.dynamic;
    if (dynamic.empty()) {
        return ORBIS_OK;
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
        return ORBIS_KERNEL_ERROR_ENOEXEC;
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
                return ORBIS_KERNEL_ERROR_EINVAL;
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
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            has_relaent = true;
            break;
        case DT_SCE_SYMENT:
        case DtSyment:
            rel.symbol_table_entries_size = value;
            if (value != sizeof(elf_symbol)) {
                return ORBIS_KERNEL_ERROR_EINVAL;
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
            return ORBIS_KERNEL_ERROR_EINVAL;
        case DtPltgot:
        case DtRpath:
        case DtBindNow:
        case DtRunpath:
        case DtEncoding:
        default:
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }

    if (!has_hash_size || !has_symtab_size) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if ((obj.elf.IsSharedLib() && (!has_original_filename || !has_module_info)) ||
        !has_fingerprint || !has_hash || !has_pltgot || !has_jmprel || !has_pltrel ||
        !has_pltrelsz || !has_rela || !has_relasz || !has_relaent || !has_strtab || !has_strsz ||
        !has_symtab || !has_syment) {
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    if (rel.jmp_relocation_table_size % sizeof(elf_relocation) ||
        rel.relocation_table_size % sizeof(elf_relocation)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (!strtab_offset || !hash_offset || !symtab_offset || !rela_offset || !jmprel_offset ||
        !range_valid(*strtab_offset, rel.str_table_size) || *strtab_offset == dynlib.size() ||
        !range_valid(*hash_offset, rel.hash_table_size) ||
        !range_valid(*symtab_offset, rel.symbol_table_total_size) ||
        !range_valid(*rela_offset, rel.relocation_table_size) ||
        !range_valid(*jmprel_offset, rel.jmp_relocation_table_size) ||
        rel.symbol_table_total_size % sizeof(elf_symbol) || rel.hash_table_size < 2 * sizeof(u32)) {
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }

    u32 counts[2];
    std::memcpy(counts, rel.hash_table, sizeof(counts));
    if ((u64{counts[0]} + counts[1] + 2) * sizeof(u32) > rel.hash_table_size) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    rel.nbuckets = counts[0];
    rel.nchains = counts[1];

    rel.refs = 1;
    obj.rel_data = &g_rel_data.push_front(*rel_owner.release());
    return ORBIS_OK;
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

s32 DigestDynamic(LibraryInfo& obj) {
    if (!obj.rel_data || obj.rel_data->dynamic.empty()) {
        return ORBIS_OK;
    }
    const auto& rel = *obj.rel_data;
    auto& info = obj.info;
    const auto& dynlib = rel.sce_dynlib_data;
    const auto& dynamic = rel.dynamic;

    if (dynamic.size() % sizeof(elf_dynamic) || !rel.str_table) {
        return ORBIS_KERNEL_ERROR_ENOEXEC;
    }
    const auto entries = std::span(reinterpret_cast<const elf_dynamic*>(dynamic.data()),
                                   dynamic.size() / sizeof(elf_dynamic));
    const auto end = std::ranges::find(entries, DT_NULL, &elf_dynamic::d_tag);
    const auto get_string = [&rel](u64 offset) -> std::optional<std::string_view> {
        if (offset >= rel.str_table_size) {
            return std::nullopt;
        }
        const char* begin = rel.str_table + offset;
        const auto* terminator =
            static_cast<const char*>(std::memchr(begin, '\0', rel.str_table_size - offset));
        return terminator ? std::optional<std::string_view>{std::string_view(begin, terminator)}
                          : std::nullopt;
    };

    constexpr s64 DtFlags1 = 0x6ffffffb;
    constexpr u64 DfSymbolic = 0x2;
    constexpr u64 DfTextrel = 0x4;
    constexpr u64 DfBindNow = 0x8;
    std::optional<u64> soname_offset;
    bool has_fingerprint{};

    for (auto dyn = entries.begin(); dyn != end; ++dyn) {
        const u64 value = dyn->d_un.d_val;
        switch (dyn->d_tag) {
        case DT_INIT:
        case DT_FINI: {
            if (value > std::numeric_limits<VAddr>::max() - obj.relocbase) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            const VAddr address = obj.relocbase + value;
            if (address < obj.mapbase || obj.text_size < sizeof(u64) ||
                address - obj.mapbase > obj.text_size - sizeof(u64)) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            if (dyn->d_tag == DT_INIT) {
                obj.init_proc_addr = address;
            } else {
                obj.fini_proc_addr = address;
            }
            break;
        }
        case DT_SCE_PLTGOT: {
            obj.pltgot_virtual_addr = value;
            if (value > std::numeric_limits<VAddr>::max() - obj.relocbase) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            const VAddr address = obj.relocbase + value;
            const bool in_data = address >= obj.data_addr && obj.data_size >= sizeof(u64) &&
                                 address - obj.data_addr <= obj.data_size - sizeof(u64);
            const bool in_relro = address >= obj.relro_addr && obj.relro_size >= sizeof(u64) &&
                                  address - obj.relro_addr <= obj.relro_size - sizeof(u64);
            if (!in_data && !in_relro) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            break;
        }
        case DT_TEXTREL:
            obj.textrel = true;
            break;
        case DT_FLAGS:
            obj.flags = value;
            if ((value & DfSymbolic) || (value & DfBindNow)) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            if (value & DfTextrel) {
                obj.textrel = true;
            }
            break;
        case DtFlags1:
            if (value & (0x40 | 0x8 | 0x1 | 0x10)) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            break;
        case DT_DEBUG:
            obj.debug = value;
            break;
        case DT_INIT_ARRAY:
            obj.init_array_virtual_addr = value;
            break;
        case DT_FINI_ARRAY:
            obj.fini_array_virtual_addr = value;
            break;
        case DT_INIT_ARRAYSZ:
            obj.init_array_size = value;
            break;
        case DT_FINI_ARRAYSZ:
            obj.fini_array_size = value;
            break;
        case DT_PREINIT_ARRAY:
            obj.preinit_array_virtual_addr = value;
            break;
        case DT_PREINIT_ARRAYSZ:
            obj.preinit_array_size = value;
            break;
        case DT_NEEDED: {
            const auto name = get_string(value);
            if (!name) {
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            obj.needed.push_back(*new NeededEntry{}).name = *name;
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
                const auto module_name = get_string(entry.name_offset);
                if (!module_name) {
                    return ORBIS_KERNEL_ERROR_EINVAL;
                }
                std::string full_name(*module_name);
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
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            entry->attr = static_cast<u16>(value);
            break;
        }
        case DT_SCE_FINGERPRINT:
            if (value > dynlib.size() || info.fingerprint.size() > dynlib.size() - value) {
                return ORBIS_KERNEL_ERROR_ENOEXEC;
            }
            std::memcpy(info.fingerprint.data(), dynlib.data() + value, info.fingerprint.size());
            has_fingerprint = true;
            break;
        case DT_SCE_ORIGINAL_FILENAME: {
            const auto filename = get_string(value);
            if (!filename) {
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            obj.original_filename.assign(*filename);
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
            break;
        case 2:          // DT_PLTRELSZ
        case 8:          // DT_RELASZ
        case 9:          // DT_RELAENT
        case 10:         // DT_STRSZ
        case 11:         // DT_SYMENT
        case 20:         // DT_PLTREL
        case 0x6ffffff9: // DT_RELACOUNT
            break;
        case 0x60000005: // DT_SCE_IDTABENTSZ
            if (value != sizeof(u64)) {
                return ORBIS_KERNEL_ERROR_EINVAL;
            }
            break;
        case 16: // DT_SYMBOLIC
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        default:
            // AcquirePerFileInfoObj rejects unsupported tags before this pass.
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }

    if (!has_fingerprint && dynlib.size() >= info.fingerprint.size()) {
        std::memcpy(info.fingerprint.data(), dynlib.data(), info.fingerprint.size());
    }

    if (soname_offset) {
        const auto soname = get_string(*soname_offset);
        if (!soname) {
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
        obj.soname.assign(*soname);
        obj.names.push_back(*new NameEntry{}).name.assign(*soname);
    }

    return ORBIS_OK;
}

std::string_view LibraryInfo::ObjGetStr(u64 offset) const {
    if (!rel_data || !rel_data->str_table || offset >= rel_data->str_table_size) {
        return {};
    }
    const char* begin = rel_data->str_table + offset;
    const auto* end =
        static_cast<const char*>(std::memchr(begin, 0, rel_data->str_table_size - offset));
    return end ? std::string_view(begin, end) : std::string_view{};
}

const LibraryEntry* LibraryInfo::GetSubModule(u16 id) const {
    const auto entry = std::ranges::find(lib_modules, id, &LibraryEntry::id);
    return entry == lib_modules.end() ? nullptr : &*entry;
}

const LibraryEntry* LibraryInfo::GetSubLib(u16 id) const {
    const auto entry = std::ranges::find(lib_table, id, &LibraryEntry::id);
    return entry == lib_table.end() ? nullptr : &*entry;
}

static s32 CopyoutModuleHandleList(Proc& process, s32* handles, u64 capacity, u64* count,
                                   bool include_system) {
    auto& dl = process.p_dynlib;
    std::vector<s32> loaded;
    {
        std::scoped_lock lock{dl.sx_bind};
        if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
            return ORBIS_KERNEL_ERROR_EPERM;
        }
        if (include_system && dl.obj_count > capacity) {
            return ORBIS_KERNEL_ERROR_ENOMEM;
        }
        loaded.reserve(dl.obj_count);
        for (const auto& object : dl.objects) {
            if (include_system || !object.IsSystemLib()) {
                if (loaded.size() >= capacity) {
                    return ORBIS_KERNEL_ERROR_ENOMEM;
                }
                loaded.push_back(object.id);
            }
        }
    }
    if (!loaded.empty()) {
        if (!handles) {
            return ORBIS_KERNEL_ERROR_EFAULT;
        }
        std::ranges::copy(loaded, handles);
    }
    if (!count) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    *count = loaded.size();
    return ORBIS_OK;
}

s32 SysDynlibGetList(Proc& process, s32* handles, u64 capacity, u64* count) {
    return CopyoutModuleHandleList(process, handles, capacity, count, true);
}

s32 SysDynlibGetList2(Proc& process, s32* handles, u64 capacity, u64* count) {
    return CopyoutModuleHandleList(process, handles, capacity, count, false);
}

s32 SysDynlibGetProcParam(Proc& process, VAddr* address, u64* size) {
    auto& dl = process.p_dynlib;
    std::scoped_lock lock{dl.sx_bind};
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (!address) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    *address = dl.libprogram->proc_param_virtual_addr;
    if (!size) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    *size = dl.libprogram->proc_param_size;
    return ORBIS_OK;
}

s32 SysDynlibDlsym(Proc& process, s32 handle, const char* symbol, void** address) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (!symbol) {
        return ORBIS_KERNEL_ERROR_EFAULT;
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
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }

    const std::string_view query{name.data(), length};
    const auto* caller = dl.GetLibByAddr(g_guest_caller_address, 1);
    const auto* target = dl.FindObjByHandle(handle);
    if (!target) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const bool from_libkernel = caller && caller == dl.libkernel;
    constexpr auto protected_objects = RtldFlags::System | RtldFlags::AppModule;
    if (caller && !from_libkernel && dl.sdk_version >= Common::ElfInfo::FW_400 &&
        False(caller->rtld_flags & protected_objects) &&
        True(target->rtld_flags & protected_objects)) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    const bool encoded = from_libkernel && (query == "BaOKcng8g88" || query == "KpDMrPHvt3Q");
    auto* result = dl.Dlsym(handle, query, encoded);
    LOG_DEBUG(Lib_Kernel, "handle = {}, symbol = '{}', resolved = {}", handle, query,
              fmt::ptr(result));
    if (!result) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if (!address) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    *address = result;
    return ORBIS_OK;
}

static bool IsSystemModulePath(const std::filesystem::path& module_path) {
    const auto guest_path = module_path.generic_string();
    const auto sandbox = std::string{"/"} + Libraries::Kernel::sceKernelGetFsSandboxRandomWord();
    if (guest_path.starts_with("/system/") || guest_path.starts_with("/sys/common/lib/") ||
        guest_path.starts_with(sandbox + "/common/lib/") ||
        guest_path.starts_with(sandbox + "/priv/lib/")) {
        return true;
    }
    const auto host_system =
        EmulatorSettings.GetSysModulesDir().lexically_normal().generic_string();
    return !host_system.empty() &&
           module_path.lexically_normal().generic_string().starts_with(host_system + '/');
}

s32 SysDynlibLoadPrx(Proc& process, const char* path, u32 flags, s32* handle) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if ((flags & 0xfff8ffff) != 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (!path) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    constexpr size_t MaxPath = 0x400;
    const size_t length = strnlen(path, MaxPath);
    if (length == MaxPath) {
        return ORBIS_KERNEL_ERROR_ENAMETOOLONG;
    }
    if (!handle) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }

    LOG_INFO(Kernel_Sce, "path = {}, flags = {:#x}", path, flags);

    std::filesystem::path module_path{std::string_view(path, length)};
    const auto filename = module_path.filename().string();
    const bool is_system = IsSystemModulePath(module_path);
    bool allow_lle = !is_system;

    if (is_system) {
        const auto& game_serial = Common::ElfInfo::Instance().GameSerial();
        const auto override_path = EmulatorSettings.GetSysModulesDir() / game_serial / filename;
        if (!game_serial.empty()) {
            if (std::filesystem::exists(override_path)) {
                module_path = override_path;
                allow_lle = true;
            }
        }
        allow_lle |= Libraries::IsSystemModuleLleAllowed(filename);
    }

    LibraryInfo* object{};
    bool needs_init{};
    const u32 load_flags =
        flags | (dl.p_vmspace->GetVmMap().GetProcessBudget() == BudgetPtype::BigApp ? 1U : 0U);
    const s32 error = allow_lle ? dl.LoadPrx(module_path, object, needs_init, load_flags)
                                : ORBIS_KERNEL_ERROR_ENOENT;
    if (error == ORBIS_OK) {
        (void)needs_init;
        *handle = object->id;
        return ORBIS_OK;
    }
    if (error == ORBIS_KERNEL_ERROR_ENOENT &&
        (is_system || module_path.is_absolute() || (length != 0 && path[0] == '/') ||
         dl.sdk_version < Common::ElfInfo::FW_400)) {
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

s32 SysDynlibUnloadPrx(Proc& process, s32 handle) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    return dl.UnloadPrx(handle);
}

s32 SysDynlibLoadHle(Proc& process, const Libraries::HleModuleDefinition& definition, s32* handle,
                     u32 flags) {
    if (!handle) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (definition.name.empty() || definition.libraries.empty()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    LibraryInfo* object{};
    bool needs_init{};
    const s32 error = process.p_dynlib.LoadHleModule(definition, object, needs_init, flags);
    if (error != ORBIS_OK) {
        return error;
    }
    (void)needs_init;
    *handle = object->id;
    return ORBIS_OK;
}

s32 SysDynlibGetObjMember(Proc& process, s32 handle, u32 member, VAddr* value) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    std::scoped_lock lock{dl.sx_bind};
    const auto object_it = std::ranges::find(dl.objects, handle, &LibraryInfo::id);
    if (object_it == dl.objects.end()) {
        return ORBIS_KERNEL_ERROR_ESRCH;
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
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    if (!value) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    *value = result;
    return ORBIS_OK;
}

static void CopyModuleName(const LibraryInfo& object,
                           std::array<char, SCE_DBG_MAX_NAME_LENGTH>& name) {
    const std::string path = object.lib_path.string();
    const char separator = path.starts_with("/host/") ? '\\' : '/';
    const auto separator_pos = path.rfind(separator);
    const std::string_view basename =
        std::string_view{path}.substr(separator_pos == std::string::npos ? 0 : separator_pos + 1);
    std::memcpy(name.data(), basename.data(), std::min(basename.size(), name.size() - 1));
}

static s32 KernDynlibGetInfo(Proc& process, s32 handle, u32 flags, OrbisKernelModuleInfo* info) {
    auto& dl = process.p_dynlib;
    std::scoped_lock lock{dl.sx_bind};
    const auto object = std::ranges::find(dl.objects, handle, &LibraryInfo::id);
    if (object == dl.objects.end()) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    if ((flags & 1) == 0 && object->IsSystemLib()) {
        return ORBIS_KERNEL_ERROR_EPERM;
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
    return ORBIS_OK;
}

s32 SysDynlibGetInfo(Proc& process, s32 handle, OrbisKernelModuleInfo* info) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (!info) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size != sizeof(OrbisKernelModuleInfo)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    const s32 error = KernDynlibGetInfo(process, handle, 1, info);
    if (error != ORBIS_OK) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }
    info->st_size = 0;
    return ORBIS_OK;
}

s32 SysDynlibGetInfo2(Proc& process, s32 handle, OrbisKernelModuleInfo* info) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (!info) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size != sizeof(OrbisKernelModuleInfo)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    const u64 size = info->st_size;
    if (const s32 error = KernDynlibGetInfo(process, handle, 0, info); error != ORBIS_OK) {
        return error;
    }
    info->st_size = size;
    return ORBIS_OK;
}

s32 SysDynlibGetInfoEx(Proc& process, s32 handle, u32 flags, OrbisKernelModuleInfoEx* info) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        return ORBIS_KERNEL_ERROR_EPERM;
    }
    if (!info) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (info->st_size != sizeof(OrbisKernelModuleInfoEx)) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    std::scoped_lock lock{dl.sx_bind};
    const auto object_it = std::ranges::find(dl.objects, handle, &LibraryInfo::id);
    if (object_it == dl.objects.end()) {
        return ORBIS_KERNEL_ERROR_ESRCH;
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
    return ORBIS_OK;
}

s32 SysDynlibDoCopyRelocations(Proc& process) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        LOG_ERROR(Lib_Kernel, "This is not a dynamically linked program");
        return ORBIS_KERNEL_ERROR_EPERM;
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
            return ORBIS_KERNEL_ERROR_EINVAL;
        }
    }
    return ORBIS_OK;
}

s32 SysGetProcTypeInfo(Proc& process, void* info) {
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
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    ProcTypeInfo result{.size = size, .ptype = -1, .pflags = 0};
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
    std::memcpy(info, &result, sizeof(result));
    return ORBIS_OK;
}

static s32 DmemProcessRelocated(Proc& process) {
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
            return ORBIS_KERNEL_ERROR_ENOEXEC;
        }
    }
    if (proc_param.mem_param) {
        const auto address = reinterpret_cast<VAddr>(proc_param.mem_param);
        u64 size{};
        OrbisKernelMemParam mem_param{};
        std::memcpy(&size, reinterpret_cast<const void*>(address), sizeof(size));
        if (size == ~u64{0}) {
            return ORBIS_KERNEL_ERROR_EACCES;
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
                    return ORBIS_KERNEL_ERROR_EINVAL;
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
    return memory.SetupMemoryRegions(flexible_size, use_extended_memory_1, use_extended_memory_2);
}

s32 SysDynlibProcessNeededAndRelocate(Proc& process) {
    auto& dl = process.p_dynlib;
    if (!dl.libprogram || !dl.libprogram->IsDynamic()) {
        LOG_ERROR(Lib_Kernel, "This is not a dynamically linked program");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    s32 error = ORBIS_OK;
    {
        std::scoped_lock lk{dl.sx_bind};
        error = dl.LoadNeededSharedObjects();
        if (error == ORBIS_OK) {
            error = dl.LoadRelocate();
        }
    }
    if (error != ORBIS_OK) {
        return error;
    }
    return DmemProcessRelocated(process);
}

} // namespace Core
