// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fmt/format.h>
#include "common/alignment.h"
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/sha1.h"
#include "common/singleton.h"
#include "common/string_util.h"
#include "core/aerolib/aerolib.h"
#include "core/aerolib/stubs.h"
#include "core/devtools/widget/module_list.h"
#include "core/emulator_settings.h"
#include "core/file_sys/backends/host_fs.h"
#include "core/file_sys/fs.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/sysmodule/sysmodule_internal.h"
#include "core/memory/dynlib.h"
#include "core/memory/imgact_self.h"
#include "core/memory/kernel.h"
#include "core/tls.h"

namespace Core {

using EntryFunc = PS4_SYSV_ABI int (*)(size_t args, const void* argp, void* param);

static std::string EncodeId(u64 nVal) {
    std::string enc;
    static constexpr std::string_view codes =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    if (nVal < 0x40u) {
        enc += codes[nVal];
    } else if (nVal < 0x1000u) {
        enc += codes[static_cast<u16>(nVal >> 6u) & 0x3fu];
        enc += codes[nVal & 0x3fu];
    } else {
        enc += codes[static_cast<u16>(nVal >> 12u) & 0x3fu];
        enc += codes[static_cast<u16>(nVal >> 6u) & 0x3fu];
        enc += codes[nVal & 0x3fu];
    }
    return enc;
}

static Loader::SymbolType ToSymbolType(u8 st) {
    switch (st) {
    case STT_FUN:
        return Loader::SymbolType::Function;
    case STT_OBJECT:
        return Loader::SymbolType::Object;
    case STT_TLS:
        return Loader::SymbolType::Tls;
    case STT_NOTYPE:
    default:
        return Loader::SymbolType::NoType;
    }
}

std::string Module::StringToNid(std::string_view symbol) {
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

Module::Module(MemoryManager* memory_, const std::filesystem::path& file_,
               std::unique_ptr<FileSys::IFile> handle, u32& max_tls_index, s32 id_, bool is_dynamic)
    : memory{memory_}, file{file_}, name{file.filename().string()}, id{id_} {
    const size_t copy_len = std::min(name.size(), info.name.size() - 1);
    std::memcpy(info.name.data(), name.data(), copy_len);
    elf.Open(std::move(handle));
    if (elf.IsElfFile()) {
        LoadSelfToMemory(*memory, *this, max_tls_index, is_dynamic);
        LoadDynamicInfo();
        LoadSymbols();
    }
}

Module::~Module() {
    if (memory != nullptr) {
        UnloadSelfFromMemory(*memory, *this);
    }
}

s32 Module::Start(u64 args, const void* argp, void* param) {
    LOG_INFO(Core_Linker, "Module started : {}", name);
    const VAddr base = GetBaseAddress();
    s32 res = ORBIS_OK;
    if (dynamic_info.has_init) {
        const VAddr addr = base + dynamic_info.init_virtual_addr;
        res = reinterpret_cast<EntryFunc>(addr)(args, argp, param);
    } else if (void* mod_start = FindByNid("BaOKcng8g88")) {
        res = reinterpret_cast<EntryFunc>(mod_start)(args, argp, param);
    }
    is_started = true;
    return res;
}

s32 Module::Stop(u64 args, const void* argp, void* param) {
    if (!is_started) {
        return ORBIS_OK;
    }
    s32 res = ORBIS_OK;
    const VAddr base = GetBaseAddress();
    if (dynamic_info.has_fini) {
        const VAddr addr = base + dynamic_info.fini_virtual_addr;
        res = reinterpret_cast<EntryFunc>(addr)(args, argp, param);
    } else if (void* mod_stop = FindByNid("KpDMrPHvt3Q")) {
        res = reinterpret_cast<EntryFunc>(mod_stop)(args, argp, param);
    }
    is_started = false;
    return res;
}

void Module::LoadDynamicInfo() {
    if (m_dynamic.empty()) {
        return;
    }
    const u64 dyn_data_size = m_dynamic_data.size();
    const auto dynlib_ptr = [&](u64 offset, u64 size = 1) -> u8* {
        if (offset > dyn_data_size || size > dyn_data_size - offset) {
            return nullptr;
        }
        return m_dynamic_data.data() + offset;
    };
    const auto* dyn_end = reinterpret_cast<const elf_dynamic*>(m_dynamic.data() + m_dynamic.size());
    for (const auto* dyn = reinterpret_cast<const elf_dynamic*>(m_dynamic.data());
         dyn < dyn_end && dyn->d_tag != DT_NULL; dyn++) {
        switch (dyn->d_tag) {
        case DT_SCE_HASH:
            dynamic_info.hash_table = dynlib_ptr(dyn->d_un.d_ptr);
            break;
        case DT_SCE_HASHSZ:
            dynamic_info.hash_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_STRTAB:
            dynamic_info.str_table = reinterpret_cast<char*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_STRSZ:
            dynamic_info.str_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_SYMTAB:
            dynamic_info.symbol_table = reinterpret_cast<elf_symbol*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_SYMTABSZ:
            dynamic_info.symbol_table_total_size = dyn->d_un.d_val;
            break;
        case DT_INIT:
            dynamic_info.init_virtual_addr = dyn->d_un.d_ptr;
            dynamic_info.has_init = true;
            break;
        case DT_FINI:
            dynamic_info.fini_virtual_addr = dyn->d_un.d_ptr;
            dynamic_info.has_fini = true;
            break;
        case DT_SCE_PLTGOT:
            dynamic_info.pltgot_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_SCE_JMPREL:
            dynamic_info.jmp_relocation_table =
                reinterpret_cast<elf_relocation*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_PLTRELSZ:
            dynamic_info.jmp_relocation_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_PLTREL:
            dynamic_info.jmp_relocation_type = dyn->d_un.d_val;
            if (dynamic_info.jmp_relocation_type != DT_RELA) {
                LOG_WARNING(Core_Linker, "DT_SCE_PLTREL is NOT DT_RELA should check!");
            }
            break;
        case DT_SCE_RELA:
            dynamic_info.relocation_table =
                reinterpret_cast<elf_relocation*>(dynlib_ptr(dyn->d_un.d_ptr));
            break;
        case DT_SCE_RELASZ:
            dynamic_info.relocation_table_size = dyn->d_un.d_val;
            break;
        case DT_SCE_RELAENT:
            dynamic_info.relocation_table_entries_size = dyn->d_un.d_val;
            if (dynamic_info.relocation_table_entries_size != 0x18) {
                LOG_WARNING(Core_Linker, "DT_SCE_RELAENT is NOT 0x18 should check!");
            }
            break;
        case DT_INIT_ARRAY:
            dynamic_info.init_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_FINI_ARRAY:
            dynamic_info.fini_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_INIT_ARRAYSZ:
            dynamic_info.init_array_size = dyn->d_un.d_val;
            break;
        case DT_FINI_ARRAYSZ:
            dynamic_info.fini_array_size = dyn->d_un.d_val;
            break;
        case DT_PREINIT_ARRAY:
            dynamic_info.preinit_array_virtual_addr = dyn->d_un.d_ptr;
            break;
        case DT_PREINIT_ARRAYSZ:
            dynamic_info.preinit_array_size = dyn->d_un.d_val;
            break;
        case DT_SCE_SYMENT:
            dynamic_info.symbol_table_entries_size = dyn->d_un.d_val;
            if (dynamic_info.symbol_table_entries_size != 0x18) {
                LOG_WARNING(Core_Linker, "DT_SCE_SYMENT is NOT 0x18 should check!");
            }
            break;
        case DT_DEBUG:
            dynamic_info.debug = dyn->d_un.d_val;
            break;
        case DT_TEXTREL:
            dynamic_info.textrel = dyn->d_un.d_val;
            break;
        case DT_FLAGS:
            dynamic_info.flags = dyn->d_un.d_val;
            if (dynamic_info.flags != 0x04) {
                LOG_WARNING(Core_Linker, "DT_FLAGS is NOT 0x04 should check!");
            }
            break;
        case DT_NEEDED:
            if (dynamic_info.str_table) {
                dynamic_info.needed.push_back(dynamic_info.str_table + dyn->d_un.d_val);
            } else {
                LOG_ERROR(Core_Linker, "DT_NEEDED str table is not loaded should check!");
            }
            break;
        case DT_SCE_NEEDED_MODULE: {
            ModuleInfo& mod_info = dynamic_info.import_modules.emplace_back();
            mod_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && mod_info.name_offset < dynamic_info.str_table_size) {
                mod_info.name = dynamic_info.str_table + mod_info.name_offset;
            }
            mod_info.enc_id = EncodeId(mod_info.id);
            break;
        }
        case DT_SCE_IMPORT_LIB: {
            LibraryInfo& lib_info = dynamic_info.import_libs.emplace_back();
            lib_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && lib_info.name_offset < dynamic_info.str_table_size) {
                lib_info.name = dynamic_info.str_table + lib_info.name_offset;
            }
            lib_info.enc_id = EncodeId(lib_info.id);
            break;
        }
        case DT_SCE_FINGERPRINT:
            LOG_INFO(Core_Linker, "DT_SCE_FINGERPRINT offset = {:#018x}", dyn->d_un.d_val);
            if (const u8* fp = dynlib_ptr(dyn->d_un.d_val, SCE_DBG_NUM_FINGERPRINT)) {
                std::memcpy(info.fingerprint.data(), fp, SCE_DBG_NUM_FINGERPRINT);
            }
            break;
        case DT_SCE_IMPORT_LIB_ATTR:
            LOG_TRACE(Core_Linker, "DT_SCE_IMPORT_LIB_ATTR value = {:#018x}", dyn->d_un.d_val);
            break;
        case DT_SCE_ORIGINAL_FILENAME:
            if (dynamic_info.str_table && dyn->d_un.d_val < dynamic_info.str_table_size) {
                dynamic_info.filename = dynamic_info.str_table + dyn->d_un.d_val;
            }
            break;
        case DT_SCE_MODULE_INFO: {
            ModuleInfo& mod_info = dynamic_info.export_modules.emplace_back();
            mod_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && mod_info.name_offset < dynamic_info.str_table_size) {
                mod_info.name = dynamic_info.str_table + mod_info.name_offset;
            }
            mod_info.enc_id = EncodeId(mod_info.id);
            if (info.name[0] == '\0' && IsSharedLib() && !mod_info.name.empty()) {
                const std::string full_name = mod_info.name + ".sprx";
                const size_t n = std::min(full_name.size(), info.name.size() - 1);
                std::memcpy(info.name.data(), full_name.data(), n);
                info.name[n] = '\0';
            }
            break;
        }
        case DT_SCE_MODULE_ATTR:
            LOG_TRACE(Core_Linker, "DT_SCE_MODULE_ATTR value = {:#018x}", dyn->d_un.d_val);
            break;
        case DT_SCE_EXPORT_LIB: {
            LibraryInfo& lib_info = dynamic_info.export_libs.emplace_back();
            lib_info.value = dyn->d_un.d_val;
            if (dynamic_info.str_table && lib_info.name_offset < dynamic_info.str_table_size) {
                lib_info.name = dynamic_info.str_table + lib_info.name_offset;
            }
            lib_info.enc_id = EncodeId(lib_info.id);
            break;
        }
        default:
            LOG_INFO(Core_Linker, "unsupported dynamic tag ..........: {:#018x}", dyn->d_tag);
        }
    }
    if (dynamic_info.str_table_size > 0 && !dynamic_info.str_table) {
        dynamic_info.str_table_size = 0;
    }
    if (!dynlib_ptr(0, dynamic_info.relocation_table_size)) {
        dynamic_info.relocation_table_size = 0;
    }
    if (!dynlib_ptr(0, dynamic_info.jmp_relocation_table_size)) {
        dynamic_info.jmp_relocation_table_size = 0;
    }
    const u32 relabits_num =
        static_cast<u32>(dynamic_info.relocation_table_size / sizeof(elf_relocation) +
                         dynamic_info.jmp_relocation_table_size / sizeof(elf_relocation));
    rela_bits.resize((relabits_num + 7) / 8);
}

