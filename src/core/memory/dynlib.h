// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "common/types.h"
#include "core/emulator_settings.h"
#include "core/loader/elf.h"
#include "core/loader/symbols_resolver.h"
#include "core/memory/budget.h"

namespace Core {

class MemoryManager;

static constexpr size_t SCE_DBG_MAX_NAME_LENGTH = 256;
static constexpr size_t SCE_DBG_MAX_SEGMENTS = 4;
static constexpr size_t SCE_DBG_NUM_FINGERPRINT = 20;

struct OrbisKernelMemParam {
    u64 size;
    u64* extended_page_table;
    u64* flexible_memory_size;
    u8* extended_memory_1;
    u64* extended_gpu_page_table;
    u8* extended_memory_2;
    u64* extended_cpu_page_table;
};
static_assert(sizeof(OrbisKernelMemParam) == 0x38);

struct OrbisProcParam {
    u64 size;
    u32 magic;
    u32 entry_count;
    u64 sdk_version;
    char* process_name;
    char* main_thread_name;
    u32* main_thread_prio;
    u32* main_thread_stack_size;
    void* libc_param;
    OrbisKernelMemParam* mem_param;
    void* fs_param;
    u32* process_preload_enable;
    u64 unknown1;
};

struct HeapAPI {
    PS4_SYSV_ABI void* (*heap_malloc)(u64);
    PS4_SYSV_ABI void (*heap_free)(void*);
    PS4_SYSV_ABI void* (*heap_calloc)(u64, u64);
    PS4_SYSV_ABI void* (*heap_realloc)(void*, u64);
    PS4_SYSV_ABI void* (*heap_memalign)(u64, u64);
    PS4_SYSV_ABI s32 (*heap_posix_memalign)(void**, u64, u64);
    PS4_SYSV_ABI s32 (*heap_reallocalign)(void*, u64, u64);
    PS4_SYSV_ABI s32 (*heap_malloc_stats)(void*);
    PS4_SYSV_ABI s32 (*heap_malloc_stats_fast)(void*);
    PS4_SYSV_ABI u64 (*heap_malloc_usable_size)(void*);
};
using AppHeapAPI = HeapAPI*;

struct OrbisKernelModuleSegmentInfo {
    VAddr address;
    u32 size;
    s32 prot;
};

struct OrbisKernelModuleInfo {
    u64 st_size = sizeof(OrbisKernelModuleInfo);
    std::array<char, SCE_DBG_MAX_NAME_LENGTH> name;
    std::array<OrbisKernelModuleSegmentInfo, SCE_DBG_MAX_SEGMENTS> segments;
    u32 num_segments;
    std::array<u8, SCE_DBG_NUM_FINGERPRINT> fingerprint;
};

struct OrbisKernelModuleInfoEx {
    u64 st_size = sizeof(OrbisKernelModuleInfoEx);
    std::array<char, SCE_DBG_MAX_NAME_LENGTH> name;
    s32 id;
    u32 tls_index;
    VAddr tls_init_addr;
    u32 tls_init_size;
    u32 tls_size;
    u32 tls_offset;
    u32 tls_align;
    VAddr init_proc_addr;
    VAddr fini_proc_addr;
    u64 reserved1;
    u64 reserved2;
    VAddr eh_frame_hdr_addr;
    VAddr eh_frame_addr;
    u32 eh_frame_hdr_size;
    u32 eh_frame_size;
    std::array<OrbisKernelModuleSegmentInfo, SCE_DBG_MAX_SEGMENTS> segments;
    u32 segment_count;
    u32 ref_count;
};
static_assert(sizeof(OrbisKernelModuleInfo) == 0x160);
static_assert(sizeof(OrbisKernelModuleInfoEx) == 0x1a8);

struct ModuleInfo {
    bool operator==(const ModuleInfo& other) const {
        return name == other.name;
    }
    std::string name;
    union {
        u64 value;
        struct {
            u32 name_offset;
            u8 version_minor;
            u8 version_major;
            u16 id;
        };
    };
    std::string enc_id;
};

struct LibraryInfo {
    bool operator==(const LibraryInfo& other) const {
        return version == other.version && name == other.name;
    }
    std::string name;
    union {
        u64 value;
        struct {
            u32 name_offset;
            u16 version;
            u16 id;
        };
    };
    std::string enc_id;
};

struct ThreadLocalImage {
    u32 align;
    u32 image_size;
    u32 offset;
    u32 modid;
    VAddr image_virtual_addr;
    u32 init_image_size;
};

struct DynamicModuleInfo {
    void* hash_table = nullptr;
    u64 hash_table_size = 0;

    char* str_table = nullptr;
    u64 str_table_size = 0;

