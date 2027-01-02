// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <functional>

#include "common/logging/log.h"
#include "common/thread.h"
#include "video_core/renderer_vulkan/vk_instance.h"
#include "video_core/renderer_vulkan/vk_occlusion.h"
#include "video_core/renderer_vulkan/vk_platform.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"

#include "video_core/host_shaders/bool64_predicate_comp.h"
#include "video_core/host_shaders/occlusion_predicate_comp.h"

namespace Vulkan {

namespace {

constexpr u32 NumQueries = 16384;
constexpr u64 WaitSliceNs = 5'000'000;
constexpr u64 ValidBit = 1ULL << 63;
constexpr u32 DumpStride = 16;
constexpr u32 ZpassIncrementDisable = 1u << 0;
constexpr u32 ZpassEnableMask = 0xFu << 8;

constexpr u32 NumJobs = 4096;
constexpr u32 NumBool64Preds = 1024;
constexpr u32 ResultsOffset = 0;
constexpr u32 JobsOffset = ResultsOffset + NumQueries * 2 * sizeof(u32);
constexpr u32 PredsOffset = JobsOffset + NumJobs * 2 * sizeof(u32);
constexpr u32 Bool64PredsOffset = PredsOffset + NumJobs * 2 * sizeof(u32);
constexpr u32 PredicateBufferSize = Bool64PredsOffset + NumBool64Preds * sizeof(u32);
constexpr u32 PredicateGroupSize = 64;

struct PredicatePushConstants {
    u32 job_count;
    u32 out_start;
    u32 num_queries;
    u32 num_preds;
    u32 jobs_base;
    u32 preds_base;
};

struct Bool64PushConstants {
    u32 src_word_offset;
    u32 dst_word_offset;
};

} // Anonymous namespace

OcclusionCounter::OcclusionCounter(const Instance& instance_, Scheduler& scheduler_,
                                   const Core::AddressSpace& address_space, u32 num_dbs_)
    : instance{instance_}, scheduler{scheduler_}, backing_pages{address_space.BackingPages()},
      num_dbs{num_dbs_}, predicate_buffer{instance_.GetDevice(), instance_.GetAllocator()} {
    if (instance.IsConditionalRenderingSupported()) {
        CreatePredicatePass();
    }
    if (!instance.IsHostQueryResetSupported()) {
        return;
    }
    const vk::Device device = instance.GetDevice();
    auto [result, query_pool] = device.createQueryPoolUnique({
        .queryType = vk::QueryType::eOcclusion,
        .queryCount = NumQueries,
    });
    if (result != vk::Result::eSuccess) {
        return;
    }
    pool = std::move(query_pool);
    query_flags = instance.IsOcclusionQueryPreciseSupported() ? vk::QueryControlFlagBits::ePrecise
                                                              : vk::QueryControlFlags{};
    device.resetQueryPool(*pool, 0, NumQueries);
    results.resize(NumQueries * 2);
    resolver = std::jthread(std::bind_front(&OcclusionCounter::ResolverThread, this));
}

OcclusionCounter::~OcclusionCounter() {
    if (resolver.joinable()) {
        resolver.request_stop();
        records_cv.notify_all();
        fence_cv.notify_all();
        resolver.join();
    }
}

void OcclusionCounter::CreatePredicatePass() {
    const vk::Device device = instance.GetDevice();
    vk::BufferCreateInfo buffer_ci = {
        .size = PredicateBufferSize,
        .usage = vk::BufferUsageFlagBits::eStorageBuffer | vk::BufferUsageFlagBits::eTransferDst |
                 vk::BufferUsageFlagBits::eConditionalRenderingEXT,
        .sharingMode = vk::SharingMode::eExclusive,
    };
    predicate_buffer.Create(buffer_ci, VideoCore::MemoryType::DeviceLocal, nullptr);
    SetObjectName(device, predicate_buffer.buffer, "Occlusion Predicates");

    const vk::DescriptorSetLayoutBinding binding = {
        .binding = 0,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .descriptorCount = 1,
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
    };
    predicate_desc_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = 1,
        .pBindings = &binding,
    }));
    const vk::PushConstantRange push_range = {
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(PredicatePushConstants),
    };
    predicate_pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*predicate_desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &push_range,
    }));
    const vk::ShaderModule module = CompileSPV(OCCLUSION_PREDICATE_COMP, device);
    predicate_pipeline = Check(device.createComputePipelineUnique(
        {}, {
                .stage =
                    {
                        .stage = vk::ShaderStageFlagBits::eCompute,
                        .module = module,
                        .pName = "main",
                    },
                .layout = *predicate_pipeline_layout,
            }));
    device.destroyShaderModule(module);

    const std::array<vk::DescriptorSetLayoutBinding, 2> bool64_bindings = {{
        {
            .binding = 0,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
        {
            .binding = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .descriptorCount = 1,
            .stageFlags = vk::ShaderStageFlagBits::eCompute,
        },
    }};
    bool64_desc_layout = Check(device.createDescriptorSetLayoutUnique({
        .flags = vk::DescriptorSetLayoutCreateFlagBits::ePushDescriptorKHR,
        .bindingCount = static_cast<u32>(bool64_bindings.size()),
        .pBindings = bool64_bindings.data(),
    }));
    const vk::PushConstantRange bool64_push_range = {
        .stageFlags = vk::ShaderStageFlagBits::eCompute,
        .offset = 0,
        .size = sizeof(Bool64PushConstants),
    };
    bool64_pipeline_layout = Check(device.createPipelineLayoutUnique({
        .setLayoutCount = 1,
        .pSetLayouts = &*bool64_desc_layout,
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &bool64_push_range,
    }));
    const vk::ShaderModule bool64_module = CompileSPV(BOOL64_PREDICATE_COMP, device);
    bool64_pipeline = Check(device.createComputePipelineUnique(
        {}, {
                .stage =
                    {
                        .stage = vk::ShaderStageFlagBits::eCompute,
                        .module = bool64_module,
                        .pName = "main",
                    },
                .layout = *bool64_pipeline_layout,
            }));
    device.destroyShaderModule(bool64_module);

    jobs.resize(NumJobs);
    job_upload.reserve(NumJobs * 2);
    predicates_enabled = true;
}