void Module::LoadSymbols() {
    const auto symbol_database = [this](Loader::SymbolsResolver& symbol, bool export_func) {
        if (!dynamic_info.symbol_table || !dynamic_info.str_table ||
            dynamic_info.symbol_table_total_size == 0) {
            LOG_INFO(Core_Linker, "Symbol table not found!");
            return;
        }
        for (auto* sym = dynamic_info.symbol_table;
             reinterpret_cast<u8*>(sym) < reinterpret_cast<u8*>(dynamic_info.symbol_table) +
                                              dynamic_info.symbol_table_total_size;
             sym++) {
            if (sym->st_name >= dynamic_info.str_table_size) {
                continue;
            }
            const u8 bind = sym->GetBind();
            const u8 type = sym->GetType();
            const u8 visibility = sym->GetVisibility();
            const auto id_str = std::string(dynamic_info.str_table + sym->st_name);
            const auto ids = Common::SplitString(id_str, '#');
            if (ids.size() != 3) {
                continue;
            }

            const auto* library = FindLibrary(ids[1]);
            const auto* module = FindModule(ids[2]);
            ASSERT_MSG(library && module, "Unable to find library and module");
            if ((bind != STB_GLOBAL && bind != STB_WEAK) ||
                (type != STT_FUN && type != STT_OBJECT && type != STT_TLS && type != STT_NOTYPE) ||
                export_func != (sym->st_value != 0 || sym->st_shndx != 0)) {
                continue;
            }
            if (export_func && (visibility == STV_HIDDEN || visibility == STV_INTERNAL)) {
                continue;
            }

            const auto aeronid = AeroLib::FindByNid(ids.at(0).c_str());
            const auto nid_name = aeronid ? aeronid->name : "UNK";

            Loader::SymbolResolver sym_r{};
            sym_r.name = ids.at(0);
            sym_r.nidName = nid_name;
            sym_r.library = library->name;
            sym_r.library_version = library->version;
            sym_r.module = module->name;
            sym_r.type = ToSymbolType(type);
            const VAddr sym_addr =
                export_func ? (type == STT_TLS ? sym->st_value : sym->st_value + base_virtual_addr)
                            : 0;
            symbol.AddSymbol(sym_r, sym_addr, bind == STB_WEAK);
        }
    };
    symbol_database(export_sym, true);
    symbol_database(import_sym, false);
}

