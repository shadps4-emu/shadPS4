// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "core/libraries/kernel/equeue.h"
#include "gnm_error.h"
#include "gnmdriver.h"

#include "common/assert.h"
#include "common/debug.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/slot_vector.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/kernel/address_space.h"
#include "core/kernel/kernel.h"
#include "core/libraries/gnmdriver/gnm_error.h"
#include "core/libraries/gnmdriver/gnmdriver_init.h"
#include "core/libraries/kernel/memory.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/videoout/video_out.h"
#include "core/platform.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/amdgpu/pm4_cmds.h"
#include "video_core/renderer_vulkan/vk_presenter.h"

extern Frontend::WindowSDL* g_window;
std::unique_ptr<Vulkan::Presenter> presenter;
std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::GnmDriver {

struct LibkernelImports {
    Symbol<&Kernel::sceKernelAllocateDirectMemory, "rTXw65xmLIA"> sceKernelAllocateDirectMemory;
    Symbol<&Kernel::sceKernelGetCompiledSdkVersion, "WB66evu8bsU"> sceKernelGetCompiledSdkVersion;
    Symbol<&Kernel::sceKernelGetEventData, "kwGyyjohI50"> sceKernelGetEventData;
    Symbol<&Kernel::sceKernelIsNeoMode, "WslcK1FQcGI"> sceKernelIsNeoMode;
    Symbol<&Kernel::sceKernelGetDirectMemorySize, "pO96TwzOm5E"> sceKernelGetDirectMemorySize;
    Symbol<&Kernel::sceKernelMapNamedDirectMemory, "NcaWUxfMNIQ"> sceKernelMapNamedDirectMemory;
};

static const LibkernelImports* g_libkernel{};

using namespace AmdGpu;

enum GnmEventType : u64 {
    Compute0RelMem = 0x00,
    Compute1RelMem = 0x01,
    Compute2RelMem = 0x02,
    Compute3RelMem = 0x03,
    Compute4RelMem = 0x04,
    Compute5RelMem = 0x05,
    Compute6RelMem = 0x06,
    GfxEop = 0x40
};

enum ShaderStages : u32 {
    Cs,
    Ps,
    Vs,
    Gs,
    Es,
    Hs,
    Ls,

    Max
};

static constexpr std::array indirect_sgpr_offsets{0u, 0u, 0x4cu, 0u, 0xccu, 0u, 0x14cu};

// Gates use of what appear to be the neo-mode init sequences but with the older
// IA_MULTI_VGT_PARAM register address. No idea what this is for as the ioctl
// that controls it is still a mystery, but leaving the sequences in gated behind
// this flag in case we need it in the future.
static constexpr bool UseNeoCompatSequences = false;

// In case if `submitDone` is issued we need to block submissions until GPU idle
static u32 submission_lock{};
std::condition_variable cv_lock{};
std::mutex m_wait_idle{};
std::mutex m_submit_lock{};
static u64 frames_submitted{};      // frame counter
static bool send_init_packet{true}; // initialize HW state before first game's submit in a frame
static s32 sdk_version{0};

static u32 asc_next_offs_dw[Liverpool::NumComputeRings];

// This address is initialized in sceGnmGetTheTessellationFactorRingBufferBaseAddress
static VAddr tessellation_factors_ring_addr = -1;
static constexpr u32 tessellation_offchip_buffer_size = 0x800000u;

static void ResetSubmissionLock(Platform::InterruptId irq) {
    std::unique_lock lock{m_wait_idle};
    submission_lock = 0;
    cv_lock.notify_all();
}

static void WaitGpuIdle() {
    HLE_TRACE;
    std::unique_lock lock{m_wait_idle};
    cv_lock.wait(lock, [] { return submission_lock == 0; });
}

// Write a special NOP packet with N DWs data block
static inline u32* WriteNop(u32* cmdbuf, u32 data_block_size) {
    auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf);
    nop->header = PM4Type3Header{PM4ItOpcode::Nop, data_block_size - 1};
    nop->data_block[0] = 0u; // only one out of `data_block_size` is initialized
    return cmdbuf + data_block_size + 1 /* header */;
}

// Write a special NOP packet with N DWs data block
template <u32 data_block_size>
static inline u32* WriteNop(u32* cmdbuf) {
    auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf);
    nop->header = PM4Type3Header{PM4ItOpcode::Nop, data_block_size - 1};
    nop->data_block[0] = 0u; // only one out of `data_block_size` is initialized
    return cmdbuf + data_block_size + 1 /* header */;
}

static inline u32* ClearContextState(u32* cmdbuf) {
    static constexpr std::array ClearStateSequence{
        0xc0012800u, 0x80000000u, 0x80000000u, 0xc0001200u, 0u, 0xc0055800u,
        0x2ec47fc0u, 0xffffffffu, 0u,          0u,          0u, 10u,
    };
    static_assert(ClearStateSequence.size() == 0xc);

    std::memcpy(cmdbuf, ClearStateSequence.data(), ClearStateSequence.size() * 4);
    return cmdbuf + ClearStateSequence.size();
}

static inline bool IsValidEventType(Platform::InterruptId id) {
    return (static_cast<u32>(id) >= static_cast<u32>(Platform::InterruptId::Compute0RelMem) &&
            static_cast<u32>(id) <= static_cast<u32>(Platform::InterruptId::Compute6RelMem)) ||
           static_cast<u32>(id) == static_cast<u32>(Platform::InterruptId::GfxEop);
}

