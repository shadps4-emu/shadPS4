// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "common/elf_info.h"
#include "common/enum.h"
#include "common/sx_lock.h"
#include "core/file_format/psf.h"
#include "core/kernel/queue.h"
#include "core/libraries/kernel/threads.h"
#include "core/libraries/libs.h"
#include "core/loader/elf.h"

namespace Core {

enum class RtldFlags : u16 {
    MainProgram = 0x1,
    TlsDone = 0x8,
    InitList = 0x10,
    DagInited = 0x40,
    System = 0x100,
    AppModule = 0x400,
    JumpSlotsDone = 0x800,
    OnFiniList = 0x1000,
};
DECLARE_ENUM_FLAG_OPERATORS(RtldFlags)

enum class PreloadFlags : u32 {
    None = 0,
    DlOpen = 0x2,
    Wire = 0x20,
    SkipCallerDir = 0x40,
};
DECLARE_ENUM_FLAG_OPERATORS(PreloadFlags)

inline constexpr u32 DynlibsInfoHideSegments = 0x1;
inline constexpr u32 DynlibsInfoHideInfoEx = 0x2;

struct Tcb;
class MemoryManager;
struct Proc;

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
    static constexpr u32 Magic = 0x4942524f;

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

struct OrbisModuleParam {
    static constexpr u32 Magic = 0x3c13f4bf;

    u64 size;
    u32 magic;
    u32 version;
    u32 sdk_version;
    u32 reserved;
};

using ExitFunc = PS4_SYSV_ABI void (*)();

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
    s32 size;
    s32 prot;
};

struct OrbisKernelModuleInfo {
    u64 st_size = sizeof(OrbisKernelModuleInfo);
    std::array<char, SCE_DBG_MAX_NAME_LENGTH> name;
    std::array<OrbisKernelModuleSegmentInfo, SCE_DBG_MAX_SEGMENTS> segments;
    u32 num_segments;
    std::array<u8, SCE_DBG_NUM_FINGERPRINT> fingerprint;
};
static_assert(sizeof(OrbisKernelModuleInfo) == 0x160);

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
static_assert(sizeof(OrbisKernelModuleInfoEx) == 0x1a8);

struct LibraryInfo;

struct LibraryEntry : StailqEntry<LibraryEntry> {
    u32 name_offset{};
    u16 version{};
    u16 id{};
    u16 attr{};
    bool exported{};
};

struct ObjListEntry : StailqEntry<ObjListEntry> {
    LibraryInfo* obj{};
};

struct NeededEntry : StailqEntry<NeededEntry> {
    LibraryInfo* obj{};
    std::string_view name;
};

struct NameEntry : StailqEntry<NameEntry> {
    std::string name;
};

struct ThreadLocalImage {
    u32 align;
    u32 image_size;
    u32 offset;
    u32 modid;
    VAddr image_virtual_addr;
    u32 init_image_size;
};

struct RelData : ListEntry<RelData> {
    u32 refs = 0;
    std::string file_path;
    std::vector<u8> dynamic;
    std::vector<u8> sce_dynlib_data;
    std::string comment;

    const void* hash_table = nullptr;
    u64 hash_table_size = 0;
    u32 nbuckets{};
    u32 nchains{};

    const char* str_table = nullptr;
    u64 str_table_size = 0;

    const elf_symbol* symbol_table = nullptr;
    u64 symbol_table_total_size = 0;
    u64 symbol_table_entries_size = 0;

    const elf_relocation* jmp_relocation_table = nullptr;
    u64 jmp_relocation_table_size = 0;
    s64 jmp_relocation_type = 0;

    const elf_relocation* relocation_table = nullptr;
    u64 relocation_table_size = 0;
    u64 relocation_table_entries_size = 0;
};

class MemoryManager;

struct LibraryInfo {
    ~LibraryInfo();

    VAddr GetRelocBase() const noexcept {
        return relocbase;
    }

    VAddr GetEntryAddr() const noexcept {
        return relocbase + elf.GetElfEntry();
    }

