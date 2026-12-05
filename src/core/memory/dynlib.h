// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>
#include "common/sx_lock.h"
#include "core/emulator_settings.h"
#include "core/libraries/kernel/threads.h"
#include "core/loader/elf.h"
#include "core/loader/symbols_resolver.h"
#include "core/memory/budget.h"
#include "core/memory/forward_list.h"

namespace Core {

enum class MemoryProt : u8;
struct Tcb;
class MemoryManager;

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

using ExitFunc = PS4_SYSV_ABI void (*)();

struct EntryParams {
    int argc;
    u32 padding;
    const char* argv[41];
    VAddr entry_addr;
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

static constexpr size_t SCE_DBG_MAX_NAME_LENGTH = 256;
static constexpr size_t SCE_DBG_MAX_SEGMENTS = 4;
static constexpr size_t SCE_DBG_NUM_FINGERPRINT = 20;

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
static_assert(offsetof(OrbisKernelModuleInfo, num_segments) == 0x148);
static_assert(sizeof(OrbisKernelModuleInfo) == 0x160);
static_assert(offsetof(OrbisKernelModuleInfoEx, segment_count) == 0x1a0);
static_assert(offsetof(OrbisKernelModuleInfoEx, ref_count) == 0x1a4);
static_assert(sizeof(OrbisKernelModuleInfoEx) == 0x1a8);

struct LibraryInfo;

struct LibraryEntry : ForwardListNode<LibraryEntry> {
    u32 name_offset{};
    u16 version{};
    u16 id{};
    u16 attr{};
    bool exported{};
};

struct ObjListEntry : ForwardListNode<ObjListEntry> {
    LibraryInfo* obj{};
};

struct NeededEntry : ForwardListNode<NeededEntry> {
    LibraryInfo* obj{};
    std::string_view name;
};

struct ThreadLocalImage {
    u32 align;
    u32 image_size;
    u32 offset;
    u32 modid;
    VAddr image_virtual_addr;
    u32 init_image_size;
};

struct RelData {
    void* hash_table = nullptr;
    u64 hash_table_size = 0;
    u32 nbuckets{};
    u32 nchains{};

    char* str_table = nullptr;
    u64 str_table_size = 0;

    elf_symbol* symbol_table = nullptr;
    u64 symbol_table_total_size = 0;
    u64 symbol_table_entries_size = 0;

    bool has_init = false;
    u64 init_virtual_addr = 0;
    bool has_fini = false;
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

    std::string filename;
    std::string soname;
};

class MemoryManager;

struct LibraryInfo {
    LibraryInfo() = default;
    LibraryInfo(const LibraryInfo&) = delete;
    LibraryInfo& operator=(const LibraryInfo&) = delete;
    ~LibraryInfo();

    VAddr GetRelocBase() const noexcept {
        return relocbase;
    }

    VAddr GetEntryAddr() const noexcept {
        return relocbase + elf.GetElfEntry();
    }

    OrbisKernelModuleInfo GetModuleInfo() const noexcept {
        return info;
    }

    bool IsValid() const noexcept {
        return relocbase != 0;
    }

    bool IsSystemLib() const {
        if (is_sysmodule) {
            return true;
        }
        auto system_path = EmulatorSettings.GetSysModulesDir().lexically_normal();
        if (!system_path.empty() && system_path.filename().empty()) {
            system_path = system_path.parent_path();
        }
        const auto sys_str = system_path.generic_string();
        const auto lib_str = lib_path.lexically_normal().generic_string();
        return !sys_str.empty() && (lib_str == sys_str || (lib_str.starts_with(sys_str) &&
                                                           lib_str.size() > sys_str.size() &&
                                                           lib_str[sys_str.size()] == '/'));
    }

    [[nodiscard]] bool ContainsSegmentAddress(VAddr addr, u32 flags) const;

    template <typename T = VAddr>
    T GetProcParam() const noexcept {
        return reinterpret_cast<T>(proc_param_virtual_addr);
    }

    void SetReloBit(u32 index) {
        relo_bits_process[index / 64] |= u64{1} << (index % 64);
    }

    void ClearReloBit(u32 index) {
        relo_bits_process[index / 64] &= ~(u64{1} << (index % 64));
    }

    bool TestReloBit(u32 index) const {
        return (relo_bits_process[index / 64] >> (index % 64)) & 1;
    }