s32 PS4_SYSV_ABI sceGnmAddEqEvent(OrbisKernelEqueue eq, u64 id, void* udata) {
    LOG_TRACE(Lib_GnmDriver, "called");

    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    EqueueEvent kernel_event{};
    kernel_event.event.ident = id;
    kernel_event.event.filter = OrbisKernelEvent::Filter::GraphicsCore;
    kernel_event.event.flags = OrbisKernelEvent::Flags::Add;
    kernel_event.event.fflags = 0;
    kernel_event.event.data = id;
    kernel_event.event.udata = udata;

    equeue->AddEvent(kernel_event);

    Platform::IrqC::Instance()->Register(
        static_cast<Platform::InterruptId>(id),
        [=](Platform::InterruptId irq) {
            ASSERT_MSG(irq == static_cast<Platform::InterruptId>(id), "An unexpected IRQ occured");

            // We need to convert IRQ# to event id
            if (!IsValidEventType(irq))
                return;

            // Event data is expected to be an event type as per sceGnmGetEqEventType.
            equeue->TriggerEvent(static_cast<GnmEventType>(id),
                                 OrbisKernelEvent::Filter::GraphicsCore,
                                 reinterpret_cast<void*>(id));
        },
        equeue.get());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmAreSubmitsAllowed() {
    LOG_TRACE(Lib_GnmDriver, "called");
    return submission_lock == 0;
}

int PS4_SYSV_ABI sceGnmBeginWorkload(u32 workload_stream, u64* workload) {
    if (workload) {
        *workload = (-(u32)(workload_stream < 0x10) & 1);
        return 0xf < workload_stream;
    }
    return 3;
}

s32 PS4_SYSV_ABI sceGnmComputeWaitOnAddress(u32* cmdbuf, u32 size, uintptr_t addr, u32 mask,
                                            u32 cmp_func, u32 ref) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 0xe)) {
        cmdbuf = WriteNop<3>(cmdbuf);

        const u32 is_mem = addr > 0xffffu;
        const u32 addr_mask = is_mem ? 0xfffffffcu : 0xffffu;
        auto* wait_reg_mem = reinterpret_cast<PM4CmdWaitRegMem*>(cmdbuf);
        wait_reg_mem->header = PM4Type3Header{PM4ItOpcode::WaitRegMem, 5};
        wait_reg_mem->raw = (is_mem << 4u) | (cmp_func & 7u);
        wait_reg_mem->poll_addr_lo_raw = u32(addr & addr_mask);
        wait_reg_mem->poll_addr_hi = u32(addr >> 32u);
        wait_reg_mem->ref = ref;
        wait_reg_mem->mask = mask;
        wait_reg_mem->poll_interval = 10u;

        WriteNop<2>(cmdbuf + 7);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmComputeWaitSemaphore(u32* cmdbuf, u32 size, u64 sem_addr, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");
    if (cmdbuf && size == 0xa) {
        cmdbuf = WriteNop<3>(cmdbuf);
        cmdbuf = WriteHeader<PM4ItOpcode::MemSemaphore>(cmdbuf, 2);
        cmdbuf[0] = u32(sem_addr);
        cmdbuf[1] = (flags == 1 ? 0x100000 : 0) - 0x20000000 + u32(sem_addr >> 0x20);
        cmdbuf += 2;

        WriteNop<2>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

int PS4_SYSV_ABI sceGnmCreateWorkloadStream(u64 param1, u32* workload_stream) {
    if (param1 != 0 && workload_stream) {
        *workload_stream = 1;
        return 0;
    }
    return 3;
}

int PS4_SYSV_ABI sceGnmDebuggerGetAddressWatch() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerHaltWavefront() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerReadGds() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerReadSqIndirectRegister() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerResumeWavefront() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerResumeWavefrontCreation() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerSetAddressWatch() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerWriteGds() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebuggerWriteSqIndirectRegister() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebugHardwareStatus() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmDeleteEqEvent(OrbisKernelEqueue eq, u64 id) {
    LOG_TRACE(Lib_GnmDriver, "called");

    auto equeue = GetEqueue(eq);
    if (!equeue) {
        return ORBIS_KERNEL_ERROR_EBADF;
    }

    equeue->RemoveEvent(id, OrbisKernelEvent::Filter::GraphicsCore);

    Platform::IrqC::Instance()->Unregister(static_cast<Platform::InterruptId>(id), equeue.get());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDestroyWorkloadStream() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

void PS4_SYSV_ABI sceGnmDingDong(u32 gnm_vqid, u32 next_offs_dw) {
    HLE_TRACE;
    LOG_DEBUG(Lib_GnmDriver, "vqid {}, offset_dw {}", gnm_vqid, next_offs_dw);

    if (gnm_vqid == 0) {
        return;
    }

    std::scoped_lock lk{m_submit_lock};
    WaitGpuIdle();

    if (DebugState.ShouldPauseInSubmit()) {
        DebugState.PauseGuestThreads();
    }

    auto vqid = gnm_vqid - 1;
    auto& asc_queue = liverpool->asc_queues[{vqid}];

    auto& offs_dw = asc_next_offs_dw[vqid];

    if (next_offs_dw == offs_dw) {
        return;
    }

    if (next_offs_dw < offs_dw && next_offs_dw != 0) {
        // For cases if a submission is split at the end of the ring buffer, we need to submit it in
        // two parts to handle the wrap
        liverpool->SubmitAsc(gnm_vqid, {reinterpret_cast<const u32*>(asc_queue.map_addr) + offs_dw,
                                        asc_queue.ring_size_dw - offs_dw});
        offs_dw = 0;
    }

    const auto* acb_ptr = reinterpret_cast<const u32*>(asc_queue.map_addr) + offs_dw;
    const auto acb_size_dw = (next_offs_dw ? next_offs_dw : asc_queue.ring_size_dw) - offs_dw;
    const std::span acb_span{acb_ptr, acb_size_dw};

    asc_next_offs_dw[vqid] = next_offs_dw;

    if (DebugState.DumpingCurrentFrame()) {
        static auto last_frame_num = -1LL;
        static u32 seq_num{};
        if (last_frame_num == frames_submitted) {
            ++seq_num;
        } else {
            last_frame_num = frames_submitted;
            seq_num = 0u;
        }

        // Up to this point, all ACB submissions have been stored in a secondary command buffer.
        // Dumping them using the current ring pointer would result in files containing only the
        // `IndirectBuffer` command. To access the actual command stream, we need to unwrap the IB.
        auto acb = acb_span;
        auto base_addr = reinterpret_cast<uintptr_t>(acb_ptr);
        const auto* indirect_buffer =
            reinterpret_cast<const PM4CmdIndirectBuffer*>(acb_span.data());
        if (indirect_buffer->header.opcode == PM4ItOpcode::IndirectBuffer) {
            base_addr = reinterpret_cast<uintptr_t>(indirect_buffer->Address<const u32>());
            acb = {reinterpret_cast<const u32*>(base_addr), indirect_buffer->ib_size};
        }

        using namespace DebugStateType;

        DebugState.PushQueueDump({
            .type = QueueType::acb,
            .submit_num = seq_num,
            .num2 = gnm_vqid,
            .data = {acb.begin(), acb.end()},
            .base_addr = base_addr,
        });
    }
    liverpool->SubmitAsc(gnm_vqid, acb_span);
}

void PS4_SYSV_ABI sceGnmDingDongForWorkload(u32 gnm_vqid, u32 next_offs_dw, u64 workload_id) {
    LOG_DEBUG(Lib_GnmDriver, "called, redirecting to sceGnmDingDong");
    sceGnmDingDong(gnm_vqid, next_offs_dw);
}

int PS4_SYSV_ABI sceGnmDisableMipStatsReport() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmDispatchDirect(u32* cmdbuf, u32 size, u32 threads_x, u32 threads_y,
                                      u32 threads_z, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 9) && ((s32)(threads_x | threads_y | threads_z) > -1)) {
        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DispatchDirect>(cmdbuf, 4, PM4ShaderType::ShaderCompute,
                                                          predicate);
        cmdbuf = WriteBody(cmdbuf, threads_x, threads_y, threads_z);
        cmdbuf[0] = (flags & 0x18) + 1; // ordered append mode

        WriteNop<3>(cmdbuf + 1);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDispatchIndirect(u32* cmdbuf, u32 size, u32 data_offset, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 7)) {
        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DispatchIndirect>(cmdbuf, 2, PM4ShaderType::ShaderCompute,
                                                            predicate);
        cmdbuf[0] = data_offset;
        cmdbuf[1] = (flags & 0x18) + 1; // ordered append mode

        WriteNop<3>(cmdbuf + 2);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDispatchIndirectOnMec(u32* cmdbuf, u32 size, VAddr args, u32 modifier) {
    if (cmdbuf != nullptr && size == 8 && args != 0 && ((args & 3u) == 0)) {
        cmdbuf[0] = 0xc0021602 | (modifier & 1u);
        *(VAddr*)(&cmdbuf[1]) = args;
        cmdbuf[3] = (modifier & 0x18) | 1u;
        cmdbuf[4] = 0xc0021000;
        cmdbuf[5] = 0;
        return ORBIS_OK;
    }
    return ORBIS_FAIL;
}

u32 PS4_SYSV_ABI sceGnmDispatchInitDefaultHardwareState(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (size < HwInitPacketSize) {
        return 0;
    }

    cmdbuf = PM4CmdSetData::SetShReg<PM4ShaderType::ShaderCompute>(
        cmdbuf, 0x216u,
        0xffffffffu); // COMPUTE_STATIC_THREAD_MGMT_SE0
    cmdbuf = PM4CmdSetData::SetShReg<PM4ShaderType::ShaderCompute>(
        cmdbuf, 0x217u,
        0xffffffffu); // COMPUTE_STATIC_THREAD_MGMT_SE1

    if (g_libkernel->sceKernelIsNeoMode()) {
        cmdbuf = PM4CmdSetData::SetShReg<PM4ShaderType::ShaderCompute>(
            cmdbuf, 0x219u,
            0xffffffffu); // COMPUTE_STATIC_THREAD_MGMT_SE2
        cmdbuf = PM4CmdSetData::SetShReg<PM4ShaderType::ShaderCompute>(
            cmdbuf, 0x21au,
            0xffffffffu); // COMPUTE_STATIC_THREAD_MGMT_SE3
    }

    cmdbuf = PM4CmdSetData::SetShReg<PM4ShaderType::ShaderCompute>(
        cmdbuf, 0x215u, 0x170u); // COMPUTE_RESOURCE_LIMITS

    cmdbuf = WriteHeader<PM4ItOpcode::AcquireMem>(cmdbuf, 6);
    cmdbuf = WriteBody(cmdbuf, 0x28000000u, 0u, 0u, 0u, 0u, 0xau);

    cmdbuf = WriteHeader<PM4ItOpcode::Nop>(cmdbuf, g_libkernel->sceKernelIsNeoMode() ? 0xe9 : 0xef);
    cmdbuf = WriteBody(cmdbuf, 0u);
    return HwInitPacketSize;
}

s32 PS4_SYSV_ABI sceGnmDrawIndex(u32* cmdbuf, u32 size, u32 index_count, uintptr_t index_addr,
                                 u32 flags, u32 type) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 10) && (index_addr != 0) && (index_addr & 1) == 0 &&
        (flags & 0x1ffffffe) == 0) { // no predication will be set in the packet
        auto* draw_index = reinterpret_cast<PM4CmdDrawIndex2*>(cmdbuf);
        draw_index->header =
            PM4Type3Header{PM4ItOpcode::DrawIndex2, 4, PM4ShaderType::ShaderGraphics};
        draw_index->max_size = index_count;
        draw_index->index_base_lo = u32(index_addr);
        draw_index->index_base_hi = u32(index_addr >> 32);
        draw_index->index_count = index_count;
        draw_index->draw_initiator = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u : 0;

        WriteNop<3>(cmdbuf + 6);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDrawIndexAuto(u32* cmdbuf, u32 size, u32 index_count, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 7) &&
        (flags & 0x1ffffffe) == 0) { // no predication will be set in the packet
        cmdbuf = WritePacket<PM4ItOpcode::DrawIndexAuto>(
            cmdbuf, PM4ShaderType::ShaderGraphics, index_count,
            g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u | 2u : 2u);
        WriteNop<3>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDrawIndexIndirect(u32* cmdbuf, u32 size, u32 data_offset, u32 shader_stage,
                                         u32 vertex_sgpr_offset, u32 instance_sgpr_offset,
                                         u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 9) && (shader_stage < ShaderStages::Max) &&
        (vertex_sgpr_offset < 0x10u) && (instance_sgpr_offset < 0x10u)) {

        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndexIndirect>(
            cmdbuf, 4, PM4ShaderType::ShaderGraphics, predicate);

        const auto sgpr_offset = indirect_sgpr_offsets[shader_stage];

        cmdbuf[0] = data_offset;
        cmdbuf[1] = vertex_sgpr_offset == 0 ? 0 : (vertex_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[2] = instance_sgpr_offset == 0 ? 0 : (instance_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[3] = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u : 0u;

        cmdbuf += 4;
        WriteNop<3>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDrawIndexIndirectCountMulti(u32* cmdbuf, u32 size, u32 data_offset,
                                                   u32 max_count, u64 count_addr, u32 shader_stage,
                                                   u32 vertex_sgpr_offset, u32 instance_sgpr_offset,
                                                   u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if ((!g_libkernel->sceKernelIsNeoMode() || !UseNeoCompatSequences) && cmdbuf && (size == 16) &&
        (vertex_sgpr_offset < 0x10u) && (instance_sgpr_offset < 0x10u) &&
        (shader_stage == ShaderStages::Vs || shader_stage == ShaderStages::Es ||
         shader_stage == ShaderStages::Ls)) {

        cmdbuf = WriteNop<2>(cmdbuf);

        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndexIndirectCountMulti>(
            cmdbuf, 9, PM4ShaderType::ShaderGraphics, predicate);

        const auto sgpr_offset = indirect_sgpr_offsets[shader_stage];

        cmdbuf[0] = data_offset;
        cmdbuf[1] = vertex_sgpr_offset == 0 ? 0 : (vertex_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[2] = instance_sgpr_offset == 0 ? 0 : (instance_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[3] = (count_addr != 0 ? 1u : 0u) << 0x1e;
        cmdbuf[4] = max_count;
        *(u64*)(&cmdbuf[5]) = count_addr;
        cmdbuf[7] = sizeof(DrawIndexedIndirectArgs);
        cmdbuf[8] = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u : 0;

        cmdbuf += 9;
        WriteNop<2>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

int PS4_SYSV_ABI sceGnmDrawIndexIndirectMulti(u32* cmdbuf, u32 size, u32 data_offset, u32 max_count,
                                              u32 shader_stage, u32 vertex_sgpr_offset,
                                              u32 instance_sgpr_offset, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 11) && (vertex_sgpr_offset < 0x10u) && (instance_sgpr_offset < 0x10u) &&
        (shader_stage == ShaderStages::Vs || shader_stage == ShaderStages::Es ||
         shader_stage == ShaderStages::Ls)) {

        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndexIndirectMulti>(
            cmdbuf, 6, PM4ShaderType::ShaderGraphics, predicate);

        const auto sgpr_offset = indirect_sgpr_offsets[shader_stage];

        cmdbuf[0] = data_offset;
        cmdbuf[1] = vertex_sgpr_offset == 0 ? 0 : (vertex_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[2] = instance_sgpr_offset == 0 ? 0 : (instance_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[3] = max_count;
        cmdbuf[4] = sizeof(DrawIndexedIndirectArgs);
        cmdbuf[5] = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u : 0;

        cmdbuf += 6;
        WriteNop<3>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

int PS4_SYSV_ABI sceGnmDrawIndexMultiInstanced() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    UNREACHABLE();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmDrawIndexOffset(u32* cmdbuf, u32 size, u32 index_offset, u32 index_count,
                                       u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 9)) {
        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndexOffset2>(
            cmdbuf, 4, PM4ShaderType::ShaderGraphics, predicate);
        cmdbuf = WriteBody(cmdbuf, index_count, index_offset, index_count,
                           g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u : 0u);

        WriteNop<3>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDrawIndirect(u32* cmdbuf, u32 size, u32 data_offset, u32 shader_stage,
                                    u32 vertex_sgpr_offset, u32 instance_sgpr_offset, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 9) && (shader_stage < ShaderStages::Max) &&
        (vertex_sgpr_offset < 0x10u) && (instance_sgpr_offset < 0x10u)) {

        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndirect>(cmdbuf, 4, PM4ShaderType::ShaderGraphics,
                                                        predicate);

        const auto sgpr_offset = indirect_sgpr_offsets[shader_stage];

        cmdbuf[0] = data_offset;
        cmdbuf[1] = vertex_sgpr_offset == 0 ? 0 : (vertex_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[2] = instance_sgpr_offset == 0 ? 0 : (instance_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[3] = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u | 2u : 2u; // auto index

        cmdbuf += 4;
        WriteNop<3>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDrawIndirectCountMulti(u32* cmdbuf, u32 size, u32 data_offset, u32 max_count,
                                              u64 count_addr, u32 shader_stage,
                                              u32 vertex_sgpr_offset, u32 instance_sgpr_offset,
                                              u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 0x10) && (shader_stage < ShaderStages::Max) &&
        (vertex_sgpr_offset < 0x10u) && (instance_sgpr_offset < 0x10u)) {

        cmdbuf = WriteNop<2>(cmdbuf);

        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndirectCountMulti>(
            cmdbuf, 9, PM4ShaderType::ShaderGraphics, predicate);

        const auto sgpr_offset = indirect_sgpr_offsets[shader_stage];

        cmdbuf[0] = data_offset;
        cmdbuf[1] = vertex_sgpr_offset == 0 ? 0 : (vertex_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[2] = instance_sgpr_offset == 0 ? 0 : (instance_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[3] = (count_addr != 0 ? 1u : 0u) << 0x1e;
        cmdbuf[4] = max_count;
        *(u64*)(&cmdbuf[5]) = count_addr;
        cmdbuf[7] = sizeof(DrawIndirectArgs);
        cmdbuf[8] = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u | 2u : 2u; // auto index

        cmdbuf += 9;
        WriteNop<2>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmDrawIndirectMulti(u32* cmdbuf, u32 size, u32 data_offset, u32 max_count,
                                         u32 shader_stage, u32 vertex_sgpr_offset,
                                         u32 instance_sgpr_offset, u32 flags) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && size == 11 && shader_stage < ShaderStages::Max && vertex_sgpr_offset < 0x10 &&
        instance_sgpr_offset < 0x10) {
        const auto predicate = flags & 1 ? PM4Predicate::PredEnable : PM4Predicate::PredDisable;
        cmdbuf = WriteHeader<PM4ItOpcode::DrawIndirectMulti>(
            cmdbuf, 6, PM4ShaderType::ShaderGraphics, predicate);

        const auto sgpr_offset = indirect_sgpr_offsets[shader_stage];
        cmdbuf[0] = data_offset;
        cmdbuf[1] = vertex_sgpr_offset == 0 ? 0 : (vertex_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[2] = instance_sgpr_offset == 0 ? 0 : (instance_sgpr_offset & 0xffffu) + sgpr_offset;
        cmdbuf[3] = max_count;
        cmdbuf[4] = sizeof(DrawIndirectArgs);
        cmdbuf[5] = g_libkernel->sceKernelIsNeoMode() ? flags & 0xe0000000u | 2u : 2u; // auto index

        cmdbuf += 6;
        WriteNop<3>(cmdbuf);
        return ORBIS_OK;
    }
    return -1;
}

u32 PS4_SYSV_ABI sceGnmDrawInitDefaultHardwareState(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (size < HwInitPacketSize) {
        return 0;
    }

    const auto& SetupContext = [](u32* cmdbuf, u32 size, bool clear_state) {
        const auto* cmdbuf_end = cmdbuf + HwInitPacketSize;
        if (clear_state) {
            cmdbuf = ClearContextState(cmdbuf);
        }

        std::memcpy(cmdbuf, &InitSequence[2], (InitSequence.size() - 2) * 4);
        cmdbuf += InitSequence.size() - 2;

        const auto cmdbuf_left = cmdbuf_end - cmdbuf - 1;
        WriteNop(cmdbuf, cmdbuf_left);

        return HwInitPacketSize;
    };

    return SetupContext(cmdbuf, size, true);
}

u32 PS4_SYSV_ABI sceGnmDrawInitDefaultHardwareState175(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (size < HwInitPacketSize) {
        return 0;
    }

    const auto* cmdbuf_end = cmdbuf + HwInitPacketSize;
    cmdbuf = ClearContextState(cmdbuf);
    std::memcpy(cmdbuf, &InitSequence175[2], (InitSequence175.size() - 2) * 4);
    cmdbuf += InitSequence175.size() - 2;

    const auto cmdbuf_left = cmdbuf_end - cmdbuf - 1;
    WriteNop(cmdbuf, cmdbuf_left);

    return HwInitPacketSize;
}

u32 PS4_SYSV_ABI sceGnmDrawInitDefaultHardwareState200(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (size < HwInitPacketSize) {
        return 0;
    }

    const auto& SetupContext200 = [](u32* cmdbuf, u32 size, bool clear_state) {
        const auto* cmdbuf_end = cmdbuf + HwInitPacketSize;
        if (clear_state) {
            cmdbuf = ClearContextState(cmdbuf);
        }

        if (g_libkernel->sceKernelIsNeoMode()) {
            if (!UseNeoCompatSequences) {
                std::memcpy(cmdbuf, &InitSequence200Neo[2], (InitSequence200Neo.size() - 2) * 4);
                cmdbuf += InitSequence200Neo.size() - 2;
            } else {
                std::memcpy(cmdbuf, &InitSequence200NeoCompat[2],
                            (InitSequence200NeoCompat.size() - 2) * 4);
                cmdbuf += InitSequence200NeoCompat.size() - 2;
            }
        } else {
            std::memcpy(cmdbuf, &InitSequence200[2], (InitSequence200.size() - 2) * 4);
            cmdbuf += InitSequence200.size() - 2;
        }

        const auto cmdbuf_left = cmdbuf_end - cmdbuf - 1;
        WriteNop(cmdbuf, cmdbuf_left);

        return HwInitPacketSize;
    };

    return SetupContext200(cmdbuf, size, true);
}

u32 PS4_SYSV_ABI sceGnmDrawInitDefaultHardwareState350(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (size < HwInitPacketSize) {
        return 0;
    }

    const auto& SetupContext350 = [](u32* cmdbuf, u32 size, bool clear_state) {
        const auto* cmdbuf_end = cmdbuf + HwInitPacketSize;
        if (clear_state) {
            cmdbuf = ClearContextState(cmdbuf);
        }

        if (g_libkernel->sceKernelIsNeoMode()) {
            if (!UseNeoCompatSequences) {
                std::memcpy(cmdbuf, &InitSequence350Neo[2], (InitSequence350Neo.size() - 2) * 4);
                cmdbuf += InitSequence350Neo.size() - 2;
            } else {
                std::memcpy(cmdbuf, &InitSequence350NeoCompat[2],
                            (InitSequence350NeoCompat.size() - 2) * 4);
                cmdbuf += InitSequence350NeoCompat.size() - 2;
            }
        } else {
            std::memcpy(cmdbuf, &InitSequence350[2], (InitSequence350.size() - 2) * 4);
            cmdbuf += InitSequence350.size() - 2;
        }

        const auto cmdbuf_left = cmdbuf_end - cmdbuf - 1;
        WriteNop(cmdbuf, cmdbuf_left);

        return HwInitPacketSize;
    };

    return SetupContext350(cmdbuf, size, true);
}

u32 PS4_SYSV_ABI sceGnmDrawInitToDefaultContextState(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    constexpr auto CtxInitPacketSize = 0x20u;
    if (size != CtxInitPacketSize) {
        return 0;
    }

    if (g_libkernel->sceKernelIsNeoMode()) {
        std::memcpy(cmdbuf, CtxInitSequenceNeo.data(), CtxInitSequenceNeo.size() * 4);
    } else {
        std::memcpy(cmdbuf, CtxInitSequence.data(), CtxInitSequence.size() * 4);
    }
    return CtxInitPacketSize;
}

u32 PS4_SYSV_ABI sceGnmDrawInitToDefaultContextState400(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    constexpr auto CtxInitPacketSize = 0x100u;
    if (size != CtxInitPacketSize) {
        return 0;
    }

    if (g_libkernel->sceKernelIsNeoMode()) {
        if (!UseNeoCompatSequences) {
            std::memcpy(cmdbuf, CtxInitSequence400Neo.data(), CtxInitSequence400Neo.size() * 4);
        } else {
            std::memcpy(cmdbuf, CtxInitSequence400NeoCompat.data(),
                        CtxInitSequence400NeoCompat.size() * 4);
        }
    } else {
        std::memcpy(cmdbuf, CtxInitSequence400.data(), CtxInitSequence400.size() * 4);
    }
    return CtxInitPacketSize;
}

int PS4_SYSV_ABI sceGnmDrawOpaqueAuto() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceGnmDriverCaptureInProgress() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return false;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterface() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterfaceForGpuDebugger() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterfaceForGpuException() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterfaceForHDRScopes() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterfaceForReplay() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterfaceForResourceRegistration() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

u32 PS4_SYSV_ABI sceGnmDriverInternalRetrieveGnmInterfaceForValidation() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0x80000000;
}

int PS4_SYSV_ABI sceGnmDriverInternalVirtualQuery() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceGnmDriverTraceInProgress() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return false;
}

int PS4_SYSV_ABI sceGnmDriverTriggerCapture() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_CAPTURE_RAZOR_NOT_LOADED;
}

int PS4_SYSV_ABI sceGnmEndWorkload(u64 workload) {
    if (workload != 0) {
        return (0xf < ((workload >> 0x38) & 0xff)) * 2;
    }
    return 2;
}

s32 PS4_SYSV_ABI sceGnmFindResourcesPublic() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

void PS4_SYSV_ABI sceGnmFlushGarlic() {
    LOG_TRACE(Lib_GnmDriver, "(STUBBED) called");
}

int PS4_SYSV_ABI sceGnmGetCoredumpAddress() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetCoredumpMode() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetCoredumpProtectionFaultTimestamp() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetDbgGcHandle() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return -1;
}

int PS4_SYSV_ABI sceGnmGetDebugTimestamp() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetEqEventType(const OrbisKernelEvent* ev) {
    LOG_TRACE(Lib_GnmDriver, "called");
    return g_libkernel->sceKernelGetEventData(ev);
}

int PS4_SYSV_ABI sceGnmGetEqTimeStamp() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetGpuBlockStatus() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

u32 PS4_SYSV_ABI sceGnmGetGpuCoreClockFrequency() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // On console this uses an ioctl check, but we assume it is equal to just checking for neo mode.
    return g_libkernel->sceKernelIsNeoMode() ? 911'000'000 : 800'000'000;
}

int PS4_SYSV_ABI sceGnmGetGpuInfoStatus() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetLastWaitedAddress() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetNumTcaUnits() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetOffChipTessellationBufferSize() {
    LOG_TRACE(Lib_GnmDriver, "called");
    return tessellation_offchip_buffer_size;
}

int PS4_SYSV_ABI sceGnmGetOwnerName() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetPhysicalCounterFromVirtualized() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

u32 PS4_SYSV_ABI sceGnmGetProtectionFaultTimeStamp() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0;
}

int PS4_SYSV_ABI sceGnmGetResourceBaseAddressAndSizeInBytes() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetResourceName() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetResourceShaderGuid() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetResourceType() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetResourceUserData() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetShaderProgramBaseAddress() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmGetShaderStatus() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

VAddr PS4_SYSV_ABI sceGnmGetTheTessellationFactorRingBufferBaseAddress() {
    LOG_TRACE(Lib_GnmDriver, "called");
    if (tessellation_factors_ring_addr == -1) {
        auto* memory = Core::Memory::Instance();
        auto& address_space = memory->GetAddressSpace();
        tessellation_factors_ring_addr = address_space.SystemReservedVirtualBase() +
                                         address_space.SystemReservedVirtualSize() - 0x10000000;
    }

    return tessellation_factors_ring_addr;
}

void PS4_SYSV_ABI sceGnmGpuPaDebugEnter() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
}

void PS4_SYSV_ABI sceGnmGpuPaDebugLeave() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
}

s32 PS4_SYSV_ABI sceGnmInsertDingDongMarker(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf == nullptr || size != 4) {
        return -1;
    }
    WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0u, 0u, 0u);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmInsertPopMarker(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && (size == 6)) {
        cmdbuf =
            WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics,
                                          PM4CmdNop::PayloadType::DebugMarkerPop, 0u, 0u, 0u, 0u);
        return ORBIS_OK;
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmInsertPushColorMarker(u32* cmdbuf, u32 size, const char* marker, u32 color) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && marker) {
        const auto len = std::strlen(marker);
        const u32 packet_size = ((len + 0xc) >> 2) + ((len + 0x10) >> 3) * 2;
        if (packet_size + 2 == size) {
            auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf);
            nop->header =
                PM4Type3Header{PM4ItOpcode::Nop, packet_size, PM4ShaderType::ShaderGraphics};
            nop->data_block[0] = PM4CmdNop::PayloadType::DebugColorMarkerPush;
            const auto marker_len = len + 1;
            std::memcpy(&nop->data_block[1], marker, marker_len);
            *reinterpret_cast<u32*>(reinterpret_cast<u8*>(&nop->data_block[1]) + marker_len + 8) =
                color;
            std::memset(reinterpret_cast<u8*>(&nop->data_block[1]) + marker_len + 8 + sizeof(u32),
                        0, packet_size * 4 - marker_len - 8 - sizeof(u32));
            return ORBIS_OK;
        }
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmInsertPushMarker(u32* cmdbuf, u32 size, const char* marker) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && marker) {
        const auto len = std::strlen(marker);
        const u32 packet_size = ((len + 8) >> 2) + ((len + 0xc) >> 3) * 2;
        if (packet_size + 2 == size) {
            auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf);
            nop->header =
                PM4Type3Header{PM4ItOpcode::Nop, packet_size, PM4ShaderType::ShaderGraphics};
            nop->data_block[0] = PM4CmdNop::PayloadType::DebugMarkerPush;
            const auto marker_len = len + 1;
            std::memcpy(&nop->data_block[1], marker, marker_len);
            std::memset(reinterpret_cast<u8*>(&nop->data_block[1]) + marker_len, 0,
                        packet_size * 4 - marker_len);
            return ORBIS_OK;
        }
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmInsertSetColorMarker(u32* cmdbuf, u32 size, const char* marker, u32 color) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && marker) {
        const auto len = std::strlen(marker);
        const u32 packet_size = ((len + 0xc) >> 2) + ((len + 0x10) >> 3) * 2;
        if (packet_size + 2 == size) {
            auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf);
            nop->header =
                PM4Type3Header{PM4ItOpcode::Nop, packet_size, PM4ShaderType::ShaderGraphics};
            nop->data_block[0] = PM4CmdNop::PayloadType::DebugColorSetMarker;
            const auto marker_len = len + 1;
            auto* payload = reinterpret_cast<u8*>(&nop->data_block[1]);
            std::memcpy(payload, marker, marker_len);
            std::memcpy(payload + marker_len, &color, sizeof(color));
            std::memset(payload + marker_len + sizeof(color), 0,
                        packet_size * 4 - marker_len - sizeof(color));
            return ORBIS_OK;
        }
    }
    return -1;
}