OcclusionCounter::DumpSlot& OcclusionCounter::SlotFor(VAddr address) {
    auto& slot = dump_slots[address];
    slot.address = address;
    return slot;
}

bool OcclusionCounter::Dump(VAddr address, u32 dbs, u32 stride) {
    if (!pool) {
        return false;
    }
    End();
    {
        std::scoped_lock lk{mutex};
        const u64 id = next_dump_id++;
        const u32 slot_dbs = dbs ? dbs : num_dbs;
        const u32 slot_stride = stride ? stride : DumpStride;
        pending_records.push_back({
            .address = address,
            .id = id,
            .query_end = query_write,
            .tick = 0,
            .num_dbs = slot_dbs,
            .stride = slot_stride,
        });
        u64 job_seq = ~0ULL;
        auto it = dump_slots.find(address - 8);
        if (it == dump_slots.end() && slot_stride > 8) {
            it = dump_slots.find(address - slot_stride / 2);
        }
        if (it == dump_slots.end()) {
            it = dump_slots.find(address - 16);
        }
        if (it != dump_slots.end() && it->second.query_end < query_write) {
            if (predicates_enabled) {
                const DumpSlot& begin = it->second;
                job_seq = next_job_seq++;
                jobs[job_seq % NumJobs] = {
                    .seq = job_seq,
                    .first = begin.query_end,
                    .count = static_cast<u32>(query_write - begin.query_end),
                };
            }
        }
        SlotFor(address) = {
            .address = address,
            .id = id,
            .query_end = query_write,
            .uncounted = uncounted,
            .job_seq = job_seq,
            .num_dbs = slot_dbs,
            .stride = slot_stride,
        };

        if (dump_slots.size() > 8192) {
            std::erase_if(dump_slots, [&](const auto& pair) {
                return pair.second.resolved && (id - pair.second.id > 4096);
            });
        }
    }
    return true;
}