bool Module::ContainsSegmentAddress(VAddr addr, u32 flags) const {
    if (flags == 1) {
        return ex_segment_count > 0 && addr >= ex_segments[0].address &&
               addr < ex_segments[0].address + ex_segments[0].size;
    }
    if (flags == 2) {
        for (u32 i = 1; i < ex_segment_count; ++i) {
            if (addr >= ex_segments[i].address &&
                addr < ex_segments[i].address + ex_segments[i].size) {
                return true;
            }
        }
        return false;
    }
    return false;
}

OrbisKernelModuleInfoEx Module::GetModuleInfoEx() const {
    return OrbisKernelModuleInfoEx{
        .name = info.name,
        .id = id,
        .tls_index = tls.modid,
        .tls_init_addr = tls.image_virtual_addr,
        .tls_init_size = tls.init_image_size,
        .tls_size = tls.image_size,
        .tls_offset = tls.offset,
        .tls_align = tls.align,
        .init_proc_addr =
            dynamic_info.has_init ? base_virtual_addr + dynamic_info.init_virtual_addr : 0,
        .fini_proc_addr =
            dynamic_info.has_fini ? base_virtual_addr + dynamic_info.fini_virtual_addr : 0,
        .eh_frame_hdr_addr = base_virtual_addr + eh_frame_hdr_addr,
        .eh_frame_addr = base_virtual_addr + eh_frame_addr,
        .eh_frame_hdr_size = eh_frame_hdr_size,
        .eh_frame_size = eh_frame_size,
        .segments = ex_segments,
        .segment_count = ex_segment_count,
        .ref_count = ref_count,
    };
}

const ModuleInfo* Module::FindModule(std::string_view mod_id) {
    const auto& import_modules = dynamic_info.import_modules;
    for (u32 i = 0; const auto& mod : import_modules) {
        if (mod.enc_id == mod_id) {
            return &import_modules[i];
        }
        i++;
    }
    const auto& export_modules = dynamic_info.export_modules;
    for (u32 i = 0; const auto& mod : export_modules) {
        if (mod.enc_id == mod_id) {
            return &export_modules[i];
        }
        i++;
    }
    return mod_id.empty() ? &export_modules[0] : nullptr;
}

const LibraryInfo* Module::FindLibrary(std::string_view lib_id) {
    const auto& import_libs = dynamic_info.import_libs;
    for (u32 i = 0; const auto& lib : import_libs) {
        if (lib.enc_id == lib_id) {
            return &import_libs[i];
        }
        i++;
    }
    const auto& export_libs = dynamic_info.export_libs;
    for (u32 i = 0; const auto& lib : export_libs) {
        if (lib.enc_id == lib_id) {
            return &export_libs[i];
        }
        i++;
    }
    return lib_id.empty() ? &export_libs[0] : nullptr;
}

void* Module::FindByName(std::string_view sym_name) {
    const auto nid_str = StringToNid(sym_name);
    const auto symbols = export_sym.GetSymbols();
    const auto it = std::ranges::find_if(symbols, [&](const Loader::SymbolRecord& record) {
        return record.symbol.name == nid_str ||
               (record.symbol.nidName != "UNK" && record.symbol.nidName == sym_name);
    });
    if (it != symbols.end()) {
        return reinterpret_cast<void*>(it->virtual_address);
    }
    return nullptr;
}

void* Module::FindByNid(std::string_view nid) {
    const auto symbols = export_sym.GetSymbols();
    const auto it = std::ranges::find_if(
        symbols, [&](const Loader::SymbolRecord& record) { return record.symbol.name == nid; });
    if (it != symbols.end()) {
        return reinterpret_cast<void*>(it->virtual_address);
    }
    return nullptr;
}

Dynlib::Dynlib(MemoryManager& memory_) : memory{memory_} {}

Dynlib::~Dynlib() = default;

s32 Dynlib::FindByName(const std::filesystem::path& name) const {
    const auto resolved = ResolveModulePath(name);
    for (const s32 handle : m_load_order) {
        const auto* mod = GetModule(handle);
        if (!mod) {
            continue;
        }
        if (name == mod->file || resolved == mod->file) {
            return handle;
        }
    }
    return -1;
}