    elf_symbol* symbol_table = nullptr;
    u64 symbol_table_total_size = 0;
    u64 symbol_table_entries_size = 0;

    u64 init_virtual_addr = 0;
    u64 fini_virtual_addr = 0;
    u64 pltgot_virtual_addr = 0;
    u64 init_array_virtual_addr = 0;
    u64 fini_array_virtual_addr = 0;
    u64 preinit_array_virtual_addr = 0;
    u64 init_array_size = 0;
    u64 fini_array_size = 0;
    u64 preinit_array_size = 0;

    elf_relocation* jmp_relocation_table = nullptr;
    u64 jmp_relocation_table_size = 0;
    s64 jmp_relocation_type = 0;

    elf_relocation* relocation_table = nullptr;
    u64 relocation_table_size = 0;
    u64 relocation_table_entries_size = 0;

    u64 debug = 0;
    u64 textrel = 0;
    u64 flags = 0;
    bool has_init = false;
    bool has_fini = false;

    std::vector<const char*> needed;
    std::vector<ModuleInfo> import_modules;
    std::vector<ModuleInfo> export_modules;
    std::vector<LibraryInfo> import_libs;
    std::vector<LibraryInfo> export_libs;

    std::string filename;
};

class Module {
public:
    explicit Module(MemoryManager* memory, const std::filesystem::path& file,
                    std::unique_ptr<FileSys::IFile> handle, u32& max_tls_index, s32 id,
                    bool is_dynamic);
    ~Module();

    VAddr GetBaseAddress() const noexcept {
        return base_virtual_addr;
    }

    VAddr GetEntryAddress() const noexcept {
        return base_virtual_addr + elf.GetElfEntry();
    }

    OrbisKernelModuleInfo GetModuleInfo() const noexcept {
        return info;
    }

    bool IsValid() const noexcept {
        return base_virtual_addr != 0;
    }

    bool IsSharedLib() const noexcept {
        return elf.IsSharedLib();
    }

    bool IsSystemLib() const {
        if (is_sysmodule) {
            return true;
        }
        auto system_path = EmulatorSettings.GetSysModulesDir();
        return file.string().starts_with(system_path.string().c_str());
    }

    template <typename T = VAddr>
    T GetProcParam() const noexcept {
        return reinterpret_cast<T>(proc_param_virtual_addr);
    }

    template <typename T = VAddr>
    T GetModuleParam() const noexcept {
        return reinterpret_cast<T>(module_param_virtual_addr);
    }

    std::span<const ModuleInfo> GetImportModules() const {
        return dynamic_info.import_modules;
    }

    std::span<const ModuleInfo> GetExportModules() const {
        return dynamic_info.export_modules;
    }

    std::span<const LibraryInfo> GetImportLibs() const {
        return dynamic_info.import_libs;
    }

    std::span<const LibraryInfo> GetExportLibs() const {
        return dynamic_info.export_libs;
    }

    void ForEachRelocation(auto&& func) {
        for (u32 i = 0; i < dynamic_info.relocation_table_size / sizeof(elf_relocation); i++) {
            func(&dynamic_info.relocation_table[i], i, false);
        }
        for (u32 i = 0; i < dynamic_info.jmp_relocation_table_size / sizeof(elf_relocation); i++) {
            func(&dynamic_info.jmp_relocation_table[i], i, true);
        }
    }

    void SetRelaBit(u32 index) {
        rela_bits[index >> 3] |= (1 << (index & 7));
    }

    void ClearRelaBit(u32 index) {
        rela_bits[index >> 3] &= ~(1 << (index & 7));
    }

    bool TestRelaBit(u32 index) const {
        return (rela_bits[index >> 3] >> (index & 7)) & 1;
    }

    s32 Start(u64 args, const void* argp, void* param);
    s32 Stop(u64 args, const void* argp, void* param);
    void LoadDynamicInfo();
    void LoadSymbols();
    static std::string StringToNid(std::string_view symbol);

    [[nodiscard]] bool ContainsSegmentAddress(VAddr addr, u32 flags) const;
    [[nodiscard]] u32 GetRefCount() const noexcept {
        return ref_count;
    }
    u32 AddRef() noexcept {
        return ++ref_count;
    }
    u32 ReleaseRef() noexcept {
        return ref_count > 0 ? --ref_count : 0;
    }

    void* FindByName(std::string_view name);
    void* FindByNid(std::string_view nid);