void OcclusionCounter::OnSubmit(u64 tick) {
    {
        std::scoped_lock lk{mutex};
        if (pending_records.empty()) {
            return;
        }
        for (auto& record : pending_records) {
            record.tick = tick;
            records.push_back(record);
        }
        pending_records.clear();
    }
    records_cv.notify_one();
}

void OcclusionCounter::BeforeDraw(u32 db_count_control) {
    if (!pool) {
        return;
    }
    if (next_dump_id == 1 || (db_count_control & ZpassIncrementDisable) != 0 ||
        (db_count_control & ZpassEnableMask) == 0) {
        End();
        return;
    }
    if (active) {
        return;
    }
    if (query_write - query_read.load(std::memory_order_acquire) >= NumQueries) {
        LOG_TRACE(Render_Vulkan, "Occlusion query pool exhausted ({}/{}), skipping query",
                  NumQueries, NumQueries);
        ++uncounted;
        return;
    }
    scheduler.CommandBuffer().beginQuery(*pool, query_write % NumQueries, query_flags);
    active = true;
}

void OcclusionCounter::OnEndRendering() {
    End();
}

void OcclusionCounter::End() {
    if (!active) {
        return;
    }
    scheduler.CommandBuffer().endQuery(*pool, query_write % NumQueries);
    ++query_write;
    active = false;
}

ZpassPredicate OcclusionCounter::EvaluateZpass(VAddr address, bool draw_if_visible) {
    if (!pool) {
        return {};
    }
    bool check_guest_memory = false;
    u32 read_dbs = num_dbs;
    u32 read_stride = DumpStride;
    u32 read_end_offset = 8;
    u64 job_seq = ~0ULL;
    {
        std::scoped_lock lk{mutex};
        auto it_begin = dump_slots.find(address);
        auto it_end = dump_slots.find(address + 8);
        if (it_end == dump_slots.end() && it_begin != dump_slots.end() &&
            it_begin->second.stride > 8) {
            it_end = dump_slots.find(address + it_begin->second.stride / 2);
        }
        if (it_end == dump_slots.end()) {
            it_end = dump_slots.find(address + 16);
        }
        if (it_begin != dump_slots.end() && it_end != dump_slots.end()) {
            const DumpSlot& begin = it_begin->second;
            const DumpSlot& end = it_end->second;
            if (end.id <= begin.id || end.uncounted != begin.uncounted) {
                LOG_TRACE(Render_Vulkan,
                          "EvaluateZpass: query slot mismatch or uncounted query for addr={:#x}",
                          address);
                return {};
            }
            if (end.resolved) {
                if (!begin.resolved || end.lost != begin.lost) {
                    return {};
                }
                check_guest_memory = true;
                read_dbs = end.num_dbs;
                read_stride = end.stride;
                read_end_offset = static_cast<u32>(end.address - begin.address);
            } else {
                if (end.query_end == begin.query_end) {
                    LOG_TRACE(Render_Vulkan, "EvaluateZpass: empty query range for addr={:#x}",
                              address);
                    return {};
                }
                job_seq = end.job_seq;
            }
        } else if (it_begin != dump_slots.end() && !it_begin->second.resolved) {
            return {};
        } else {
            check_guest_memory = true;
        }
    }
    if (check_guest_memory) {
        u64 passed = 0;
        for (u32 db = 0; db < read_dbs; ++db) {
            u64* word_begin = Word(address, db, read_stride);
            u64* word_end = Word(address + read_end_offset, db, read_stride);
            if (!word_begin || !word_end) {
                return {};
            }
            const u64 begin_val = std::atomic_ref<u64>{*word_begin}.load(std::memory_order_acquire);
            const u64 end_val = std::atomic_ref<u64>{*word_end}.load(std::memory_order_acquire);
            if (!(begin_val & ValidBit) || !(end_val & ValidBit)) {
                return {};
            }
            passed += (end_val & ~ValidBit) - (begin_val & ~ValidBit);
        }
        return {passed > 0 ? ZpassPredicate::Kind::Visible : ZpassPredicate::Kind::Occluded, 0};
    }
    if (!predicates_enabled || job_seq == ~0ULL) {
        return {};
    }
    const Job& job = jobs[job_seq % NumJobs];
    if (job.seq != job_seq) {
        return {};
    }
    if (job_seq >= computed_seq) {
        ComputePredicates();
    }
    if (!job.computed) {
        return {};
    }
    const u32 word = static_cast<u32>(job_seq % NumJobs) * 2 + (draw_if_visible ? 0 : 1);
    return {ZpassPredicate::Kind::Gpu, PredsOffset + word * static_cast<u32>(sizeof(u32))};
}