s32 Dynlib::FindByGuestOrBaseName(std::string_view name) const {
    for (const s32 handle : m_load_order) {
        const auto* mod = GetModule(handle);
        if (!mod) {
            continue;
        }
        if (mod->name == name || std::string_view{mod->info.name.data()} == name) {
            return handle;
        }
    }
    return -1;
}

void Dynlib::RelocateAnyImports(Module* m) {
    std::scoped_lock lk{mutex};

    Relocate(m);
    const auto exports = m->GetExportModules();
    for (const auto& export_mod : exports) {
        for (const s32 handle : m_load_order) {
            auto* module = GetModule(handle);
            if (!module) {
                continue;
            }
            const auto imports = module->GetImportModules();
            if (std::ranges::contains(imports, export_mod.name, &ModuleInfo::name)) {
                Relocate(module);
            }
        }
    }
}

void Dynlib::RelocateAllImports() {
    std::scoped_lock lk{mutex};
    for (const s32 handle : m_load_order) {
        if (auto* module = GetModule(handle)) {
            Relocate(module);
        }
    }
}

std::filesystem::path Dynlib::ResolveModulePath(const std::filesystem::path& path) const {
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
        if (raw.starts_with("/system/common/lib/") || raw.starts_with("/system/priv/lib/")) {
            const auto sys_candidate = EmulatorSettings.GetSysModulesDir() / path.filename();
            if (std::filesystem::exists(sys_candidate)) {
                return sys_candidate;
            }
        }
        if (raw.starts_with("/app0/lib/")) {
            const std::filesystem::path alt =
                std::filesystem::path{"/app0/sce_module"} / path.filename();
            if (exists_in_vfs_or_host(alt)) {
                return alt;
            }
        } else if (raw.starts_with("/app0/sce_module/")) {
            const std::filesystem::path alt = std::filesystem::path{"/app0/lib"} / path.filename();
            if (exists_in_vfs_or_host(alt)) {
                return alt;
            }
        }
        return path;
    }

    if (!raw.contains('/')) {
        for (const std::string_view dir : {"/app0/sce_module", "/app0/lib", "/app0"}) {
            const std::filesystem::path candidate = std::filesystem::path{dir} / path;
            if (exists_in_vfs_or_host(candidate)) {
                return candidate;
            }
        }
    }
    return path;
}

s32 Dynlib::AllocateHandle(bool is_dynamic) {
    if (!is_dynamic && !m_modules.contains(0)) {
        return 0;
    }
    while (next_dynamic_handle == 0 || next_dynamic_handle == LibKernelHandle ||
           m_modules.contains(next_dynamic_handle)) {
        next_dynamic_handle++;
        if (next_dynamic_handle > 0x70000000) {
            next_dynamic_handle = 2;
        }
    }
    return next_dynamic_handle++;
}

bool Dynlib::LoadDependencies(Module* module, std::unordered_set<std::string>& loading) {
    for (const char* needed_name : module->dynamic_info.needed) {
        if (!needed_name || needed_name[0] == '\0') {
            continue;
        }
        const std::filesystem::path dep_path = ResolveModulePath(needed_name);
        const std::string dep_key = dep_path.generic_string();
        if (loading.contains(dep_key)) {
            continue;
        }
        const s32 existing = FindByName(dep_path);
        if (existing > 0) {
            if (auto* dep_mod = GetModule(existing)) {
                dep_mod->AddRef();
                module->dependencies.push_back(existing);
            }
            continue;
        }
        auto* mnt = Common::Singleton<FileSys::MntPoints>::Instance();
        const bool can_open =
            (!dep_key.empty() && dep_key.front() == '/' && mnt->Exists(dep_key)) ||
            std::filesystem::exists(dep_path);
        if (!can_open) {
            continue;
        }
        loading.insert(dep_key);
        s32 dep_err = ORBIS_OK;
        const s32 dep_handle = LoadAndStartModule(dep_path, 0, nullptr, nullptr, &dep_err);
        loading.erase(dep_key);
        if (dep_handle > 0) {
            module->dependencies.push_back(dep_handle);
        }
    }
    return true;
}