    bool IsValid() const noexcept {
        return image_base != 0;
    }

    bool IsSystemLib() const {
        return True(rtld_flags & RtldFlags::System);
    }

    bool IsDynamic() const noexcept {
        return rel_data != nullptr && !rel_data->dynamic.empty();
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

    std::string_view ObjGetStr(u64 offset) const;

    const LibraryEntry* GetSubModule(u16 id) const;
    const LibraryEntry* GetSubLib(u16 id) const;

    LibraryInfo* next{};
    Core::MemoryManager* memory{};
    std::string lib_path;
    std::string name;
    Loader::Elf elf;
    s32 id{};
    u32 lazy_plt_id{};
    VAddr image_base{};
    u64 mapsize{};
    VAddr relocbase{};
    VAddr mapbase{};
    u64 text_size{};
    VAddr data_addr{};
    u64 data_size{};
    u32 ref_count{};
    RtldFlags rtld_flags{};
    std::atomic<s32> thread_dtor_count{};
    bool started{};
    bool is_hle{};
    VAddr hle_metadata_addr{};
    u64 hle_metadata_size{};
    Libraries::HleModuleInit hle_dt_init{};
    Libraries::HleProcessEntry hle_process_entry{};
    const Libraries::HleModuleDefinition* hle_definition{};
    VAddr proc_param_virtual_addr{};
    u64 proc_param_size{};
    VAddr module_param_virtual_addr{};
    u64 module_param_size{};
    std::string interpreter_path{};
    VAddr eh_frame_hdr_addr{};
    VAddr eh_frame_addr{};
    u32 eh_frame_hdr_size{};
    u32 eh_frame_size{};
    VAddr init_proc_addr{};
    VAddr fini_proc_addr{};
    VAddr pltgot{};
    bool textrel{};
    std::string original_filename;
    std::string soname;
    RelData* rel_data{};
    ThreadLocalImage tls{};
    VAddr relro_addr{};
    u64 relro_size{};
    OrbisKernelModuleInfo info{};
    std::vector<u64> relo_bits_process;
    Stailq<NeededEntry> needed;
    Stailq<NameEntry> names;
    Stailq<LibraryEntry> lib_table;
    Stailq<LibraryEntry> lib_modules;
    Stailq<ObjListEntry> dagmembers;
    Stailq<ObjListEntry> dldags;
};

struct ExecImageParams {
    Core::MemoryManager* memory{};
    std::string lib_path;
    std::string name;
    Loader::Elf elf;
    VAddr image_base{};
    u64 mapsize{};
    VAddr relocbase{};
    VAddr mapbase{};
    u64 text_size{};
    VAddr data_addr{};
    u64 data_size{};
    VAddr proc_param_virtual_addr{};
    u64 proc_param_size{};
    VAddr module_param_virtual_addr{};
    u64 module_param_size{};
    std::string interpreter_path;
    VAddr eh_frame_hdr_addr{};
    u32 eh_frame_hdr_size{};
    ThreadLocalImage tls{};
    VAddr relro_addr{};
    u64 relro_size{};
    OrbisKernelModuleInfo info{};
};

KernelError AcquirePerFileInfoObj(LibraryInfo& obj);
void ReleasePerFileInfoObj(LibraryInfo& obj);
KernelError DigestDynamic(LibraryInfo& obj);

struct SymDef;
struct SymLook;
struct DoneList;

struct DynlibsInfo {
private:
    static void FreeObject(LibraryInfo* obj);
    void ObjFree(LibraryInfo* obj);

    struct ObjDeleter {
        void operator()(LibraryInfo* obj) const {
            FreeObject(obj);
        }
    };

    using PendingObject = std::unique_ptr<LibraryInfo, ObjDeleter>;

public:
    explicit DynlibsInfo(Proc* owner = nullptr);
    ~DynlibsInfo();
    DynlibsInfo(const DynlibsInfo&) = delete;
    DynlibsInfo& operator=(const DynlibsInfo&) = delete;