u32 OcclusionCounter::PredicateBool64(vk::Buffer src_buffer, u64 src_size, u64 src_offset) {
    scheduler.EndRendering();

    const u32 slot = static_cast<u32>(next_bool64_slot++ % NumBool64Preds);
    const u32 dst_offset = Bool64PredsOffset + slot * static_cast<u32>(sizeof(u32));
    const auto cmdbuf = scheduler.CommandBuffer();

    const vk::MemoryBarrier2 to_compute = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask =
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_compute,
    });

    const u64 aligned_offset = src_offset & ~u64{0xFF};
    const u64 range = std::min<u64>(src_size - aligned_offset, 264);

    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *bool64_pipeline);
    const vk::DescriptorBufferInfo src_info = {
        .buffer = src_buffer,
        .offset = aligned_offset,
        .range = range,
    };
    const vk::DescriptorBufferInfo dst_info = {
        .buffer = predicate_buffer.buffer,
        .offset = 0,
        .range = PredicateBufferSize,
    };
    const std::array<vk::WriteDescriptorSet, 2> writes = {{
        {
            .dstSet = VK_NULL_HANDLE,
            .dstBinding = 0,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &src_info,
        },
        {
            .dstSet = VK_NULL_HANDLE,
            .dstBinding = 1,
            .dstArrayElement = 0,
            .descriptorCount = 1,
            .descriptorType = vk::DescriptorType::eStorageBuffer,
            .pBufferInfo = &dst_info,
        },
    }};
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *bool64_pipeline_layout, 0,
                                writes);

    const Bool64PushConstants push = {
        .src_word_offset = static_cast<u32>((src_offset - aligned_offset) / sizeof(u32)),
        .dst_word_offset = dst_offset / static_cast<u32>(sizeof(u32)),
    };
    cmdbuf.pushConstants(*bool64_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch(1, 1, 1);

    const vk::MemoryBarrier2 to_predicate = {
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eConditionalRenderingEXT,
        .dstAccessMask = vk::AccessFlagBits2::eConditionalRenderingReadEXT,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_predicate,
    });
    return dst_offset;
}