s32 PS4_SYSV_ABI sceGnmInsertSetMarker(u32* cmdbuf, u32 size, const char* marker) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (cmdbuf && marker) {
        const auto len = std::strlen(marker);
        const u32 packet_size = ((len + 8) >> 2) + ((len + 0xc) >> 3) * 2;
        if (packet_size + 2 == size) {
            auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf);
            nop->header =
                PM4Type3Header{PM4ItOpcode::Nop, packet_size, PM4ShaderType::ShaderGraphics};
            nop->data_block[0] = PM4CmdNop::PayloadType::DebugSetMarker;
            const auto marker_len = len + 1;
            std::memcpy(&nop->data_block[1], marker, marker_len);
            std::memset(reinterpret_cast<u8*>(&nop->data_block[1]) + marker_len, 0,
                        packet_size * 4 - marker_len);
            return ORBIS_OK;
        }
    }
    return -1;
}

int PS4_SYSV_ABI sceGnmInsertThreadTraceMarker() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmInsertWaitFlipDone(u32* cmdbuf, u32 size, s32 vo_handle, u32 buf_idx) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (size != 7) {
        return -1;
    }

    uintptr_t label_addr{};
    ASSERT_MSG(VideoOut::sceVideoOutGetBufferLabelAddress(vo_handle, &label_addr) == 16,
               "sceVideoOutGetBufferLabelAddress call failed");

    auto* wait_reg_mem = reinterpret_cast<PM4CmdWaitRegMem*>(cmdbuf);
    wait_reg_mem->header = PM4Type3Header{PM4ItOpcode::WaitRegMem, 5};
    wait_reg_mem->raw = 0x13u;
    *reinterpret_cast<uintptr_t*>(&wait_reg_mem->poll_addr_lo) =
        (label_addr + buf_idx * sizeof(uintptr_t)) & ~0x3ull;
    wait_reg_mem->ref = 0u;
    wait_reg_mem->mask = 0xffff'ffffu;
    wait_reg_mem->poll_interval = 10u;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmIsCoredumpValid() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

bool PS4_SYSV_ABI sceGnmIsUserPaEnabled() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return false;
}

int PS4_SYSV_ABI sceGnmLogicalCuIndexToPhysicalCuIndex() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmLogicalCuMaskToPhysicalCuMask(s64, s32 logical_cu_mask) {
    LOG_INFO(Lib_GnmDriver, "called, logical_cu_mask: {}", logical_cu_mask);
    return logical_cu_mask;
}

int PS4_SYSV_ABI sceGnmLogicalTcaUnitToPhysical() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmMapComputeQueue(u32 pipe_id, u32 queue_id, VAddr ring_base_addr,
                                       u32 ring_size_dw, u32* read_ptr_addr) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (pipe_id >= Liverpool::NumComputePipes) {
        return ORBIS_GNM_ERROR_COMPUTEQUEUE_INVALID_PIPE_ID;
    }

    if (queue_id >= Liverpool::NumQueuesPerPipe) {
        return ORBIS_GNM_ERROR_COMPUTEQUEUE_INVALID_QUEUE_ID;
    }

    if (VAddr(ring_base_addr) % 256 != 0) { // alignment check
        return ORBIS_GNM_ERROR_COMPUTEQUEUE_INVALID_RING_BASE_ADDR;
    }

    if (!std::has_single_bit(ring_size_dw)) {
        return ORBIS_GNM_ERROR_COMPUTEQUEUE_INVALID_RING_SIZE;
    }

    if (VAddr(read_ptr_addr) % 4 != 0) { // alignment check
        return ORBIS_GNM_ERROR_COMPUTEQUEUE_INVALID_READ_PTR_ADDR;
    }

    const auto vqid =
        liverpool->asc_queues.Insert(VAddr(ring_base_addr), read_ptr_addr, ring_size_dw, pipe_id);
    // We need to offset index as `dingDong` assumes it to be from the range [1..64]
    const auto gnm_vqid = vqid.index + 1;
    LOG_INFO(Lib_GnmDriver, "ASC pipe {} queue {} mapped to vqueue {}", pipe_id, queue_id,
             gnm_vqid);

    const auto& queue = liverpool->asc_queues[vqid];
    *queue.read_addr = 0u;
    asc_next_offs_dw[vqid.index] = 0;

    return gnm_vqid;
}

int PS4_SYSV_ABI sceGnmMapComputeQueueWithPriority(u32 pipe_id, u32 queue_id, VAddr ring_base_addr,
                                                   u32 ring_size_dw, u32* read_ptr_addr,
                                                   u32 pipePriority) {
    LOG_TRACE(Lib_GnmDriver, "called");

    (void)pipePriority;
    return sceGnmMapComputeQueue(pipe_id, queue_id, ring_base_addr, ring_size_dw, read_ptr_addr);
}

int PS4_SYSV_ABI sceGnmPaDisableFlipCallbacks() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmPaEnableFlipCallbacks() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmPaHeartbeat() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmQueryResourceRegistrationUserMemoryRequirements() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmRaiseUserExceptionEvent() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmRegisterGdsResource() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

void PS4_SYSV_ABI sceGnmRegisterGnmLiveCallbackConfig() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
}

