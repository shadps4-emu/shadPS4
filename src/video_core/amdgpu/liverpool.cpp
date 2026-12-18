// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <bit>
#include <boost/preprocessor/stringize.hpp>

#include "common/assert.h"
#include "common/debug.h"
#include "common/polyfill_thread.h"
#include "common/scope_exit.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/kernel/kernel.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/videoout/driver.h"
#include "core/platform.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderdoc.h"
#include "video_core/renderer_vulkan/vk_rasterizer.h"

namespace AmdGpu {

static const char* dcb_task_name{"DCB_TASK"};
static const char* ccb_task_name{"CCB_TASK"};

#define MAX_NAMES 56
static_assert(Liverpool::NumComputeRings <= MAX_NAMES);

#define NAME_NUM(z, n, name) BOOST_PP_STRINGIZE(name) BOOST_PP_STRINGIZE(n),
#define NAME_ARRAY(name, num) {BOOST_PP_REPEAT(num, NAME_NUM, name)}

static const char* acb_task_name[] = NAME_ARRAY(ACB_TASK, MAX_NAMES);

#define YIELD(name)                                                                                \
    FIBER_EXIT;                                                                                    \
    co_yield {};                                                                                   \
    FIBER_ENTER(name);

#define YIELD_CE() YIELD(ccb_task_name)
#define YIELD_GFX() YIELD(dcb_task_name)
#define YIELD_ASC(id) YIELD(acb_task_name[id])

#define RESUME(task, name)                                                                         \
    FIBER_EXIT;                                                                                    \
    task.handle.resume();                                                                          \
    FIBER_ENTER(name);

#define RESUME_CE(task) RESUME(task, ccb_task_name)
#define RESUME_GFX(task) RESUME(task, dcb_task_name)
#define RESUME_ASC(task, id) RESUME(task, acb_task_name[id])

std::array<u8, 48_KB> Liverpool::ConstantEngine::constants_heap;

static std::span<const u32> NextPacket(std::span<const u32> span, size_t offset) {
    if (offset > span.size()) {
        LOG_ERROR(
            Lib_GnmDriver,
            ": packet length exceeds remaining submission size. Packet dword count={}, remaining "
            "submission dwords={}",
            offset, span.size());
        // Return empty subspan so check for next packet bails out
        return {};
    }

    return span.subspan(offset);
}

void Liverpool::RestorePredicatedIndexBase() {
    if (!saved_index_base) {
        return;
    }
    regs.index_base_address.base_addr_lo = saved_index_base->first;
    regs.index_base_address.base_addr_hi = saved_index_base->second;
    saved_index_base.reset();
}

Liverpool::Liverpool() : guest_markers_enabled{EmulatorSettings.IsVkGuestMarkersEnabled()} {
    num_counter_pairs = Libraries::Kernel::sceKernelIsNeoMode() ? 16 : 8;
    pipe_stat_control.num_dbs = num_counter_pairs;
    pipe_stat_control.stride = 16;
    pipe_stat_control.instance_mask = (1u << num_counter_pairs) - 1;
    process_thread = std::jthread{std::bind_front(&Liverpool::Process, this)};
}

Liverpool::~Liverpool() {
    process_thread.request_stop();
    process_thread.join();
    while (!ce_submits.empty()) {
        ce_submits.front().destroy();
        ce_submits.pop();
    }
    for (auto& queue : mapped_queues) {
        while (!queue.submits.empty()) {
            queue.submits.front().destroy();
            queue.submits.pop();
        }
    }
}

void Liverpool::ProcessCeQueue() {
    auto& queue = mapped_queues[GfxQueueId];
    Task::Handle task{};
    {
        std::scoped_lock lock{queue.m_access};
        if (ce_submits.empty()) {
            return;
        }
        task = ce_submits.front();
    }
    task.resume();
    if (task.done()) {
        task.destroy();
        std::scoped_lock lock{queue.m_access};
        ce_submits.pop();
        --num_submits;
        std::scoped_lock lock2{submit_mutex};
        submit_cv.notify_all();
    }
}

void Liverpool::ProcessCommands() {
    // Process incoming commands with high priority
    while (num_commands) {
        Common::UniqueFunction<void> callback{};
        {
            std::scoped_lock lk{submit_mutex};
            callback = std::move(command_queue.front());
            command_queue.pop();
            --num_commands;
        }
        callback();
    }
}

void Liverpool::Process(std::stop_token stoken) {
    Common::SetCurrentThreadName("shadPS4:GpuCommandProcessor");
    gpu_id = std::this_thread::get_id();
#ifdef __linux__
    gpu_tid = gettid();
#endif

    while (!stoken.stop_requested()) {
        {
            std::unique_lock lk{submit_mutex};
            Common::CondvarWait(submit_cv, lk, stoken,
                                [this] { return num_commands || num_submits || submit_done; });
        }
        if (stoken.stop_requested()) {
            break;
        }

        VideoCore::StartCapture();

        curr_qid = -1;

        while ((num_submits || num_commands) && !stoken.stop_requested()) {
            ProcessCommands();
            ProcessCeQueue();

            curr_qid = (curr_qid + 1) % num_mapped_queues;

            auto& queue = mapped_queues[curr_qid];

            Task::Handle task{};
            {
                std::scoped_lock lock{queue.m_access};
                if (queue.submits.empty()) {
                    continue;
                }
                task = queue.submits.front();
            }
            task.resume();

            if (task.done()) {
                task.destroy();

                std::scoped_lock lock{queue.m_access};
                queue.submits.pop();

                --num_submits;
                std::scoped_lock lock2{submit_mutex};
                submit_cv.notify_all();
            }
        }

        if (submit_done) {
            VideoCore::EndCapture();
            if (rasterizer) {
                rasterizer->OnSubmit();
                rasterizer->Flush();
            }
            submit_done = false;
        }

        Platform::IrqC::Instance()->Signal(Platform::InterruptId::GpuIdle);
    }
}

Liverpool::Task Liverpool::ProcessCeUpdate(std::span<const u32> ccb) {
    FIBER_ENTER(ccb_task_name);

    while (!ccb.empty()) {
        ProcessCommands();

        const auto* header = reinterpret_cast<const PM4Header*>(ccb.data());
        const u32 type = header->type;
        if (type == 2) {
            ccb = NextPacket(ccb, 1);
            continue;
        }
        if (type != 3) {
            // No other types of packets were spotted so far
            UNREACHABLE_MSG("Invalid PM4 type {}", type);
        }

        const PM4ItOpcode opcode = header->type3.opcode;
        // Read the size before running the packet: once it signals the guest, the guest may
        // already reuse the buffer.
        const u32 count = header->type3.NumWords();
        const u32 packet_words = count + 1;
        const auto* it_body = reinterpret_cast<const u32*>(header) + 1;
        switch (opcode) {
        case PM4ItOpcode::Nop: {
            // const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
            break;
        }
        case PM4ItOpcode::WriteConstRam: {
            const auto* write_const = reinterpret_cast<const PM4WriteConstRam*>(header);
            memcpy(cblock.constants_heap.data() + write_const->Offset(), &write_const->data,
                   write_const->Size());
            break;
        }
        case PM4ItOpcode::DumpConstRam: {
            const auto* dump_const = reinterpret_cast<const PM4DumpConstRam*>(header);
            memcpy(dump_const->Address<void*>(),
                   cblock.constants_heap.data() + dump_const->Offset(), dump_const->Size());
            break;
        }
        case PM4ItOpcode::IncrementCeCounter: {
            ++cblock.ce_count;
            break;
        }
        case PM4ItOpcode::WaitOnDeCounterDiff: {
            const auto diff = it_body[0];
            while (cblock.ce_count >= cblock.de_count &&
                   (cblock.ce_count - cblock.de_count) >= diff) {
                YIELD_CE();
            }
            break;
        }
        case PM4ItOpcode::IndirectBufferConst: {
            const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
            if (indirect_buffer->chain.Value() == 1) {
                LOG_TRACE(Render, "CE IndirectBufferConst chained to {:p}, size={}",
                          static_cast<const void*>(indirect_buffer->Address<const u32>()),
                          indirect_buffer->ib_size.Value());
                ccb = {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size.Value()};
                continue;
            }
            auto task = ProcessCeUpdate(
                {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size.Value()});
            SCOPE_EXIT {
                task.handle.destroy();
            };
            RESUME_CE(task);

            while (!task.handle.done()) {
                YIELD_CE();
                RESUME_CE(task);
            }
            break;
        }
        case PM4ItOpcode::Rewind: {
            if (!rasterizer) {
                break;
            }
            const auto* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
            while (!rewind->Valid()) {
                YIELD_CE();
            }
            break;
        }
        default:
            UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                            static_cast<u32>(opcode), count);
        }
        ccb = NextPacket(ccb, packet_words);
    }

