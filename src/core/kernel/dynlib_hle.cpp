// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/logging/log.h"
#include "core/aerolib/aerolib.h"
#include "core/aerolib/stubs.h"
#include "core/devtools/widget/module_list.h"
#include "core/kernel/dynlib.h"
#include "core/kernel/kernel.h"
#include "core/kernel/process.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"

namespace Core {

static VAddr LookupProcessHleImportOverride(const VAddr* slot) noexcept {
    auto* proc = TryCurProc();
    if (!proc) {
        return 0;
    }
    auto& dl = proc->p_dynlib;
    if (!dl.has_hle_import_overrides.load(std::memory_order_acquire)) {
        return 0;
    }
    std::shared_lock lk{dl.hle_override_mutex};
    const auto it = dl.hle_import_overrides.find(slot);
    return it != dl.hle_import_overrides.end() ? it->second : 0;
}

void DynlibsInfo::ClearHleImportOverrides() noexcept {
    std::unique_lock lk{hle_override_mutex};
    hle_import_overrides.clear();
    if (has_hle_import_overrides.exchange(false, std::memory_order_acq_rel)) {
        g_active_hle_import_overrides.fetch_sub(1, std::memory_order_relaxed);
    }
}

static std::string EncodeHleDynlibId(u16 id) {
    static constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    std::string encoded;
    for (; id != 0; id >>= 6) {
        encoded.push_back(alphabet[id & 0x3f]);
    }
    std::ranges::reverse(encoded);
    return encoded;
}

static u8 HleElfSymbolType(Libraries::HleExportType type) {
    switch (type) {
    case Libraries::HleExportType::Function:
        return STT_FUN;
    case Libraries::HleExportType::Object:
        return STT_OBJECT;
    case Libraries::HleExportType::Tls:
        return STT_TLS;
    default:
        return STT_NOTYPE;
    }
}

static std::string MakeHleModulePath(std::string_view name) {
    std::string filename{name};
    if (!filename.ends_with(".sprx")) {
        filename += ".sprx";
    }
    return "/system/common/lib/" + filename;
}

static s32 PS4_SYSV_ABI DefaultHleModuleInit(u64, const void*, void*) {
    return 0;
}

LibraryInfo* DynlibsInfo::CreateHleModule(const Libraries::HleModuleDefinition& definition,
                                          KernelError& error) {
    const auto path = MakeHleModulePath(definition.name);
    if (auto* existing = FindObjByPath(path)) {
        error = KernelError::Ok;
        return existing;
    }

    struct LibEntry {
        u32 name_offset;
        u16 version;
        u16 id;
    };
    struct ModEntry {
        std::string_view name;
        u32 name_offset;
        u16 id;
    };

    std::string strings(1, '\0');
    auto append_string = [&](std::string_view s) -> u32 {
        const auto offset = static_cast<u32>(strings.size());
        strings.append(s);
        strings.push_back('\0');
        return offset;
    };

    std::vector<LibEntry> library_ids;
    std::vector<ModEntry> module_ids;
    std::vector<elf_symbol> symbols(1);

    for (const auto& library : definition.libraries) {
        ASSERT(library_ids.size() < std::numeric_limits<u16>::max());
        const auto lib_id = static_cast<u16>(library_ids.size());
        library_ids.push_back({append_string(library.name), library.version, lib_id});

        auto mod_it = std::ranges::find(module_ids, library.module, &ModEntry::name);
        if (mod_it == module_ids.end()) {
            ASSERT(module_ids.size() < std::numeric_limits<u16>::max());
            const auto id = static_cast<u16>(module_ids.size());
            module_ids.push_back({library.module, append_string(library.module), id});
            mod_it = std::prev(module_ids.end());
        }

        const size_t export_count = symbols.size() - 1;
        ASSERT(library.exports.size() < std::numeric_limits<u16>::max() - export_count);

        const std::string suffix =
            "#" + EncodeHleDynlibId(lib_id) + "#" + EncodeHleDynlibId(mod_it->id);
        for (const auto& export_record : library.exports) {
            const auto symbol_name_offset = static_cast<u32>(strings.size());
            const std::string_view nid{export_record.nid};
            strings.append(nid);
            if (nid != "BaOKcng8g88" && nid != "KpDMrPHvt3Q") {
                strings.append(suffix);
            }
            strings.push_back('\0');

            VAddr symbol_address = export_record.address;
            if (owner_proc != nullptr && definition.name == "libkernel") {
                if (nid == "+2thxYZ4syk") {
                    symbol_address = reinterpret_cast<VAddr>(&owner_proc->guest_environ);
                } else if (nid == "djxxOmW6-aw") {
                    symbol_address = reinterpret_cast<VAddr>(&owner_proc->guest_progname);
                }
            }

            symbols.push_back(elf_symbol{
                .st_name = symbol_name_offset,
                .st_info =
                    static_cast<u8>((STB_GLOBAL << 4) | HleElfSymbolType(export_record.type)),
                .st_other = STV_DEFAULT,
                .st_shndx = SHN_ABS,
                .st_value = symbol_address,
                .st_size = 0,
            });
        }
    }

    const size_t export_count = symbols.size() - 1;
    const size_t symbol_table_offset = Common::AlignUp(strings.size(), alignof(elf_symbol));
    const size_t symbol_table_size = symbols.size() * sizeof(elf_symbol);
    const size_t hash_table_offset =
        Common::AlignUp(symbol_table_offset + symbol_table_size, alignof(u32));
    const size_t hash_table_size = (2 + 1 + symbols.size()) * sizeof(u32);
    constexpr u64 PageSize = 16 * 1024;
    const u64 mapping_size = Common::AlignUp(hash_table_offset + hash_table_size, PageSize);

    auto object = ObjNew(path);
    VAddr metadata_addr{};
    error = p_vmspace->MapMemory(&metadata_addr, mapping_size, MemoryProt::CpuReadWrite,
                                 MemoryMapFlags::Private | MemoryMapFlags::Anon |
                                     MemoryMapFlags::System,
                                 -1, 0, "HLE dynlib metadata");
    if (error != KernelError::Ok) {
        return nullptr;
    }
    object->hle_metadata_addr = metadata_addr;
    object->hle_metadata_size = mapping_size;
    std::memset(reinterpret_cast<void*>(metadata_addr), 0, mapping_size);

    auto* string_table = reinterpret_cast<char*>(metadata_addr);
    auto* symbol_table = reinterpret_cast<elf_symbol*>(metadata_addr + symbol_table_offset);
    auto* hash_table = reinterpret_cast<u32*>(metadata_addr + hash_table_offset);
    std::memcpy(string_table, strings.data(), strings.size());
    std::memcpy(symbol_table, symbols.data(), symbol_table_size);

    for (const auto& entry : library_ids) {
        auto& library = object->lib_table.push_back(*new LibraryEntry{});
        library.name_offset = entry.name_offset;
        library.version = entry.version;
        library.id = entry.id;
        library.exported = true;
    }
    for (const auto& entry : module_ids) {
        auto& module = object->lib_modules.push_back(*new LibraryEntry{});
        module.name_offset = entry.name_offset;
        module.id = entry.id;
        module.exported = true;
    }

    hash_table[0] = 1;
    hash_table[1] = static_cast<u32>(symbols.size());
    hash_table[2] = export_count == 0 ? 0 : 1;
    for (u32 i = 1; i <= export_count; ++i) {
        hash_table[2 + 1 + i] = i == export_count ? 0 : i + 1;
    }

    error = p_vmspace->Protect(metadata_addr, mapping_size, MemoryProt::CpuRead);
    if (error != KernelError::Ok) {
        p_vmspace->UnmapMemory(metadata_addr, mapping_size);
        object->hle_metadata_addr = 0;
        object->hle_metadata_size = 0;
        return nullptr;
    }

    object->is_hle = true;
    object->rtld_flags |= RtldFlags::System;
    object->hle_dt_init = definition.dt_init;
    object->init_proc_addr =
        std::bit_cast<VAddr>(definition.dt_init ? definition.dt_init : &DefaultHleModuleInit);
    object->hle_process_entry = definition.entry;
    object->hle_definition = &definition;
    object->rel_data = new RelData{};
    object->rel_data->str_table = string_table;
    object->rel_data->str_table_size = strings.size();
    object->rel_data->hash_table = hash_table;
    object->rel_data->hash_table_size = hash_table_size;
    object->rel_data->nbuckets = hash_table[0];
    object->rel_data->nchains = hash_table[1];
    object->rel_data->symbol_table = symbol_table;
    object->rel_data->symbol_table_total_size = symbol_table_size;
    object->rel_data->symbol_table_entries_size = sizeof(elf_symbol);
    std::memcpy(object->info.name.data(), object->name.data(),
                std::min(object->name.size(), object->info.name.size() - 1));
    error = KernelError::Ok;
    return LinkObject(std::move(object));
}

KernelError DynlibsInfo::LoadHleModule(const Libraries::HleModuleDefinition& definition,
                                       LibraryInfo*& object, u32 flags) {
    std::scoped_lock lock{sx_bind};
    return LoadHleModuleLocked(definition, object, flags);
}

KernelError DynlibsInfo::LoadHleModuleLocked(const Libraries::HleModuleDefinition& definition,
                                             LibraryInfo*& object, u32 flags, bool relocate) {
    const auto path = MakeHleModulePath(definition.name);
    object = FindObjByPath(path);
    if (!object) {
        KernelError error{};
        object = CreateHleModule(definition, error);
        if (!object) {
            return error;
        }
        if (object->id == 0) {
            object->id = AllocHandle();
        }
        if (const auto bind_error = BindHleImports(&definition); bind_error != KernelError::Ok) {
            LibraryInfo* prev = nullptr;
            for (auto* it = objects.front(); it != nullptr; prev = it, it = it->next) {
                if (it == object) {
                    objects.unlink_after(prev);
                    --obj_count;
                    break;
                }
            }
            ObjFree(object);
            object = nullptr;
            return bind_error;
        }
        SetLoadPrxFlags(*object, flags);
        InitDag(*object, obj_count);
        RefDag(*object);
        if (!std::ranges::contains(list_global, object, &ObjListEntry::obj)) {
            list_global.push_back(*new ObjListEntry{}).obj = object;
        }
        if (relocate) {
            if (const auto relocate_error = RelocateObject(object);
                relocate_error != KernelError::Ok) {
                UnrefDag(*object);
                if (object->ref_count == 0) {
                    UnloadObject(*object);
                }
                object = nullptr;
                return relocate_error;
            }
        }
        Devtools::Widget::ModuleList::AddModule(object->name, object->lib_path);
    } else {
        InitDag(*object, obj_count);
        RefDag(*object);
        if (!std::ranges::contains(list_global, object, &ObjListEntry::obj)) {
            list_global.push_back(*new ObjListEntry{}).obj = object;
        }
    }
    return KernelError::Ok;
}

KernelError DynlibsInfo::BindHleModuleImports(const Libraries::HleModuleDefinition& definition) {
    std::scoped_lock lock{sx_bind};
    return BindHleImports(&definition);
}

KernelError DynlibsInfo::BindHleImports(const Libraries::HleModuleDefinition* definition) {
    if (!definition || definition->imports_bound) {
        return KernelError::Ok;
    }
    for (const auto& table : definition->imports) {
        if (table.module != definition->name && owner_proc != nullptr &&
            !(table.module == "libkernel" && libkernel != nullptr) &&
            !FindObjByPath(MakeHleModulePath(table.module)) &&
            !FindObjByPath(std::string{table.module} + ".sprx") &&
            !FindObjByPath(std::string{table.module} + ".prx")) {
            if (const auto* dep_def =
                    Libraries::FindOrRegisterHleModule(owner_proc->hle_modules, table.module)) {
                LibraryInfo* dep_obj{};
                if (const auto dep_error = LoadHleModuleLocked(*dep_def, dep_obj, 0, false);
                    dep_error != KernelError::Ok) {
                    return dep_error;
                }
            }
        }
        for (const auto& import : table.entries) {
            VAddr resolved_addr{};
            LibraryInfo* provider{};
            if (!LookupHleImportSymbol(import.nid, table.library, table.module, table.version,
                                       HleElfSymbolType(import.type), resolved_addr, &provider)) {
                LOG_ERROR(Core_Linker, "{} imports {} from {}:{} (version {})", definition->name,
                          import.nid, table.module, table.library, table.version);
                return KernelError::NoEnt;
            }
            if (provider && !provider->is_hle) {
                std::unique_lock lk{hle_override_mutex};
                hle_import_overrides[import.target] = resolved_addr;
                if (!has_hle_import_overrides.exchange(true, std::memory_order_acq_rel)) {
                    g_lookup_hle_import_override.store(&LookupProcessHleImportOverride,
                                                       std::memory_order_relaxed);
                    g_active_hle_import_overrides.fetch_add(1, std::memory_order_release);
                }
            } else {
                std::atomic_ref{*import.target}.store(resolved_addr, std::memory_order_relaxed);
            }
        }
    }
    definition->imports_bound = true;
    return KernelError::Ok;
}

bool DynlibsInfo::ResolveStub(LibraryInfo& object, u32 symbol_index, u64& address) {
    if (!object.rel_data) {
        return false;
    }
    const auto& rel = *object.rel_data;
    if (!rel.symbol_table || symbol_index >= rel.symbol_table_total_size / sizeof(elf_symbol)) {
        return false;
    }
    const auto& ref = rel.symbol_table[symbol_index];
    const auto name = object.ObjGetStr(ref.st_name);
    std::string_view nid_view;
    std::string_view library;
    std::string_view module;
    if (!ParseMangledSymbol(object, name, nid_view, library, module)) {
        return false;
    }

    if (ref.GetBind() == STB_WEAK) {
        return false;
    }

    const std::string nid{nid_view};
    const auto aeronid = AeroLib::FindByNid(nid.c_str());
    if (ref.GetType() == STT_OBJECT) {
        address = 0;
    } else if (aeronid) {
        address = AeroLib::GetStub(aeronid->nid);
    } else {
        address = AeroLib::GetStub(nid.c_str());
    }
    const std::string_view nid_name = aeronid ? aeronid->name : "Unknown !!!";
    if (library != "libc" && library != "libSceFios2") {
        // LOG_WARNING(Core_Linker, "Stub resolved {} as {} (lib: {}, mod: {})", nid_view,
        // nid_name,
        //             library, module);
    } else {
        if (library == "libc" && nid_name == "Need_sceLibc") {
            CurProc().need_scelibc = true;
        }
        if (library == "libSceFios2" && nid_name == "sceFiosInitialize") {
            CurProc().need_fios2 = true;
        }
    }
    return false;
}

} // namespace Core