s32 PS4_SYSV_ABI sceGnmRegisterOwner(void* handle, const char* name) {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

s32 PS4_SYSV_ABI sceGnmRegisterResource(void* res_handle, void* owner_handle, const void* addr,
                                        size_t size, const char* name, int res_type,
                                        u64 user_data) {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

static inline s32 PatchFlipRequest(u32* cmdbuf, u32 size, u32 vo_handle, u32 buf_idx, u32 flip_mode,
                                   s64 flip_arg, void* unk) {
    // check for `prepareFlip` packet
    cmdbuf += size - 64;
    ASSERT_MSG(cmdbuf[0] == 0xc03e1000, "Can't find `prepareFlip` packet");

    std::array<u32, 7> backup{};
    std::memcpy(backup.data(), cmdbuf, backup.size() * sizeof(decltype(backup)::value_type));

    ASSERT_MSG(((backup[2] & 3) == 0u) || (backup[1] != PM4CmdNop::PayloadType::PrepareFlipLabel),
               "Invalid flip packet");
    ASSERT_MSG(buf_idx != 0xffff'ffffu, "Invalid VO buffer index");

    const s32 flip_result = VideoOut::sceVideoOutSubmitEopFlip(vo_handle, buf_idx, flip_mode,
                                                               flip_arg, nullptr /*unk*/);
    if (flip_result != 0) {
        if (flip_result == 0x80290012) {
            LOG_ERROR(Lib_GnmDriver, "Flip queue is full");
            return 0x80d11081;
        } else {
            LOG_ERROR(Lib_GnmDriver, "Flip request failed");
            return flip_result;
        }
    }

    uintptr_t label_addr{};
    ASSERT_MSG(VideoOut::sceVideoOutGetBufferLabelAddress(vo_handle, &label_addr) == 16,
               "sceVideoOutGetBufferLabelAddress call failed");

    // Write event to lock the VO surface
    auto* write_lock = reinterpret_cast<PM4CmdWriteData*>(cmdbuf);
    write_lock->header = PM4Type3Header{PM4ItOpcode::WriteData, 3};
    write_lock->raw = 0x500u;
    const auto addr = (label_addr + buf_idx * sizeof(label_addr)) & ~0x3ull;
    write_lock->Address<uintptr_t>(addr);
    write_lock->data[0] = 1;

    auto* nop = reinterpret_cast<PM4CmdNop*>(cmdbuf + 5);

    if (backup[1] == PM4CmdNop::PayloadType::PrepareFlip) {
        nop->header = PM4Type3Header{PM4ItOpcode::Nop, 0x39};
        nop->data_block[0] = PM4CmdNop::PayloadType::PatchedFlip;
    } else {
        if (backup[1] == PM4CmdNop::PayloadType::PrepareFlipLabel) {
            nop->header = PM4Type3Header{PM4ItOpcode::Nop, 0x34};
            nop->data_block[0] = PM4CmdNop::PayloadType::PatchedFlip;

            // Write event to update label
            auto* write_label = reinterpret_cast<PM4CmdWriteData*>(cmdbuf + 0x3b);
            write_label->header = PM4Type3Header{PM4ItOpcode::WriteData, 3};
            write_label->raw = 0x500u;
            write_label->dst_addr_lo = backup[2] & 0xffff'fffcu;
            write_label->dst_addr_hi = backup[3];
            write_label->data[0] = backup[4];
        }
        if (backup[1] == PM4CmdNop::PayloadType::PrepareFlipInterruptLabel) {
            nop->header = PM4Type3Header{PM4ItOpcode::Nop, 0x33};
            nop->data_block[0] = PM4CmdNop::PayloadType::PatchedFlip;

            auto* write_eop = reinterpret_cast<PM4CmdEventWriteEop*>(cmdbuf + 0x3a);
            write_eop->header = PM4Type3Header{PM4ItOpcode::EventWriteEop, 4};
            write_eop->event_control = (backup[5] & 0x3f) + 0x500u + (backup[6] & 0x3f) * 0x1000;
            write_eop->address_lo = backup[2] & 0xffff'fffcu;
            write_eop->data_control = (backup[3] & 0xffffu) | 0x2200'0000u;
            write_eop->data_lo = backup[4];
            write_eop->data_hi = 0u;
        }
        if (backup[1] == PM4CmdNop::PayloadType::PrepareFlipInterrupt) {
            nop->header = PM4Type3Header{PM4ItOpcode::Nop, 0x33};
            nop->data_block[0] = PM4CmdNop::PayloadType::PatchedFlip;

            auto* write_eop = reinterpret_cast<PM4CmdEventWriteEop*>(cmdbuf + 0x3a);
            write_eop->header = PM4Type3Header{PM4ItOpcode::EventWriteEop, 4};
            write_eop->event_control = (backup[5] & 0x3f) + 0x500u + (backup[6] & 0x3f) * 0x1000;
            write_eop->address_lo = 0u;
            write_eop->data_control = 0x100'0000u;
            write_eop->data_lo = 0u;
            write_eop->data_hi = 0u;
        }
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmRequestFlipAndSubmitDone(u32* gpu_addr, u32 gpu_addr_size_in_bytes,
                                                u32 video_out_handle, u32 display_buffer_index,
                                                u32 flip_mode, s64 flip_arg) {
    return sceGnmRequestFlipAndSubmitDoneForWorkload(reinterpret_cast<u64>(gpu_addr), gpu_addr,
                                                     gpu_addr_size_in_bytes, video_out_handle,
                                                     display_buffer_index, flip_mode, flip_arg);
}

s32 PS4_SYSV_ABI sceGnmRequestFlipAndSubmitDoneForWorkload(u64 workload, u32* gpu_addr,
                                                           u32 gpu_addr_size_in_bytes,
                                                           u32 vo_handle, u32 buf_idx,
                                                           u32 flip_mode, s64 flip_arg) {
    LOG_DEBUG(Lib_GnmDriver, "called [buf = {}]", buf_idx);
    if (gpu_addr_size_in_bytes < 0x100) {
        return ORBIS_GNM_ERROR_SUBMISSION_NOT_ENOUGH_RESOURCES;
    }

    std::scoped_lock lk{m_submit_lock};
    WaitGpuIdle();

    // Write a PrepareFlip, then patch the flip request
    auto* nop = reinterpret_cast<PM4CmdNop*>(gpu_addr);
    nop->header = PM4Type3Header{PM4ItOpcode::Nop, 0x3e};
    nop->data_block[0] = PM4CmdNop::PayloadType::PrepareFlip;
    const s32 patch_result =
        PatchFlipRequest(gpu_addr, 0x40, vo_handle, buf_idx, flip_mode, flip_arg, nullptr /*unk*/);
    if (patch_result != ORBIS_OK) {
        return patch_result;
    }

    // Submit
    const auto& dcb_span = std::span{gpu_addr, 0x40};
    if (DebugState.DumpingCurrentFrame()) {
        static auto last_frame_num = -1LL;
        static u32 seq_num{};
        if (last_frame_num == frames_submitted) {
            ++seq_num;
        } else {
            last_frame_num = frames_submitted;
            seq_num = 0u;
        }

        using DebugStateType::QueueType;

        DebugState.PushQueueDump({
            .type = QueueType::dcb,
            .submit_num = seq_num,
            .num2 = 0,
            .data = {dcb_span.begin(), dcb_span.end()},
            .base_addr = reinterpret_cast<uintptr_t>(gpu_addr),
        });
    }
    liverpool->SubmitGfx(dcb_span, {});

    if (!liverpool->IsGpuIdle()) {
        submission_lock = true;
    }
    liverpool->SubmitDone();
    send_init_packet = true;

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmRequestMipStatsReportAndReset() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmResetVgtControl(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");
    if (cmdbuf == nullptr || size != 3) {
        return -1;
    }
    if (g_libkernel->sceKernelIsNeoMode()) {
        if (!UseNeoCompatSequences) {
            PM4CmdSetData::SetUconfigReg(cmdbuf, 0x40000258u, 0x6d007fu); // IA_MULTI_VGT_PARAM
        } else {
            PM4CmdSetData::SetContextReg(cmdbuf, 0x100002aau, 0xd00ffu); // IA_MULTI_VGT_PARAM
        }
    } else {
        PM4CmdSetData::SetContextReg(cmdbuf, 0x2aau, 0xffu); // IA_MULTI_VGT_PARAM
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmSdmaClose() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaConstFill() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaCopyLinear() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaCopyTiled() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaCopyWindow() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaFlush() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaGetMinCmdSize() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSdmaOpen() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

s32 PS4_SYSV_ABI sceGnmSetCsShader(u32* cmdbuf, u32 size, const u32* cs_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x18) {
        return -1;
    }
    if (!cs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer in shader registers.");
        return -1;
    }
    if (cs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address.");
        return -1;
    }

    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x20cu, cs_regs[0],
                                     0u); // COMPUTE_PGM_LO/COMPUTE_PGM_HI
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x212u, cs_regs[2],
                                     cs_regs[3]); // COMPUTE_PGM_RSRC1/COMPUTE_PGM_RSRC2
    cmdbuf = PM4CmdSetData::SetShReg(
        cmdbuf, 0x207u, cs_regs[4], cs_regs[5],
        cs_regs[6]); // COMPUTE_NUM_THREAD_X/COMPUTE_NUM_THREAD_Y/COMPUTE_NUM_THREAD_Z

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetCsShaderWithModifier(u32* cmdbuf, u32 size, const u32* cs_regs,
                                               u32 modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x18) {
        return -1;
    }
    if (!cs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer in shader registers.");
        return -1;
    }
    if ((modifier & 0xfffffc3fu) != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid modifier mask.");
        return -1;
    }
    if (cs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address.");
        return -1;
    }

    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x20cu, cs_regs[0],
                                     0u); // COMPUTE_PGM_LO/COMPUTE_PGM_HI
    const u32 rsrc1 = modifier == 0 ? cs_regs[2] : (cs_regs[2] & 0xfffffc3fu) | modifier;
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x212u, rsrc1,
                                     cs_regs[3]); // COMPUTE_PGM_RSRC1/COMPUTE_PGM_RSRC2
    cmdbuf = PM4CmdSetData::SetShReg(
        cmdbuf, 0x207u, cs_regs[4], cs_regs[5],
        cs_regs[6]); // COMPUTE_NUM_THREAD_X/COMPUTE_NUM_THREAD_Y/COMPUTE_NUM_THREAD_Z

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetEmbeddedPsShader(u32* cmdbuf, u32 size, u32 shader_id,
                                           u32 shader_modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (shader_id > 1) {
        LOG_ERROR(Lib_GnmDriver, "Unknown shader id {}", shader_id);
        return ORBIS_GNM_ERROR_FAILURE;
    }

    // clang-format off
    constexpr static std::array ps0_code alignas(256) = {
        0xbeeb03ffu, 0x00000003u, // s_mov_b32     vcc_hi, $0x00000003
        0x7e000280u,              // v_mov_b32     v0, 0
        0x5e000100u,              // v_cvt_pkrtz_f16_f32 v0, v0, v0
        0xbf800000u,              // s_nop
        0xf8001c0fu, 0x00000000u, // exp           mrt0, v0, v0 compr vm done
        0xbf810000u,              // s_endpgm

        // Binary header
        0x5362724fu, 0x07726468u, 0x00002043u, 0u, 0xb0a45b2bu, 0x1d39766du, 0x72044b7bu, 0x0000000fu,
        // PS regs
        0x0fe000f0u, 0u, 0xc0000u, 4u, 0u, 4u, 2u, 2u, 0u, 0u, 0x10u, 0xfu, 0xcu, 0u, 0u, 0u,
    };

    const auto shader0_addr = uintptr_t(ps0_code.data()); // Original address is 0xfe000f00
    const static u32 ps0_regs[] = {
        u32(shader0_addr >> 8), u32(shader0_addr >> 40), 0xc0000u, 4u, 0u, 4u, 2u, 2u, 0u, 0u, 0x10u, 0xfu, 0xcu};

    constexpr static std::array ps1_code alignas(256) = {
        0xbeeb03ffu, 0x00000003u, // s_mov_b32     vcc_hi, $0x00000003
        0x7e040280u,              // v_mov_b32     v2, 0
        0xf8001803u, 0x02020202u, // exp           mrt0, v2, v2, off, off vm done
        0xbf810000u,              // s_endpgm

        // Binary header
        0x5362724fu, 0x07726468u, 0x00001841u, 0x04080002u, 0x98b9cb94u, 0u, 0x6f130734u, 0x0000000fu,
        // PS regs
        0x0fe000f2u, 0u, 0x2000u, 0u, 0u, 2u, 2u, 2u, 0u, 0u, 0x10u, 3u, 0xcu,
    };

    const auto shader1_addr = uintptr_t(ps1_code.data()); // Original address is 0xfe000f20
    const static u32 ps1_regs[] = {
        u32(shader1_addr >> 8), u32(shader1_addr >> 40), 0x2000u, 0u, 0u, 2u, 2u, 2u, 0u, 0u, 0x10u, 3u, 0xcu};
    // clang-format on

    const auto ps_regs = shader_id == 0 ? ps0_regs : ps1_regs;

    // Normally the driver will do a call to `sceGnmSetPsShader350()`, but this function has
    // a check for zero in the upper part of shader address. In our case, the address is a
    // pointer to a stack memory, so the check will likely fail. To workaround it we will
    // repeat set shader functionality here as it is trivial.
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, ps_regs[0],
                                     ps_regs[1]); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 10u, ps_regs[2],
                                     ps_regs[3]); // SPI_SHADER_PGM_RSRC1_PS/SPI_SHADER_PGM_RSRC2_PS
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1c4u, ps_regs[4],
                                          ps_regs[5]); // SPI_SHADER_Z_FORMAT/SPI_SHADER_COL_FORMAT
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b3u, ps_regs[6],
                                          ps_regs[7]); // SPI_PS_INPUT_ENA/SPI_PS_INPUT_ADDR
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b6u, ps_regs[8]);  // SPI_PS_IN_CONTROL
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b8u, ps_regs[9]);  // SPI_BARYC_CNTL
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x203u, ps_regs[10]); // DB_SHADER_CONTROL
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x8fu, ps_regs[11]);  // CB_SHADER_MASK

    WriteNop<11>(cmdbuf);

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetEmbeddedVsShader(u32* cmdbuf, u32 size, u32 shader_id,
                                           u32 shader_modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (shader_id != 0) {
        LOG_ERROR(Lib_GnmDriver, "Unknown shader id {}", shader_id);
        return ORBIS_GNM_ERROR_FAILURE;
    }

    // A fullscreen triangle with one uv set
    // clang-format off
    constexpr static std::array shader_code alignas(256) = {
        0xbeeb03ffu, 0x00000007u, // s_mov_b32     vcc_hi, $0x00000007
        0x36020081u,              // v_and_b32     v1, 1, v0
        0x34020281u,              // v_lshlrev_b32 v1, 1, v1
        0x360000c2u,              // v_and_b32     v0, -2, v0
        0x4a0202c1u,              // v_add_i32     v1, vcc, -1, v1
        0x4a0000c1u,              // v_add_i32     v0, vcc, -1, v0
        0x7e020b01u,              // v_cvt_f32_i32 v1, v1
        0x7e000b00U,              // v_cvt_f32_i32 v0, v0
        0x7e040280u,              // v_mov_b32     v2, 0
        0x7e0602f2u,              // v_mov_b32     v3, 1.0
        0xf80008cfu, 0x03020001u, // exp           pos0, v1, v0, v2, v3 done
        0xf800020fu, 0x03030303u, // exp           param0, v3, v3, v3, v3
        0xbf810000u,              // s_endpgm

        // Binary header
        0x5362724fu, 0x07726468u, 0x00004047u, 0u, 0x47f8c29fu, 0x9b2da5cfu, 0xff7c5b7du, 0x00000017u,
        // VS regs
        0x0fe000f1u, 0u, 0x000c0000u, 4u, 0u, 4u, 0u, 7u,
    };
    // clang-format on

    const auto shader_addr = uintptr_t(shader_code.data()); // Original address is 0xfe000f10
    const static u32 vs_regs[] = {
        u32(shader_addr >> 8), u32(shader_addr >> 40), 0xc0000u, 4, 0, 4, 0, 7};

    // Normally the driver will do a call to `sceGnmSetVsShader()`, but this function has
    // a check for zero in the upper part of shader address. In our case, the address is a
    // pointer to a stack memory, so the check will likely fail. To workaround it we will
    // repeat set shader functionality here as it is trivial.
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x48u, vs_regs[0], vs_regs[1]); // SPI_SHADER_PGM_LO_VS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x4au, vs_regs[2],
                                     vs_regs[3]); // SPI_SHADER_PGM_RSRC1_VS/SPI_SHADER_PGM_RSRC2_VS
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x207u, vs_regs[6]); // PA_CL_VS_OUT_CNTL
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b1u, vs_regs[4]); // SPI_VS_OUT_CONFIG
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1c3u, vs_regs[5]); // SPI_SHADER_POS_FORMAT

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetEsShader(u32* cmdbuf, u32 size, const u32* es_regs, u32 shader_modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size < 0x14) {
        return -1;
    }

    if (!es_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (shader_modifier & 0xfcfffc3f) {
        LOG_ERROR(Lib_GnmDriver, "Invalid modifier mask");
        return -1;
    }

    if (es_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    const u32 var =
        shader_modifier == 0 ? es_regs[2] : ((es_regs[2] & 0xfcfffc3f) | shader_modifier);
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0xc8u, es_regs[0], 0u);  // SPI_SHADER_PGM_LO_ES
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0xcau, var, es_regs[3]); // SPI_SHADER_PGM_RSRC1_ES

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetGsRingSizes(u32 esgs_ring_size, u32 gsvs_ring_size) {
    LOG_TRACE(Lib_GnmDriver, "esgs_ring_size = {:#x}, gsvs_ring_size = {:#x}", esgs_ring_size,
              gsvs_ring_size);
    // Sony libSceGnmDriver validates 1 MB alignment and [4 MB, 8 MB] range.
    constexpr u32 MinRingSize = 0x400000;   // 4 MB
    constexpr u32 MaxRingSize = 0x800000;   // 8 MB
    constexpr u32 RingAlignment = 0x100000; // 1 MB
    if (esgs_ring_size < MinRingSize || esgs_ring_size > MaxRingSize ||
        ((esgs_ring_size & (RingAlignment - 1)) != 0) || gsvs_ring_size < MinRingSize ||
        gsvs_ring_size > MaxRingSize || ((gsvs_ring_size & (RingAlignment - 1)) != 0)) {
        return 0x08000000;
    }
    if (liverpool) {
        liverpool->regs.vgt_esgs_ring_size = esgs_ring_size >> 8;
        liverpool->regs.vgt_gsvs_ring_size = gsvs_ring_size >> 8;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetGsShader(u32* cmdbuf, u32 size, const u32* gs_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size < 0x1d) {
        return -1;
    }

    if (!gs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (gs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x88u, gs_regs[0], 0u); // SPI_SHADER_PGM_LO_GS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x8au, gs_regs[2],
                                     gs_regs[3]); // SPI_SHADER_PGM_RSRC1_GS/SPI_SHADER_PGM_RSRC2_GS
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x2e5u, gs_regs[4]); // VGT_STRMOUT_CONFIG
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x29bu, gs_regs[5]); // VGT_GS_OUT_PRIM_TYPE
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x2e4u, gs_regs[6]); // VGT_GS_INSTANCE_CNT

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetHsShader(u32* cmdbuf, u32 size, const u32* hs_regs, u32 param4) {
    LOG_TRACE(Lib_GnmDriver, "called");
    if (!cmdbuf || size < 0x1E) {
        return -1;
    }

    if (!hs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (hs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x108u, hs_regs[0], 0u); // SPI_SHADER_PGM_LO_HS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x10au, hs_regs[2],
                                     hs_regs[3]); // SPI_SHADER_PGM_RSRC1_HS/SPI_SHADER_PGM_RSRC2_HS
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x286u,
                                          hs_regs[5],                  // VGT_HOS_MAX_TESS_LEVEL
                                          hs_regs[6]);                 // VGT_HOS_MIN_TESS_LEVEL
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x2dbu, hs_regs[4]); // VGT_TF_PARAM
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x2d6u, param4);     // VGT_LS_HS_CONFIG

    // right padding?
    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetLsShader(u32* cmdbuf, u32 size, const u32* ls_regs, u32 shader_modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size < 0x17) {
        return -1;
    }

    if (!ls_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    const auto modifier_mask = ((shader_modifier & 0xfffffc3f) == 0) ? 0xfffffc3f : 0xfcfffc3f;
    if (shader_modifier & modifier_mask) {
        LOG_ERROR(Lib_GnmDriver, "Invalid modifier mask");
        return -1;
    }

    if (ls_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    const u32 var =
        shader_modifier == 0 ? ls_regs[2] : ((ls_regs[2] & modifier_mask) | shader_modifier);
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x148u, ls_regs[0], 0u);  // SPI_SHADER_PGM_LO_LS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x14bu, ls_regs[3]);      // SPI_SHADER_PGM_RSRC2_LS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x14au, var, ls_regs[3]); // SPI_SHADER_PGM_RSRC1_LS

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetPsShader(u32* cmdbuf, u32 size, const u32* ps_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x27) {
        return -1;
    }
    if (!ps_regs) {
        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, 0u,
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x203u, 0u); // DB_SHADER_CONTROL

        WriteNop<0x20>(cmdbuf);
    } else {
        if (ps_regs[1] != 0) {
            LOG_ERROR(Lib_GnmDriver, "Invalid shader address.");
            return -1;
        }

        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, ps_regs[0],
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf =
            PM4CmdSetData::SetShReg(cmdbuf, 10u, ps_regs[2],
                                    ps_regs[3]); // SPI_SHADER_PGM_RSRC1_PS/SPI_SHADER_PGM_RSRC2_PS
        cmdbuf = PM4CmdSetData::SetContextReg(
            cmdbuf, 0x1c4u, ps_regs[4], ps_regs[5]); // SPI_SHADER_Z_FORMAT/SPI_SHADER_COL_FORMAT
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b3u, ps_regs[6],
                                              ps_regs[7]); // SPI_PS_INPUT_ENA/SPI_PS_INPUT_ADDR
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b6u, ps_regs[8]);  // SPI_PS_IN_CONTROL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b8u, ps_regs[9]);  // SPI_BARYC_CNTL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x203u, ps_regs[10]); // DB_SHADER_CONTROL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x8fu, ps_regs[11]);  // CB_SHADER_MASK

        WriteNop<11>(cmdbuf);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetPsShader350(u32* cmdbuf, u32 size, const u32* ps_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x27) {
        return -1;
    }
    if (!ps_regs) {
        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, 0u,
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x203u, 0u);  // DB_SHADER_CONTROL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x8fu, 0xfu); // CB_SHADER_MASK

        WriteNop<0x1d>(cmdbuf);
    } else {
        if (ps_regs[1] != 0) {
            LOG_ERROR(Lib_GnmDriver, "Invalid shader address.");
            return -1;
        }

        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, ps_regs[0],
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf =
            PM4CmdSetData::SetShReg(cmdbuf, 10u, ps_regs[2],
                                    ps_regs[3]); // SPI_SHADER_PGM_RSRC1_PS/SPI_SHADER_PGM_RSRC2_PS
        cmdbuf = PM4CmdSetData::SetContextReg(
            cmdbuf, 0x1c4u, ps_regs[4], ps_regs[5]); // SPI_SHADER_Z_FORMAT/SPI_SHADER_COL_FORMAT
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b3u, ps_regs[6],
                                              ps_regs[7]); // SPI_PS_INPUT_ENA/SPI_PS_INPUT_ADDR
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b6u, ps_regs[8]);  // SPI_PS_IN_CONTROL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b8u, ps_regs[9]);  // SPI_BARYC_CNTL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x203u, ps_regs[10]); // DB_SHADER_CONTROL
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x8fu, ps_regs[11]);  // CB_SHADER_MASK

        WriteNop<11>(cmdbuf);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmSetResourceRegistrationUserMemory() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSetResourceUserData() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSetSpiEnableSqCounters() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSetSpiEnableSqCountersForUnitInstance() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