    KernelError LoadNeededSharedObjects();
    KernelError LoadRelocate();
    KernelError LoadHleModule(const Libraries::HleModuleDefinition& definition,
                              LibraryInfo*& object, u32 flags);
    KernelError BindHleModuleImports(const Libraries::HleModuleDefinition& definition);
    void RefreshNeededAndDag(LibraryInfo& root);
    bool HasLoadedModule(std::string_view name);
    KernelError LoadPrx(std::string_view path, LibraryInfo*& obj, u32 flags);
    s32 AllocHandle();
    KernelError UnloadPrx(s32 handle);
    LibraryInfo* GetLibByAddr(VAddr address, u32 segment_flags);
    LibraryInfo* FindObjByHandle(s32 handle);
    void* Dlsym(s32 handle, std::string_view name, bool encoded = false);
    void SetHeapApi(void* funcs[]);
    void StopUnloadAll();
    void SetSkipGuestHeapFree(bool skip) noexcept {
        skip_guest_heap_free = skip;
    }
    void IncrementTlsGeneration() noexcept {
        tls_generation.fetch_add(1, std::memory_order_release);
    }
    void ClearHleImportOverrides() noexcept;
    void DebugDump();
    void DiscardExecObject();
    void AbortExec();
    KernelError ProcInitializeStep1(ExecImageParams& image, LibraryInfo*& object);
    KernelError ProcInitializeStep2();
    void CopyExecutableSdkVersion();
    KernelError ProcInitializeStep3(const Libraries::HleModuleRegistry& hle_modules,
                                    VAddr& entry_addr);