    s32 CallInit(u64 args, const void* argp, void* param);
    s32 CallFini(u64 args, const void* argp, void* param);
    std::string_view ObjGetStr(u64 offset) const;

    static std::string ConvertRawSymbolStrToBase64(std::string_view name);

    OrbisKernelModuleInfoEx GetModuleInfoEx() const;
    const LibraryEntry* GetSubModule(u16 id) const;
    const LibraryEntry* GetSubLib(u16 id) const;

    LibraryInfo* next{};
    Core::MemoryManager* memory{};
    std::filesystem::path lib_path;
    std::string name;
    Loader::Elf elf;
    s32 id{};
    u64 mapsize{};
    VAddr relocbase{};
    VAddr mapbase{};
    u64 text_size{};
    VAddr data_addr{};
    u64 data_size{};
    u64 wired_size{};
    BudgetPtype wired_budget_ptype{BudgetPtype::Invalid};
    u32 ref_count{};
    u32 sdk_version{};
    bool is_started{false};
    bool is_sysmodule{false};
    bool is_dynamic{false};
    bool is_initializing{false};
    std::vector<s32> dependencies;
    VAddr proc_param_virtual_addr{};
    VAddr module_param_virtual_addr{};
    std::string interpreter_path{};
    std::string comment{};
    VAddr eh_frame_hdr_addr{};
    VAddr eh_frame_addr{};
    u32 eh_frame_hdr_size{};
    u32 eh_frame_size{};
    RelData rel_data{};
    std::vector<u8> dynamic;
    std::vector<u8> sce_dynlib_data;
    ThreadLocalImage tls{};
    VAddr relro_addr{};
    u64 relro_size{};
    OrbisKernelModuleInfo info{};
    std::array<OrbisKernelModuleSegmentInfo, SCE_DBG_MAX_SEGMENTS> ex_segments{};
    u32 ex_segment_count{};
    std::vector<u64> relo_bits_process;
    ForwardList<NeededEntry> needed;
    ForwardList<LibraryEntry> lib_table;
    ForwardList<LibraryEntry> lib_modules;
    ForwardList<ObjListEntry> dagmembers;
    ForwardList<ObjListEntry> dldags;
};

s32 DigestDynamic(LibraryInfo& obj);

struct SymDef;
struct SymLook;

struct DynlibsInfo {
private:
    static void ObjFree(LibraryInfo* obj);

    struct ObjDeleter {
        void operator()(LibraryInfo* obj) const {
            ObjFree(obj);
        }
    };

    using PendingObject = std::unique_ptr<LibraryInfo, ObjDeleter>;

public:
    static constexpr u32 MaxModulesDefault = 0x100;
    static constexpr u32 MaxModulesExtended = 0x300;
    static constexpr s32 LibKernelHandle = 0x2001;

    DynlibsInfo();
    ~DynlibsInfo();
    DynlibsInfo(const DynlibsInfo&) = delete;
    DynlibsInfo& operator=(const DynlibsInfo&) = delete;

    void LoadRelocate(bool startup = false);
    s32 LoadStartModule(const std::filesystem::path& path, u64 args, const void* argp, int* result,
                        s32* out_error = nullptr, bool is_sysmodule = false, u32 flags = 0);
    s32 StopUnloadModule(s32 handle, u64 args, const void* argp, int* result);
    LibraryInfo* GetLibByAddr(VAddr address, u32 flags = 0);
    LibraryInfo* FindObjByHandle(s32 handle);
    s32 FindByGuestOrBaseName(std::string_view name);
    s32 FindHandleByPath(const std::filesystem::path& path);
    OrbisProcParam* GetProcParam();
    void* Dlsym(s32 handle, std::string_view name);
    void SetHeapApi(void* funcs[]);
    void AllocateDtv(Tcb& tcb);
    void* AllocateTls(bool is_primary);
    void FreeTls(void* pointer);
    void* TlsGetAddr(u64 module_index, u64 offset);
    void DebugDump();
    s32 ProcInitializeStep1(const std::filesystem::path& path);
    s32 ProcInitializeStep2();
    LibraryInfo* ProcInitializeStep3(const std::filesystem::path& path);