    OrbisKernelModuleInfoEx GetModuleInfoEx() const;
    const ModuleInfo* FindModule(std::string_view id);
    const LibraryInfo* FindLibrary(std::string_view id);

public:
    MemoryManager* memory;
    std::filesystem::path file;
    std::string name;
    Loader::Elf elf;
    s32 id{};
    u32 ref_count{1};
    bool is_started{false};
    bool is_sysmodule{false};
    std::vector<s32> dependencies;
    u64 aligned_base_size{};
    u64 wired_size{};
    BudgetPtype wired_budget_ptype{BudgetPtype::Invalid};
    VAddr base_virtual_addr{};
    VAddr proc_param_virtual_addr{};
    VAddr module_param_virtual_addr{};
    std::string interpreter_path{};
    std::string comment{};
    u32 sdk_version{};
    VAddr eh_frame_hdr_addr{};
    VAddr eh_frame_addr{};
    u32 eh_frame_hdr_size{};
    u32 eh_frame_size{};
    DynamicModuleInfo dynamic_info{};
    std::vector<u8> m_dynamic;
    std::vector<u8> m_dynamic_data;
    Loader::SymbolsResolver export_sym;
    Loader::SymbolsResolver import_sym;
    ThreadLocalImage tls{};
    OrbisKernelModuleInfo info{};
    std::array<OrbisKernelModuleSegmentInfo, SCE_DBG_MAX_SEGMENTS> ex_segments{};
    u32 ex_segment_count{};
    std::vector<u8> rela_bits;
};

class Dynlib {
public:
    static constexpr u32 MaxModulesDefault = 0x100;
    static constexpr u32 MaxModulesExtended = 0x300;
    static constexpr s32 LibKernelHandle = 0x2001;

    explicit Dynlib(MemoryManager& memory);
    ~Dynlib();

    void SetHleSymbols(Loader::SymbolsResolver* resolver) noexcept {
        hle_symbols = resolver;
    }

    void SetHeapAPI(AppHeapAPI api) noexcept {
        heap_api = api;
    }

    OrbisProcParam* GetProcParam() const {
        const auto* mod = GetModule(0);
        return mod ? mod->GetProcParam<OrbisProcParam*>() : nullptr;
    }

    Module* GetModule(s32 handle) const {
        const auto it = m_modules.find(handle);
        return it != m_modules.end() ? it->second.get() : nullptr;
    }

    const std::vector<s32>& GetModuleOrder() const noexcept {
        return m_load_order;
    }

    s32 FindByName(const std::filesystem::path& name) const;
    s32 FindByGuestOrBaseName(std::string_view name) const;
    Module* FindByAddress(VAddr address, u32 flags = 0);

    u32 MaxTlsIndex() const {
        return max_tls_index;
    }

    u32 GenerationCounter() const {
        return dtv_generation_counter;
    }

    size_t StaticTlsSize() const noexcept {
        return static_tls_size;
    }

    void SetStaticTlsSize(size_t size) noexcept {
        static_tls_size = size;
    }

    void AdvanceGenerationCounter() noexcept {
        dtv_generation_counter++;
    }

    void RelocateAnyImports(Module* m);
    void RelocateAllImports();
    void Relocate(Module* module);
    bool Resolve(const std::string& name, Loader::SymbolType sym_type, Module* module,
                 Loader::SymbolRecord* return_info, bool skip_copy_source = false);

    s32 LoadModule(const std::filesystem::path& elf_name, bool is_dynamic = false,
                   s32* out_error = nullptr);
    s32 LoadAndStartModule(const std::filesystem::path& path, u64 args, const void* argp, int* pRes,
                           s32* out_error = nullptr, bool is_sysmodule = false);
    s32 StopUnloadModule(s32 handle, u64 args, const void* argp, int* pRes);
    s32 Dlsym(s32 handle, const char* symbol, void** addrp);

    void* TlsGetAddr(u64 module_index, u64 offset);
    void* AllocateTlsForThread(bool is_primary);
    void FreeTlsForNonPrimaryThread(void* pointer);

private:
    s32 AllocateHandle(bool is_dynamic);
    std::filesystem::path ResolveModulePath(const std::filesystem::path& path) const;
    bool LoadDependencies(Module* module, std::unordered_set<std::string>& loading);
    void UnlinkRelocationsLocked(const Module* target_module);
    void UnloadModuleLocked(s32 handle, std::vector<s32>& deps_to_release);

    MemoryManager& memory;
    mutable std::recursive_mutex mutex;
    Loader::SymbolsResolver* hle_symbols{nullptr};
    AppHeapAPI heap_api{nullptr};
    u32 dtv_generation_counter{1};
    size_t static_tls_size{};
    u32 max_tls_index{};
    u32 max_modules{MaxModulesDefault};
    s32 next_dynamic_handle{2};
    u32 num_static_modules{};
    std::map<s32, std::unique_ptr<Module>> m_modules;
    std::vector<s32> m_load_order;
    std::map<u32, Module*> m_tls_modules;
};

} // namespace Core