    FIBER_EXIT;
}

void Liverpool::ExecuteCopyData(const PM4CmdCopyData* copy_data) {
    static constexpr u32 VgtStrmoutDrawOpaqueBufferFilledSize = 0xA2CB;
    const u32 copy_bytes = copy_data->count_sel.Value() ? sizeof(u64) : sizeof(u32);
    u64 value = 0;
    VAddr src_mem_addr = 0;
    bool has_value = false;

    switch (copy_data->src_sel.Value()) {
    case CopyDataSrc::MappedRegister: {
        const u32 reg = copy_data->src_addr_lo;
        if (reg < regs.reg_array.size()) {
            value = regs.reg_array[reg];
            if (copy_bytes == sizeof(u64) && reg + 1 < regs.reg_array.size()) {
                value |= u64(regs.reg_array[reg + 1]) << 32;
            }
            has_value = true;
        }
        break;
    }
    case CopyDataSrc::Immediate:
        value = copy_data->src_addr_lo | (u64(copy_data->src_addr_hi) << 32);
        has_value = true;
        break;
    case CopyDataSrc::Memory:
    case CopyDataSrc::TCL2: {
        const VAddr src_addr = copy_data->SrcAddress<VAddr>();
        src_mem_addr = src_addr;
        auto* memory = Core::Memory::Instance();
        if (src_addr && memory && memory->IsValidMapping(src_addr, copy_bytes)) {
            if (rasterizer) {
                rasterizer->ReadMemory(src_addr, copy_bytes);
            }
            std::memcpy(&value, reinterpret_cast<const void*>(src_addr), copy_bytes);
            has_value = true;
        }
        break;
    }
    default:
        LOG_WARNING(Render, "unhandled IT_COPY_DATA src_sel = {}", u32(copy_data->src_sel.Value()));
        break;
    }

    if (has_value) {
        switch (copy_data->dst_sel.Value()) {
        case CopyDataDst::MappedRegister: {
            const u32 reg = copy_data->dst_addr_lo;
            if (reg < regs.reg_array.size()) {
                regs.reg_array[reg] = static_cast<u32>(value);
                if (copy_bytes == sizeof(u64) && reg + 1 < regs.reg_array.size()) {
                    regs.reg_array[reg + 1] = static_cast<u32>(value >> 32);
                }
                if (reg == VgtStrmoutDrawOpaqueBufferFilledSize) {
                    opaque_draw_counter_addr = src_mem_addr;
                }
            }
            break;
        }
        case CopyDataDst::MemorySync:
        case CopyDataDst::MemoryAsync:
        case CopyDataDst::TCL2: {
            const VAddr dst_addr = copy_data->DstAddress<VAddr>();
            auto* memory = Core::Memory::Instance();
            if (dst_addr && memory && memory->IsValidMapping(dst_addr, copy_bytes)) {
                std::memcpy(reinterpret_cast<void*>(dst_addr), &value, copy_bytes);
                if (rasterizer) {
                    rasterizer->InvalidateMemory(dst_addr, copy_bytes);
                }
            }
            break;
        }
        default:
            LOG_WARNING(Render, "unhandled IT_COPY_DATA dst_sel = {}",
                        u32(copy_data->dst_sel.Value()));
            break;
        }
    }
}