void Dynlib::UnlinkRelocationsLocked(const Module* target_module) {
    if (!target_module || target_module->export_sym.GetSize() == 0) {
        return;
    }

    const auto target_exports = target_module->GetExportModules();
    if (target_exports.empty()) {
        return;
    }

    for (const s32 other_handle : m_load_order) {
        auto* other = GetModule(other_handle);
        if (!other || other == target_module || !other->dynamic_info.symbol_table ||
            !other->dynamic_info.str_table) {
            continue;
        }

        const auto imports = other->GetImportModules();
        const bool shares_module = std::ranges::any_of(target_exports, [&](const ModuleInfo& exp) {
            return std::ranges::contains(imports, exp.name, &ModuleInfo::name);
        });
        if (!shares_module) {
            continue;
        }

        const u32 num_relocs =
            static_cast<u32>(other->dynamic_info.relocation_table_size / sizeof(elf_relocation));
        const u32 num_syms =
            static_cast<u32>(other->dynamic_info.symbol_table_total_size / sizeof(elf_symbol));
        const auto* sym_table = other->dynamic_info.symbol_table;
        const char* str_table = other->dynamic_info.str_table;
        const VAddr other_base = other->GetBaseAddress();

        other->ForEachRelocation([&](elf_relocation* rel, u32 i, bool is_jmp_rel) {
            const u32 bit_idx = (is_jmp_rel ? num_relocs : 0) + i;
            if (!other->TestRelaBit(bit_idx)) {
                return;
            }

            const u32 sym_idx = rel->GetSymbol();
            if (sym_idx >= num_syms) {
                return;
            }
            const auto& sym = sym_table[sym_idx];
            const u8 bind = sym.GetBind();
            if ((bind != STB_GLOBAL && bind != STB_WEAK) || sym.st_shndx != 0) {
                return;
            }

            const auto sym_type = ToSymbolType(sym.GetType());
            const auto ids = Common::SplitString(str_table + sym.st_name, '#');
            if (ids.size() != 3 && sym_type != Loader::SymbolType::NoType) {
                return;
            }
            const LibraryInfo* lib =
                (ids.size() == 1) ? other->FindLibrary("") : other->FindLibrary(ids[1]);
            const ModuleInfo* mod =
                (ids.size() == 1) ? other->FindModule("") : other->FindModule(ids[2]);
            if (!lib || !mod || !std::ranges::contains(target_module->GetExportLibs(), *lib) ||
                !std::ranges::contains(target_module->GetExportModules(), *mod)) {
                return;
            }

            Loader::SymbolResolver sr{};
            sr.name = ids[0];
            sr.library = lib->name;
            sr.library_version = lib->version;
            sr.module = mod->name;
            sr.type = sym_type;
            if ((hle_symbols && hle_symbols->FindSymbol(sr) != nullptr) ||
                target_module->export_sym.FindSymbol(sr) == nullptr) {
                return;
            }

            const VAddr where = other_base + rel->rel_offset;
            const auto rel_type = rel->GetType();
            if (is_jmp_rel) {
                if (rel_type == R_X86_64_JUMP_SLOT) {
                    const u64 stub_slot = 0xeffffffe00000000ULL | static_cast<u64>(i);
                    std::memcpy(reinterpret_cast<void*>(where), &stub_slot, sizeof(u64));
                    other->ClearRelaBit(bit_idx);
                }
                return;
            }

            switch (rel_type) {
            case R_X86_64_64:
            case R_X86_64_GLOB_DAT:
            case R_X86_64_TPOFF64: {
                constexpr u64 UnlinkedAddr = 0x840000000ULL;
                std::memcpy(reinterpret_cast<void*>(where), &UnlinkedAddr, sizeof(u64));
                other->ClearRelaBit(bit_idx);
                break;
            }
            case R_X86_64_PC32: {
                constexpr u32 UnlinkedAddr32 = 0x40000000U;
                std::memcpy(reinterpret_cast<void*>(where), &UnlinkedAddr32, sizeof(u32));
                other->ClearRelaBit(bit_idx);
                break;
            }
            case R_X86_64_DTPMOD64:
            case R_X86_64_DTPOFF64: {
                constexpr u64 Zero = 0;
                std::memcpy(reinterpret_cast<void*>(where), &Zero, sizeof(u64));
                other->ClearRelaBit(bit_idx);
                break;
            }
            default:
                break;
            }
        });
    }
}

void Dynlib::UnloadModuleLocked(s32 handle, std::vector<s32>& deps_to_release) {
    const auto it = m_modules.find(handle);
    if (it == m_modules.end()) {
        return;
    }
    auto& mod = it->second;
    UnlinkRelocationsLocked(mod.get());
    deps_to_release = std::move(mod->dependencies);
    if (mod->tls.modid != 0) {
        m_tls_modules.erase(mod->tls.modid);
        AdvanceGenerationCounter();
    }
    std::erase(m_load_order, handle);
    m_modules.erase(it);
}

s32 Dynlib::LoadModule(const std::filesystem::path& elf_name, bool is_dynamic, s32* out_error) {
    std::scoped_lock lk{mutex};
    const auto set_err = [out_error](s32 err) {
        if (out_error) {
            *out_error = err;
        }
    };

    if (m_modules.size() >= max_modules) {
        set_err(ORBIS_KERNEL_ERROR_ENOMEM);
        return -1;
    }

    const auto resolved_path = ResolveModulePath(elf_name);
    auto* mnt = Common::Singleton<FileSys::MntPoints>::Instance();
    const std::string as_guest = resolved_path.generic_string();
    std::unique_ptr<FileSys::IFile> handle;
    if (!as_guest.empty() && as_guest.front() == '/') {
        handle = mnt->Open(as_guest, /*writable=*/false);
    }
    if (!handle) {
        if (!std::filesystem::exists(resolved_path)) {
            LOG_ERROR(Core_Linker, "Provided file {} does not exist", resolved_path.string());
            set_err(ORBIS_KERNEL_ERROR_ENOENT);
            return -1;
        }
        auto host = std::make_unique<FileSys::HostFile>(
            resolved_path, Common::FS::FileAccessMode::Read, /*read_only=*/true);
        if (!host->IsOpen()) {
            LOG_ERROR(Core_Linker, "Provided file {} could not be opened", resolved_path.string());
            set_err(ORBIS_KERNEL_ERROR_EACCES);
            return -1;
        }
        handle = std::move(host);
    }

    const s32 mod_id = AllocateHandle(is_dynamic);
    auto module = std::make_unique<Module>(&memory, resolved_path, std::move(handle), max_tls_index,
                                           mod_id, is_dynamic);
    if (!module->IsValid()) {
        if (!is_dynamic) {
            ASSERT_MSG(
                false,
                "Provided file {} is not valid ELF file. This usually indicated a corrupted dump.",
                resolved_path.string());
        }
        LOG_ERROR(Core_Linker, "Invalid ELF/SELF file {}", resolved_path.string());
        set_err(ORBIS_KERNEL_ERROR_ENOEXEC);
        return -1;
    }

    if (module->tls.modid != 0) {
        m_tls_modules[module->tls.modid] = module.get();
    }
    num_static_modules += !is_dynamic;
    m_modules.emplace(mod_id, std::move(module));
    m_load_order.push_back(mod_id);

    Devtools::Widget::ModuleList::AddModule(resolved_path.filename().string(), resolved_path);
    set_err(ORBIS_OK);
    return mod_id;
}