s32 PS4_SYSV_ABI sceGnmSetupMipStatsReport(void* output_buffer, u32 size_in_bytes,
                                           u8 intervals_between_reports,
                                           u8 num_reports_before_reset, u32 mip_stats_reset_force) {
    LOG_DEBUG(
        Lib_GnmDriver,
        "(STUBBED) output_buffer = {}, size_in_bytes = {:#x}, intervals = {}, num_reports = {}, "
        "force_reset = {}",
        output_buffer, size_in_bytes, intervals_between_reports, num_reports_before_reset,
        mip_stats_reset_force);
    if (!output_buffer ||
        (reinterpret_cast<uintptr_t>(output_buffer) & 0xffffff000000003fULL) != 0) {
        return 0x80000001;
    }
    if (size_in_bytes < 0x1040 || (size_in_bytes & 0x7ff) != 0x40) {
        return 0x80000002;
    }
    std::memset(output_buffer, 0, size_in_bytes);
    *static_cast<u32*>(output_buffer) = 0x40u;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetVgtControl(u32* cmdbuf, u32 size, u32 prim_group_sz_minus_one,
                                     u32 partial_vs_wave_mode, u32 wd_switch_only_on_eop_mode) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size != 3 || (prim_group_sz_minus_one >= 0x100) ||
        ((wd_switch_only_on_eop_mode | partial_vs_wave_mode) >= 2)) {
        return -1;
    }

    if (g_libkernel->sceKernelIsNeoMode()) {
        const u32 wd_switch_on_eop = u32(wd_switch_only_on_eop_mode != 0) << 0x14;
        const u32 switch_on_eoi = u32(wd_switch_only_on_eop_mode == 0) << 0x13;
        const u32 reg_value =
            wd_switch_only_on_eop_mode != 0
                ? (partial_vs_wave_mode & 1) << 0x10 | prim_group_sz_minus_one | wd_switch_on_eop |
                      switch_on_eoi | 0x40000u
                : prim_group_sz_minus_one & 0x1cffffu | wd_switch_on_eop | switch_on_eoi | 0x50000u;
        if (!UseNeoCompatSequences) {
            PM4CmdSetData::SetUconfigReg(cmdbuf, 0x40000258u,
                                         reg_value | 0x600000u); // IA_MULTI_VGT_PARAM
        } else {
            PM4CmdSetData::SetContextReg(cmdbuf, 0x100002aau, reg_value); // IA_MULTI_VGT_PARAM
        }
    } else {
        const u32 reg_value =
            ((partial_vs_wave_mode & 1) << 0x10) | (prim_group_sz_minus_one & 0xffffu);
        PM4CmdSetData::SetContextReg(cmdbuf, 0x2aau, reg_value); // IA_MULTI_VGT_PARAM
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSetVsShader(u32* cmdbuf, u32 size, const u32* vs_regs, u32 shader_modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x1c) {
        return -1;
    }

    if (!vs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (shader_modifier & 0xfcfffc3f) {
        LOG_ERROR(Lib_GnmDriver, "Invalid modifier mask");
        return -1;
    }

    if (vs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    const u32 var = shader_modifier == 0 ? vs_regs[2] : (vs_regs[2] & 0xfcfffc3f) | shader_modifier;
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x48u, vs_regs[0], 0u);   // SPI_SHADER_PGM_LO_VS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x4au, var, vs_regs[3]);  // SPI_SHADER_PGM_RSRC1_VS
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x207u, vs_regs[6]); // PA_CL_VS_OUT_CNTL
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1b1u, vs_regs[4]); // SPI_VS_OUT_CONFIG
    cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x1c3u, vs_regs[5]); // SPI_SHADER_POS_FORMAT

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmSetWaveLimitMultiplier() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmSetWaveLimitMultipliers() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmSpmEndSpm() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmInit() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmInit2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmSetDelay() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmSetMuxRam() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmSetMuxRam2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmSetSelectCounter() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmSetSpmSelects() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmSetSpmSelects2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSpmStartSpm() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttFini() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttFinishTrace() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetBcInfo() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetGpuClocks() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetHiWater() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetStatus() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetTraceCounter() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetTraceWptr() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetWrapCounts() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetWrapCounts2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttGetWritebackLabels() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttInit() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSelectMode() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSelectTarget() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSelectTokens() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetCuPerfMask() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetDceEventWrite() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetHiWater() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetTraceBuffer2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetTraceBuffers() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetUserData() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSetUserdataTimer() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttStartTrace() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttStopTrace() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSwitchTraceBuffer() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttSwitchTraceBuffer2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmSqttWaitForEvent() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