Liverpool::Task Liverpool::ProcessGraphics(std::span<const u32> dcb) {
    FIBER_ENTER(dcb_task_name);

    auto base_addr = reinterpret_cast<uintptr_t>(dcb.data());
    struct PacketTrace {
        PM4ItOpcode opcode{};
        u32 count{};
        bool is_predicated{};
    };
    std::array<PacketTrace, 8> recent_packets{};
    size_t recent_packet_idx{0};

    while (!dcb.empty()) {
        ProcessCommands();

        const auto* header = reinterpret_cast<const PM4Header*>(dcb.data());
        const u32 type = header->type;

        switch (type) {
        default:
            UNREACHABLE_MSG("Wrong PM4 type {}", type);
            break;
        case 0: {
            std::string recent_str;
            const size_t total = std::min(recent_packet_idx, recent_packets.size());
            for (size_t i = 0; i < total; ++i) {
                const auto& p =
                    recent_packets[(recent_packet_idx - total + i) % recent_packets.size()];
                recent_str += fmt::format("{}(count={}, pred={}) ", magic_enum::enum_name(p.opcode),
                                          p.count, p.is_predicated);
            }
            std::string dcb_dump;
            for (size_t i = 0; i < std::min<size_t>(dcb.size(), 16); ++i) {
                dcb_dump += fmt::format("{:08x} ", dcb[i]);
            }
            LOG_CRITICAL(Render,
                         "PM4 Type 0 hit! dcb_ptr={:p}, Recent opcodes: [{}], remaining dwords: "
                         "{}, dump: [{}]",
                         static_cast<const void*>(dcb.data()), recent_str, dcb.size(), dcb_dump);
            UNREACHABLE_MSG("Unimplemented PM4 type 0, base reg: {}, size: {}",
                            header->type0.base.Value(), header->type0.NumWords());
            break;
        }
        case 2:
            // Type-2 packet are used for padding purposes
            dcb = NextPacket(dcb, 1);
            continue;
        case 3:
            const u32 count = header->type3.NumWords();
            const PM4ItOpcode opcode = header->type3.opcode;
            predication.is_packet_predicated =
                (header->type3.predicate == PM4Predicate::PredEnable);
            recent_packets[recent_packet_idx++ % recent_packets.size()] = {
                .opcode = opcode,
                .count = count,
                .is_predicated = predication.is_packet_predicated,
            };
            switch (opcode) {
            case PM4ItOpcode::Nop: {
                const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
                if (nop->header.count.Value() == 0) {
                    break;
                }

                switch (nop->data_block[0]) {
                case PM4CmdNop::PayloadType::PatchedFlip: {
                    // There is no evidence that GPU CP drives flip events by parsing
                    // special NOP packets. For convenience lets assume that it does.
                    Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxFlip);
                    break;
                }
                case PM4CmdNop::PayloadType::DebugMarkerPush: {
                    if (guest_markers_enabled) {
                        const auto marker_sz = nop->header.count.Value() * 2;
                        const std::string_view label{
                            reinterpret_cast<const char*>(&nop->data_block[1]), marker_sz};
                        rasterizer->ScopeMarkerBegin(label, true);
                    }
                    break;
                }
                case PM4CmdNop::PayloadType::DebugColorMarkerPush: {
                    if (guest_markers_enabled) {
                        const auto marker_sz = nop->header.count.Value() * 2;
                        const std::string_view label{
                            reinterpret_cast<const char*>(&nop->data_block[1]), marker_sz};
                        const u32 color = *reinterpret_cast<const u32*>(
                            reinterpret_cast<const u8*>(&nop->data_block[1]) + marker_sz);
                        rasterizer->ScopedMarkerInsertColor(label, color, true);
                    }
                    break;
                }
                case PM4CmdNop::PayloadType::DebugMarkerPop: {
                    if (guest_markers_enabled) {
                        rasterizer->ScopeMarkerEnd(true);
                    }
                    break;
                }
                default:
                    break;
                }
                break;
            }
            case PM4ItOpcode::ContextControl: {
                break;
            }
            case PM4ItOpcode::ClearState: {
                regs.SetDefaults();
                predication = {};
                break;
            }
            case PM4ItOpcode::SetConfigReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto reg_addr = Regs::ConfigRegWordOffset + set_data->reg_offset;
                const auto* payload = reinterpret_cast<const u32*>(header + 2);
                std::memcpy(&regs.reg_array[reg_addr], payload, (count - 1) * sizeof(u32));
                break;
            }
            case PM4ItOpcode::SetContextReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto reg_addr = Regs::ContextRegWordOffset + set_data->reg_offset;
                const auto* payload = reinterpret_cast<const u32*>(header + 2);

                std::memcpy(&regs.reg_array[reg_addr], payload, (count - 1) * sizeof(u32));

                // In the case of HW, render target memory has alignment as color block operates on
                // tiles. There is no information of actual resource extents stored in CB context
                // regs, so any deduction of it from slices/pitch will lead to a larger surface
                // created. The same applies to the depth targets. Fortunately, the guest always
                // sends a trailing NOP packet right after the context regs setup, so we can use the
                // heuristic below and extract the hint to determine actual resource dims.

                switch (reg_addr) {
                case ContextRegs::CbColor0Base:
                case ContextRegs::CbColor1Base:
                case ContextRegs::CbColor2Base:
                case ContextRegs::CbColor3Base:
                case ContextRegs::CbColor4Base:
                case ContextRegs::CbColor5Base:
                case ContextRegs::CbColor6Base:
                case ContextRegs::CbColor7Base: {
                    const auto col_buf_id = (reg_addr - ContextRegs::CbColor0Base) /
                                            (ContextRegs::CbColor1Base - ContextRegs::CbColor0Base);
                    ASSERT(col_buf_id < NUM_COLOR_BUFFERS);

                    const auto nop_offset = count - 1;
                    if (nop_offset == 0x0e || nop_offset == 0x0d || nop_offset == 0x0b) {
                        ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                                   "NOP hint is missing in CB setup sequence");
                        last_cb_extent[col_buf_id].raw = payload[nop_offset + 1];
                    } else {
                        last_cb_extent[col_buf_id].raw = 0;
                    }
                    break;
                }
                case ContextRegs::CbColor0Cmask:
                case ContextRegs::CbColor1Cmask:
                case ContextRegs::CbColor2Cmask:
                case ContextRegs::CbColor3Cmask:
                case ContextRegs::CbColor4Cmask:
                case ContextRegs::CbColor5Cmask:
                case ContextRegs::CbColor6Cmask:
                case ContextRegs::CbColor7Cmask: {
                    const auto col_buf_id =
                        (reg_addr - ContextRegs::CbColor0Cmask) /
                        (ContextRegs::CbColor1Cmask - ContextRegs::CbColor0Cmask);
                    ASSERT(col_buf_id < NUM_COLOR_BUFFERS);

                    const auto nop_offset = count - 1;
                    if (nop_offset == 0x04) {
                        ASSERT_MSG(payload[nop_offset] == 0xc0001000,
                                   "NOP hint is missing in CB setup sequence");
                        last_cb_extent[col_buf_id].raw = payload[nop_offset + 1];
                    }
                    break;
                }
                case ContextRegs::DbZInfo: {
                    if (count - 1 == 8) {
                        ASSERT_MSG(payload[20] == 0xc0001000,
                                   "NOP hint is missing in DB setup sequence");
                        last_db_extent.raw = payload[21];
                    } else {
                        last_db_extent.raw = 0;
                    }
                    break;
                }
                default:
                    if (reg_addr <= 0xA2CB && reg_addr + (count - 1) > 0xA2CB) {
                        opaque_draw_counter_addr = 0;
                    }
                    break;
                }
                break;
            }
            case PM4ItOpcode::SetShReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                const auto set_size = (count - 1) * sizeof(u32);

                if (set_data->reg_offset >= 0x200 &&
                    set_data->reg_offset <= (0x200 + sizeof(ComputeProgram) / 4)) {
                    ASSERT(set_size <= sizeof(ComputeProgram));
                    auto* addr = reinterpret_cast<u32*>(&mapped_queues[GfxQueueId].cs_state) +
                                 (set_data->reg_offset - 0x200);
                    std::memcpy(addr, header + 2, set_size);
                } else {
                    std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + set_data->reg_offset],
                                header + 2, set_size);
                }
                break;
            }
            case PM4ItOpcode::SetUconfigReg: {
                const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
                std::memcpy(&regs.reg_array[Regs::UconfigRegWordOffset + set_data->reg_offset],
                            header + 2, (count - 1) * sizeof(u32));
                break;
            }
            case PM4ItOpcode::SetPredication: {
                RestorePredicatedIndexBase();
                const auto* set_pred = reinterpret_cast<const PM4CmdSetPredication*>(header);
                const bool is_continue = (set_pred->continue_bit.Value() == 1);
                if (!is_continue) {
                    predication.accumulated_result = true;
                    predication.chain.clear();
                }
                LOG_TRACE(
                    Render,
                    "IT_SET_PREDICATION pred_op = {}, draw_op = {}, hint = {}, continue = {}, "
                    "addr = {:#x}",
                    magic_enum::enum_name(set_pred->pred_op.Value()), set_pred->draw_op.Value(),
                    set_pred->hint.Value(), set_pred->continue_bit.Value(), set_pred->Address());
                switch (set_pred->pred_op.Value()) {
                case PM4CmdSetPredication::PredOp::Disable:
                    predication.enabled = false;
                    predication.op = PM4CmdSetPredication::PredOp::Disable;
                    predication.address = 0;
                    predication.inverted = false;
                    predication.hint = false;
                    predication.continue_bit = false;
                    predication.accumulated_result = true;
                    predication.chain.clear();
                    break;
                case PM4CmdSetPredication::PredOp::Zpass:
                case PM4CmdSetPredication::PredOp::Bool64:
                case PM4CmdSetPredication::PredOp::Bool32:
                case PM4CmdSetPredication::PredOp::PrimCount:
                    predication.enabled = true;
                    predication.op = set_pred->pred_op.Value();
                    predication.address = set_pred->Address();
                    predication.inverted = (set_pred->draw_op.Value() == 0);
                    predication.hint = (set_pred->hint.Value() == 1);
                    predication.continue_bit = is_continue;
                    predication.chain.push_back({
                        .op = predication.op,
                        .address = predication.address,
                        .inverted = predication.inverted,
                        .hint = predication.hint,
                    });
                    break;
                default:
                    LOG_WARNING(Render, "Unknown IT_SET_PREDICATION pred_op {} addr={:#x}",
                                static_cast<u32>(set_pred->pred_op.Value()), set_pred->Address());
                    predication.enabled = false;
                    predication.op = PM4CmdSetPredication::PredOp::Disable;
                    predication.address = 0;
                    predication.inverted = false;
                    predication.hint = false;
                    predication.continue_bit = false;
                    predication.chain.clear();
                    break;
                }
                break;
            }
            case PM4ItOpcode::IndexType: {
                const auto* index_type = reinterpret_cast<const PM4CmdDrawIndexType*>(header);
                regs.index_buffer_type.raw = index_type->raw;
                break;
            }
            case PM4ItOpcode::DrawIndex2: {
                const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndex2*>(header);
                if (predication.is_packet_predicated && predication.enabled) {
                    if (!saved_index_base) {
                        saved_index_base.emplace(
                            static_cast<u32>(regs.index_base_address.base_addr_lo),
                            static_cast<u32>(regs.index_base_address.base_addr_hi));
                    }
                } else {
                    saved_index_base.reset();
                }
                regs.max_index_size = draw_index->max_size;
                regs.index_base_address.base_addr_lo = draw_index->index_base_lo;
                regs.index_base_address.base_addr_hi = draw_index->index_base_hi;
                regs.num_indices = draw_index->index_count;
                regs.draw_initiator = draw_index->draw_initiator;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker("gfx:{}:DrawIndex2", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->Draw(true); });
                break;
            }
            case PM4ItOpcode::DrawIndexOffset2: {
                const auto* draw_index_off =
                    reinterpret_cast<const PM4CmdDrawIndexOffset2*>(header);
                regs.max_index_size = draw_index_off->max_size;
                regs.num_indices = draw_index_off->index_count;
                regs.draw_initiator = draw_index_off->draw_initiator;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexOffset2", fmt::make_format_args(cmd_address),
                    [&] { rasterizer->Draw(true, draw_index_off->index_offset); });
                break;
            }
            case PM4ItOpcode::DrawIndexAuto: {
                const auto* draw_index = reinterpret_cast<const PM4CmdDrawIndexAuto*>(header);
                regs.num_indices = draw_index->index_count;
                regs.draw_initiator = draw_index->draw_initiator;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker("gfx:{}:DrawIndexAuto", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->Draw(false); });
                break;
            }
            case PM4ItOpcode::DrawIndirect: {
                const auto* draw_indirect = reinterpret_cast<const PM4CmdDrawIndirect*>(header);
                const auto offset = draw_indirect->data_offset;
                const auto stride = sizeof(DrawIndirectArgs);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirect", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(false, indirect_args_addr, offset, stride, 1, 0,
                                                 draw_indirect->base_vtx_loc,
                                                 draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndirectCountMulti: {
                const auto* draw_indirect =
                    reinterpret_cast<const PM4CmdDrawIndirectCountMulti*>(header);
                const auto offset = draw_indirect->data_offset;
                const auto stride = sizeof(DrawIndirectArgs);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirectCountMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            false, indirect_args_addr, offset, draw_indirect->stride,
                            draw_indirect->count, draw_indirect->count_addr,
                            draw_indirect->base_vtx_loc, draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndirectMulti: {
                const auto* draw_indirect =
                    reinterpret_cast<const PM4CmdDrawIndirectMulti*>(header);
                const auto offset = draw_indirect->data_offset;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndirectMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(false, indirect_args_addr, offset,
                                                 draw_indirect->stride, draw_indirect->count, 0,
                                                 draw_indirect->base_vtx_loc,
                                                 draw_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirect: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirect*>(header);
                const auto offset = draw_index_indirect->data_offset;
                const auto stride = sizeof(DrawIndexedIndirectArgs);
                regs.max_index_size = index_buffer_num_indices;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirect", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(true, indirect_args_addr, offset, stride, 1, 0,
                                                 draw_index_indirect->base_vtx_loc,
                                                 draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirectMulti: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirectMulti*>(header);
                const auto offset = draw_index_indirect->data_offset;
                regs.max_index_size = index_buffer_num_indices;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirectMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            true, indirect_args_addr, offset, draw_index_indirect->stride,
                            draw_index_indirect->count, 0, draw_index_indirect->base_vtx_loc,
                            draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DrawIndexIndirectCountMulti: {
                const auto* draw_index_indirect =
                    reinterpret_cast<const PM4CmdDrawIndexIndirectCountMulti*>(header);
                const auto offset = draw_index_indirect->data_offset;
                regs.max_index_size = index_buffer_num_indices;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDump(base_addr, reinterpret_cast<uintptr_t>(header), regs);
                }
                if (!rasterizer) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DrawIndexIndirectCountMulti", fmt::make_format_args(cmd_address), [&] {
                        rasterizer->DrawIndirect(
                            true, indirect_args_addr, offset, draw_index_indirect->stride,
                            draw_index_indirect->count,
                            draw_index_indirect->count_indirect_enable.Value()
                                ? draw_index_indirect->count_addr
                                : 0,
                            draw_index_indirect->base_vtx_loc, draw_index_indirect->start_inst_loc);
                    });
                break;
            }
            case PM4ItOpcode::DispatchDirect: {
                const auto* dispatch_direct = reinterpret_cast<const PM4CmdDispatchDirect*>(header);
                auto& cs_program = GetCsRegs();
                cs_program.dim_x = dispatch_direct->dim_x;
                cs_program.dim_y = dispatch_direct->dim_y;
                cs_program.dim_z = dispatch_direct->dim_z;
                cs_program.dispatch_initiator = dispatch_direct->dispatch_initiator;
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                                   cs_program);
                }
                if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                    break;
                }

                const bool ordered_append_enable = (cs_program.dispatch_initiator & (1 << 3));
                if (ordered_append_enable) {
                    const bool is_per_workgroup = (cs_program.dispatch_initiator & (1 << 4));
                    ASSERT_MSG(!is_per_workgroup, "ORDERED_APPEND_MODE is per-workgroup");
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker("gfx:{}:DispatchDirect", fmt::make_format_args(cmd_address),
                                        [&] { rasterizer->DispatchDirect(); });
                break;
            }
            case PM4ItOpcode::DispatchIndirect: {
                const auto* dispatch_indirect =
                    reinterpret_cast<const PM4CmdDispatchIndirect*>(header);
                auto& cs_program = GetCsRegs();
                const auto offset = dispatch_indirect->data_offset;
                const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
                if (DebugState.DumpingCurrentReg()) {
                    DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                                   cs_program);
                }
                if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                    break;
                }
                const auto cmd_address = reinterpret_cast<const void*>(header);
                rasterizer->ScopeMarker(
                    "gfx:{}:DispatchIndirect", fmt::make_format_args(cmd_address),
                    [&] { rasterizer->DispatchIndirect(indirect_args_addr, offset, size); });
                break;
            }
            case PM4ItOpcode::NumInstances: {
                const auto* num_instances = reinterpret_cast<const PM4CmdDrawNumInstances*>(header);
                regs.num_instances.num_instances = num_instances->num_instances;
                break;
            }
            case PM4ItOpcode::IndexBase: {
                const auto* index_base = reinterpret_cast<const PM4CmdDrawIndexBase*>(header);
                saved_index_base.reset();
                regs.index_base_address.base_addr_lo = index_base->addr_lo;
                regs.index_base_address.base_addr_hi = index_base->addr_hi;
                break;
            }
            case PM4ItOpcode::IndexBufferSize: {
                const auto* index_size = reinterpret_cast<const PM4CmdDrawIndexBufferSize*>(header);
                index_buffer_num_indices = index_size->num_indices;
                break;
            }
            case PM4ItOpcode::SetBase: {
                const auto* set_base = reinterpret_cast<const PM4CmdSetBase*>(header);
                ASSERT(set_base->base_index == PM4CmdSetBase::BaseIndex::DrawIndexIndirPatchTable);
                indirect_args_addr = set_base->Address<u64>();
                break;
            }
            case PM4ItOpcode::EventWrite: {
                const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
                const auto* dwords = reinterpret_cast<const u32*>(header);
                if (event->event_type.Value() == EventType::SoVgtStreamoutFlush) {
                    // TODO: handle proper synchronization, for now signal that update is done
                    // immediately
                    regs.cp_strmout_cntl.offset_update_done = 1;
                } else if (event->event_type.Value() == EventType::PixelPipeStatControl &&
                           count >= 2) {
                    const u32 dw2 = dwords[2];
                    const u32 stride_enum = (dw2 >> 9) & 0x3;
                    static constexpr std::array<u32, 4> Strides = {4, 8, 16, 32};
                    pipe_stat_control.stride = Strides[stride_enum];
                    pipe_stat_control.instance_mask = (dw2 >> 11) & 0x1fffff;
                    pipe_stat_control.num_dbs = std::popcount(pipe_stat_control.instance_mask);
                    if (pipe_stat_control.num_dbs == 0) {
                        pipe_stat_control.num_dbs = num_counter_pairs;
                    }
                    LOG_TRACE(Render, "EventWrite: PixelPipeStatControl num_dbs = {}, stride = {}",
                              pipe_stat_control.num_dbs, pipe_stat_control.stride);
                } else if ((event->event_type.Value() == EventType::PixelPipeStatDump ||
                            event->event_type.Value() == EventType::ZpassDone ||
                            event->event_index.Value() == EventIndex::ZpassDone) &&
                           count >= 3) {
                    const VAddr addr = (u64(dwords[3]) << 32u) | u64(dwords[2]);
                    const u32 num_dbs =
                        pipe_stat_control.num_dbs ? pipe_stat_control.num_dbs : num_counter_pairs;
                    const u32 stride = pipe_stat_control.stride ? pipe_stat_control.stride : 16;
                    const u32 total_bytes = num_dbs * stride;
                    LOG_TRACE(
                        Render,
                        "EventWrite: occlusion stats dump to {:#x}, num_dbs = {}, stride = {}",
                        addr, num_dbs, stride);
                    if (rasterizer) {
                        rasterizer->InvalidateMemory(addr, total_bytes);
                        rasterizer->OcclusionDump(addr, num_dbs, stride);
                    } else {
                        static constexpr u64 OcclusionCounterValidMask = 0x8000000000000000ULL;
                        auto* memory = Core::Memory::Instance();
                        if (addr != 0 && memory && memory->IsValidMapping(addr, total_bytes)) {
                            u8* ptr = reinterpret_cast<u8*>(addr);
                            for (u32 i = 0; i < num_dbs; ++i) {
                                *reinterpret_cast<u64*>(ptr + i * stride) =
                                    pixel_counter | OcclusionCounterValidMask;
                            }
                        }
                        pixel_counter += 0x2FFFFFFULL;
                    }
                } else if (event->event_index.Value() == EventIndex::SampleStreamoutStatSx ||
                           event->event_type.Value() == EventType::SampleStreamoutStats ||
                           event->event_type.Value() == EventType::SampleStreamoutStats1 ||
                           event->event_type.Value() == EventType::SampleStreamoutStats2 ||
                           event->event_type.Value() == EventType::SampleStreamoutStats3) {
                    if (count >= 3) {
                        const VAddr addr = (u64(dwords[3]) << 32u) | u64(dwords[2]);
                        u32 stream = 0;
                        switch (event->event_type.Value()) {
                        case EventType::SampleStreamoutStats1:
                            stream = 1;
                            break;
                        case EventType::SampleStreamoutStats2:
                            stream = 2;
                            break;
                        case EventType::SampleStreamoutStats3:
                            stream = 3;
                            break;
                        default:
                            stream = 0;
                            break;
                        }
                        LOG_TRACE(Render, "EventWrite: primitive stats sample stream {} to {:#x}",
                                  stream, addr);
                        if (rasterizer) {
                            rasterizer->StreamoutDump(addr, stream);
                            rasterizer->InvalidateMemory(addr, sizeof(u64) * 2);
                        } else {
                            static constexpr u64 StreamoutCounterValidMask = 0x8000000000000000ULL;
                            auto* memory = Core::Memory::Instance();
                            if (addr != 0 && memory &&
                                memory->IsValidMapping(addr, sizeof(u64) * 2)) {
                                u64* ptr = reinterpret_cast<u64*>(addr);
                                ptr[0] = streamout_counter | StreamoutCounterValidMask;
                                ptr[1] = streamout_counter | StreamoutCounterValidMask;
                            }
                            streamout_counter += 1000ULL;
                        }
                    }
                }
                break;
            }
            case PM4ItOpcode::EventWriteEos: {
                const auto* event_eos = reinterpret_cast<const PM4CmdEventWriteEos*>(header);
                if (rasterizer) {
                    rasterizer->OnFence();
                }
                event_eos->SignalFence([](void* address, u64 data, u32 num_bytes) {
                    auto* memory = Core::Memory::Instance();
                    ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
                });
                if (event_eos->command == PM4CmdEventWriteEos::Command::GdsStore) {
                    ASSERT(event_eos->size == 1);
                    if (rasterizer) {
                        rasterizer->Finish();
                        const u32 value = rasterizer->ReadDataFromGds(event_eos->gds_index);
                        *event_eos->Address() = value;
                    }
                }
                break;
            }
            case PM4ItOpcode::EventWriteEop: {
                const auto* event_eop = reinterpret_cast<const PM4CmdEventWriteEop*>(header);
                if (rasterizer) {
                    rasterizer->OnFence();
                }
                event_eop->SignalFence(
                    [](void* address, u64 data, u32 num_bytes) {
                        auto* memory = Core::Memory::Instance();
                        ASSERT(memory->TryWriteBacking(address, &data, num_bytes));
                    },
                    [] { Platform::IrqC::Instance()->Signal(Platform::InterruptId::GfxEop); });
                break;
            }
            case PM4ItOpcode::DmaData: {
                const auto* dma_data = reinterpret_cast<const PM4DmaData*>(header);
                if (dma_data->dst_addr_lo == 0x3022C || !rasterizer) {
                    break;
                }
                ASSERT(dma_data->command.das == 0);
                if (dma_data->src_sel == DmaDataSrc::Data && dma_data->dst_sel == DmaDataDst::Gds) {
                    rasterizer->FillBuffer(dma_data->dst_addr_lo, dma_data->NumBytes(),
                                           dma_data->data, true);
                } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                            dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                           dma_data->dst_sel == DmaDataDst::Gds) {
                    rasterizer->CopyBuffer(dma_data->dst_addr_lo, dma_data->SrcAddress<VAddr>(),
                                           dma_data->NumBytes(), true, false);
                } else if (dma_data->src_sel == DmaDataSrc::Data &&
                           (dma_data->dst_sel == DmaDataDst::Memory ||
                            dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                    rasterizer->FillBuffer(dma_data->DstAddress<VAddr>(), dma_data->NumBytes(),
                                           dma_data->data, false);
                } else if (dma_data->src_sel == DmaDataSrc::Gds &&
                           (dma_data->dst_sel == DmaDataDst::Memory ||
                            dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                    rasterizer->CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->src_addr_lo,
                                           dma_data->NumBytes(), false, true);
                } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                            dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                           (dma_data->dst_sel == DmaDataDst::Memory ||
                            dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                    rasterizer->CopyBuffer(dma_data->DstAddress<VAddr>(),
                                           dma_data->SrcAddress<VAddr>(), dma_data->NumBytes(),
                                           false, false);
                } else {
                    UNREACHABLE_MSG("WriteData src_sel = {}, dst_sel = {}", u32(dma_data->src_sel),
                                    u32(dma_data->dst_sel));
                }
                break;
            }
            case PM4ItOpcode::WriteData: {
                const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(header);
                ASSERT(write_data->dst_sel.Value() == 2 || write_data->dst_sel.Value() == 5);
                const u32 data_size = (count - 3) * 4;
                u64* address = write_data->Address<u64*>();
                if (!write_data->wr_one_addr.Value()) {
                    if (rasterizer) {
                        rasterizer->OnFence();
                        rasterizer->InvalidateMemory(write_data->Address<VAddr>(), data_size);
                    }
                    std::memcpy(address, write_data->data, data_size);
                } else {
                    UNREACHABLE();
                }
                break;
            }
            case PM4ItOpcode::CopyData: {
                const auto* copy_data = reinterpret_cast<const PM4CmdCopyData*>(header);
                ExecuteCopyData(copy_data);
                break;
            }
            case PM4ItOpcode::MemSemaphore: {
                const auto* mem_semaphore = reinterpret_cast<const PM4CmdMemSemaphore*>(header);
                if (mem_semaphore->IsSignaling()) {
                    mem_semaphore->Signal();
                } else {
                    while (!mem_semaphore->Signaled()) {
                        YIELD_GFX();
                    }
                    mem_semaphore->Decrement();
                }
                break;
            }
            case PM4ItOpcode::AcquireMem: {
                // const auto* acquire_mem = reinterpret_cast<PM4CmdAcquireMem*>(header);
                break;
            }
            case PM4ItOpcode::Rewind: {
                if (!rasterizer) {
                    break;
                }
                LOG_TRACE(Render, "Rewind packet encountered");
                const PM4CmdRewind* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
                while (!rewind->Valid()) {
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::WaitRegMem: {
                const auto* wait_reg_mem = reinterpret_cast<const PM4CmdWaitRegMem*>(header);
                // ASSERT(wait_reg_mem->engine.Value() == PM4CmdWaitRegMem::Engine::Me);
                // Optimization: VO label waits are special because the emulator
                // will write to the label when presentation is finished. So if
                // there are no other submits to yield to we can sleep the thread
                // instead and allow other tasks to run.
                const u64* wait_addr = wait_reg_mem->Address<u64*>();
                if (vo_port->IsVoLabel(wait_addr) &&
                    num_submits == mapped_queues[GfxQueueId].submits.size()) {
                    vo_port->WaitVoLabel([&] { return wait_reg_mem->Test(regs.reg_array); });
                    break;
                }
                while (!wait_reg_mem->Test(regs.reg_array)) {
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::IndirectBuffer: {
                const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
                if (indirect_buffer->chain.Value() == 1) {
                    // A chained buffer replaces the current one: the CP never comes back to the
                    // rest of this buffer, which in reused segments still holds old commands.
                    LOG_TRACE(Render, "IndirectBuffer chained to {:p}, size={}",
                              static_cast<const void*>(indirect_buffer->Address<const u32>()),
                              indirect_buffer->ib_size.Value());
                    dcb = {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size.Value()};
                    base_addr = reinterpret_cast<uintptr_t>(dcb.data());
                    continue;
                }
                auto task = ProcessGraphics(
                    {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size.Value()});
                SCOPE_EXIT {
                    task.handle.destroy();
                };
                RESUME_GFX(task);

                while (!task.handle.done()) {
                    YIELD_GFX();
                    RESUME_GFX(task);
                }
                break;
            }
            case PM4ItOpcode::IncrementDeCounter: {
                ++cblock.de_count;
                break;
            }
            case PM4ItOpcode::WaitOnCeCounter: {
                while (cblock.ce_count <= cblock.de_count) {
                    YIELD_GFX();
                }
                break;
            }
            case PM4ItOpcode::PfpSyncMe: {
                break;
            }
            case PM4ItOpcode::StrmoutBufferUpdate: {
                const auto* strmout = reinterpret_cast<const PM4CmdStrmoutBufferUpdate*>(header);
                const u32 buf_idx = strmout->buffer_select.Value();
                LOG_DEBUG(Render,
                          "IT_STRMOUT_BUFFER_UPDATE buffer_select = {}, source_select = {}, "
                          "update_memory = {}",
                          buf_idx, magic_enum::enum_name(strmout->source_select.Value()),
                          strmout->update_memory.Value());
                const VAddr src_addr = strmout->source_select.Value() == SourceSelect::SrcAddress
                                           ? strmout->SrcAddress<VAddr>()
                                           : 0;
                const VAddr dst_addr =
                    strmout->update_memory.Value() ? strmout->DstAddress<VAddr>() : 0;
                if (rasterizer) {
                    rasterizer->UpdateStreamoutBuffer(
                        buf_idx, strmout->source_select.Value(), strmout->data_type.Value(),
                        strmout->buffer_offset, src_addr, strmout->update_memory.Value() != 0,
                        dst_addr);
                } else {
                    u32 offset = vgt_strmout_buffer_filled_size[buf_idx];
                    switch (strmout->source_select.Value()) {
                    case SourceSelect::BufferOffset:
                        offset = strmout->buffer_offset;
                        break;
                    case SourceSelect::VgtStrmoutBufferFilledSize:
                        offset = vgt_strmout_buffer_filled_size[buf_idx];
                        break;
                    case SourceSelect::SrcAddress: {
                        auto* memory = Core::Memory::Instance();
                        if (src_addr && memory &&
                            memory->IsValidMapping(src_addr, sizeof(offset))) {
                            std::memcpy(&offset, reinterpret_cast<const void*>(src_addr),
                                        sizeof(offset));
                        }
                        break;
                    }
                    case SourceSelect::None:
                        break;
                    }
                    if (strmout->source_select.Value() != SourceSelect::None) {
                        vgt_strmout_buffer_filled_size[buf_idx] = offset;
                        regs.vgt_strmout_buffer_filled_size[buf_idx] = offset;
                    }
                    if (dst_addr) {
                        auto* memory = Core::Memory::Instance();
                        if (memory && memory->IsValidMapping(dst_addr, sizeof(offset))) {
                            std::memcpy(reinterpret_cast<void*>(dst_addr),
                                        &vgt_strmout_buffer_filled_size[buf_idx], sizeof(offset));
                        }
                    }
                }
                regs.cp_strmout_cntl.offset_update_done = 1;
                break;
            }
            case PM4ItOpcode::GetLodStats: {
                const auto* get_lod = reinterpret_cast<const PM4CmdGetLodStats*>(header);
                HandleGetLodStats(get_lod);
                break;
            }
            case PM4ItOpcode::OcclusionQuery: {
                const auto* occ_query = reinterpret_cast<const PM4CmdOcclusionQuery*>(header);
                LOG_TRACE(Render, "IT_OCCLUSION_QUERY start={:#x} query={:#x}",
                          occ_query->StartAddress(), occ_query->QueryAddress());
                break;
            }
            case PM4ItOpcode::CondExec: {
                const auto* cond_exec = reinterpret_cast<const PM4CmdCondExec*>(header);
                if (count < 4 && cond_exec->command.Value() != 0) {
                    LOG_WARNING(Render, "IT_COND_EXEC used a reserved command {}",
                                cond_exec->command.Value());
                }
                const VAddr address = cond_exec->Address();
                bool skip = false;
                auto* memory = Core::Memory::Instance();
                if (address != 0 && memory && memory->IsValidMapping(address, sizeof(u32))) {
                    if (rasterizer) {
                        rasterizer->ReadMemory(address, sizeof(u32));
                    }
                    skip = (std::atomic_ref<u32>{
                                *const_cast<u32*>(reinterpret_cast<const u32*>(address))}
                                .load(std::memory_order_acquire) == 0);
                    LOG_TRACE(Render, "IT_COND_EXEC: addr = {:#x}, skip = {}, exec_count = {}",
                              address, skip, cond_exec->ExecCount());
                } else {
                    LOG_WARNING(Render, "IT_COND_EXEC: invalid condition address {:#x}", address);
                }
                if (skip) {
                    dcb = NextPacket(dcb, count + 1 + cond_exec->ExecCount());
                    continue;
                }
                break;
            }
            case PM4ItOpcode::PredExec: {
                const auto* pred_exec = reinterpret_cast<const PM4CmdPredExec*>(header);
                if (!predication.accumulated_result) {
                    LOG_TRACE(Render, "IT_PRED_EXEC: skipping {} dwords", pred_exec->ExecCount());
                    dcb = NextPacket(dcb, count + 1 + pred_exec->ExecCount());
                    continue;
                }
                break;
            }
            default:
                UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                                static_cast<u32>(opcode), count);
            }
            // The size read before running the packet: a flip or an EOP interrupt lets the guest
            // reuse this buffer while we are still on it, so the header may be gone by now.
            dcb = NextPacket(dcb, count + 1);
            break;
        }
    }

    FIBER_EXIT;
}