s32 Dynlib::LoadAndStartModule(const std::filesystem::path& path, u64 args, const void* argp,
                               int* pRes, s32* out_error, bool is_sysmodule) {
    const auto set_err = [out_error](s32 err) {
        if (out_error) {
            *out_error = err;
        }
    };

    std::unique_lock lk{mutex};
    const auto resolved_path = ResolveModulePath(path);
    s32 handle = FindByName(resolved_path);
    if (handle != -1) {
        if (auto* existing = GetModule(handle)) {
            if (is_sysmodule) {
                existing->is_sysmodule = true;
            }
            existing->AddRef();
        }
        set_err(ORBIS_OK);
        return handle;
    }

    s32 load_err = ORBIS_OK;
    handle = LoadModule(resolved_path, true, &load_err);
    if (handle == -1) {
        set_err(load_err);
        return -1;
    }

    auto* module = GetModule(handle);
    module->is_sysmodule = is_sysmodule;
    auto* param = module->GetProcParam<OrbisProcParam*>();
    if ((param && param->size < 0x18) ||
        (module->sdk_version != 0 && (module->sdk_version & 0xffff0000U) > 0x14000000U)) {
        const s32 err = (param && param->size < 0x18) ? ORBIS_KERNEL_ERROR_ENOEXEC
                                                      : ORBIS_KERNEL_ERROR_ESDKVERSION;
        std::vector<s32> deps;
        UnloadModuleLocked(handle, deps);
        set_err(err);
        return -1;
    }

    std::unordered_set<std::string> loading;
    loading.insert(resolved_path.generic_string());
    LoadDependencies(module, loading);

    RelocateAnyImports(module);

    if (module->tls.image_size != 0) {
        AdvanceGenerationCounter();
    }

    lk.unlock();

    const s32 ret = module->Start(args, argp, nullptr);
    if (pRes) {
        *pRes = ret;
    }

    s32 sdk_ver = 0;
    Libraries::Kernel::sceKernelGetCompiledSdkVersion(&sdk_ver);
    if (ret < 0 && sdk_ver >= 0x02000000) {
        module->Stop(0, nullptr, nullptr);
        lk.lock();
        std::vector<s32> deps;
        UnloadModuleLocked(handle, deps);
        lk.unlock();
        for (const s32 dep : deps) {
            StopUnloadModule(dep, 0, nullptr, nullptr);
        }
        const s32 ret_err = (sdk_ver < static_cast<s32>(Common::ElfInfo::FW_1150))
                                ? ORBIS_KERNEL_ERROR_EINVAL
                                : ORBIS_KERNEL_ERROR_ESTART;
        set_err(ret_err);
        return -1;
    }

    set_err(ORBIS_OK);
    return handle;
}

s32 Dynlib::StopUnloadModule(s32 handle, u64 args, const void* argp, int* pRes) {
    if (handle == 0) {
        return ORBIS_KERNEL_ERROR_EINVAL;
    }

    std::unique_lock lk{mutex};
    auto* module = GetModule(handle);
    if (!module) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    if (module->GetRefCount() <= 1) {
        for (const s32 other_handle : m_load_order) {
            if (other_handle == handle) {
                continue;
            }
            const auto* other = GetModule(other_handle);
            if (other && std::ranges::contains(other->dependencies, handle)) {
                return ORBIS_KERNEL_ERROR_EBUSY;
            }
        }
    }

    if (module->ReleaseRef() > 0) {
        return ORBIS_OK;
    }

    lk.unlock();
    const s32 stop_ret = module->Stop(args, argp, nullptr);
    if (pRes) {
        *pRes = stop_ret;
    }
    lk.lock();

    std::vector<s32> deps;
    UnloadModuleLocked(handle, deps);
    lk.unlock();

    for (const s32 dep : deps) {
        StopUnloadModule(dep, 0, nullptr, nullptr);
    }
    return ORBIS_OK;
}

Module* Dynlib::FindByAddress(VAddr address, u32 flags) {
    std::scoped_lock lk{mutex};
    for (const s32 handle : m_load_order) {
        auto* module = GetModule(handle);
        if (!module) {
            continue;
        }
        if (flags != 0) {
            if (module->ContainsSegmentAddress(address, flags)) {
                return module;
            }
        } else {
            const VAddr base = module->GetBaseAddress();
            if (address >= base && address < base + module->aligned_base_size) {
                return module;
            }
        }
    }
    return nullptr;
}