    MemoryManager* p_vmspace;
    Proc* owner_proc{};
    Common::SxLock sx_bind;
    LibraryInfo* libprogram{};
    LibraryInfo* libkernel{};
    LibraryInfo* libc_internal{};
    PendingObject pending_exec;
    elf_symbol sym_zero{};
    u32 obj_count{};
    s32 next_handle{1};
    u32 next_lazy_plt_id{1};
    u32 sdk_version{};
    Stailq<LibraryInfo> objects;
    Stailq<ObjListEntry> list_main;
    Stailq<ObjListEntry> list_global;
    u32 tls_max{};
    size_t tls_static_space{};
    u64 tls_last_offset{};
    u64 tls_last_size{};
    size_t tls_static_size{};
    void* primary_tls_base{};
    std::unordered_set<void*> host_tls_allocs;
    std::atomic<u32> tls_generation{1};
    u32 bits{};
    AppHeapAPI heap_api{};
    bool is_system_proc{false};
    bool skip_guest_heap_free{false};
    std::atomic<bool> has_hle_import_overrides{false};
    std::shared_mutex hle_override_mutex;
    std::unordered_map<const VAddr*, VAddr> hle_import_overrides;

private:
    static void InitDag(LibraryInfo& root, u32 object_count);
    static void RefDag(LibraryInfo& root);
    static void UnrefDag(LibraryInfo& root);
    static void SetLoadPrxFlags(LibraryInfo& object, u32 flags);
    bool LookupHleImportSymbol(std::string_view nid, std::string_view library,
                               std::string_view module, u16 version, u8 symbol_type,
                               VAddr& out_addr, LibraryInfo** out_provider = nullptr);
    static bool ParseMangledSymbol(const LibraryInfo& obj, std::string_view name,
                                   std::string_view& nid, std::string_view& library,
                                   std::string_view& module);
    KernelError RelocateObject(LibraryInfo* root);
    KernelError ChangeRelroProtectionAll(MemoryProt protection);
    KernelError RelocateOneObject(LibraryInfo& obj, bool relocate_jmp_slots);
    KernelError RelocEntry(LibraryInfo& object, const elf_relocation& rela, u32 index,
                           std::span<SymDef> cache = {});
    KernelError RelocJmpSlot(LibraryInfo& object, u32 index, bool from_fault,
                             std::span<SymDef> cache = {});
    void* DoDlsym(LibraryInfo& object, std::string_view name, bool encoded,
                  std::string_view libname = {});
    bool ResolveStub(LibraryInfo& object, u32 symbol_index, u64& address);
    LibraryInfo* FindObjByHandleLocked(s32 handle) const;
    LibraryInfo* FindObjByPath(std::string_view path) const;
    PendingObject ObjNew(std::string_view path);
    LibraryInfo* LinkObject(PendingObject obj);
    void UnlinkObject(LibraryInfo& obj);
    void UnloadObject(LibraryInfo& obj);
    LibraryInfo* DoLoadObject(std::string_view requested_path, std::string_view resolved_path,
                              KernelError& error, bool wire = false);
    LibraryInfo* PreloadPrxModules(std::string_view requested_path, LibraryInfo* caller,
                                   PreloadFlags flags, bool relative, KernelError& error);
    KernelError AssignStaticTls(LibraryInfo& object);
    LibraryInfo* CreateHleModule(const Libraries::HleModuleDefinition& definition,
                                 KernelError& error);
    KernelError LoadHleModuleLocked(const Libraries::HleModuleDefinition& definition,
                                    LibraryInfo*& object, u32 flags);
    KernelError BindHleImports(const Libraries::HleModuleDefinition* definition);
    KernelError RelocNonPlt(LibraryInfo& obj);
    KernelError RelocJmpSlots(LibraryInfo& obj);
    KernelError UnlinkNonPltRelocEach(LibraryInfo& obj, LibraryInfo& root);
    KernelError UnlinkPltRelocEach(LibraryInfo& obj, LibraryInfo& root);
    void UnlinkImportedSymbols(LibraryInfo& root);
    void LinkNeededObjectsLocked();
    bool SymLookGlobal(SymLook& req, DoneList& done);
    SymDef SymLookDefault(SymLook& req);
    SymDef FindSymDef(LibraryInfo& obj, u32 symnum, bool in_plt, std::span<SymDef> cache = {});
    KernelError RelocateTextOrDataSegment(const LibraryInfo& obj, const void* src, VAddr dst,
                                          size_t size) const;
    bool ResolveLazyPlt(void* context);
    void LoadCustomModules();
};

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
    s32 parent_socket_fd{-1};
    bool owns_download_mount{false};
    s32 has_param_sfo{1};
    PSF param_sfo;
    Common::PSFAttributes psf_attributes{};
    u32 firmware_ver{0};
    bool has_psf_metadata{false};
    bool has_custom_app_info{false};
    std::optional<u64> direct_memory_size;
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
    std::condition_variable exit_cv;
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
void MarkProcExited(s32 pid, s32 exit_code);
s32 ReapChildProc(s32 parent_pid, s32 target_pid, s32 options, s32* status_out);

KernelError SysDynlibGetList(Proc& process, s32* handles, u64 capacity, u64* count);
KernelError SysDynlibGetList2(Proc& process, s32* handles, u64 capacity, u64* count);
KernelError SysDynlibGetProcParam(Proc& process, VAddr* address, u64* size);
KernelError SysDynlibDlsym(Proc& process, s32 handle, const char* symbol, void** address);
KernelError SysDynlibLoadPrx(Proc& process, const char* path, u32 flags, s32* handle);
KernelError SysDynlibUnloadPrx(Proc& process, s32 handle);
KernelError SysDynlibLoadHle(Proc& process, const Libraries::HleModuleDefinition& definition,
                             s32* handle, u32 flags = 0);
KernelError SysDynlibGetObjMember(Proc& process, s32 handle, u32 member, VAddr* value);
KernelError SysDynlibGetInfo(Proc& process, s32 handle, OrbisKernelModuleInfo* info);
KernelError SysDynlibGetInfo2(Proc& process, s32 handle, OrbisKernelModuleInfo* info);
KernelError SysDynlibGetInfoEx(Proc& process, s32 handle, u32 flags, OrbisKernelModuleInfoEx* info);
KernelError SysDynlibProcessNeededAndRelocate(Proc& process);
KernelError SysDynlibDoCopyRelocations(Proc& process);
KernelError SysGetProcTypeInfo(Proc& process, void* info);

} // namespace Core