void OcclusionCounter::ComputePredicates() {
    const u64 start = std::max(computed_seq, next_job_seq > NumJobs ? next_job_seq - NumJobs : 0);
    const u32 job_count = static_cast<u32>(next_job_seq - start);
    computed_seq = next_job_seq;
    if (job_count == 0) {
        return;
    }

    scheduler.EndRendering();

    u64 copy_first = ~0ULL;
    for (u64 seq = start; seq < next_job_seq; ++seq) {
        copy_first = std::min(copy_first, jobs[seq % NumJobs].first);
    }
    const u64 copy_end = query_write;
    {
        std::scoped_lock lk{mutex};
        copy_first = std::max(copy_first, query_read.load(std::memory_order_acquire));
        if (copy_first < copy_end) {
            hold_begin = std::min(hold_begin, copy_first);
            hold_end = std::max(hold_end, copy_end);
            hold_tick = scheduler.CurrentTick();
        }
    }

    job_upload.clear();
    for (u64 seq = start; seq < next_job_seq; ++seq) {
        Job& job = jobs[seq % NumJobs];
        job.computed = job.first >= copy_first;
        job_upload.push_back(static_cast<u32>(job.first % NumQueries));
        job_upload.push_back(job.computed ? job.count : 0);
    }

    const vk::Buffer buffer = predicate_buffer.buffer;
    const auto cmdbuf = scheduler.CommandBuffer();
    const vk::MemoryBarrier2 to_transfer = {
        .srcStageMask = vk::PipelineStageFlagBits2::eAllCommands,
        .srcAccessMask = vk::AccessFlagBits2::eMemoryWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .dstAccessMask = vk::AccessFlagBits2::eTransferWrite,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_transfer,
    });
    for (u64 query = copy_first; query < copy_end;) {
        const u32 slot = static_cast<u32>(query % NumQueries);
        const u32 count = static_cast<u32>(std::min<u64>(copy_end - query, NumQueries - slot));
        cmdbuf.copyQueryPoolResults(
            *pool, slot, count, buffer, ResultsOffset + slot * 2 * sizeof(u32), 2 * sizeof(u32),
            vk::QueryResultFlagBits::eWithAvailability | vk::QueryResultFlagBits::eWait);
        query += count;
    }
    cmdbuf.updateBuffer(buffer, JobsOffset, job_upload.size() * sizeof(u32), job_upload.data());
    const vk::MemoryBarrier2 to_compute = {
        .srcStageMask = vk::PipelineStageFlagBits2::eTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .dstAccessMask =
            vk::AccessFlagBits2::eShaderStorageRead | vk::AccessFlagBits2::eShaderStorageWrite,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_compute,
    });

    cmdbuf.bindPipeline(vk::PipelineBindPoint::eCompute, *predicate_pipeline);
    const vk::DescriptorBufferInfo buffer_info = {
        .buffer = buffer,
        .offset = 0,
        .range = PredicateBufferSize,
    };
    const vk::WriteDescriptorSet write = {
        .dstSet = VK_NULL_HANDLE,
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = vk::DescriptorType::eStorageBuffer,
        .pBufferInfo = &buffer_info,
    };
    cmdbuf.pushDescriptorSetKHR(vk::PipelineBindPoint::eCompute, *predicate_pipeline_layout, 0,
                                write);
    const PredicatePushConstants push = {
        .job_count = job_count,
        .out_start = static_cast<u32>(start % NumJobs),
        .num_queries = NumQueries,
        .num_preds = NumJobs,
        .jobs_base = JobsOffset / sizeof(u32),
        .preds_base = PredsOffset / sizeof(u32),
    };
    cmdbuf.pushConstants(*predicate_pipeline_layout, vk::ShaderStageFlagBits::eCompute, 0,
                         sizeof(push), &push);
    cmdbuf.dispatch((job_count + PredicateGroupSize - 1) / PredicateGroupSize, 1, 1);

    const vk::MemoryBarrier2 to_predicate = {
        .srcStageMask = vk::PipelineStageFlagBits2::eComputeShader,
        .srcAccessMask = vk::AccessFlagBits2::eShaderStorageWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eConditionalRenderingEXT,
        .dstAccessMask = vk::AccessFlagBits2::eConditionalRenderingReadEXT,
    };
    cmdbuf.pipelineBarrier2({
        .memoryBarrierCount = 1,
        .pMemoryBarriers = &to_predicate,
    });
}

u64* OcclusionCounter::Word(VAddr address, u32 db, u32 stride) const {
    const VAddr word = address + db * stride;
    const auto* entry = backing_pages.find(word >> Core::AddressSpace::Traits::PAGE_BITS);
    if (!entry || !*entry) {
        return nullptr;
    }
    const VAddr offset = word & ((VAddr{1} << Core::AddressSpace::Traits::PAGE_BITS) - 1);
    return reinterpret_cast<u64*>(*entry + offset);
}

void OcclusionCounter::ResolverThread(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:OcclusionResolver");
    std::vector<Record> batch;
    while (!stoken.stop_requested()) {
        {
            std::unique_lock lk{mutex};
            if (!records_cv.wait(lk, stoken, [this] { return !records.empty(); })) {
                break;
            }
            batch.swap(records);
            is_resolving = true;
        }
        bool ok = true;
        for (const Record& record : batch) {
            if (!WaitTick(record.tick, stoken) || !Resolve(record, stoken)) {
                ok = false;
                break;
            }
        }
        batch.clear();
        {
            std::unique_lock lk{mutex};
            is_resolving = false;
        }
        fence_cv.notify_all();
        if (!ok) {
            break;
        }
    }
    {
        std::unique_lock lk{mutex};
        stopped = true;
        is_resolving = false;
    }
    fence_cv.notify_all();
}