template <bool is_indirect>
Liverpool::Task Liverpool::ProcessCompute(std::span<const u32> acb, u32 vqid) {
    FIBER_ENTER(acb_task_name[vqid]);
    auto& queue = asc_queues[{vqid}];

    struct IndirectPatch {
        const PM4Header* header;
        VAddr indirect_addr;
    };
    boost::container::small_vector<IndirectPatch, 4> indirect_patches;

    auto base_addr = reinterpret_cast<VAddr>(acb.data());
    size_t acb_size = acb.size_bytes();
    while (!acb.empty()) {
        ProcessCommands();

        auto* header = reinterpret_cast<const PM4Header*>(acb.data());
        u32 next_dw_off = header->type3.NumWords() + 1;

        // If we have a buffered packet, use it.
        if (queue.tmp_dwords > 0) [[unlikely]] {
            header = reinterpret_cast<const PM4Header*>(queue.tmp_packet.data());
            next_dw_off = header->type3.NumWords() + 1 - queue.tmp_dwords;
            std::memcpy(queue.tmp_packet.data() + queue.tmp_dwords, acb.data(),
                        next_dw_off * sizeof(u32));
            queue.tmp_dwords = 0;
        }

        // If the packet is split across ring boundary, buffer until next submission
        if (next_dw_off > acb.size()) [[unlikely]] {
            std::memcpy(queue.tmp_packet.data(), acb.data(), acb.size_bytes());
            queue.tmp_dwords = acb.size();
            if constexpr (!is_indirect) {
                *queue.read_addr += acb.size();
                *queue.read_addr %= queue.ring_size_dw;
            }
            break;
        }

        if (header->type == 2) {
            // Type-2 packet are used for padding purposes
            next_dw_off = 1;
            acb = NextPacket(acb, next_dw_off);
            if constexpr (!is_indirect) {
                *queue.read_addr += next_dw_off;
                *queue.read_addr %= queue.ring_size_dw;
            }
            continue;
        }

        if (header->type != 3) {
            // No other types of packets were spotted so far
            UNREACHABLE_MSG("Invalid PM4 type {}", header->type.Value());
        }

        const u32 count = header->type3.NumWords();
        const PM4ItOpcode opcode = header->type3.opcode;
        predication.is_packet_predicated = (header->type3.predicate == PM4Predicate::PredEnable);

        const auto* it_body = reinterpret_cast<const u32*>(header) + 1;
        switch (opcode) {
        case PM4ItOpcode::Nop: {
            const auto* nop = reinterpret_cast<const PM4CmdNop*>(header);
            break;
        }
        case PM4ItOpcode::IndirectBuffer: {
            const auto* indirect_buffer = reinterpret_cast<const PM4CmdIndirectBuffer*>(header);
            if constexpr (is_indirect) {
                if (indirect_buffer->chain.Value() == 1) {
                    // As for graphics, a chained buffer replaces the current one.
                    LOG_TRACE(Render, "Compute IndirectBuffer chained to {:p}, size={}",
                              static_cast<const void*>(indirect_buffer->Address<const u32>()),
                              indirect_buffer->ib_size.Value());
                    acb = {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size.Value()};
                    base_addr = reinterpret_cast<VAddr>(acb.data());
                    acb_size = acb.size_bytes();
                    continue;
                }
            }
            auto task = ProcessCompute<true>(
                {indirect_buffer->Address<const u32>(), indirect_buffer->ib_size.Value()}, vqid);
            SCOPE_EXIT {
                task.handle.destroy();
            };
            RESUME_ASC(task, vqid);

            while (!task.handle.done()) {
                YIELD_ASC(vqid);
                RESUME_ASC(task, vqid);
            }
            break;
        }
        case PM4ItOpcode::DmaData: {
            const auto* dma_data = reinterpret_cast<const PM4DmaData*>(header);
            if (dma_data->dst_addr_lo == 0x3022C || !rasterizer) {
                break;
            }
            ASSERT(dma_data->command.das == 0);
            if (dma_data->src_sel == DmaDataSrc::Data && dma_data->dst_sel == DmaDataDst::Gds) {
                rasterizer->FillBuffer(dma_data->dst_addr_lo, dma_data->NumBytes(), dma_data->data,
                                       true);
            } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                        dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                       dma_data->dst_sel == DmaDataDst::Gds) {
                rasterizer->CopyBuffer(dma_data->dst_addr_lo, dma_data->SrcAddress<VAddr>(),
                                       dma_data->NumBytes(), true, false);
            } else if (dma_data->src_sel == DmaDataSrc::Data &&
                       (dma_data->dst_sel == DmaDataDst::Memory ||
                        dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                rasterizer->FillBuffer(dma_data->DstAddress<VAddr>(), dma_data->NumBytes(),
                                       dma_data->data, false);
            } else if (dma_data->src_sel == DmaDataSrc::Gds &&
                       (dma_data->dst_sel == DmaDataDst::Memory ||
                        dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                rasterizer->CopyBuffer(dma_data->DstAddress<VAddr>(), dma_data->src_addr_lo,
                                       dma_data->NumBytes(), false, true);
            } else if ((dma_data->src_sel == DmaDataSrc::Memory ||
                        dma_data->src_sel == DmaDataSrc::MemoryUsingL2) &&
                       (dma_data->dst_sel == DmaDataDst::Memory ||
                        dma_data->dst_sel == DmaDataDst::MemoryUsingL2)) {
                const u32 num_bytes = dma_data->NumBytes();
                const VAddr src_addr = dma_data->SrcAddress<VAddr>();
                const VAddr dst_addr = dma_data->DstAddress<VAddr>();
                const PM4Header* header =
                    reinterpret_cast<const PM4Header*>(dst_addr - sizeof(PM4Header));
                if (dst_addr >= base_addr && dst_addr < base_addr + acb_size &&
                    num_bytes == sizeof(PM4CmdDispatchIndirect::GroupDimensions) &&
                    header->type == 3 && header->type3.opcode == PM4ItOpcode::DispatchDirect) {
                    indirect_patches.emplace_back(header, src_addr);
                } else {
                    rasterizer->CopyBuffer(dst_addr, src_addr, num_bytes, false, false);
                }
            } else {
                UNREACHABLE_MSG("WriteData src_sel = {}, dst_sel = {}", u32(dma_data->src_sel),
                                u32(dma_data->dst_sel));
            }
            break;
        }
        case PM4ItOpcode::AcquireMem: {
            break;
        }
        case PM4ItOpcode::Rewind: {
            if (!rasterizer) {
                break;
            }
            LOG_TRACE(Render, "Compute Rewind packet encountered");
            const PM4CmdRewind* rewind = reinterpret_cast<const PM4CmdRewind*>(header);
            while (!rewind->Valid()) {
                YIELD_ASC(vqid);
            }
            break;
        }
        case PM4ItOpcode::SetShReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetData*>(header);
            const auto set_size = (count - 1) * sizeof(u32);

            if (set_data->reg_offset >= 0x200 &&
                set_data->reg_offset <= (0x200 + sizeof(ComputeProgram) / 4)) {
                ASSERT(set_size <= sizeof(ComputeProgram));
                auto* addr = reinterpret_cast<u32*>(&mapped_queues[vqid + 1].cs_state) +
                             (set_data->reg_offset - 0x200);
                std::memcpy(addr, header + 2, set_size);
            } else {
                std::memcpy(&regs.reg_array[Regs::ShRegWordOffset + set_data->reg_offset],
                            header + 2, set_size);
            }
            break;
        }
        case PM4ItOpcode::SetQueueReg: {
            const auto* set_data = reinterpret_cast<const PM4CmdSetQueueReg*>(header);
            LOG_WARNING(Render, "Encountered compute SetQueueReg: vqid = {}, reg_offset = {:#x}",
                        set_data->vqid.Value(), set_data->reg_offset.Value());
            break;
        }
        case PM4ItOpcode::SetPredication: {
            const auto* set_pred = reinterpret_cast<const PM4CmdSetPredication*>(header);
            const bool is_continue = (set_pred->continue_bit.Value() == 1);
            if (!is_continue) {
                predication.accumulated_result = true;
                predication.chain.clear();
            }
            LOG_TRACE(
                Render,
                "compute IT_SET_PREDICATION pred_op = {}, draw_op = {}, hint = {}, continue = "
                "{}, addr = {:#x}",
                magic_enum::enum_name(set_pred->pred_op.Value()), set_pred->draw_op.Value(),
                set_pred->hint.Value(), set_pred->continue_bit.Value(), set_pred->Address());
            switch (set_pred->pred_op.Value()) {
            case PM4CmdSetPredication::PredOp::Disable:
                predication.enabled = false;
                predication.op = PM4CmdSetPredication::PredOp::Disable;
                predication.address = 0;
                predication.inverted = false;
                predication.hint = false;
                predication.continue_bit = false;
                predication.accumulated_result = true;
                predication.chain.clear();
                break;
            case PM4CmdSetPredication::PredOp::Zpass:
            case PM4CmdSetPredication::PredOp::Bool64:
            case PM4CmdSetPredication::PredOp::Bool32:
            case PM4CmdSetPredication::PredOp::PrimCount:
                predication.enabled = true;
                predication.op = set_pred->pred_op.Value();
                predication.address = set_pred->Address();
                predication.inverted = (set_pred->draw_op.Value() == 0);
                predication.hint = (set_pred->hint.Value() == 1);
                predication.continue_bit = is_continue;
                predication.chain.push_back({
                    .op = predication.op,
                    .address = predication.address,
                    .inverted = predication.inverted,
                    .hint = predication.hint,
                });
                break;
            default:
                LOG_WARNING(Render, "Unknown compute IT_SET_PREDICATION pred_op {} addr={:#x}",
                            static_cast<u32>(set_pred->pred_op.Value()), set_pred->Address());
                predication.enabled = false;
                predication.op = PM4CmdSetPredication::PredOp::Disable;
                predication.address = 0;
                predication.inverted = false;
                predication.hint = false;
                predication.continue_bit = false;
                predication.chain.clear();
                break;
            }
            break;
        }
        case PM4ItOpcode::DispatchDirect: {
            const auto* dispatch_direct = reinterpret_cast<const PM4CmdDispatchDirect*>(header);
            if (auto it = std::ranges::find(indirect_patches, header, &IndirectPatch::header);
                it != indirect_patches.end()) {
                const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
                rasterizer->DispatchIndirect(it->indirect_addr, 0, size);
                break;
            }
            auto& cs_program = GetCsRegs();
            cs_program.dim_x = dispatch_direct->dim_x;
            cs_program.dim_y = dispatch_direct->dim_y;
            cs_program.dim_z = dispatch_direct->dim_z;
            cs_program.dispatch_initiator = dispatch_direct->dispatch_initiator;
            if (DebugState.DumpingCurrentReg()) {
                DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                               cs_program);
            }
            if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                break;
            }
            const auto cmd_address = reinterpret_cast<const void*>(header);
            rasterizer->ScopeMarker("asc[{}]:{}:DispatchDirect",
                                    fmt::make_format_args(vqid, cmd_address),
                                    [&] { rasterizer->DispatchDirect(); });
            break;
        }
        case PM4ItOpcode::DispatchIndirect: {
            const auto* dispatch_indirect =
                reinterpret_cast<const PM4CmdDispatchIndirectMec*>(header);
            auto& cs_program = GetCsRegs();
            const auto ib_address = dispatch_indirect->Address<VAddr>();
            const auto size = sizeof(PM4CmdDispatchIndirect::GroupDimensions);
            if (DebugState.DumpingCurrentReg()) {
                DebugState.PushRegsDumpCompute(base_addr, reinterpret_cast<uintptr_t>(header),
                                               cs_program);
            }
            if (!rasterizer || (cs_program.dispatch_initiator & 1) == 0) {
                break;
            }
            const auto cmd_address = reinterpret_cast<const void*>(header);
            rasterizer->ScopeMarker("asc[{}]:{}:DispatchIndirect",
                                    fmt::make_format_args(vqid, cmd_address),
                                    [&] { rasterizer->DispatchIndirect(ib_address, 0, size); });
            break;
        }
        case PM4ItOpcode::WriteData: {
            const auto* write_data = reinterpret_cast<const PM4CmdWriteData*>(header);
            ASSERT(write_data->dst_sel.Value() == 2 || write_data->dst_sel.Value() == 5);
            const u32 data_size = (count - 3) * 4;
            if (!write_data->wr_one_addr.Value()) {
                if (rasterizer) {
                    rasterizer->OnFence();
                }
                std::memcpy(write_data->Address<void*>(), write_data->data, data_size);
            } else {
                UNREACHABLE();
            }
            break;
        }
        case PM4ItOpcode::MemSemaphore: {
            const auto* mem_semaphore = reinterpret_cast<const PM4CmdMemSemaphore*>(header);
            if (mem_semaphore->IsSignaling()) {
                mem_semaphore->Signal();
            } else {
                while (!mem_semaphore->Signaled()) {
                    YIELD_ASC(vqid);
                }
                mem_semaphore->Decrement();
            }
            break;
        }
        case PM4ItOpcode::WaitRegMem: {
            const auto* wait_reg_mem = reinterpret_cast<const PM4CmdWaitRegMem*>(header);
            ASSERT(wait_reg_mem->engine.Value() == PM4CmdWaitRegMem::Engine::Me);
            while (!wait_reg_mem->Test(regs.reg_array)) {
                YIELD_ASC(vqid);
            }
            break;
        }
        case PM4ItOpcode::ReleaseMem: {
            const auto* release_mem = reinterpret_cast<const PM4CmdReleaseMem*>(header);
            if (rasterizer) {
                rasterizer->OnFence();
            }
            release_mem->SignalFence(
                [pipe_id = queue.pipe_id] {
                    Platform::IrqC::Instance()->Signal(static_cast<Platform::InterruptId>(pipe_id));
                },
                [this](VAddr dst, u16 gds_index, u16 num_dwords) {
                    rasterizer->CopyBuffer(dst, gds_index, num_dwords * sizeof(u32), false, true);
                });
            break;
        }
        case PM4ItOpcode::EventWrite: {
            // const auto* event = reinterpret_cast<const PM4CmdEventWrite*>(header);
            break;
        }
        case PM4ItOpcode::GetLodStats: {
            const auto* get_lod = reinterpret_cast<const PM4CmdGetLodStats*>(header);
            HandleGetLodStats(get_lod);
            break;
        }
        case PM4ItOpcode::CopyData: {
            const auto* copy_data = reinterpret_cast<const PM4CmdCopyData*>(header);
            ExecuteCopyData(copy_data);
            break;
        }
        case PM4ItOpcode::CondExec: {
            const auto* cond_exec = reinterpret_cast<const PM4CmdCondExec*>(header);
            if (count < 4 && cond_exec->command.Value() != 0) {
                LOG_WARNING(Render, "Compute IT_COND_EXEC used a reserved command {}",
                            cond_exec->command.Value());
            }
            const VAddr address = cond_exec->Address();
            bool skip = false;
            auto* memory = Core::Memory::Instance();
            if (address != 0 && memory && memory->IsValidMapping(address, sizeof(u32))) {
                if (rasterizer) {
                    rasterizer->ReadMemory(address, sizeof(u32));
                }
                skip =
                    (std::atomic_ref<u32>{*const_cast<u32*>(reinterpret_cast<const u32*>(address))}
                         .load(std::memory_order_acquire) == 0);
                LOG_TRACE(Render, "Compute IT_COND_EXEC: addr = {:#x}, skip = {}, exec_count = {}",
                          address, skip, cond_exec->ExecCount());
            } else {
                LOG_WARNING(Render, "Compute IT_COND_EXEC: invalid condition address {:#x}",
                            address);
            }
            if (skip) {
                const u32 skip_words = next_dw_off + cond_exec->ExecCount();
                acb = NextPacket(acb, skip_words);
                if constexpr (!is_indirect) {
                    *queue.read_addr += skip_words;
                    *queue.read_addr %= queue.ring_size_dw;
                }
                continue;
            }
            break;
        }
        case PM4ItOpcode::PredExec: {
            const auto* pred_exec = reinterpret_cast<const PM4CmdPredExec*>(header);
            if (!predication.accumulated_result) {
                LOG_TRACE(Render, "Compute IT_PRED_EXEC: skipping {} dwords",
                          pred_exec->ExecCount());
                const u32 skip_words = next_dw_off + pred_exec->ExecCount();
                acb = NextPacket(acb, skip_words);
                if constexpr (!is_indirect) {
                    *queue.read_addr += skip_words;
                    *queue.read_addr %= queue.ring_size_dw;
                }
                continue;
            }
            break;
        }
        default:
            UNREACHABLE_MSG("Unknown PM4 type 3 opcode {:#x} with count {}",
                            static_cast<u32>(opcode), count);
        }

        acb = NextPacket(acb, next_dw_off);

        if constexpr (!is_indirect) {
            *queue.read_addr += next_dw_off;
            *queue.read_addr %= queue.ring_size_dw;
        }
    }

    FIBER_EXIT;
}