static inline s32 PerformSubmit(u32 count, const u32* dcb_gpu_addrs[], u32* dcb_sizes_in_bytes,
                                const u32* ccb_gpu_addrs[], u32* ccb_sizes_in_bytes) {
    if (DebugState.ShouldPauseInSubmit()) {
        DebugState.PauseGuestThreads();
    }

    if (send_init_packet) {
        if (sdk_version < Common::ElfInfo::FW_200) {
            liverpool->SubmitGfx(InitSequence, {});
        } else if (sdk_version < Common::ElfInfo::FW_400) {
            if (g_libkernel->sceKernelIsNeoMode()) {
                if (!UseNeoCompatSequences) {
                    liverpool->SubmitGfx(InitSequence200Neo, {});
                } else {
                    liverpool->SubmitGfx(InitSequence200NeoCompat, {});
                }
            } else {
                liverpool->SubmitGfx(InitSequence200, {});
            }
        } else {
            if (g_libkernel->sceKernelIsNeoMode()) {
                if (!UseNeoCompatSequences) {
                    liverpool->SubmitGfx(InitSequence350Neo, {});
                } else {
                    liverpool->SubmitGfx(InitSequence350NeoCompat, {});
                }
            } else {
                liverpool->SubmitGfx(InitSequence350, {});
            }
        }
        send_init_packet = false;
    }

    for (auto cbpair = 0u; cbpair < count; ++cbpair) {
        const auto* ccb = ccb_gpu_addrs ? ccb_gpu_addrs[cbpair] : nullptr;
        const auto ccb_size_in_bytes = ccb_sizes_in_bytes ? ccb_sizes_in_bytes[cbpair] : 0;

        const auto dcb_size_dw = dcb_sizes_in_bytes[cbpair] >> 2;
        const auto ccb_size_dw = ccb_size_in_bytes >> 2;

        const auto& dcb_span = std::span{dcb_gpu_addrs[cbpair], dcb_size_dw};
        const auto& ccb_span = std::span{ccb, ccb_size_dw};

        if (DebugState.DumpingCurrentFrame()) {
            static auto last_frame_num = -1LL;
            static u32 seq_num{};
            if (last_frame_num == frames_submitted && cbpair == 0) {
                ++seq_num;
            } else {
                last_frame_num = frames_submitted;
                seq_num = 0u;
            }

            using DebugStateType::QueueType;

            DebugState.PushQueueDump({
                .type = QueueType::dcb,
                .submit_num = seq_num,
                .num2 = cbpair,
                .data = {dcb_span.begin(), dcb_span.end()},
                .base_addr = reinterpret_cast<uintptr_t>(dcb_gpu_addrs[cbpair]),
            });
            DebugState.PushQueueDump({
                .type = QueueType::ccb,
                .submit_num = seq_num,
                .num2 = cbpair,
                .data = {ccb_span.begin(), ccb_span.end()},
                .base_addr = reinterpret_cast<uintptr_t>(ccb),
            });
        }
        liverpool->SubmitGfx(dcb_span, ccb_span);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmSubmitAndFlipCommandBuffers(u32 count, u32* dcb_gpu_addrs[],
                                                   u32* dcb_sizes_in_bytes, u32* ccb_gpu_addrs[],
                                                   u32* ccb_sizes_in_bytes, u32 vo_handle,
                                                   u32 buf_idx, u32 flip_mode, s64 flip_arg) {
    return sceGnmSubmitAndFlipCommandBuffersForWorkload(
        count, count, dcb_gpu_addrs, dcb_sizes_in_bytes, ccb_gpu_addrs, ccb_sizes_in_bytes,
        vo_handle, buf_idx, flip_mode, flip_arg);
}

s32 PS4_SYSV_ABI sceGnmSubmitAndFlipCommandBuffersForWorkload(
    u32 workload, u32 count, u32* dcb_gpu_addrs[], u32* dcb_sizes_in_bytes, u32* ccb_gpu_addrs[],
    u32* ccb_sizes_in_bytes, u32 vo_handle, u32 buf_idx, u32 flip_mode, s64 flip_arg) {
    LOG_DEBUG(Lib_GnmDriver, "called [buf = {}]", buf_idx);

    if (count != 0) {
        if (!dcb_gpu_addrs) {
            LOG_ERROR(Lib_GnmDriver, "dcbGpuAddrs must not be NULL");
            return 0x80d11000;
        }
        if (!dcb_sizes_in_bytes) {
            LOG_ERROR(Lib_GnmDriver, "dcbSizesInBytes must not be NULL");
            return 0x80d11000;
        }
        if (ccb_sizes_in_bytes && !ccb_gpu_addrs) {
            LOG_ERROR(Lib_GnmDriver, "ccbGpuAddrs must not be NULL if ccbSizesInBytes is non-NULL");
            return 0x80d11000;
        }
    }

    for (u32 i = 0; i < count; i++) {
        if (dcb_sizes_in_bytes[i] == 0) {
            LOG_ERROR(Lib_GnmDriver, "Submitting a null DCB {}", i);
            return 0x80d11000;
        }
        if (dcb_sizes_in_bytes[i] > 0x3ffffc) {
            LOG_ERROR(Lib_GnmDriver, "dcbSizesInBytes[{}] ({}) is limited to (2*20)-1 DWORDS", i,
                      dcb_sizes_in_bytes[i]);
            return 0x80d11000;
        }
        if (ccb_sizes_in_bytes && ccb_sizes_in_bytes[i] > 0x3ffffc) {
            LOG_ERROR(Lib_GnmDriver, "ccbSizesInBytes[{}] ({}) is limited to (2*20)-1 DWORDS", i,
                      ccb_sizes_in_bytes[i]);
            return 0x80d11000;
        }
    }

    auto* cmdbuf = dcb_gpu_addrs[count - 1];
    const auto size_dw = dcb_sizes_in_bytes[count - 1] / 4;

    std::scoped_lock lk{m_submit_lock};
    WaitGpuIdle();

    const s32 patch_result =
        PatchFlipRequest(cmdbuf, size_dw, vo_handle, buf_idx, flip_mode, flip_arg, nullptr /*unk*/);
    if (patch_result != ORBIS_OK) {
        return patch_result;
    }

    return PerformSubmit(count, const_cast<const u32**>(dcb_gpu_addrs), dcb_sizes_in_bytes,
                         const_cast<const u32**>(ccb_gpu_addrs), ccb_sizes_in_bytes);
}

s32 PS4_SYSV_ABI sceGnmSubmitCommandBuffersForWorkload(u32 workload, u32 count,
                                                       const u32* dcb_gpu_addrs[],
                                                       u32* dcb_sizes_in_bytes,
                                                       const u32* ccb_gpu_addrs[],
                                                       u32* ccb_sizes_in_bytes) {
    HLE_TRACE;
    LOG_DEBUG(Lib_GnmDriver, "called");

    if (!dcb_gpu_addrs || !dcb_sizes_in_bytes) {
        LOG_ERROR(Lib_GnmDriver, "dcbGpuAddrs and dcbSizesInBytes must not be NULL");
        return 0x80d11000;
    }

    for (u32 i = 0; i < count; i++) {
        if (dcb_sizes_in_bytes[i] == 0) {
            LOG_ERROR(Lib_GnmDriver, "Submitting a null DCB {}", i);
            return 0x80d11000;
        }
        if (dcb_sizes_in_bytes[i] > 0x3ffffc) {
            LOG_ERROR(Lib_GnmDriver, "dcbSizesInBytes[{}] ({}) is limited to (2*20)-1 DWORDS", i,
                      dcb_sizes_in_bytes[i]);
            return 0x80d11000;
        }
        if (ccb_sizes_in_bytes && ccb_sizes_in_bytes[i] > 0x3ffffc) {
            LOG_ERROR(Lib_GnmDriver, "ccbSizesInBytes[{}] ({}) is limited to (2*20)-1 DWORDS", i,
                      ccb_sizes_in_bytes[i]);
            return 0x80d11000;
        }
    }

    std::scoped_lock lk{m_submit_lock};
    WaitGpuIdle();

    return PerformSubmit(count, const_cast<const u32**>(dcb_gpu_addrs), dcb_sizes_in_bytes,
                         const_cast<const u32**>(ccb_gpu_addrs), ccb_sizes_in_bytes);
}

s32 PS4_SYSV_ABI sceGnmSubmitCommandBuffers(u32 count, const u32* dcb_gpu_addrs[],
                                            u32* dcb_sizes_in_bytes, const u32* ccb_gpu_addrs[],
                                            u32* ccb_sizes_in_bytes) {
    return sceGnmSubmitCommandBuffersForWorkload(count, count, dcb_gpu_addrs, dcb_sizes_in_bytes,
                                                 ccb_gpu_addrs, ccb_sizes_in_bytes);
}

s32 PS4_SYSV_ABI sceGnmSubmitDone() {
    HLE_TRACE;
    LOG_DEBUG(Lib_GnmDriver, "called");
    std::scoped_lock lk{m_submit_lock};
    WaitGpuIdle();
    if (!liverpool->IsGpuIdle()) {
        submission_lock = true;
    }
    liverpool->SubmitDone();
    send_init_packet = true;
    ++frames_submitted;
    DebugState.IncGnmFrameNum();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmUnmapComputeQueue(u32 vqid) {
    liverpool->asc_queues.Erase(Common::SlotId{vqid - 1});
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmUnregisterAllResourcesForOwner() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmUnregisterOwnerAndResources() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmUnregisterResource() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

s32 PS4_SYSV_ABI sceGnmUpdateGsShader(u32* cmdbuf, u32 size, const u32* gs_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size < 0x1d) {
        return -1;
    }

    if (!gs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (gs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x88u, gs_regs[0], 0u); // SPI_SHADER_PGM_LO_GS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x8au, gs_regs[2],
                                     gs_regs[3]); // SPI_SHADER_PGM_RSRC1_GS/SPI_SHADER_PGM_RSRC2_GS
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e02e5u,
                                           gs_regs[4]);
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e029bu,
                                           gs_regs[5]);
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e02e4u,
                                           gs_regs[6]);

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmUpdateHsShader(u32* cmdbuf, u32 size, const u32* hs_regs, u32 ls_hs_config) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x1c) {
        return -1;
    }

    if (!hs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (hs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x108u, hs_regs[0],
                                     0u); // SPI_SHADER_PGM_LO_HS/SPI_SHADER_PGM_HI_HS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x10au, hs_regs[2],
                                     hs_regs[3]); // SPI_SHADER_PGM_RSRC1_HS/SPI_SHADER_PGM_RSRC1_LS
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(
        cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e0286u, hs_regs[5],
        hs_regs[6]); // VGT_HOS_MAX_TESS_LEVEL/VGT_HOS_MIN_TESS_LEVEL update
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e02dbu,
                                           hs_regs[4]); // VGT_TF_PARAM update
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e02d6u,
                                           ls_hs_config); // VGT_LS_HS_CONFIG update

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmUpdatePsShader(u32* cmdbuf, u32 size, const u32* ps_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x27) {
        return -1;
    }
    if (!ps_regs) {
        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, 0u,
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e0203u,
                                               0u); // DB_SHADER_CONTROL update
        WriteNop<0x20>(cmdbuf);
    } else {
        if (ps_regs[1] != 0) {
            LOG_ERROR(Lib_GnmDriver, "Invalid shader address.");
            return -1;
        }

        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, ps_regs[0],
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf =
            PM4CmdSetData::SetShReg(cmdbuf, 10u, ps_regs[2],
                                    ps_regs[3]); // SPI_SHADER_PGM_RSRC1_PS/SPI_SHADER_PGM_RSRC2_PS
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(
            cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01c4u, ps_regs[4],
            ps_regs[5]); // SPI_SHADER_Z_FORMAT/SPI_SHADER_COL_FORMAT update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(
            cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b3u, ps_regs[6],
            ps_regs[7]); // SPI_PS_INPUT_ENA/SPI_PS_INPUT_ADDR update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b6u,
                                               ps_regs[8]); // SPI_PS_IN_CONTROL update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b8u,
                                               ps_regs[9]); // SPI_BARYC_CNTL update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e0203u,
                                               ps_regs[10]); // DB_SHADER_CONTROL update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e008fu,
                                               ps_regs[11]); // CB_SHADER_MASK update

        WriteNop<11>(cmdbuf);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmUpdatePsShader350(u32* cmdbuf, u32 size, const u32* ps_regs) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x27) {
        return -1;
    }
    if (!ps_regs) {
        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, 0u,
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e0203u,
                                               0u);                 // DB_SHADER_CONTROL update
        cmdbuf = PM4CmdSetData::SetContextReg(cmdbuf, 0x8fu, 0xfu); // CB_SHADER_MASK

        WriteNop<0x1d>(cmdbuf);
    } else {
        if (ps_regs[1] != 0) {
            LOG_ERROR(Lib_GnmDriver, "Invalid shader address.");
            return -1;
        }

        cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 8u, ps_regs[0],
                                         0u); // SPI_SHADER_PGM_LO_PS/SPI_SHADER_PGM_HI_PS
        cmdbuf =
            PM4CmdSetData::SetShReg(cmdbuf, 10u, ps_regs[2],
                                    ps_regs[3]); // SPI_SHADER_PGM_RSRC1_PS/SPI_SHADER_PGM_RSRC2_PS
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(
            cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01c4u, ps_regs[4],
            ps_regs[5]); // SPI_SHADER_Z_FORMAT/SPI_SHADER_COL_FORMAT update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(
            cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b3u, ps_regs[6],
            ps_regs[7]); // SPI_PS_INPUT_ENA/SPI_PS_INPUT_ADDR update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b6u,
                                               ps_regs[8]); // SPI_PS_IN_CONTROL update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b8u,
                                               ps_regs[9]); // SPI_BARYC_CNTL update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e0203u,
                                               ps_regs[10]); // DB_SHADER_CONTROL update
        cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e008fu,
                                               ps_regs[11]); // CB_SHADER_MASK update

        WriteNop<11>(cmdbuf);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmUpdateVsShader(u32* cmdbuf, u32 size, const u32* vs_regs,
                                      u32 shader_modifier) {
    LOG_TRACE(Lib_GnmDriver, "called");

    if (!cmdbuf || size <= 0x1c) {
        return -1;
    }

    if (!vs_regs) {
        LOG_ERROR(Lib_GnmDriver, "Null pointer passed as argument");
        return -1;
    }

    if (shader_modifier & 0xfcfffc3f) {
        LOG_ERROR(Lib_GnmDriver, "Invalid modifier mask");
        return -1;
    }

    if (vs_regs[1] != 0) {
        LOG_ERROR(Lib_GnmDriver, "Invalid shader address");
        return -1;
    }

    const u32 var =
        shader_modifier == 0 ? vs_regs[2] : ((vs_regs[2] & 0xfcfffc3f) | shader_modifier);
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x48u, vs_regs[0], 0u);  // SPI_SHADER_PGM_LO_VS
    cmdbuf = PM4CmdSetData::SetShReg(cmdbuf, 0x4au, var, vs_regs[3]); // SPI_SHADER_PGM_RSRC1_VS
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e0207u,
                                           vs_regs[6]); // PA_CL_VS_OUT_CNTL update
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01b1u,
                                           vs_regs[4]); // PA_CL_VS_OUT_CNTL update
    cmdbuf = WritePacket<PM4ItOpcode::Nop>(cmdbuf, PM4ShaderType::ShaderGraphics, 0xc01e01c3u,
                                           vs_regs[5]); // PA_CL_VS_OUT_CNTL update

    WriteNop<11>(cmdbuf);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceGnmValidateCommandBuffers() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateDisableDiagnostics() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateDisableDiagnostics2() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateDispatchCommandBuffers() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateDrawCommandBuffers() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateGetDiagnosticInfo() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateGetDiagnostics() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidateGetVersion() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return 0;
}

bool PS4_SYSV_ABI sceGnmValidateOnSubmitEnabled() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return false;
}

int PS4_SYSV_ABI sceGnmValidateResetState() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceGnmValidationRegisterMemoryCheckCallback() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_VALIDATION_NOT_ENABLED;
}

int PS4_SYSV_ABI sceRazorCaptureCommandBuffersOnlyImmediate() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_CAPTURE_FAILED_INTERNAL;
}

int PS4_SYSV_ABI sceRazorCaptureCommandBuffersOnlySinceLastFlip() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_CAPTURE_FAILED_INTERNAL;
}

int PS4_SYSV_ABI sceRazorCaptureImmediate() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_CAPTURE_FAILED_INTERNAL;
}