bool OcclusionCounter::WaitTick(u64 tick, std::stop_token stoken) {
    const vk::Device device = instance.GetDevice();
    const vk::Semaphore semaphore = scheduler.GetWorkSemaphore()->Handle();
    const vk::SemaphoreWaitInfo wait_info = {
        .semaphoreCount = 1,
        .pSemaphores = &semaphore,
        .pValues = &tick,
    };
    while (device.waitSemaphores(wait_info, WaitSliceNs) == vk::Result::eTimeout) {
        if (stoken.stop_requested()) {
            return false;
        }
    }
    return true;
}

bool OcclusionCounter::Resolve(const Record& record, std::stop_token stoken) {
    const vk::Device device = instance.GetDevice();
    const u64 first = query_read.load(std::memory_order_relaxed);
    bool complete = true;
    for (u64 query = first; query < record.query_end;) {
        const u32 slot = query % NumQueries;
        const u32 count =
            static_cast<u32>(std::min<u64>(record.query_end - query, NumQueries - slot));
        const vk::Result result = device.getQueryPoolResults(
            *pool, slot, count, count * 2 * sizeof(u64), results.data(), 2 * sizeof(u64),
            vk::QueryResultFlagBits::e64 | vk::QueryResultFlagBits::eWithAvailability |
                vk::QueryResultFlagBits::eWait);
        const bool read = result == vk::Result::eSuccess || result == vk::Result::eNotReady;
        for (u32 i = 0; i < count; ++i) {
            if (read && results[2 * i + 1] != 0) {
                total += results[2 * i];
            } else {
                complete = false;
                ++lost;
            }
        }
        query += count;
    }

    if (complete) {
        for (u32 db = 0; db < record.num_dbs; ++db) {
            if (u64* word = Word(record.address, db, record.stride)) {
                std::atomic_ref<u64>{*word}.store(ValidBit | (total + db) / record.num_dbs,
                                                  std::memory_order_release);
            }
        }
    }

    {
        std::unique_lock lk{mutex};
        while (first < record.query_end && first < hold_end && record.query_end > hold_begin) {
            const u64 tick = hold_tick;
            lk.unlock();
            if (!WaitTick(tick, stoken)) {
                return false;
            }
            lk.lock();
            if (hold_tick == tick) {
                hold_begin = ~0ULL;
                hold_end = 0;
            }
        }
        for (u64 query = first; query < record.query_end;) {
            const u32 slot = query % NumQueries;
            const u32 count =
                static_cast<u32>(std::min<u64>(record.query_end - query, NumQueries - slot));
            device.resetQueryPool(*pool, slot, count);
            query += count;
        }
        query_read.store(record.query_end, std::memory_order_release);
        DumpSlot& slot = SlotFor(record.address);
        if (slot.address == record.address && slot.id == record.id) {
            slot.total = total;
            slot.lost = lost;
            slot.resolved = true;
        }
        if (complete) {
            resolved_ranges.emplace_back(record.address,
                                         static_cast<u64>(record.num_dbs) * record.stride);
            has_resolved_ranges.store(true, std::memory_order_release);
        }
    }
    return true;
}

void OcclusionCounter::TakeResolvedRanges(std::vector<std::pair<VAddr, u64>>& out) {
    if (!has_resolved_ranges.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{mutex};
    out.swap(resolved_ranges);
    has_resolved_ranges.store(false, std::memory_order_release);
}

void OcclusionCounter::OnFence() {
    if (!pool) {
        return;
    }
    End();
    {
        std::scoped_lock lk{mutex};
        if (pending_records.empty() && records.empty() && !is_resolving) {
            return;
        }
    }
    scheduler.Flush();
    // On GCN (GFX7/GFX8), EVENT_WRITE_EOP orders after all preceding ZPASS_DONE writes, so guest
    // memory must hold resolved counter values before the fence signals and allows buffer reuse.
    std::unique_lock lk{mutex};
    fence_cv.wait(lk, [this] {
        return stopped || (pending_records.empty() && records.empty() && !is_resolving);
    });
}

} // namespace Vulkan