void Dynlib::Relocate(Module* module) {
    if (!module || !module->dynamic_info.symbol_table || !module->dynamic_info.str_table) {
        return;
    }
    const u32 num_relocs =
        static_cast<u32>(module->dynamic_info.relocation_table_size / sizeof(elf_relocation));
    module->ForEachRelocation([&](elf_relocation* rel, u32 i, bool is_jmp_rel) {
        const u32 bit_idx = (is_jmp_rel ? num_relocs : 0) + i;
        if (module->TestRelaBit(bit_idx)) {
            return;
        }
        const auto type = rel->GetType();
        const auto symbol = rel->GetSymbol();
        auto addend = rel->rel_addend;
        auto* symbol_table = module->dynamic_info.symbol_table;
        auto* names_tlb = module->dynamic_info.str_table;

        const VAddr rel_base_virtual_addr = module->GetBaseAddress();
        const VAddr rel_virtual_addr = rel_base_virtual_addr + rel->rel_offset;
        bool rel_is_resolved = false;
        bool mark_done = false;
        u64 rel_value = 0;
        u32 rel_write_size = sizeof(u64);
        Loader::SymbolType rel_sym_type = Loader::SymbolType::Unknown;
        std::string rel_name;

        const u32 num_syms =
            static_cast<u32>(module->dynamic_info.symbol_table_total_size / sizeof(elf_symbol));

        switch (type) {
        case R_X86_64_NONE:
            module->SetRelaBit(bit_idx);
            return;
        case R_X86_64_RELATIVE:
            rel_value = rel_base_virtual_addr + addend;
            rel_is_resolved = true;
            mark_done = true;
            break;
        case R_X86_64_DTPMOD64: {
            if (symbol == 0 || symbol >= num_syms || symbol_table[symbol].GetBind() == STB_LOCAL ||
                symbol_table[symbol].st_shndx != 0) {
                rel_value = static_cast<u64>(module->tls.modid);
                rel_is_resolved = true;
                mark_done = true;
            } else {
                const auto& sym = symbol_table[symbol];
                rel_name = names_tlb + sym.st_name;
                Loader::SymbolRecord symrec{};
                if (Resolve(rel_name, ToSymbolType(sym.GetType()), module, &symrec)) {
                    for (const s32 handle : m_load_order) {
                        const auto* candidate = GetModule(handle);
                        if (candidate && candidate->export_sym.FindSymbol(symrec.symbol)) {
                            rel_value = static_cast<u64>(candidate->tls.modid);
                            rel_is_resolved = true;
                            mark_done = true;
                            break;
                        }
                    }
                }
            }
            rel_sym_type = Loader::SymbolType::Tls;
            break;
        }
        case R_X86_64_DTPOFF64: {
            if (symbol < num_syms) {
                const auto& sym = symbol_table[symbol];
                if (sym.GetBind() == STB_LOCAL || sym.st_shndx != 0) {
                    const u64 sym_off =
                        (sym.GetType() == STT_TLS || sym.st_value < module->tls.image_size)
                            ? sym.st_value
                            : 0;
                    rel_value = sym_off + addend;
                    rel_is_resolved = true;
                    mark_done = true;
                } else {
                    rel_name = names_tlb + sym.st_name;
                    Loader::SymbolRecord symrec{};
                    if (Resolve(rel_name, ToSymbolType(sym.GetType()), module, &symrec)) {
                        rel_value = symrec.virtual_address + addend;
                        rel_is_resolved = true;
                        mark_done = true;
                    }
                }
            }
            break;
        }
        case R_X86_64_TPOFF64: {
            if (symbol < num_syms) {
                const auto& sym = symbol_table[symbol];
                rel_value = sym.st_value - module->tls.offset + addend;
                rel_is_resolved = true;
                mark_done = true;
            }
            break;
        }
        case R_X86_64_COPY: {
            if (symbol < num_syms) {
                const auto& sym = symbol_table[symbol];
                rel_name = names_tlb + sym.st_name;
                Loader::SymbolRecord symrec{};
                if (Resolve(rel_name, Loader::SymbolType::Object, module, &symrec, true) &&
                    symrec.virtual_address != 0 && sym.st_size > 0) {
                    std::memcpy(reinterpret_cast<void*>(rel_virtual_addr),
                                reinterpret_cast<const void*>(symrec.virtual_address), sym.st_size);
                    module->SetRelaBit(bit_idx);
                }
            }
            return;
        }
        case R_X86_64_GLOB_DAT:
        case R_X86_64_JUMP_SLOT:
            addend = 0;
        case R_X86_64_PC32:
        case R_X86_64_64: {
            if (symbol >= num_syms) {
                break;
            }
            const auto sym = symbol_table[symbol];
            const auto sym_bind = sym.GetBind();
            const auto sym_type = sym.GetType();
            u64 symbol_virtual_addr = 0;
            Loader::SymbolRecord symrec{};
            rel_sym_type = ToSymbolType(sym_type);

            switch (sym_bind) {
            case STB_LOCAL:
                symbol_virtual_addr = rel_base_virtual_addr + sym.st_value;
                mark_done = true;
                break;
            case STB_GLOBAL:
            case STB_WEAK: {
                rel_name = names_tlb + sym.st_name;
                if (Resolve(rel_name, rel_sym_type, module, &symrec)) {
                    mark_done = true;
                    symbol_virtual_addr = symrec.virtual_address;
                } else if (sym_bind == STB_WEAK) {
                    symbol_virtual_addr = 0;
                    rel_is_resolved = true;
                } else {
                    symbol_virtual_addr = symrec.virtual_address;
                }
                break;
            }
            default:
                UNREACHABLE_MSG("Unknown bind type {}", sym_bind);
            }
            if (symbol_virtual_addr != 0) {
                rel_is_resolved = true;
            }
            if (type == R_X86_64_PC32) {
                rel_value = rel_is_resolved && symbol_virtual_addr != 0
                                ? static_cast<u32>(static_cast<s32>(symbol_virtual_addr + addend -
                                                                    rel_virtual_addr))
                                : 0;
                rel_write_size = sizeof(u32);
            } else {
                rel_value = (symbol_virtual_addr != 0 ? symbol_virtual_addr + addend : 0);
            }
            rel_name = symrec.symbol.name;
            break;
        }
        default:
            LOG_INFO(Core_Linker, "UNK type {:#010x} rel symbol : {:#010x}", type, symbol);
        }

        if (mark_done) {
            module->SetRelaBit(bit_idx);
        }
        if (rel_is_resolved) {
            std::memcpy(reinterpret_cast<void*>(rel_virtual_addr), &rel_value, rel_write_size);
        } else if (rel_sym_type == Loader::SymbolType::Function) {
            LOG_INFO(Core_Linker, "Function not patched! {}", rel_name);
        }
    });
}

bool Dynlib::Resolve(const std::string& name, Loader::SymbolType sym_type, Module* m,
                     Loader::SymbolRecord* return_info, bool skip_copy_source) {
    const auto ids = Common::SplitString(name, '#');
    const LibraryInfo* library;
    const ModuleInfo* module;
    if (ids.size() != 3 && sym_type != Loader::SymbolType::NoType) {
        return_info->virtual_address = 0;
        return_info->symbol.name = ids.at(0);
        LOG_ERROR(Core_Linker, "Not Resolved {}", name);
        return false;
    } else if (ids.size() == 1 && sym_type == Loader::SymbolType::NoType) {
        LOG_DEBUG(Core_Linker, "NoType export {}", name);
        library = m->FindLibrary("");
        module = m->FindModule("");
    } else {
        library = m->FindLibrary(ids[1]);
        module = m->FindModule(ids[2]);
    }

    ASSERT_MSG(library && module, "Unable to find library and module");

    Loader::SymbolResolver sr{};
    sr.name = ids.at(0);
    sr.library = library->name;
    sr.library_version = library->version;
    sr.module = module->name;
    sr.type = sym_type;

    const auto* record = (skip_copy_source || !hle_symbols) ? nullptr : hle_symbols->FindSymbol(sr);
    if (record) {
        *return_info = *record;
        Devtools::Widget::ModuleList::AddModule(sr.library);
        return true;
    }

    const Loader::SymbolRecord* weak_candidate = nullptr;
    auto check_module = [&](const Module* mod) -> const Loader::SymbolRecord* {
        if (!mod || (skip_copy_source && mod == m)) {
            return nullptr;
        }
        if (!std::ranges::contains(mod->GetExportLibs(), *library) ||
            !std::ranges::contains(mod->GetExportModules(), *module)) {
            return nullptr;
        }
        if (mod->export_sym.GetSize() == 0) {
            return nullptr;
        }
        const auto* rec = mod->export_sym.FindSymbol(sr);
        if (rec && rec->is_weak && !weak_candidate) {
            weak_candidate = rec;
            return nullptr;
        }
        return rec;
    };

    for (const s32 dep_handle : m->dependencies) {
        if (const auto* rec = check_module(GetModule(dep_handle))) {
            *return_info = *rec;
            return true;
        }
    }
    for (const s32 handle : m_load_order) {
        if (const auto* rec = check_module(GetModule(handle))) {
            *return_info = *rec;
            return true;
        }
    }
    if (weak_candidate) {
        *return_info = *weak_candidate;
        return true;
    }

    const auto aeronid = AeroLib::FindByNid(sr.name.c_str());
    if (sym_type == Loader::SymbolType::Object) {
        return_info->symbol.nidName = aeronid ? aeronid->name : "Unknown object";
        return_info->virtual_address = 0;
    } else if (aeronid) {
        return_info->symbol.nidName = aeronid->name;
        return_info->virtual_address = AeroLib::GetStub(aeronid->nid);
    } else {
        return_info->virtual_address = AeroLib::GetStub(sr.name.c_str());
        return_info->symbol.nidName = "Unknown !!!";
    }
    if (library->name != "libc" && library->name != "libSceFios2") {
        LOG_WARNING(Core_Linker, "Linker: Stub resolved {} as {} (lib: {}, mod: {})", sr.name,
                    return_info->symbol.nidName, library->name, module->name);
    } else {
        if (library->name == "libc" && return_info->symbol.nidName == "Need_sceLibc") {
            Libraries::SysModule::g_need_scelibc = true;
        }
        if (library->name == "libSceFios2" && return_info->symbol.nidName == "sceFiosInitialize") {
            Libraries::SysModule::g_need_scelibc = true;
        }
    }
    return false;
}

