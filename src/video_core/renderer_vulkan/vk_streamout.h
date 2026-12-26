// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <span>
#include <utility>
#include <vector>

#include "common/types.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/buffer_cache/buffer.h"
#include "video_core/renderer_vulkan/vk_common.h"

namespace AmdGpu {
union Regs;
}

namespace VideoCore {
class BufferCache;
}

namespace Vulkan {

class Instance;
class Runtime;
class Scheduler;

struct StreamoutBinding {
    const VideoCore::Buffer* buffer{nullptr};
    u64 offset{0};
    u64 size{0};
};

class StreamoutController {
public:
    explicit StreamoutController(const Instance& instance, Scheduler& scheduler,
                                 VideoCore::BufferCache& buffer_cache, Runtime& runtime);
    ~StreamoutController();

    [[nodiscard]] bool IsSupported() const noexcept {
        return static_cast<bool>(counter_buffer.buffer);
    }

    void UpdateBufferOffset(u32 buf_idx, AmdGpu::SourceSelect source_select, u32 data_type,
                            u32 buffer_offset, VAddr src_addr, bool update_memory, VAddr dst_addr);

    std::pair<vk::Buffer, vk::DeviceSize> PrepareOpaqueCounter(VAddr opaque_counter_addr,
                                                               u32 reg_filled_size);

    void DrawOpaque(vk::CommandBuffer cmdbuf, vk::Buffer counter_buf, vk::DeviceSize counter_ofs,
                    u32 instance_count, u32 first_instance, u32 opaque_offset,
                    u32 vertex_stride) const;

    void PrepareDraw();
    void BeginDraw(vk::CommandBuffer cmdbuf, const AmdGpu::Regs& regs,
                   std::span<const StreamoutBinding> bindings, bool has_xfb_shader);
    void EndDraw(vk::CommandBuffer cmdbuf);

    void DumpStats(VAddr address, u32 stream);

private:
    void DrainQueries();

    const Instance& instance;
    Scheduler& scheduler;
    VideoCore::BufferCache& buffer_cache;
    Runtime& runtime;

    VideoCore::UniqueBuffer counter_buffer;
    vk::UniqueQueryPool query_pool;

    u64 query_write{};
    u64 query_read{};
    std::vector<u8> slot_streams;
    std::vector<u64> results;
    std::array<u64, 4> total_needed{};
    std::array<u64, 4> total_written{};

    std::array<bool, 4> counter_initialized{};

    bool tfb_active{false};
    u32 active_count{0};
    u32 active_stream_mask{0};
    std::array<vk::Buffer, 4> active_begin_counters{};
    std::array<vk::Buffer, 4> active_end_counters{};
    std::array<vk::DeviceSize, 4> active_counter_offsets{};
    std::array<StreamoutBinding, 4> active_bindings{};
    std::array<u32, 4> active_query_slots{};
};

} // namespace Vulkan
