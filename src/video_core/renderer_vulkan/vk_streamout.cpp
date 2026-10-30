// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cstring>

#include "core/kernel/kernel.h"
#include "video_core/amdgpu/regs.h"
#include "video_core/buffer_cache/buffer_cache.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_runtime.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_streamout.h"

namespace Vulkan {

namespace {

constexpr u32 NumStreamoutQueries = 4096;
constexpr u32 NumCounterSlots = 5; // 4 streamout buffer counters + 1 opaque draw scratch slot
constexpr u64 ValidBit = 1ULL << 63;

} // namespace

StreamoutController::StreamoutController(const Instance& instance_, Scheduler& scheduler_,
                                         VideoCore::BufferCache& buffer_cache_, Runtime& runtime_)
    : instance{instance_}, scheduler{scheduler_}, buffer_cache{buffer_cache_}, runtime{runtime_},
      counter_buffer{instance_.GetDevice(), instance_.GetAllocator()} {
    if (!instance.IsTransformFeedbackSupported()) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    vk::BufferCreateInfo buffer_ci = {
        .size = NumCounterSlots * sizeof(u32),
        .usage = vk::BufferUsageFlagBits::eTransformFeedbackCounterBufferEXT |
                 vk::BufferUsageFlagBits::eTransferSrc | vk::BufferUsageFlagBits::eTransferDst |
                 vk::BufferUsageFlagBits::eIndirectBuffer,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    counter_buffer.Create(buffer_ci, VideoCore::MemoryType::DeviceLocal, nullptr);
    SetObjectName(device, counter_buffer.buffer, "Streamout Counters");

    if (instance.IsHostQueryResetSupported()) {
        auto [result, pool] = device.createQueryPoolUnique({
            .queryType = vk::QueryType::eTransformFeedbackStreamEXT,
            .queryCount = NumStreamoutQueries,
        });
        if (result == vk::Result::eSuccess) {
            query_pool = std::move(pool);
            device.resetQueryPool(*query_pool, 0, NumStreamoutQueries);
            slot_streams.resize(NumStreamoutQueries);
            results.resize(NumStreamoutQueries * 2);
        }
    }
}

StreamoutController::~StreamoutController() = default;

void StreamoutController::UpdateBufferOffset(u32 buf_idx, AmdGpu::SourceSelect source_select,
                                             u32 data_type, u32 buffer_offset, VAddr src_addr,
                                             bool update_memory, VAddr dst_addr) {
    if (!counter_buffer.buffer || buf_idx >= 4u) {
        return;
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::DeviceSize slot_ofs = static_cast<vk::DeviceSize>(buf_idx) * sizeof(u32);

    const auto emit_barrier = [&](vk::PipelineStageFlags2 src_stage, vk::AccessFlags2 src_access,
                                  vk::PipelineStageFlags2 dst_stage, vk::AccessFlags2 dst_access) {
        const vk::MemoryBarrier2 barrier = {
            .srcStageMask = src_stage,
            .srcAccessMask = src_access,
            .dstStageMask = dst_stage,
            .dstAccessMask = dst_access,
        };
        cmdbuf.pipelineBarrier2({
            .memoryBarrierCount = 1,
            .pMemoryBarriers = &barrier,
        });
    };

    if (source_select == AmdGpu::SourceSelect::BufferOffset) {
        // On GCN, data_type == 0 is dword count while data_type == 1 is byte count.
        const u32 offset_bytes = data_type ? buffer_offset : (buffer_offset << 2u);
        emit_barrier(vk::PipelineStageFlagBits2::eAllCommands,
                     vk::AccessFlagBits2::eMemoryWrite | vk::AccessFlagBits2::eMemoryRead,
                     vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
        cmdbuf.updateBuffer(counter_buffer.buffer, slot_ofs, sizeof(u32), &offset_bytes);
        counter_initialized[buf_idx] = true;
        emit_barrier(vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite,
                     vk::PipelineStageFlagBits2::eTransformFeedbackEXT |
                         vk::PipelineStageFlagBits2::eDrawIndirect,
                     vk::AccessFlagBits2::eTransformFeedbackCounterReadEXT |
                         vk::AccessFlagBits2::eTransformFeedbackCounterWriteEXT |
                         vk::AccessFlagBits2::eIndirectCommandRead);
    } else if (source_select == AmdGpu::SourceSelect::SrcAddress && src_addr != 0) {
        if (data_type != 0) {
            const auto [src_buf, src_ofs] = buffer_cache.ObtainBuffer(src_addr, sizeof(u32));
            if (src_buf) {
                emit_barrier(
                    vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                    vk::PipelineStageFlagBits2::eTransfer,
                    vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite);
                const vk::BufferCopy region = {
                    .srcOffset = src_ofs,
                    .dstOffset = slot_ofs,
                    .size = sizeof(u32),
                };
                cmdbuf.copyBuffer(src_buf->Handle(), counter_buffer.buffer, region);
                counter_initialized[buf_idx] = true;
                emit_barrier(vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferWrite,
                             vk::PipelineStageFlagBits2::eTransformFeedbackEXT |
                                 vk::PipelineStageFlagBits2::eDrawIndirect,
                             vk::AccessFlagBits2::eTransformFeedbackCounterReadEXT |
                                 vk::AccessFlagBits2::eTransformFeedbackCounterWriteEXT |
                                 vk::AccessFlagBits2::eIndirectCommandRead);
            }
        } else {
            auto* memory = Core::Memory::Instance();
            if (memory && memory->IsValidMapping(src_addr, sizeof(u32))) {
                buffer_cache.ReadMemory(src_addr, sizeof(u32), false, false, true);
                u32 dwords = 0;
                std::memcpy(&dwords, reinterpret_cast<const void*>(src_addr), sizeof(u32));
                const u32 offset_bytes = dwords << 2u;
                emit_barrier(
                    vk::PipelineStageFlagBits2::eAllCommands, vk::AccessFlagBits2::eMemoryWrite,
                    vk::PipelineStageFlagBits2::eTransfer, vk::AccessFlagBits2::eTransferWrite);
                cmdbuf.updateBuffer(counter_buffer.buffer, slot_ofs, sizeof(u32), &offset_bytes);
                counter_initialized[buf_idx] = true;
                emit_barrier(vk::PipelineStageFlagBits2::eTransfer,
                             vk::AccessFlagBits2::eTransferWrite,
                             vk::PipelineStageFlagBits2::eTransformFeedbackEXT |
                                 vk::PipelineStageFlagBits2::eDrawIndirect,
                             vk::AccessFlagBits2::eTransformFeedbackCounterReadEXT |
                                 vk::AccessFlagBits2::eTransformFeedbackCounterWriteEXT |
                                 vk::AccessFlagBits2::eIndirectCommandRead);
            }
        }
    }

    if (update_memory && dst_addr != 0) {
        const auto [dst_buf, dst_ofs] = buffer_cache.ObtainBuffer(
            dst_addr, sizeof(u32), VideoCore::ObtainBufferFlags::IsWritten);
        if (dst_buf) {
            emit_barrier(vk::PipelineStageFlagBits2::eTransformFeedbackEXT |
                             vk::PipelineStageFlagBits2::eTransfer,
                         vk::AccessFlagBits2::eTransformFeedbackCounterWriteEXT |
                             vk::AccessFlagBits2::eTransferWrite,
                         vk::PipelineStageFlagBits2::eTransfer,
                         vk::AccessFlagBits2::eTransferRead | vk::AccessFlagBits2::eTransferWrite);
            const vk::BufferCopy region = {
                .srcOffset = slot_ofs,
                .dstOffset = dst_ofs,
                .size = sizeof(u32),
            };
            cmdbuf.copyBuffer(counter_buffer.buffer, dst_buf->Handle(), region);
            runtime.AccessBuffer(dst_buf, dst_ofs, sizeof(u32),
                                 vk::PipelineStageFlagBits2::eTransfer,
                                 vk::AccessFlagBits2::eTransferWrite);
            if (data_type == 0) {
                // Convert stored byte count back to dwords for guests requesting dword granularity.
                auto* memory = Core::Memory::Instance();
                if (memory && memory->IsValidMapping(dst_addr, sizeof(u32))) {
                    buffer_cache.ReadMemory(dst_addr, sizeof(u32), false, false, true);
                    u32 bytes = 0;
                    std::memcpy(&bytes, reinterpret_cast<const void*>(dst_addr), sizeof(u32));
                    const u32 dwords = bytes >> 2u;
                    std::memcpy(reinterpret_cast<void*>(dst_addr), &dwords, sizeof(u32));
                    buffer_cache.InvalidateMemory(dst_addr, sizeof(u32));
                }
            }
        }
    }
}

std::pair<vk::Buffer, vk::DeviceSize> StreamoutController::PrepareOpaqueCounter(
    VAddr opaque_counter_addr, u32 reg_filled_size) {
    if (!counter_buffer.buffer) {
        return {VK_NULL_HANDLE, 0};
    }
    if (opaque_counter_addr != 0) {
        const auto [buf, ofs] = buffer_cache.ObtainBuffer(opaque_counter_addr, sizeof(u32));
        if (buf) {
            return {buf->Handle(), ofs};
        }
    }
    scheduler.EndRendering();
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::DeviceSize scratch_ofs = 4u * sizeof(u32);
    const vk::MemoryBarrier2 to_transfer = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryRead | vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_transfer,
    });
    cmdbuf.updateBuffer(counter_buffer.buffer, scratch_ofs, sizeof(u32), &reg_filled_size);
    const vk::MemoryBarrier2 to_indirect = {
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eDrawIndirect,
        .dstAccessMask = vk::AccessFlagBits2::eIndirectCommandRead,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_indirect,
    });
    return {counter_buffer.buffer, scratch_ofs};
}

void StreamoutController::DrawOpaque(vk::CommandBuffer cmdbuf, vk::Buffer counter_buf,
                                     vk::DeviceSize counter_ofs, u32 instance_count,
                                     u32 first_instance, u32 opaque_offset,
                                     u32 vertex_stride) const {
    if (!counter_buf || vertex_stride == 0) {
        return;
    }
    cmdbuf.drawIndirectByteCountEXT(instance_count, first_instance, counter_buf, counter_ofs,
                                    opaque_offset, vertex_stride);
}

void StreamoutController::PrepareDraw() {
    if (query_pool && query_write - query_read + 4u >= NumStreamoutQueries) {
        DrainQueries();
    }
}

void StreamoutController::BeginDraw(vk::CommandBuffer cmdbuf, const AmdGpu::Regs& regs,
                                    std::span<const StreamoutBinding> bindings,
                                    bool has_xfb_shader) {
    tfb_active = false;
    active_count = 0;
    active_stream_mask = 0;
    if (!counter_buffer.buffer || !has_xfb_shader || !regs.vgt_strmout_config.IsEnabled() ||
        bindings.empty()) {
        return;
    }

    const u32 count = static_cast<u32>(std::min<size_t>(bindings.size(), 4u));
    active_begin_counters.fill(VK_NULL_HANDLE);
    active_end_counters.fill(VK_NULL_HANDLE);
    active_counter_offsets.fill(0);
    active_bindings.fill({});
    u32 max_bound = 0;
    for (u32 i = 0; i < count; ++i) {
        if (!bindings[i].buffer || bindings[i].size == 0) {
            continue;
        }
        const vk::Buffer vk_buf = bindings[i].buffer->Handle();
        const vk::DeviceSize vk_ofs = bindings[i].offset;
        const vk::DeviceSize vk_size = bindings[i].size;
        cmdbuf.bindTransformFeedbackBuffersEXT(i, 1, &vk_buf, &vk_ofs, &vk_size);
        active_bindings[i] = bindings[i];
        active_begin_counters[i] =
            counter_initialized[i] ? counter_buffer.buffer : vk::Buffer{VK_NULL_HANDLE};
        active_end_counters[i] = counter_buffer.buffer;
        active_counter_offsets[i] = static_cast<vk::DeviceSize>(i) * sizeof(u32);
        max_bound = i + 1u;
    }
    if (max_bound == 0) {
        return;
    }

    cmdbuf.beginTransformFeedbackEXT(0, max_bound, active_begin_counters.data(),
                                     active_counter_offsets.data());
    tfb_active = true;
    active_count = max_bound;

    if (query_pool && query_write - query_read + 4u <= NumStreamoutQueries) {
        const u32 max_streams = instance.IsGeometryStreamsSupported() ? 4u : 1u;
        for (u32 s = 0; s < max_streams; ++s) {
            if ((regs.vgt_strmout_config.raw & (1u << s)) == 0) {
                continue;
            }
            const u32 slot = static_cast<u32>(query_write++ % NumStreamoutQueries);
            slot_streams[slot] = static_cast<u8>(s);
            active_query_slots[s] = slot;
            active_stream_mask |= (1u << s);
            cmdbuf.beginQueryIndexedEXT(*query_pool, slot, {}, s);
        }
    }
}

void StreamoutController::EndDraw(vk::CommandBuffer cmdbuf) {
    if (!tfb_active) {
        return;
    }
    if (query_pool) {
        for (u32 s = 0; s < 4u; ++s) {
            if (active_stream_mask & (1u << s)) {
                cmdbuf.endQueryIndexedEXT(*query_pool, active_query_slots[s], s);
            }
        }
    }
    cmdbuf.endTransformFeedbackEXT(0, active_count, active_end_counters.data(),
                                   active_counter_offsets.data());
    for (u32 i = 0; i < active_count; ++i) {
        if (!active_bindings[i].buffer) {
            continue;
        }
        counter_initialized[i] = true;
        runtime.AccessBuffer(active_bindings[i].buffer, active_bindings[i].offset,
                             active_bindings[i].size,
                             vk::PipelineStageFlagBits2::eTransformFeedbackEXT,
                             vk::AccessFlagBits2::eTransformFeedbackWriteEXT);
    }
    tfb_active = false;
    active_count = 0;
    active_stream_mask = 0;
}

void StreamoutController::DrainQueries() {
    if (!query_pool || query_read >= query_write) {
        return;
    }
    scheduler.Finish();
    const vk::Device device = instance.GetDevice();
    for (u64 q = query_read; q < query_write;) {
        const u32 slot = static_cast<u32>(q % NumStreamoutQueries);
        const u32 count =
            static_cast<u32>(std::min<u64>(query_write - q, NumStreamoutQueries - slot));
        const vk::Result res = device.getQueryPoolResults(
            *query_pool, slot, count, count * 2 * sizeof(u64), results.data(), 2 * sizeof(u64),
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWait);
        if (res == vk::Result::eSuccess) {
            for (u32 i = 0; i < count; ++i) {
                const u32 s = slot_streams[slot + i];
                // VK_QUERY_TYPE_TRANSFORM_FEEDBACK_STREAM_EXT returns {written, needed}.
                total_written[s] += results[2 * i];
                total_needed[s] += results[2 * i + 1];
            }
        }
        device.resetQueryPool(*query_pool, slot, count);
        q += count;
    }
    query_read = query_write;
}

void StreamoutController::DumpStats(VAddr address, u32 stream) {
    if (address == 0) {
        return;
    }
    auto* memory = Core::Memory::Instance();
    if (!memory || !memory->IsValidMapping(address, sizeof(u64) * 2)) {
        return;
    }
    DrainQueries();
    const u32 s = std::min(stream, 3u);
    u64* ptr = reinterpret_cast<u64*>(address);
    // GCN SAMPLE_STREAMOUTSTATS writes {PrimitiveStorageNeeded, NumPrimitivesWritten} with bit 63.
    std::atomic_ref<u64>{ptr[0]}.store(total_needed[s] | ValidBit, std::memory_order_release);
    std::atomic_ref<u64>{ptr[1]}.store(total_written[s] | ValidBit, std::memory_order_release);
}

} // namespace Vulkan