void Liverpool::HandleGetLodStats(const PM4CmdGetLodStats* get_lod) {
    LOG_DEBUG(Render, "IT_GET_LOD_STATS: buffer = {:#x}, offset = {:#x}", get_lod->Address(),
              get_lod->DataOffset());
}

Liverpool::CmdBuffer Liverpool::CopyCmdBuffers(std::span<const u32> dcb, std::span<const u32> ccb) {
    auto& queue = mapped_queues[GfxQueueId];
    ASSERT_MSG(queue.dcb_buffer.capacity() >= queue.dcb_buffer_offset + dcb.size(),
               "dcb copy buffer out of reserved space");
    ASSERT_MSG(queue.ccb_buffer.capacity() >= queue.ccb_buffer_offset + ccb.size(),
               "ccb copy buffer out of reserved space");

    queue.dcb_buffer.resize(
        std::max(queue.dcb_buffer.size(), queue.dcb_buffer_offset + dcb.size()));
    queue.ccb_buffer.resize(
        std::max(queue.ccb_buffer.size(), queue.ccb_buffer_offset + ccb.size()));

    const u32 prev_dcb_buffer_offset = queue.dcb_buffer_offset;
    const u32 prev_ccb_buffer_offset = queue.ccb_buffer_offset;
    if (!dcb.empty()) {
        std::memcpy(queue.dcb_buffer.data() + queue.dcb_buffer_offset, dcb.data(),
                    dcb.size_bytes());
        queue.dcb_buffer_offset += dcb.size();
        dcb = std::span<const u32>{queue.dcb_buffer.begin() + prev_dcb_buffer_offset,
                                   queue.dcb_buffer.begin() + queue.dcb_buffer_offset};
    }

    if (!ccb.empty()) {
        std::memcpy(queue.ccb_buffer.data() + queue.ccb_buffer_offset, ccb.data(),
                    ccb.size_bytes());
        queue.ccb_buffer_offset += ccb.size();
        ccb = std::span<const u32>{queue.ccb_buffer.begin() + prev_ccb_buffer_offset,
                                   queue.ccb_buffer.begin() + queue.ccb_buffer_offset};
    }

    return std::make_pair(dcb, ccb);
}

