// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "common/alignment.h"
#include "common/logging/log.h"
#include "core/libraries/composite/composite.h"
#include "core/libraries/composite/composite_error.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/gnmdriver/gnmdriver.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/videoout/video_out.h"
#include "core/memory/dynlib.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/resource.h"

extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::Composite {

namespace {

constexpr u64 MAX_POOL_ALLOC_SIZE = 0x20000000;
constexpr u64 POOL_ALIGNMENT = 64_KB;
constexpr u64 DUMMY_MEM_BASE = 0xff2000000ULL;
constexpr u64 DUMMY_MEM_SIZE = 0x400;
constexpr u64 SHARED_MEM_DEFAULT_SIZE = 0x1000000;
constexpr u64 SHARED_MEM_NEO_SIZE = 0x2000000;
constexpr u32 MAX_COMPOSITOR_INDICES = 16;
constexpr u32 MAX_POST_EVENTS = 16;

struct QueuedGnmContext {
    const u32* dcb_addr{};
    u32 dcb_size_bytes{};
    const u32* ccb_addr{};
    u32 ccb_size_bytes{};
};

struct PatchRecord {
    u8 type;
    u8 reserved[3];
    u32 offset;
    u32 value;
    u32 id;
};
static_assert(sizeof(PatchRecord) == 16);

struct DisplayBuffersState {
    bool initialized{false};
    u16 width{0};
    u16 height{0};
    u32 back_index{0};
    std::array<PAddr, 2> color_phys{};
    std::array<VAddr, 2> color_addr{};
    u64 color_size{0};
    PAddr depth_phys{0};
    VAddr depth_addr{0};
    u64 depth_size{0};
    std::array<AmdGpu::ColorBuffer, 2> color_targets{};
    std::array<AmdGpu::Image, 2> color_textures{};
    AmdGpu::DepthBuffer depth_target{};
    VideoOut::BufferAttribute flip_attr{};
};

struct ClientState {
    s32 pid{};
    u32 process_order{};
    PAddr system_phys{};
    VAddr system_addr{};
    u64 system_size{};
    PAddr video_phys{};
    VAddr video_addr{};
    u64 video_size{};
    std::recursive_mutex cmd_mutex;
    std::vector<QueuedGnmContext> pending_cmds;
    std::optional<AmdGpu::Image> active_canvas{};
    bool flip_requested{false};
    bool canvas_updated{false};
    bool display_patched{false};
    u64 gpu_clock{800000000ULL};
    u32 rendering_time{0};
    u32 process_rendering_time{0};
};

std::mutex g_state_mutex;
std::mutex g_display_mutex;
std::unordered_map<s32, std::unique_ptr<ClientState>> g_clients;
DisplayBuffersState g_display_state;
u32 g_allocated_indices_mask = 0;
u16 g_rt_width = 1920;
u16 g_rt_height = 1080;
u32 g_system_config = 0;
std::atomic<s64> g_flip_arg{0};

s32 CurrentPid() {
    if (const auto* proc = Core::TryCurProc()) {
        return proc->pid;
    }
    return 1;
}

ClientState* FindClientLocked(s32 pid) {
    const auto it = g_clients.find(pid);
    return it != g_clients.end() ? it->second.get() : nullptr;
}

ClientState* FindCurrentClient() {
    std::scoped_lock lk{g_state_mutex};
    return FindClientLocked(CurrentPid());
}

s32 AllocatePoolMemory(u64 size, s32 memory_type, const char* name, PAddr& out_phys,
                       VAddr& out_addr) {
    const u64 aligned_size = Common::AlignUp(size, POOL_ALIGNMENT);
    PAddr phys = 0;
    s32 ret =
        Kernel::sceKernelAllocateDirectMemory(0, Kernel::sceKernelGetDirectMemorySize(),
                                              aligned_size, POOL_ALIGNMENT, memory_type, &phys);
    if (ret != ORBIS_OK) {
        return ORBIS_COMPOSITE_ERROR_OUT_OF_MEMORY;
    }

    VAddr vaddr = 0;
    constexpr s32 prot = Kernel::ORBIS_KERNEL_PROT_CPU_READ | Kernel::ORBIS_KERNEL_PROT_CPU_WRITE |
                         Kernel::ORBIS_KERNEL_PROT_GPU_READ | Kernel::ORBIS_KERNEL_PROT_GPU_WRITE;
    ret = Kernel::sceKernelMapNamedDirectMemory(&vaddr, aligned_size, prot, 0, phys, POOL_ALIGNMENT,
                                                name);
    if (ret != ORBIS_OK) {
        Kernel::sceKernelReleaseDirectMemory(phys, aligned_size);
        return ORBIS_COMPOSITE_ERROR_OUT_OF_MEMORY;
    }

    out_phys = phys;
    out_addr = vaddr;
    return ORBIS_OK;
}

void ReleasePoolMemory(PAddr& phys, VAddr& addr, u64 size) {
    if (size == 0) {
        return;
    }
    const u64 aligned_size = Common::AlignUp(size, POOL_ALIGNMENT);
    if (addr != 0) {
        Kernel::sceKernelMunmap(addr, aligned_size);
        addr = 0;
    }
    if (phys != 0) {
        Kernel::sceKernelReleaseDirectMemory(phys, aligned_size);
        phys = 0;
    }
}

VideoOut::PixelFormat CanvasPixelFormat(const AmdGpu::Image& canvas) {
    const auto dfmt = canvas.GetDataFmt();
    const auto nfmt = canvas.GetNumberFmt();
    if (dfmt == AmdGpu::DataFormat::Format16_16_16_16) {
        return VideoOut::PixelFormat::A16R16G16B16Float;
    }
    if (dfmt == AmdGpu::DataFormat::Format2_10_10_10 ||
        dfmt == AmdGpu::DataFormat::Format10_10_10_2) {
        return nfmt == AmdGpu::NumberFormat::Srgb ? VideoOut::PixelFormat::A2R10G10B10Srgb
                                                  : VideoOut::PixelFormat::A2R10G10B10;
    }
    const auto dst_sel = canvas.DstSelect();
    if (dst_sel.r == AmdGpu::CompSwizzle::Blue && dst_sel.b == AmdGpu::CompSwizzle::Red) {
        return VideoOut::PixelFormat::A8R8G8B8Srgb;
    }
    return VideoOut::PixelFormat::A8B8G8R8Srgb;
}

AmdGpu::ColorBuffer BuildDisplayColorTarget(VAddr addr, u32 pitch, u32 aligned_height) {
    AmdGpu::ColorBuffer rt{};
    rt.base_address = static_cast<u32>(addr >> 8);
    rt.pitch.tile_max = (pitch >> 3) - 1U;
    rt.slice.tile_max = ((pitch * aligned_height) >> 6) - 1U;
    rt.info.endian = AmdGpu::ColorBuffer::EndianSwap::None;
    rt.info.format = static_cast<u32>(AmdGpu::DataFormat::Format8_8_8_8);
    // CB_COLOR_INFO encodes sRGB using number_type=6 (mapped from SnormNz in ColorBuffer).
    rt.info.number_type = static_cast<u32>(AmdGpu::NumberFormat::SnormNz);
    rt.info.comp_swap = AmdGpu::ColorBuffer::SwapMode::Alternate;
    rt.attrib.tile_mode_index = AmdGpu::TileMode::Display2DThin;
    return rt;
}

AmdGpu::Image BuildDisplayTexture(VAddr addr, u32 width, u32 height, u32 pitch) {
    AmdGpu::Image tex{};
    tex.base_address = addr >> 8;
    tex.data_format = static_cast<u64>(AmdGpu::DataFormat::Format8_8_8_8);
    tex.num_format = static_cast<u64>(AmdGpu::NumberFormat::Srgb);
    tex.width = width - 1U;
    tex.height = height - 1U;
    tex.dst_sel_x = static_cast<u64>(AmdGpu::CompSwizzle::Blue);
    tex.dst_sel_y = static_cast<u64>(AmdGpu::CompSwizzle::Green);
    tex.dst_sel_z = static_cast<u64>(AmdGpu::CompSwizzle::Red);
    tex.dst_sel_w = static_cast<u64>(AmdGpu::CompSwizzle::Alpha);
    tex.tiling_index = static_cast<u64>(AmdGpu::TileMode::Display2DThin);
    tex.type = static_cast<u64>(AmdGpu::ImageType::Color2D);
    tex.pitch = pitch - 1U;
    return tex;
}

AmdGpu::DepthBuffer BuildDisplayDepthTarget(VAddr addr, u32 pitch, u32 aligned_height) {
    AmdGpu::DepthBuffer db{};
    db.z_info.format = AmdGpu::DepthBuffer::ZFormat::Z16;
    db.z_info.tile_mode_index = static_cast<u32>(AmdGpu::TileMode::Depth2DThin64);
    db.z_read_base = static_cast<u32>(addr >> 8);
    db.z_write_base = static_cast<u32>(addr >> 8);
    db.depth_size.pitch_tile_max = (pitch >> 3) - 1U;
    db.depth_size.height_tile_max = (aligned_height >> 3) - 1U;
    db.depth_slice.tile_max = ((pitch * aligned_height) >> 6) - 1U;
    return db;
}

void ReleaseDisplayBuffersLocked() {
    if (!g_display_state.initialized) {
        return;
    }
    if (liverpool) {
        liverpool->WaitGpuIdle();
    }
    for (u32 i = 0; i < 2; ++i) {
        ReleasePoolMemory(g_display_state.color_phys[i], g_display_state.color_addr[i],
                          g_display_state.color_size);
    }
    ReleasePoolMemory(g_display_state.depth_phys, g_display_state.depth_addr,
                      g_display_state.depth_size);
    g_display_state = DisplayBuffersState{};
}

bool EnsureDisplayBuffersLocked(u16 width, u16 height) {
    if (g_display_state.initialized && g_display_state.width == width &&
        g_display_state.height == height) {
        return true;
    }
    ReleaseDisplayBuffersLocked();

    const u32 pitch = Common::AlignUp<u32>(width, 128U);
    const u32 aligned_height = Common::AlignUp<u32>(height, 8U);
    const u64 color_size = static_cast<u64>(pitch) * aligned_height * 4ULL;
    const u64 depth_size = static_cast<u64>(pitch) * aligned_height * 2ULL;

    for (u32 i = 0; i < 2; ++i) {
        if (AllocatePoolMemory(color_size, Kernel::ORBIS_KERNEL_WC_GARLIC,
                               "SceCompositorDisplayColor", g_display_state.color_phys[i],
                               g_display_state.color_addr[i]) != ORBIS_OK) {
            for (u32 j = 0; j < i; ++j) {
                ReleasePoolMemory(g_display_state.color_phys[j], g_display_state.color_addr[j],
                                  color_size);
            }
            g_display_state = DisplayBuffersState{};
            return false;
        }
        std::memset(reinterpret_cast<void*>(g_display_state.color_addr[i]), 0, color_size);
    }

    if (AllocatePoolMemory(depth_size, Kernel::ORBIS_KERNEL_WC_GARLIC, "SceCompositorDisplayDepth",
                           g_display_state.depth_phys, g_display_state.depth_addr) != ORBIS_OK) {
        for (u32 i = 0; i < 2; ++i) {
            ReleasePoolMemory(g_display_state.color_phys[i], g_display_state.color_addr[i],
                              color_size);
        }
        g_display_state = DisplayBuffersState{};
        return false;
    }
    std::memset(reinterpret_cast<void*>(g_display_state.depth_addr), 0, depth_size);

    g_display_state.initialized = true;
    g_display_state.width = width;
    g_display_state.height = height;
    g_display_state.back_index = 0;
    g_display_state.color_size = color_size;
    g_display_state.depth_size = depth_size;
    for (u32 i = 0; i < 2; ++i) {
        g_display_state.color_targets[i] =
            BuildDisplayColorTarget(g_display_state.color_addr[i], pitch, aligned_height);
        g_display_state.color_textures[i] =
            BuildDisplayTexture(g_display_state.color_addr[i], width, height, pitch);
    }
    g_display_state.depth_target =
        BuildDisplayDepthTarget(g_display_state.depth_addr, pitch, aligned_height);
    g_display_state.flip_attr = VideoOut::BufferAttribute{
        .pixel_format = VideoOut::PixelFormat::A8R8G8B8Srgb,
        .tiling_mode = VideoOut::TilingMode::Tile,
        .aspect_ratio = 0,
        .width = width,
        .height = height,
        .pitch_in_pixel = pitch,
        .option = VideoOut::SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE,
    };
    return true;
}

bool IsInClientRange(VAddr base, u64 pool_size, VAddr addr, u64 size) {
    return pool_size >= size && addr >= base && (addr - base) <= (pool_size - size);
}

bool IsInClientPools(const ClientState& client, VAddr addr, u64 size) {
    return IsInClientRange(client.system_addr, client.system_size, addr, size) ||
           IsInClientRange(client.video_addr, client.video_size, addr, size);
}

AmdGpu::Image ResolvePatchTexture(u32 id) {
    const u16 low_id = static_cast<u16>(id);
    if (low_id == 0x81) {
        return g_display_state.color_textures[g_display_state.back_index];
    }
    if (low_id == 0x82) {
        return g_display_state.color_textures[g_display_state.back_index ^ 1U];
    }
    if (low_id == 0x80) {
        return AmdGpu::Image::Null(false);
    }
    std::scoped_lock lk{g_state_mutex};
    if (const auto* target_client = FindClientLocked(static_cast<s32>(low_id));
        target_client != nullptr && target_client->active_canvas.has_value()) {
        return *target_client->active_canvas;
    }
    return AmdGpu::Image::Null(false);
}

} // namespace

s32 PS4_SYSV_ABI sceCompositorInitWithProcessOrder(u32 system_size, u32 video_size, u32 unk,
                                                   u32 process_order) {
    if (static_cast<u8>(process_order) > 3) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    if (system_size > MAX_POOL_ALLOC_SIZE || video_size > MAX_POOL_ALLOC_SIZE ||
        unk > MAX_POOL_ALLOC_SIZE) {
        return ORBIS_COMPOSITE_ERROR_OUT_OF_MEMORY;
    }

    const s32 pid = CurrentPid();
    {
        std::scoped_lock lk{g_state_mutex};
        if (FindClientLocked(pid) != nullptr) {
            return ORBIS_COMPOSITE_ERROR_ALREADY_INITIALIZED;
        }
    }

    auto state = std::make_unique<ClientState>();
    state->pid = pid;
    state->process_order = process_order;
    state->system_size = system_size;
    state->video_size = static_cast<u64>(video_size) + unk;

    if (state->system_size > 0) {
        const s32 ret =
            AllocatePoolMemory(state->system_size, Kernel::ORBIS_KERNEL_WB_ONION,
                               "SceCompositorSystem", state->system_phys, state->system_addr);
        if (ret != ORBIS_OK) {
            return ret;
        }
    }

    if (state->video_size > 0) {
        const s32 ret =
            AllocatePoolMemory(state->video_size, Kernel::ORBIS_KERNEL_WC_GARLIC,
                               "SceCompositorVideo", state->video_phys, state->video_addr);
        if (ret != ORBIS_OK) {
            ReleasePoolMemory(state->system_phys, state->system_addr, state->system_size);
            return ret;
        }
    }

    VideoOut::EnsureCompositorPortOpen();

    const VAddr sys_addr = state->system_addr;
    const VAddr vid_addr = state->video_addr;
    const u64 vid_size = state->video_size;
    {
        std::scoped_lock lk{g_state_mutex};
        if (FindClientLocked(pid) != nullptr) {
            ReleasePoolMemory(state->video_phys, state->video_addr, state->video_size);
            ReleasePoolMemory(state->system_phys, state->system_addr, state->system_size);
            return ORBIS_COMPOSITE_ERROR_ALREADY_INITIALIZED;
        }
        g_clients.emplace(pid, std::move(state));
    }

    LOG_INFO(Lib_VideoOut,
             "sceCompositorInitWithProcessOrder pid={}, sys={:#x} ({:#x}), vid={:#x} ({:#x}), "
             "order={}",
             pid, system_size, sys_addr, vid_size, vid_addr, process_order);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorInit(u32 system_size, u32 video_size, u32 unk) {
    return sceCompositorInitWithProcessOrder(system_size, video_size, unk, 0);
}

s32 PS4_SYSV_ABI sceCompositorQuit() {
    std::unique_ptr<ClientState> removed;
    {
        std::scoped_lock lk{g_state_mutex};
        const auto it = g_clients.find(CurrentPid());
        if (it == g_clients.end()) {
            return ORBIS_OK;
        }
        removed = std::move(it->second);
        g_clients.erase(it);
    }

    ReleasePoolMemory(removed->video_phys, removed->video_addr, removed->video_size);
    ReleasePoolMemory(removed->system_phys, removed->system_addr, removed->system_size);
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceCompositorLockCommandBuffer() {
    if (auto* client = FindCurrentClient()) {
        client->cmd_mutex.lock();
    }
}

void PS4_SYSV_ABI sceCompositorReleaseCommandBuffer() {
    if (auto* client = FindCurrentClient()) {
        client->cmd_mutex.unlock();
    }
}

VAddr PS4_SYSV_ABI sceCompositorGetSystemAddress() {
    const auto* client = FindCurrentClient();
    return client ? client->system_addr : 0;
}

u64 PS4_SYSV_ABI sceCompositorGetSystemSize() {
    const auto* client = FindCurrentClient();
    return client ? client->system_size : 0;
}

VAddr PS4_SYSV_ABI sceCompositorGetVideoAddress() {
    const auto* client = FindCurrentClient();
    return client ? client->video_addr : 0;
}

u64 PS4_SYSV_ABI sceCompositorGetVideoSize() {
    const auto* client = FindCurrentClient();
    return client ? client->video_size : 0;
}

s32 PS4_SYSV_ABI sceCompositorMapAnotherProcess(u16 pid) {
    std::scoped_lock lk{g_state_mutex};
    const auto* target = FindClientLocked(static_cast<s32>(pid));
    if (!target) {
        return ORBIS_COMPOSITE_ERROR_OUT_OF_MEMORY;
    }
    return ORBIS_OK;
}

VAddr PS4_SYSV_ABI sceCompositorGetAnotherProcessSystemAddress(u16 pid) {
    std::scoped_lock lk{g_state_mutex};
    const auto* target = FindClientLocked(static_cast<s32>(pid));
    return target ? target->system_addr : 0;
}

u64 PS4_SYSV_ABI sceCompositorGetAnotherProcessSystemSize(u16 pid) {
    std::scoped_lock lk{g_state_mutex};
    const auto* target = FindClientLocked(static_cast<s32>(pid));
    return target ? target->system_size : 0;
}

VAddr PS4_SYSV_ABI sceCompositorGetAnotherProcessVideoAddress(u16 pid) {
    std::scoped_lock lk{g_state_mutex};
    const auto* target = FindClientLocked(static_cast<s32>(pid));
    return target ? target->video_addr : 0;
}

u64 PS4_SYSV_ABI sceCompositorGetAnotherProcessVideoSize(u16 pid) {
    std::scoped_lock lk{g_state_mutex};
    const auto* target = FindClientLocked(static_cast<s32>(pid));
    return target ? target->video_size : 0;
}

s32 PS4_SYSV_ABI sceCompositorAllocateIndex() {
    std::scoped_lock lk{g_state_mutex};
    for (u32 i = 0; i < MAX_COMPOSITOR_INDICES; ++i) {
        const u32 bit = 1u << i;
        if ((g_allocated_indices_mask & bit) == 0) {
            g_allocated_indices_mask |= bit;
            return static_cast<s32>(i);
        }
    }
    return -1;
}

void PS4_SYSV_ABI sceCompositorReleaseIndex(u32 index) {
    if (index >= MAX_COMPOSITOR_INDICES) {
        return;
    }
    std::scoped_lock lk{g_state_mutex};
    g_allocated_indices_mask &= ~(1u << index);
}

s32 PS4_SYSV_ABI sceCompositorMakeCanvasHandle(u16 client_id, u16 index, u32* handle_out) {
    if (handle_out == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    *handle_out = (static_cast<u32>(index) << 16) | client_id;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorGetCanvasHandle(u8 index, u32* handle_out) {
    const auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (handle_out == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    // Encode client pid in the lower 16 bits and canvas index in the upper 16 bits.
    *handle_out = (static_cast<u32>(index) << 16) | static_cast<u16>(client->pid);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetGnmContextCommand(const u32* dcb_addr, u32 dcb_size_bytes,
                                                   const u32* ccb_addr, u32 ccb_size_bytes) {
    auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (dcb_addr == nullptr || dcb_size_bytes == 0) {
        return ORBIS_OK;
    }
    client->pending_cmds.push_back(QueuedGnmContext{
        .dcb_addr = dcb_addr,
        .dcb_size_bytes = dcb_size_bytes,
        .ccb_addr = ccb_addr,
        .ccb_size_bytes = ccb_size_bytes,
    });
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetSeparateContextCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetCompositeCanvasCommandInC(u8 index, const void* canvas_info) {
    auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (index > 7 || canvas_info == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }

    AmdGpu::Image canvas{};
    std::memcpy(&canvas, canvas_info, sizeof(AmdGpu::Image));
    if (canvas.Address() != 0) {
        client->active_canvas = canvas;
        client->canvas_updated = true;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetInvisibleCanvasCommand(u8 index) {
    if (index > 7) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetFlipCommand() {
    auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    client->flip_requested = true;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetKeepDisplayBufferCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetEndOfFrameCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetPostEventCommand(u8 event_index) {
    if (event_index >= MAX_POST_EVENTS) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorWaitPostEvent(u8 event_index) {
    if (event_index >= MAX_POST_EVENTS) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    if (liverpool) {
        liverpool->WaitGpuIdle();
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorWaitEndOfRendering() {
    if (liverpool) {
        liverpool->WaitGpuIdle();
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorWaitEvent() {
    if (liverpool) {
        liverpool->WaitGpuIdle();
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetEventCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorFlush() {
    auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }

    if (!client->pending_cmds.empty()) {
        std::vector<const u32*> dcb_addrs;
        std::vector<u32> dcb_sizes;
        std::vector<const u32*> ccb_addrs;
        std::vector<u32> ccb_sizes;
        dcb_addrs.reserve(client->pending_cmds.size());
        dcb_sizes.reserve(client->pending_cmds.size());
        ccb_addrs.reserve(client->pending_cmds.size());
        ccb_sizes.reserve(client->pending_cmds.size());

        bool has_ccb = false;
        for (const auto& cmd : client->pending_cmds) {
            dcb_addrs.push_back(cmd.dcb_addr);
            dcb_sizes.push_back(cmd.dcb_size_bytes);
            ccb_addrs.push_back(cmd.ccb_addr);
            ccb_sizes.push_back(cmd.ccb_size_bytes);
            if (cmd.ccb_addr != nullptr && cmd.ccb_size_bytes != 0) {
                has_ccb = true;
            }
        }
        client->pending_cmds.clear();

        GnmDriver::sceGnmSubmitCommandBuffers(
            static_cast<u32>(dcb_addrs.size()), dcb_addrs.data(), dcb_sizes.data(),
            has_ccb ? ccb_addrs.data() : nullptr, has_ccb ? ccb_sizes.data() : nullptr);
    }

    const bool should_flip = client->flip_requested || client->canvas_updated;
    client->flip_requested = false;
    client->canvas_updated = false;
    if (should_flip) {
        GnmDriver::sceGnmSubmitDone();

        if (client->active_canvas.has_value()) {
            const auto& canvas = *client->active_canvas;
            const u32 width = static_cast<u32>(canvas.width) + 1;
            const u32 height = static_cast<u32>(canvas.height) + 1;
            const u32 pitch = std::max<u32>(static_cast<u32>(canvas.pitch) + 1, width);
            VideoOut::BufferAttribute attr{};
            attr.pixel_format = CanvasPixelFormat(canvas);
            attr.tiling_mode =
                canvas.IsTiled() ? VideoOut::TilingMode::Tile : VideoOut::TilingMode::Linear;
            attr.aspect_ratio = 0;
            attr.width = width;
            attr.height = height;
            attr.pitch_in_pixel = pitch;
            attr.option = VideoOut::SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE;
            VideoOut::SubmitCompositorFlip(canvas.Address(), attr, ++g_flip_arg);
        } else if (client->display_patched) {
            VAddr flip_addr = 0;
            VideoOut::BufferAttribute flip_attr{};
            {
                std::scoped_lock lk{g_display_mutex};
                if (g_display_state.initialized) {
                    const u32 idx = g_display_state.back_index;
                    flip_addr = g_display_state.color_addr[idx];
                    flip_attr = g_display_state.flip_attr;
                    g_display_state.back_index = idx ^ 1U;
                }
            }
            if (flip_addr != 0) {
                VideoOut::SubmitCompositorFlip(flip_addr, flip_attr, ++g_flip_arg);
            }
        }
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorFlushWithRepeat() {
    return sceCompositorFlush();
}

s32 PS4_SYSV_ABI sceCompositorSetPatchCommand(const void* patch_addr, u16 count) {
    auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (count == 0) {
        return ORBIS_OK;
    }
    if (patch_addr == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }

    const u64 patches_bytes = static_cast<u64>(count) * sizeof(PatchRecord);
    if (!IsInClientPools(*client, reinterpret_cast<VAddr>(patch_addr), patches_bytes)) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }

    u16 rt_width = 0;
    u16 rt_height = 0;
    {
        std::scoped_lock lk{g_state_mutex};
        rt_width = g_rt_width;
        rt_height = g_rt_height;
    }

    std::scoped_lock cmd_lk{client->cmd_mutex};
    std::scoped_lock disp_lk{g_display_mutex};
    if (!EnsureDisplayBuffersLocked(rt_width, rt_height)) {
        return ORBIS_COMPOSITE_ERROR_OUT_OF_MEMORY;
    }

    const auto* records = static_cast<const PatchRecord*>(patch_addr);
    const auto& rt = g_display_state.color_targets[g_display_state.back_index];
    const auto& db = g_display_state.depth_target;

    for (u16 i = 0; i < count; ++i) {
        const auto& rec = records[i];
        const VAddr base =
            (static_cast<s8>(rec.type) < 0) ? client->video_addr : client->system_addr;
        if (base == 0) {
            continue;
        }
        const VAddr target = base + rec.offset;
        if (!IsInClientPools(*client, target, sizeof(u32))) {
            continue;
        }

        switch (rec.type) {
        case 0x00: {
            if (!IsInClientPools(*client, target, 15 * sizeof(u32))) {
                break;
            }
            const u32 slot = rec.value & 7U;
            auto* cmd = reinterpret_cast<u32*>(target);
            cmd[0] = 0xc00b6900U;
            cmd[1] = 0x318U + slot * 0xfU;
            std::memcpy(&cmd[2], &rt, 11 * sizeof(u32));
            cmd[13] = 0xc0001000U;
            cmd[14] = rt.pad0;
            client->display_patched = true;
            break;
        }
        case 0x01: {
            if (!IsInClientPools(*client, target, sizeof(AmdGpu::Image))) {
                break;
            }
            const auto tex = ResolvePatchTexture(rec.id);
            std::memcpy(reinterpret_cast<void*>(target), &tex, sizeof(tex));
            break;
        }
        case 0x02: {
            if (!IsInClientPools(*client, target, 10 * sizeof(u32))) {
                break;
            }
            const auto tex = ResolvePatchTexture(rec.id);
            auto* cmd = reinterpret_cast<u32*>(target);
            cmd[0] = 0xc0001000U;
            cmd[1] = 0x68750005U;
            cmd[2] = 0xc0087600U;
            cmd[3] = 0x0cU + (rec.value & 0xffU);
            std::memcpy(&cmd[4], &tex, sizeof(tex));
            break;
        }
        case 0x03:
            break;
        case 0x04: {
            if (!IsInClientPools(*client, target, 24 * sizeof(u32))) {
                break;
            }
            auto* cmd = reinterpret_cast<u32*>(target);
            cmd[0] = 0xc0086900U;
            cmd[1] = 0x10U;
            std::memcpy(&cmd[2], &db, 8 * sizeof(u32));
            cmd[10] = 0xc0016900U;
            cmd[11] = 0x0fU;
            cmd[12] = 0;
            cmd[13] = 0xc0016900U;
            cmd[14] = 0x02U;
            cmd[15] = 0;
            cmd[16] = 0xc0016900U;
            cmd[17] = 0x05U;
            cmd[18] = 0;
            cmd[19] = 0xc0016900U;
            cmd[20] = 0x2afU;
            cmd[21] = 0;
            cmd[22] = 0xc0001000U;
            cmd[23] = 0;
            break;
        }
        case 0x08: {
            if (!IsInClientPools(*client, target, 3 * sizeof(u32))) {
                break;
            }
            const u64 patched = (static_cast<u64>(rt.base_address) << 8) + rec.value;
            *reinterpret_cast<u32*>(target + 8) = static_cast<u32>(patched >> 8);
            client->display_patched = true;
            break;
        }
        case 0x0a:
        case 0x8a: {
            if (!IsInClientPools(*client, target, 2 * sizeof(u32))) {
                break;
            }
            const u64 patched = (static_cast<u64>(rt.base_address) << 8) + rec.value;
            auto* dst = reinterpret_cast<u32*>(target);
            dst[0] = static_cast<u32>(patched >> 8);
            dst[1] &= ~0x3fU;
            client->display_patched = true;
            break;
        }
        case 0x0b:
        case 0x8b: {
            if (!IsInClientPools(*client, target, 2 * sizeof(u32))) {
                break;
            }
            const u64 patched = (static_cast<u64>(rt.base_address) << 8) + rec.value;
            auto* dst = reinterpret_cast<u32*>(target);
            dst[0] = static_cast<u32>(patched & 0xffffffffU);
            dst[1] = (dst[1] & 0xfffff000U) | static_cast<u32>((patched >> 32) & 0xfffU);
            client->display_patched = true;
            break;
        }
        default:
            LOG_WARNING(Lib_VideoOut, "Unknown compositor patch type {:#x}", rec.type);
            break;
        }
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetResolutionCommand(u32 mode) {
    std::scoped_lock lk{g_state_mutex};
    if (mode == 1) {
        g_rt_width = 3840;
        g_rt_height = 2160;
    } else {
        g_rt_width = 1920;
        g_rt_height = 1080;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetVideoOutMode(u32 /*mode*/) {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetGameSufaceControlCommand(u16 x, u16 y, u16 /*w*/, u16 /*h*/) {
    if (x > 0x140 || y > 0xb4) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetZoomCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorResetZoomCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetDebugPositionCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetCursorImageAddress(u8 index, const void* /*addr*/) {
    if (index > 1) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetMemoryCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetRepeatCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetLocalStallCommand() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorReleaseLocalStall() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorReserveCommandBuffer() {
    return ORBIS_OK;
}

u32 PS4_SYSV_ABI sceCompositorGetRemainedCommandNum() {
    return 255;
}

s32 PS4_SYSV_ABI sceCompositorGetRenderTargetResolution(u16* width, u16* height) {
    if (width == nullptr || height == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    std::scoped_lock lk{g_state_mutex};
    *width = g_rt_width;
    *height = g_rt_height;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorIsReady4K() {
    return 0;
}

s32 PS4_SYSV_ABI sceCompositorCheckCrash(u8 /*index*/) {
    return 0;
}

s32 PS4_SYSV_ABI sceCompositorSystemConfig(u32 value, u32 mask) {
    std::scoped_lock lk{g_state_mutex};
    g_system_config = (g_system_config & ~mask) | (value & mask);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorSetSystemConfigWithMask(u32 mask, u32 value) {
    std::scoped_lock lk{g_state_mutex};
    g_system_config = (g_system_config & ~mask) | (value & mask);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorGetClientList(s32* pids_out, s32 max_count) {
    if (max_count < 16 || pids_out == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    std::scoped_lock lk{g_state_mutex};
    s32 count = 0;
    for (const auto& [pid, _] : g_clients) {
        if (count >= 16 || count >= max_count) {
            break;
        }
        pids_out[count++] = pid;
    }
    return count;
}

s32 PS4_SYSV_ABI sceCompositorGetDmemOffset() {
    return 0;
}

VAddr PS4_SYSV_ABI sceCompositorGetDummyAddress() {
    return DUMMY_MEM_BASE;
}

u64 PS4_SYSV_ABI sceCompositorGetDummySize() {
    return DUMMY_MEM_SIZE;
}

s32 PS4_SYSV_ABI sceCompositorCommandGpuPerfBegin() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorCommandGpuPerfEnd() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompsoitorGetRenderingTime(u32* out_time) {
    const auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (out_time == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    *out_time = client->rendering_time;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompsoitorGetProcessRenderingTime(u32* out_time) {
    const auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (out_time == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    *out_time = client->process_rendering_time;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompsoitorGetGpuClock(u64* out_clock) {
    const auto* client = FindCurrentClient();
    if (!client) {
        return ORBIS_COMPOSITE_ERROR_NOT_CONNECTED;
    }
    if (out_clock == nullptr) {
        return ORBIS_COMPOSITE_ERROR_INVALID_ARG;
    }
    *out_clock = client->gpu_clock;
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceCompositorInsertThreadTraceMarker() {}

s32 PS4_SYSV_ABI sceCompositorIsDebugCaptureEnabled() {
    return 0;
}

s32 PS4_SYSV_ABI sceCompositorSetMorpheusState() {
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceCompositorHandleProcessEvents() {
    return ORBIS_OK;
}

u64 PS4_SYSV_ABI sceCompositorGetSystemReserveAddress() {
    return 0;
}

u64 PS4_SYSV_ABI sceCompositorGetSystemReserveSize() {
    return Kernel::sceKernelHasNeoMode() ? SHARED_MEM_NEO_SIZE : SHARED_MEM_DEFAULT_SIZE;
}

void PS4_SYSV_ABI sceCompositorFlushSystemReserve() {}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("IUlpGnuoR1c", "libSceComposite", 1, "libSceComposite",
                 sceCompositorInitWithProcessOrder);
    LIB_FUNCTION("xIkcEpdMxrw", "libSceComposite", 1, "libSceComposite", sceCompositorInit);
    LIB_FUNCTION("y5IJdPxdBrE", "libSceComposite", 1, "libSceComposite", sceCompositorQuit);
    LIB_FUNCTION("GgOrwi+9vcA", "libSceComposite", 1, "libSceComposite",
                 sceCompositorLockCommandBuffer);
    LIB_FUNCTION("1OXbuWLRxqI", "libSceComposite", 1, "libSceComposite",
                 sceCompositorReleaseCommandBuffer);
    LIB_FUNCTION("T6CVkdCDO7o", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetSystemAddress);
    LIB_FUNCTION("N6ID0KNnzY8", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetSystemSize);
    LIB_FUNCTION("bxt+muwit0w", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetVideoAddress);
    LIB_FUNCTION("FTQCTDU0b4g", "libSceComposite", 1, "libSceComposite", sceCompositorGetVideoSize);
    LIB_FUNCTION("mKEAx7QnPeg", "libSceComposite", 1, "libSceComposite",
                 sceCompositorMapAnotherProcess);
    LIB_FUNCTION("ayhAQXdGNqU", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetAnotherProcessSystemAddress);
    LIB_FUNCTION("8bAq9t5kF9k", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetAnotherProcessSystemSize);
    LIB_FUNCTION("s-6xbR71jQI", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetAnotherProcessVideoAddress);
    LIB_FUNCTION("gbjddWAc6-o", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetAnotherProcessVideoSize);
    LIB_FUNCTION("G4Q8KNkb5XE", "libSceComposite", 1, "libSceComposite",
                 sceCompositorAllocateIndex);
    LIB_FUNCTION("ZwsBB3s8qMk", "libSceComposite", 1, "libSceComposite", sceCompositorReleaseIndex);
    LIB_FUNCTION("N7PrM+lPMW0", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetCanvasHandle);
    LIB_FUNCTION("4PTzGjEmkXI", "libSceComposite", 1, "libSceComposite",
                 sceCompositorMakeCanvasHandle);
    LIB_FUNCTION("DhtKelVAIaA", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetGnmContextCommand);
    LIB_FUNCTION("5Z0YF3QKlhk", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetSeparateContextCommand);
    LIB_FUNCTION("gVoOE32ATg0", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetCompositeCanvasCommandInC);
    LIB_FUNCTION("9sdvKfLR+mY", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetInvisibleCanvasCommand);
    LIB_FUNCTION("1oTrw-ivVpA", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetFlipCommand);
    LIB_FUNCTION("dIA+v-Lh1+o", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetKeepDisplayBufferCommand);
    LIB_FUNCTION("m4cofzsxUWY", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetEndOfFrameCommand);
    LIB_FUNCTION("3Q85e5cS3e0", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetPostEventCommand);
    LIB_FUNCTION("deKovf3qViA", "libSceComposite", 1, "libSceComposite",
                 sceCompositorWaitPostEvent);
    LIB_FUNCTION("R00q9P3BKAc", "libSceComposite", 1, "libSceComposite",
                 sceCompositorWaitEndOfRendering);
    LIB_FUNCTION("0wFl-CwJ37Y", "libSceComposite", 1, "libSceComposite", sceCompositorWaitEvent);
    LIB_FUNCTION("5fbNa7tkGoI", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetEventCommand);
    LIB_FUNCTION("qZNF03+ghLI", "libSceComposite", 1, "libSceComposite", sceCompositorFlush);
    LIB_FUNCTION("9bnaeOBBD1Q", "libSceComposite", 1, "libSceComposite",
                 sceCompositorFlushWithRepeat);
    LIB_FUNCTION("YzI2BOoDw+I", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetPatchCommand);
    LIB_FUNCTION("eLU8pDi9KN0", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetResolutionCommand);
    LIB_FUNCTION("r0QtEP0p4Gs", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetVideoOutMode);
    LIB_FUNCTION("n2XkxixrY2k", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetGameSufaceControlCommand);
    LIB_FUNCTION("aroIog+umzo", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetZoomCommand);
    LIB_FUNCTION("1PX0NFNL1BQ", "libSceComposite", 1, "libSceComposite",
                 sceCompositorResetZoomCommand);
    LIB_FUNCTION("dHK+qu5D2HM", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetDebugPositionCommand);
    LIB_FUNCTION("OSqOny+kPrA", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetCursorImageAddress);
    LIB_FUNCTION("kn5tI0VFTVY", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetMemoryCommand);
    LIB_FUNCTION("fEQcEYs1yuU", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetRepeatCommand);
    LIB_FUNCTION("yW5gfrDFAoc", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetLocalStallCommand);
    LIB_FUNCTION("9zmcX1uKDGg", "libSceComposite", 1, "libSceComposite",
                 sceCompositorReleaseLocalStall);
    LIB_FUNCTION("7NxubT1-VV4", "libSceComposite", 1, "libSceComposite",
                 sceCompositorReserveCommandBuffer);
    LIB_FUNCTION("2xhRHbvhwfU", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetRemainedCommandNum);
    LIB_FUNCTION("twGXom56jw0", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetRenderTargetResolution);
    LIB_FUNCTION("RSEX1eS1tCI", "libSceComposite", 1, "libSceComposite", sceCompositorIsReady4K);
    LIB_FUNCTION("9M7HkbwUs-E", "libSceComposite", 1, "libSceComposite", sceCompositorCheckCrash);
    LIB_FUNCTION("WkdkfQun1gc", "libSceComposite", 1, "libSceComposite", sceCompositorSystemConfig);
    LIB_FUNCTION("dN3ooEQkn90", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetSystemConfigWithMask);
    LIB_FUNCTION("9vHGtqLkmTQ", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetClientList);
    LIB_FUNCTION("MjH7MOV6LVk", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetDmemOffset);
    LIB_FUNCTION("fcDt18r-ibY", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetDummyAddress);
    LIB_FUNCTION("F9gmz-sU-Z4", "libSceComposite", 1, "libSceComposite", sceCompositorGetDummySize);
    LIB_FUNCTION("6bz4VVSSFyg", "libSceComposite", 1, "libSceComposite",
                 sceCompositorCommandGpuPerfBegin);
    LIB_FUNCTION("fH2IStnGK4M", "libSceComposite", 1, "libSceComposite",
                 sceCompositorCommandGpuPerfEnd);
    LIB_FUNCTION("rIH7UTXfho4", "libSceComposite", 1, "libSceComposite",
                 sceCompsoitorGetRenderingTime);
    LIB_FUNCTION("EcTHemmz6n4", "libSceComposite", 1, "libSceComposite",
                 sceCompsoitorGetProcessRenderingTime);
    LIB_FUNCTION("4yWqjTZtvs4", "libSceComposite", 1, "libSceComposite", sceCompsoitorGetGpuClock);
    LIB_FUNCTION("-wIAG588mvg", "libSceComposite", 1, "libSceComposite",
                 sceCompositorInsertThreadTraceMarker);
    LIB_FUNCTION("q+Qw1ESxCj8", "libSceComposite", 1, "libSceComposite",
                 sceCompositorIsDebugCaptureEnabled);
    LIB_FUNCTION("H4EXZ9L3p2M", "libSceComposite", 1, "libSceComposite",
                 sceCompositorSetMorpheusState);
    LIB_FUNCTION("f9X0imA90fI", "libSceComposite", 1, "libSceComposite",
                 sceCompositorHandleProcessEvents);
    LIB_FUNCTION("KpuS3CIcckw", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetSystemReserveAddress);
    LIB_FUNCTION("XZzyQX4T5ts", "libSceComposite", 1, "libSceComposite",
                 sceCompositorGetSystemReserveSize);
    LIB_FUNCTION("pefLEQksx34", "libSceComposite", 1, "libSceComposite",
                 sceCompositorFlushSystemReserve);
}

} // namespace Libraries::Composite