int PS4_SYSV_ABI sceRazorCaptureSinceLastFlip() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_CAPTURE_FAILED_INTERNAL;
}

bool PS4_SYSV_ABI sceRazorIsLoaded() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return false;
}

int PS4_SYSV_ABI Func_063D065A2D6359C3() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_0CABACAFB258429D() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_150CF336FC2E99A3() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_17CA687F9EE52D49() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_1870B89F759C6B45() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_26F9029EF68A955E() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_301E3DBBAB092DB0() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_30BAFE172AF17FEF() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerSetGlobalTrapMask() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_40FEEF0C6534C434() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmPaAreFlipCallbacksEnabled() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_4774D83BB4DDBF9A() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_50678F1CCEEB9A00() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerResumeAllWavefronts() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_5A9C52C83138AE6B() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerGetGlobalTrapMask() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_725A36DEBB60948D() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_8021A502FA61B9BB() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_9D002FE0FA40F0E6() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerSetGlobalTrapHandler() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_A2D7EC7A7BCF79B3() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_AA12A3CB8990854A() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerClearGlobalTrapHandler() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_B0A8688B679CB42D() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_B489020B5157A5FF() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_BADE7B4C199140DD() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_D1511B9DCFFB3DD9() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_D53446649B02E58E() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_D8B6E8E28E1EF0A3() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_D93D733A19DD7454() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerStallWavefrontCreation() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebuggerHaltAllWavefronts() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_ECB4C6BA41FE3350() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDebugModuleReset() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmDebugReset() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmIsDebugResetAvailable() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceGnmDrawInitToDefaultContextStateInternalCommand(u32* cmdbuf, u32 size) {
    LOG_TRACE(Lib_GnmDriver, "called");
    if (sdk_version >= Common::ElfInfo::FW_400) {
        return sceGnmDrawInitToDefaultContextState400(cmdbuf, size);
    }
    return sceGnmDrawInitToDefaultContextState(cmdbuf, size);
}

int PS4_SYSV_ABI sceGnmDrawInitToDefaultContextStateInternalSize() {
    LOG_TRACE(Lib_GnmDriver, "called");
    if (sdk_version >= Common::ElfInfo::FW_400) {
        return 0x100;
    }
    return 0x20;
}

int PS4_SYSV_ABI sceGnmFindResources() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmGetResourceRegistrationBuffers() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI sceGnmRegisterOwnerForSystem() {
    LOG_TRACE(Lib_GnmDriver, "called");
    // Not available in retail firmware
    return ORBIS_GNM_ERROR_FAILURE;
}

int PS4_SYSV_ABI Func_1C43886B16EE5530() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_81037019ECCD0E01() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_BFB41C057478F0BF() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_E51D44DB8151238C() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_F916890425496553() {
    LOG_ERROR(Lib_GnmDriver, "(STUBBED) called");
    return ORBIS_OK;
}