    MemoryManager* p_vmspace;
    Common::SxLock sx_bind;
    std::condition_variable_any init_cv;
    LibraryInfo* libprogram{};
    PendingObject pending_exec;
    elf_symbol sym_zero{};
    u32 obj_count{};
    s32 next_dynamic_handle{2};
    ForwardList<LibraryInfo> objects;
    ForwardList<ObjListEntry> list_main;
    ForwardList<ObjListEntry> list_global;
    std::unordered_map<u32, LibraryInfo*> tls_objects;
    u32 tls_generation{1};
    u32 tls_max{};
    size_t tls_static_space{};
    void* primary_tls_base{};
    bool dags_dirty{true};
    AppHeapAPI heap_api{};
    Loader::SymbolsResolver hle_symbols{};

private:
    std::filesystem::path ResolveModulePath(const std::filesystem::path& path) const;
    s32 AllocateHandle(bool is_dynamic);
    void LoadDependencies(LibraryInfo& obj, std::unordered_set<std::string>& loading);
    void UnlinkRelocationsLocked(const LibraryInfo& target);
    void UnloadObjLocked(LibraryInfo& obj, std::vector<s32>& deps_to_release);
    void RelocateObject(LibraryInfo* root);
    s32 ChangeRelroProtectionAll(MemoryProt protection);
    void RelocateOneObject(LibraryInfo& obj);
    void RelocEntry(LibraryInfo& object, const elf_relocation& rela, u32 index);
    void LoadNeededSharedObjects();
    void* DoDlsym(LibraryInfo& object, std::string_view name);
    bool ResolveHleSymbol(std::string_view name, Loader::SymbolType sym_type, LibraryInfo& object,
                          Loader::SymbolRecord& result, bool allow_stub);
    LibraryInfo* FindObjByHandleLocked(s32 handle);
    LibraryInfo* FindObjByPath(const std::filesystem::path& path);
    PendingObject ObjNew(const std::filesystem::path& path, s32 handle, bool is_dynamic);
    LibraryInfo* LinkObject(PendingObject obj);
    LibraryInfo* DoLoadObject(const std::filesystem::path& path, s32 handle, bool is_dynamic,
                              s32& error);
    s32 LoadPrx(const std::filesystem::path& path, LibraryInfo*& obj, bool& needs_init,
                bool is_sysmodule);
    void RelocNonPlt(LibraryInfo& obj);
    void RelocJmpSlots(LibraryInfo& obj);
    bool SymLookGlobal(SymLook& req, std::unordered_set<LibraryInfo*>& done);
    SymDef SymLookDefault(SymLook& req);
    SymDef FindSymDef(LibraryInfo& obj, const elf_symbol& ref, std::string_view name,
                      bool skip_self = false);
    s32 RelocateTextOrDataSegment(const LibraryInfo& obj, const void* src, VAddr dst,
                                  size_t size) const;
};

struct SysmoduleState {
    s32 handle{-1};
    s32 is_loaded{0};
};

struct Proc {
    s32 pid{100};
    s32 ppid{38};
    s32 app_id{0x60000001};
    s32 process_type{0};
    u32 compiled_sdk_version{0};
    std::string process_name{"eboot.bin"};
    std::string cusa_name{};
    s32 has_param_sfo{1};
    bool has_custom_app_info{false};
    std::array<u8, 0x48> raw_app_info{};
    void PS4_SYSV_ABI (*thread_dtor)(){};
    std::vector<std::string> entry_args{};
    EntryParams entry_params{};
    DynlibsInfo p_dynlib;
    Libraries::Kernel::Thread main_thread{Libraries::Kernel::ThrStackInitial};
    std::mutex sysmodules_mutex;
    std::unordered_map<u32, SysmoduleState> sysmodules;
    s32 next_sysmodule_stub_handle{100};
    std::mutex state_mutex;
    std::condition_variable exit_cv;
    bool exited{false};
    s32 exit_status{0};
};

Proc& PrimaryProc();
Proc& CurProc();
Proc* TryCurProc();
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

std::shared_ptr<Proc> CreateProc(s32 ppid, s32 app_id, s32 process_type, std::string name);
std::shared_ptr<Proc> FindProc(s32 pid);
std::shared_ptr<Proc> FindProcByAppId(s32 app_id);
std::vector<std::shared_ptr<Proc>> ListProcs();
void MarkProcExited(s32 pid, s32 exit_code);
s32 ReapChildProc(s32 parent_pid, s32 target_pid, s32 options, s32* status_out);

} // namespace Core