s32 Dynlib::Dlsym(s32 handle, const char* symbol, void** addrp) {
    if (!addrp) {
        return ORBIS_KERNEL_ERROR_EFAULT;
    }
    if (!symbol || symbol[0] == '\0') {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    std::scoped_lock lk{mutex};
    if (handle == LibKernelHandle) {
        if (hle_symbols) {
            const std::string nid = Module::StringToNid(symbol);
            for (const auto& rec : hle_symbols->GetSymbols()) {
                if (rec.symbol.library == "libkernel" &&
                    (rec.symbol.name == nid || rec.symbol.nidName == symbol)) {
                    *addrp = reinterpret_cast<void*>(rec.virtual_address);
                    return ORBIS_OK;
                }
            }
        }
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    auto* module = GetModule(handle);
    if (!module) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    void* resolved = module->FindByName(symbol);
    if (!resolved) {
        return ORBIS_KERNEL_ERROR_ESRCH;
    }

    *addrp = resolved;
    return ORBIS_OK;
}

void* Dynlib::TlsGetAddr(u64 module_index, u64 offset) {
    std::scoped_lock lk{mutex};

    DtvEntry* dtv_table = GetTcbBase()->tcb_dtv;
    if (dtv_table[0].counter != dtv_generation_counter) {
        const u32 old_num_dtvs = static_cast<u32>(dtv_table[1].counter);
        const u32 new_num_dtvs = std::max(old_num_dtvs, max_tls_index);
        DtvEntry* new_dtv_table = new DtvEntry[new_num_dtvs + 2]{};
        for (u32 i = 1; i <= old_num_dtvs; ++i) {
            u8* ptr = dtv_table[i + 1].pointer;
            if (!ptr) {
                continue;
            }
            if (i <= max_tls_index && m_tls_modules.contains(i)) {
                new_dtv_table[i + 1].pointer = ptr;
            } else {
                const u8* tcb_ptr = reinterpret_cast<const u8*>(GetTcbBase());
                const u8* tls_base = tcb_ptr - static_tls_size;
                if (ptr < tls_base || ptr >= tcb_ptr) {
                    FreeTlsForNonPrimaryThread(ptr);
                }
            }
        }
        new_dtv_table[0].counter = dtv_generation_counter;
        new_dtv_table[1].counter = new_num_dtvs;
        delete[] dtv_table;

        GetTcbBase()->tcb_dtv = new_dtv_table;
        dtv_table = new_dtv_table;
    }

    const auto mod_it = m_tls_modules.find(static_cast<u32>(module_index));
    if (mod_it == m_tls_modules.end() || module_index == 0 || module_index > dtv_table[1].counter) {
        return nullptr;
    }

    u8* addr = dtv_table[module_index + 1].pointer;
    Module* module = mod_it->second;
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
            const u8* src = reinterpret_cast<const u8*>(module->tls.image_virtual_addr);
            std::memcpy(dest, src, init_image_size);
        }
        if (alloc_size > init_image_size) {
            std::memset(dest + init_image_size, 0, alloc_size - init_image_size);
        }
        dtv_table[module_index + 1].pointer = dest;
        addr = dest;
    }
    return addr + offset;
}

void* Dynlib::AllocateTlsForThread(bool is_primary) {
    static constexpr size_t TcbSize = 0x40;
    static constexpr size_t TlsAllocAlign = 0x20;
    const size_t total_tls_size = Common::AlignUp(static_tls_size, TlsAllocAlign) + TcbSize;

    // Kernel maps primary thread TLS+TCB in system-managed flexible memory;
    // secondary threads allocate via libc heap when initialized.
    static constexpr VAddr KernelAllocBase = 0x881000000ULL;

    void* addr_out{reinterpret_cast<void*>(KernelAllocBase)};
    if (is_primary) {
        const size_t tls_aligned = Common::AlignUp(total_tls_size, 16_KB);
        const int ret = Libraries::Kernel::sceKernelMapNamedFlexibleMemory(
            reinterpret_cast<VAddr*>(&addr_out), tls_aligned, 3, 0, "SceKernelPrimaryTcbTls");
        ASSERT_MSG(ret == 0, "Unable to allocate TLS+TCB for the primary thread");
    } else {
        if (heap_api && heap_api->heap_malloc) {
            addr_out = heap_api->heap_malloc(total_tls_size);
        } else {
            addr_out = std::malloc(total_tls_size);
        }
    }
    return addr_out;
}

void Dynlib::FreeTlsForNonPrimaryThread(void* pointer) {
    if (heap_api && heap_api->heap_free) {
        heap_api->heap_free(pointer);
    } else {
        std::free(pointer);
    }
}

} // namespace Core