static s32 PS4_SYSV_ABI InitializeGnmDriver(u64, const void*, void*) {
    PAddr phys_addr{};
    s32 result = g_libkernel->sceKernelAllocateDirectMemory(
        0, g_libkernel->sceKernelGetDirectMemorySize(), 0x10000, 0x10000, 3, &phys_addr);
    if (result != ORBIS_OK) {
        return result;
    }

    VAddr addr = 0xfe0000000;
    result = g_libkernel->sceKernelMapNamedDirectMemory(&addr, 0x10000, 0x13, 0, phys_addr, 0x10000,
                                                        "SceGnmDriver");
    if (result != ORBIS_OK) {
        return result;
    }

    const s32 sdk_result = g_libkernel->sceKernelGetCompiledSdkVersion(&sdk_version);
    if (sdk_result != ORBIS_OK) {
        sdk_version = 0;
    }

    if (EmulatorSettings.IsCopyGpuBuffers()) {
        liverpool->ReserveCopyBufferSpace();
    }

    Platform::IrqC::Instance()->Register(Platform::InterruptId::GpuIdle, ResetSubmissionLock,
                                         nullptr);
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);

    LOG_INFO(Lib_GnmDriver, "Initializing presenter");
    liverpool = std::make_unique<AmdGpu::Liverpool>();
    presenter = std::make_unique<Vulkan::Presenter>(*g_window, liverpool.get());

    module.dt_init = InitializeGnmDriver;
    auto& lib = module.AddLibrary("libSceGnmDriver", 1, "libSceGnmDriver");
    lib.Export<&sceGnmAddEqEvent>("b0xyllnVY-I");
    lib.Export<&sceGnmAreSubmitsAllowed>("b08AgtPlHPg");
    lib.Export<&sceGnmBeginWorkload>("ihxrbsoSKWc");
    lib.Export<&sceGnmComputeWaitOnAddress>("ffrNQOshows");
    lib.Export<&sceGnmComputeWaitSemaphore>("EJapNl2+pgU");
    lib.Export<&sceGnmCreateWorkloadStream>("5udAm+6boVg");
    lib.Export<&sceGnmDebuggerGetAddressWatch>("jwCEzr7uEP4");
    lib.Export<&sceGnmDebuggerHaltWavefront>("PNf0G7gvFHQ");
    lib.Export<&sceGnmDebuggerReadGds>("nO-tMnaxJiE");
    lib.Export<&sceGnmDebuggerReadSqIndirectRegister>("t0HIQWnvK9E");
    lib.Export<&sceGnmDebuggerResumeWavefront>("HsLtF4jKe48");
    lib.Export<&sceGnmDebuggerResumeWavefrontCreation>("JRKSSV0YzwA");
    lib.Export<&sceGnmDebuggerSetAddressWatch>("jpTMyYB8UBI");
    lib.Export<&sceGnmDebuggerWriteGds>("MJG69Q7ti+s");
    lib.Export<&sceGnmDebuggerWriteSqIndirectRegister>("PaFw9w6f808");
    lib.Export<&sceGnmDebugHardwareStatus>("qpGITzPE+Zc");
    lib.Export<&sceGnmDeleteEqEvent>("PVT+fuoS9gU");
    lib.Export<&sceGnmDestroyWorkloadStream>("UtObDRQiGbs");
    lib.Export<&sceGnmDingDong>("bX5IbRvECXk");
    lib.Export<&sceGnmDingDongForWorkload>("byXlqupd8cE");
    lib.Export<&sceGnmDisableMipStatsReport>("HHo1BAljZO8");
    lib.Export<&sceGnmDispatchDirect>("0BzLGljcwBo");
    lib.Export<&sceGnmDispatchIndirect>("Z43vKp5k7r0");
    lib.Export<&sceGnmDispatchIndirectOnMec>("wED4ZXCFJT0");
    lib.Export<&sceGnmDispatchInitDefaultHardwareState>("nF6bFRUBRAU");
    lib.Export<&sceGnmDrawIndex>("HlTPoZ-oY7Y");
    lib.Export<&sceGnmDrawIndexAuto>("GGsn7jMTxw4");
    lib.Export<&sceGnmDrawIndexIndirect>("ED9-Fjr8Ta4");
    lib.Export<&sceGnmDrawIndexIndirectCountMulti>("thbPcG7E7qk");
    lib.Export<&sceGnmDrawIndexIndirectMulti>("5q95ravnueg");
    lib.Export<&sceGnmDrawIndexMultiInstanced>("jHdPvIzlpKc");
    lib.Export<&sceGnmDrawIndexOffset>("oYM+YzfCm2Y");
    lib.Export<&sceGnmDrawIndirect>("4v+otIIdjqg");
    lib.Export<&sceGnmDrawIndirectCountMulti>("cUCo8OvArrw");
    lib.Export<&sceGnmDrawIndirectMulti>("f5QQLp9rzGk");
    lib.Export<&sceGnmDrawInitDefaultHardwareState>("Idffwf3yh8s");
    lib.Export<&sceGnmDrawInitDefaultHardwareState175>("QhnyReteJ1M");
    lib.Export<&sceGnmDrawInitDefaultHardwareState200>("0H2vBYbTLHI");
    lib.Export<&sceGnmDrawInitDefaultHardwareState350>("yb2cRhagD1I");
    lib.Export<&sceGnmDrawInitToDefaultContextState>("8lH54sfjfmU");
    lib.Export<&sceGnmDrawInitToDefaultContextState400>("im2ZuItabu4");
    lib.Export<&sceGnmDrawOpaqueAuto>("stDSYW2SBVM");
    lib.Export<&sceGnmDriverCaptureInProgress>("TLV4mswiZ4A");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterface>("ODEeJ1GfDtE");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterfaceForGpuDebugger>("4LSXsEKPTsE");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterfaceForGpuException>("MpncRjHNYRE");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterfaceForHDRScopes>("EwjWGcIOgeM");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterfaceForReplay>("3EXdrVC7WFk");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterfaceForResourceRegistration>("P9iKqxAGeck");
    lib.Export<&sceGnmDriverInternalRetrieveGnmInterfaceForValidation>("t-vIc5cTEzg");
    lib.Export<&sceGnmDriverInternalVirtualQuery>("BvvO8Up88Zc");
    lib.Export<&sceGnmDriverTraceInProgress>("R6z1xM3pW-w");
    lib.Export<&sceGnmDriverTriggerCapture>("d88anrgNoKY");
    lib.Export<&sceGnmEndWorkload>("Fa3x75OOLRA");
    lib.Export<&sceGnmFindResourcesPublic>("4Mv9OXypBG8");
    lib.Export<&sceGnmFlushGarlic>("iBt3Oe00Kvc");
    lib.Export<&sceGnmGetCoredumpAddress>("GviyYfFQIkc");
    lib.Export<&sceGnmGetCoredumpMode>("meiO-5ZCVIE");
    lib.Export<&sceGnmGetCoredumpProtectionFaultTimestamp>("O-7nHKgcNSQ");
    lib.Export<&sceGnmGetDbgGcHandle>("bSJFzejYrJI");
    lib.Export<&sceGnmGetDebugTimestamp>("pd4C7da6sEg");
    lib.Export<&sceGnmGetEqEventType>("UoYY0DWMC0U");
    lib.Export<&sceGnmGetEqTimeStamp>("H7-fgvEutM0");
    lib.Export<&sceGnmGetGpuBlockStatus>("oL4hGI1PMpw");

    lib.Export<&sceGnmGetGpuCoreClockFrequency>("Fwvh++m9IQI");
    lib.Export<&sceGnmGetGpuInfoStatus>("tZCSL5ulnB4");
    lib.Export<&sceGnmGetLastWaitedAddress>("iFirFzgYsvw");
    lib.Export<&sceGnmGetNumTcaUnits>("KnldROUkWJY");
    lib.Export<&sceGnmGetOffChipTessellationBufferSize>("FFVZcCu3zWU");
    lib.Export<&sceGnmGetOwnerName>("QJjPjlmPAL0");
    lib.Export<&sceGnmGetPhysicalCounterFromVirtualized>("dewXw5roLs0");
    lib.Export<&sceGnmGetProtectionFaultTimeStamp>("fzJdEihTFV4");
    lib.Export<&sceGnmGetResourceBaseAddressAndSizeInBytes>("4PKnYXOhcx4");
    lib.Export<&sceGnmGetResourceName>("O0S96YnD04U");
    lib.Export<&sceGnmGetResourceShaderGuid>("UBv7FkVfzcQ");
    lib.Export<&sceGnmGetResourceType>("bdqdvIkLPIU");
    lib.Export<&sceGnmGetResourceUserData>("UoBuWAhKk7U");
    lib.Export<&sceGnmGetShaderProgramBaseAddress>("nEyFbYUloIM");
    lib.Export<&sceGnmGetShaderStatus>("k7iGTvDQPLQ");
    lib.Export<&sceGnmGetTheTessellationFactorRingBufferBaseAddress>("ln33zjBrfjk");
    lib.Export<&sceGnmGpuPaDebugEnter>("QLdG7G-PBZo");
    lib.Export<&sceGnmGpuPaDebugLeave>("tVEdZe3wlbY");
    lib.Export<&sceGnmInsertDingDongMarker>("NfvOrNzy6sk");
    lib.Export<&sceGnmInsertPopMarker>("7qZVNgEu+SY");
    lib.Export<&sceGnmInsertPushColorMarker>("aPIZJTXC+cU");
    lib.Export<&sceGnmInsertPushMarker>("W1Etj-jlW7Y");
    lib.Export<&sceGnmInsertSetColorMarker>("aj3L-iaFmyk");
    lib.Export<&sceGnmInsertSetMarker>("jiItzS6+22g");
    lib.Export<&sceGnmInsertThreadTraceMarker>("URDgJcXhQOs");
    lib.Export<&sceGnmInsertWaitFlipDone>("1qXLHIpROPE");
    lib.Export<&sceGnmIsCoredumpValid>("HRyNHoAjb6E");
    lib.Export<&sceGnmIsUserPaEnabled>("jg33rEKLfVs");
    lib.Export<&sceGnmLogicalCuIndexToPhysicalCuIndex>("26PM5Mzl8zc");
    lib.Export<&sceGnmLogicalCuMaskToPhysicalCuMask>("RU74kek-N0c");
    lib.Export<&sceGnmLogicalTcaUnitToPhysical>("Kl0Z3LH07QI");
    lib.Export<&sceGnmMapComputeQueue>("29oKvKXzEZo");
    lib.Export<&sceGnmMapComputeQueueWithPriority>("A+uGq+3KFtQ");
    lib.Export<&sceGnmPaDisableFlipCallbacks>("+N+wrSYBLIw");
    lib.Export<&sceGnmPaEnableFlipCallbacks>("8WDA9RiXLaw");
    lib.Export<&sceGnmPaHeartbeat>("tNuT48mApTc");
    lib.Export<&sceGnmQueryResourceRegistrationUserMemoryRequirements>("6IMbpR7nTzA");
    lib.Export<&sceGnmRaiseUserExceptionEvent>("+rJnw2e9O+0");
    lib.Export<&sceGnmRegisterGdsResource>("9Mv61HaMhfA");
    lib.Export<&sceGnmRegisterGnmLiveCallbackConfig>("t7-VbMosbR4");
    lib.Export<&sceGnmRegisterOwner>("ZFqKFl23aMc");
    lib.Export<&sceGnmRegisterResource>("nvEwfYAImTs");
    lib.Export<&sceGnmRequestFlipAndSubmitDone>("gObODli-OH8");
    lib.Export<&sceGnmRequestFlipAndSubmitDoneForWorkload>("6YRHhh5mHCs");
    lib.Export<&sceGnmRequestMipStatsReportAndReset>("f85orjx7qts");
    lib.Export<&sceGnmResetVgtControl>("MYRtYhojKdA");
    lib.Export<&sceGnmSdmaClose>("hS0MKPRdNr0");
    lib.Export<&sceGnmSdmaConstFill>("31G6PB2oRYQ");
    lib.Export<&sceGnmSdmaCopyLinear>("Lg2isla2XeQ");
    lib.Export<&sceGnmSdmaCopyTiled>("-Se2FY+UTsI");
    lib.Export<&sceGnmSdmaCopyWindow>("OlFgKnBsALE");
    lib.Export<&sceGnmSdmaFlush>("LQQN0SwQv8c");
    lib.Export<&sceGnmSdmaGetMinCmdSize>("suUlSjWr7CE");
    lib.Export<&sceGnmSdmaOpen>("5AtqyMgO7fM");
    lib.Export<&sceGnmSetCsShader>("KXltnCwEJHQ");
    lib.Export<&sceGnmSetCsShaderWithModifier>("Kx-h-nWQJ8A");
    lib.Export<&sceGnmSetEmbeddedPsShader>("X9Omw9dwv5M");
    lib.Export<&sceGnmSetEmbeddedVsShader>("+AFvOEXrKJk");
    lib.Export<&sceGnmSetEsShader>("FUHG8sQ3R58");
    lib.Export<&sceGnmSetGsRingSizes>("jtkqXpAOY6w");
    lib.Export<&sceGnmSetGsShader>("UJwNuMBcUAk");
    lib.Export<&sceGnmSetHsShader>("VJNjFtqiF5w");
    lib.Export<&sceGnmSetLsShader>("vckdzbQ46SI");
    lib.Export<&sceGnmSetPsShader>("bQVd5YzCal0");

    lib.Export<&sceGnmSetPsShader350>("5uFKckiJYRM");
    lib.Export<&sceGnmSetResourceRegistrationUserMemory>("q-qhDxP67Hg");
    lib.Export<&sceGnmSetResourceUserData>("K3BKBBYKUSE");
    lib.Export<&sceGnmSetSpiEnableSqCounters>("0O3xxFaiObw");
    lib.Export<&sceGnmSetSpiEnableSqCountersForUnitInstance>("lN7Gk-p9u78");
    lib.Export<&sceGnmSetupMipStatsReport>("+xuDhxlWRPg");
    lib.Export<&sceGnmSetVgtControl>("cFCp0NX8wf0");
    lib.Export<&sceGnmSetVsShader>("gAhCn6UiU4Y");
    lib.Export<&sceGnmSetWaveLimitMultiplier>("y+iI2lkX+qI");
    lib.Export<&sceGnmSetWaveLimitMultipliers>("XiyzNZ9J4nQ");
    lib.Export<&sceGnmSpmEndSpm>("kkn+iy-mhyg");
    lib.Export<&sceGnmSpmInit>("aqhuK2Mj4X4");
    lib.Export<&sceGnmSpmInit2>("KHpZ9hJo1c0");
    lib.Export<&sceGnmSpmSetDelay>("QEsMC+M3yjE");
    lib.Export<&sceGnmSpmSetMuxRam>("hljMAxTLNF0");
    lib.Export<&sceGnmSpmSetMuxRam2>("bioGsp74SLM");
    lib.Export<&sceGnmSpmSetSelectCounter>("cMWWYeqQQlM");
    lib.Export<&sceGnmSpmSetSpmSelects>("-zJi8Vb4Du4");
    lib.Export<&sceGnmSpmSetSpmSelects2>("xTsOqp-1bE4");
    lib.Export<&sceGnmSpmStartSpm>("AmmYLcJGTl0");
    lib.Export<&sceGnmSqttFini>("UHDiSFDxNao");
    lib.Export<&sceGnmSqttFinishTrace>("a3tLC56vwug");
    lib.Export<&sceGnmSqttGetBcInfo>("L-owl1dSKKg");
    lib.Export<&sceGnmSqttGetGpuClocks>("LQtzqghKQm4");
    lib.Export<&sceGnmSqttGetHiWater>("wYN5mmv6Ya8");
    lib.Export<&sceGnmSqttGetStatus>("9X4SkENMS0M");
    lib.Export<&sceGnmSqttGetTraceCounter>("lbMccQM2iqc");
    lib.Export<&sceGnmSqttGetTraceWptr>("DYAC6JUeZvM");
    lib.Export<&sceGnmSqttGetWrapCounts>("pS2tjBxzJr4");
    lib.Export<&sceGnmSqttGetWrapCounts2>("rXV8az6X+fM");
    lib.Export<&sceGnmSqttGetWritebackLabels>("ARS+TNLopyk");
    lib.Export<&sceGnmSqttInit>("X6yCBYPP7HA");
    lib.Export<&sceGnmSqttSelectMode>("2IJhUyK8moE");
    lib.Export<&sceGnmSqttSelectTarget>("QA5h6Gh3r60");
    lib.Export<&sceGnmSqttSelectTokens>("F5XJY1XHa3Y");
    lib.Export<&sceGnmSqttSetCuPerfMask>("wJtaTpNZfH4");
    lib.Export<&sceGnmSqttSetDceEventWrite>("kY4dsQh+SH4");
    lib.Export<&sceGnmSqttSetHiWater>("7XRH1CIfNpI");
    lib.Export<&sceGnmSqttSetTraceBuffer2>("05YzC2r3hHo");
    lib.Export<&sceGnmSqttSetTraceBuffers>("ASUric-2EnI");
    lib.Export<&sceGnmSqttSetUserData>("gPxYzPp2wlo");
    lib.Export<&sceGnmSqttSetUserdataTimer>("d-YcZX7SIQA");
    lib.Export<&sceGnmSqttStartTrace>("ru8cb4he6O8");
    lib.Export<&sceGnmSqttStopTrace>("gVuGo1nBnG8");
    lib.Export<&sceGnmSqttSwitchTraceBuffer>("OpyolX6RwS0");
    lib.Export<&sceGnmSqttSwitchTraceBuffer2>("dl5u5eGBgNk");
    lib.Export<&sceGnmSqttWaitForEvent>("QLzOwOF0t+A");
    lib.Export<&sceGnmSubmitAndFlipCommandBuffers>("xbxNatawohc");
    lib.Export<&sceGnmSubmitAndFlipCommandBuffersForWorkload>("Ga6r7H6Y0RI");
    lib.Export<&sceGnmSubmitCommandBuffers>("zwY0YV91TTI");
    lib.Export<&sceGnmSubmitCommandBuffersForWorkload>("jRcI8VcgTz4");
    lib.Export<&sceGnmSubmitDone>("yvZ73uQUqrk");
    lib.Export<&sceGnmUnmapComputeQueue>("ArSg-TGinhk");
    lib.Export<&sceGnmUnregisterAllResourcesForOwner>("yhFCnaz5daw");
    lib.Export<&sceGnmUnregisterOwnerAndResources>("fhKwCVVj9nk");
    lib.Export<&sceGnmUnregisterResource>("k8EXkhIP+lM");
    lib.Export<&sceGnmUpdateGsShader>("nLM2i2+65hA");
    lib.Export<&sceGnmUpdateHsShader>("GNlx+y7xPdE");
    lib.Export<&sceGnmUpdatePsShader>("4MgRw-bVNQU");
    lib.Export<&sceGnmUpdatePsShader350>("mLVL7N7BVBg");
    lib.Export<&sceGnmUpdateVsShader>("V31V01UiScY");
    lib.Export<&sceGnmValidateCommandBuffers>("iCO804ZgzdA");
    lib.Export<&sceGnmValidateDisableDiagnostics>("SXw4dZEkgpA");
    lib.Export<&sceGnmValidateDisableDiagnostics2>("BgM3t3LvcNk");

    lib.Export<&sceGnmValidateDispatchCommandBuffers>("qGP74T5OWJc");
    lib.Export<&sceGnmValidateDrawCommandBuffers>("hsZPf1lON7E");
    lib.Export<&sceGnmValidateGetDiagnosticInfo>("RX7XCNSaL6I");
    lib.Export<&sceGnmValidateGetDiagnostics>("5SHGNwLXBV4");
    lib.Export<&sceGnmValidateGetVersion>("HzMN7ANqYEc");
    lib.Export<&sceGnmValidateOnSubmitEnabled>("rTIV11nMQuM");
    lib.Export<&sceGnmValidateResetState>("MBMa6EFu4Ko");
    lib.Export<&sceGnmValidationRegisterMemoryCheckCallback>("Q7t4VEYLafI");
    lib.Export<&sceRazorCaptureCommandBuffersOnlyImmediate>("xeTLfxVIQO4");
    lib.Export<&sceRazorCaptureCommandBuffersOnlySinceLastFlip>("9thMn+uB1is");
    lib.Export<&sceRazorCaptureImmediate>("u9YKpRRHe-M");
    lib.Export<&sceRazorCaptureSinceLastFlip>("4UFagYlfuAM");
    lib.Export<&sceRazorIsLoaded>("f33OrruQYbM");
    lib.Export<&Func_063D065A2D6359C3>("Bj0GWi1jWcM");
    lib.Export<&Func_0CABACAFB258429D>("DKusr7JYQp0");
    lib.Export<&Func_150CF336FC2E99A3>("FQzzNvwumaM");
    lib.Export<&Func_17CA687F9EE52D49>("F8pof57lLUk");
    lib.Export<&Func_1870B89F759C6B45>("GHC4n3Wca0U");
    lib.Export<&Func_26F9029EF68A955E>("JvkCnvaKlV4");
    lib.Export<&Func_301E3DBBAB092DB0>("MB49u6sJLbA");
    lib.Export<&Func_30BAFE172AF17FEF>("MLr+Fyrxf+8");
    lib.Export<&sceGnmDebuggerSetGlobalTrapMask>("Pmo+ggPZUxc");
    lib.Export<&Func_40FEEF0C6534C434>("QP7vDGU0xDQ");
    lib.Export<&sceGnmPaAreFlipCallbacksEnabled>("QWuQed5Mus4");
    lib.Export<&Func_4774D83BB4DDBF9A>("R3TYO7Tdv5o");
    lib.Export<&Func_50678F1CCEEB9A00>("UGePHM7rmgA");
    lib.Export<&sceGnmDebuggerResumeAllWavefronts>("VKLsX6TGJBM");
    lib.Export<&Func_5A9C52C83138AE6B>("WpxSyDE4rms");
    lib.Export<&sceGnmDebuggerGetGlobalTrapMask>("XSIZOjHqEUI");
    lib.Export<&Func_725A36DEBB60948D>("clo23rtglI0");
    lib.Export<&Func_8021A502FA61B9BB>("gCGlAvphubs");
    lib.Export<&Func_9D002FE0FA40F0E6>("nQAv4PpA8OY");
    lib.Export<&sceGnmDebuggerSetGlobalTrapHandler>("nSl-NqcCi3E");
    lib.Export<&Func_A2D7EC7A7BCF79B3>("otfsenvPebM");
    lib.Export<&Func_AA12A3CB8990854A>("qhKjy4mQhUo");
    lib.Export<&sceGnmDebuggerClearGlobalTrapHandler>("rcjdwAUCC8Y");
    lib.Export<&Func_B0A8688B679CB42D>("sKhoi2ectC0");
    lib.Export<&Func_B489020B5157A5FF>("tIkCC1FXpf8");
    lib.Export<&Func_BADE7B4C199140DD>("ut57TBmRQN0");
    lib.Export<&Func_D1511B9DCFFB3DD9>("0VEbnc-7Pdk");
    lib.Export<&Func_D53446649B02E58E>("1TRGZJsC5Y4");
    lib.Export<&Func_D8B6E8E28E1EF0A3>("2Lbo4o4e8KM");
    lib.Export<&Func_D93D733A19DD7454>("2T1zOhnddFQ");
    lib.Export<&sceGnmDebuggerStallWavefrontCreation>("3plUQ7wqgxc");
    lib.Export<&sceGnmDebuggerHaltAllWavefronts>("326VKBUMI-8");
    lib.Export<&Func_ECB4C6BA41FE3350>("7LTGukH+M1A");

    auto& lib_debugmodulereset =
        module.AddLibrary("libSceGnmDebugModuleReset", 1, "libSceGnmDriver");
    lib_debugmodulereset.Export<&sceGnmDebugModuleReset>("dqPBvjFVpTA");

    auto& lib_debugreset = module.AddLibrary("libSceGnmDebugReset", 1, "libSceGnmDriver");
    lib_debugreset.Export<&sceGnmDebugReset>("RNPAItiMLIg");
    lib_debugreset.Export<&sceGnmIsDebugResetAvailable>("xMMot887QXE");

    auto& lib_compat = module.AddLibrary("libSceGnmDriverCompat", 1, "libSceGnmDriver");
    lib_compat.Export<&sceGnmDrawInitToDefaultContextStateInternalCommand>("pF1HQjbmQJ0");
    lib_compat.Export<&sceGnmDrawInitToDefaultContextStateInternalSize>("jajhf-Gi3AI");

    auto& lib_resourceregistration =
        module.AddLibrary("libSceGnmDriverResourceRegistration", 1, "libSceGnmDriver");
    lib_resourceregistration.Export<&sceGnmFindResources>("vbcR4Ken6AA");
    lib_resourceregistration.Export<&sceGnmGetResourceRegistrationBuffers>("eLQbNsKeTkU");
    lib_resourceregistration.Export<&sceGnmRegisterOwnerForSystem>("j6mSQs3UgaY");
    lib_resourceregistration.Export<&Func_1C43886B16EE5530>("HEOIaxbuVTA");
    lib_resourceregistration.Export<&Func_81037019ECCD0E01>("gQNwGezNDgE");
    lib_resourceregistration.Export<&Func_BFB41C057478F0BF>("v7QcBXR48L8");
    lib_resourceregistration.Export<&Func_E51D44DB8151238C>("5R1E24FRI4w");
    lib_resourceregistration.Export<&Func_F916890425496553>("+RaJBCVJZVM");

    auto& lib_getgpucoreclockfrequency =
        module.AddLibrary("libSceGnmGetGpuCoreClockFrequency", 1, "libSceGnmDriver");
    lib_getgpucoreclockfrequency.Export<&sceGnmGetGpuCoreClockFrequency>("Fwvh++m9IQI");

    auto& lib_waitfreesubmit = module.AddLibrary("libSceGnmWaitFreeSubmit", 1, "libSceGnmDriver");
    lib_waitfreesubmit.Export<&Func_4774D83BB4DDBF9A>("R3TYO7Tdv5o");
    lib_waitfreesubmit.Export<&Func_BADE7B4C199140DD>("ut57TBmRQN0");
};

} // namespace Libraries::GnmDriver