void Liverpool::SubmitGfx(std::span<const u32> dcb, std::span<const u32> ccb) {
    auto& queue = mapped_queues[GfxQueueId];

    if (EmulatorSettings.IsCopyGpuBuffers()) {
        std::tie(dcb, ccb) = CopyCmdBuffers(dcb, ccb);
    }

    auto task = ProcessGraphics(dcb);
    {
        std::scoped_lock lock{submit_mutex, queue.m_access};
        if (!ccb.empty()) {
            ce_submits.emplace(ProcessCeUpdate(ccb).handle);
            ++num_submits;
        }
        queue.submits.emplace(task.handle);
        ++num_submits;
        submit_cv.notify_one();
    }
}

void Liverpool::SubmitAsc(u32 gnm_vqid, std::span<const u32> acb) {
    ASSERT_MSG(gnm_vqid > 0 && gnm_vqid < NumTotalQueues, "Invalid virtual ASC queue index");
    auto& queue = mapped_queues[gnm_vqid];

    const auto vqid = gnm_vqid - 1;
    const auto& task = ProcessCompute(acb, vqid);
    {
        std::scoped_lock lock{queue.m_access};
        queue.submits.emplace(task.handle);
    }

    std::scoped_lock lk{submit_mutex};
    num_mapped_queues = std::max(num_mapped_queues, gnm_vqid + 1);
    ++num_submits;
    submit_cv.notify_one();
}

} // namespace AmdGpu
