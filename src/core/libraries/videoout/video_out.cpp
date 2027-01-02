// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>
#include <fmt/format.h>
#include "common/assert.h"
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/kernel/process.h"
#include "core/libraries/kernel/threads/pthread.h"
#include "core/libraries/libs.h"
#include "core/libraries/system/userservice.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/video_out.h"
#include "core/libraries/videoout/videoout_error.h"
#include "core/platform.h"
#include "video_core/renderer_vulkan/vk_presenter.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;

namespace Libraries::VideoOut {

static std::unique_ptr<VideoOutDriver> driver;

void PS4_SYSV_ABI sceVideoOutSetBufferAttribute(BufferAttribute* attribute, PixelFormat pixelFormat,
                                                u32 tilingMode, u32 aspectRatio, u32 width,
                                                u32 height, u32 pitchInPixel) {
    LOG_INFO(Lib_VideoOut,
             "pixelFormat = {}, tilingMode = {}, aspectRatio = {}, width = {}, height = {}, "
             "pitchInPixel = {}",
             GetPixelFormatString(pixelFormat), tilingMode, aspectRatio, width, height,
             pitchInPixel);

    std::memset(attribute, 0, sizeof(BufferAttribute));
    attribute->pixel_format = static_cast<PixelFormat>(pixelFormat);
    attribute->tiling_mode = static_cast<TilingMode>(tilingMode);
    attribute->aspect_ratio = aspectRatio;
    attribute->width = width;
    attribute->height = height;
    attribute->pitch_in_pixel = pitchInPixel;
    attribute->option = SCE_VIDEO_OUT_BUFFER_ATTRIBUTE_OPTION_NONE;
}

s32 PS4_SYSV_ABI sceVideoOutAddFlipEvent(Kernel::OrbisKernelEqueue eq, s32 handle, void* udata) {
    LOG_INFO(Lib_VideoOut, "handle = {}", handle);

    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    Kernel::EqueueEvent event{};
    event.event.ident = MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Flip, handle);
    event.event.filter = Kernel::OrbisKernelEvent::Filter::VideoOut;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.udata = udata;
    event.event.fflags = 0;
    event.event.data = 0;
    event.data = port;
    equeue->AddEvent(event);

    {
        std::unique_lock lock{port->port_mutex};
        port->flip_events.push_back(eq);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutDeleteFlipEvent(Kernel::OrbisKernelEqueue eq, s32 handle) {
    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    equeue->RemoveEvent(MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Flip, handle),
                        Kernel::OrbisKernelEvent::Filter::VideoOut);
    {
        std::unique_lock lock{port->port_mutex};
        std::erase(port->flip_events, eq);
    }
    return ORBIS_OK;
}

static s32 AddVideoOutEventToMainPort(Kernel::OrbisKernelEqueue eq,
                                      OrbisVideoOutInternalEventId internal_id, void* udata,
                                      std::vector<Kernel::OrbisKernelEqueue>* tracked_list) {
    auto* port = driver->GetPort(1);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    Kernel::EqueueEvent event{};
    event.event.ident = MakeVideoOutEventIdent(internal_id, port->handle);
    event.event.filter = Kernel::OrbisKernelEvent::Filter::VideoOut;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.udata = udata;
    event.event.fflags = 0;
    event.event.data = 0;
    event.data = port;
    equeue->AddEvent(event);

    if (tracked_list != nullptr) {
        tracked_list->push_back(eq);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutSysAddVblankEvent(Kernel::OrbisKernelEqueue eq, s32 busType,
                                              void* udata) {
    if (busType != 0 && busType != 2) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    LOG_INFO(Lib_VideoOut, "called, busType = {}", busType);
    auto* port = driver->GetPort(1);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    std::scoped_lock lock{port->vo_mutex};
    return AddVideoOutEventToMainPort(eq, OrbisVideoOutInternalEventId::Vblank, udata,
                                      &port->vblank_events);
}

s32 PS4_SYSV_ABI sceVideoOutSysAddSetModeEvent(Kernel::OrbisKernelEqueue eq, s32 busType,
                                               void* udata) {
    if (busType != 0 && busType != 2) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    LOG_INFO(Lib_VideoOut, "called, busType = {}", busType);
    return AddVideoOutEventToMainPort(eq, OrbisVideoOutInternalEventId::SetMode, udata, nullptr);
}

s32 PS4_SYSV_ABI sceVideoOutAddVblankEvent(Kernel::OrbisKernelEqueue eq, s32 handle, void* udata) {
    LOG_INFO(Lib_VideoOut, "handle = {}", handle);

    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }

    Kernel::EqueueEvent event{};
    event.event.ident = MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Vblank, handle);
    event.event.filter = Kernel::OrbisKernelEvent::Filter::VideoOut;
    event.event.flags = Kernel::OrbisKernelEvent::Flags::Add;
    event.event.udata = udata;
    event.event.fflags = 0;
    event.event.data = 0;
    event.data = port;
    equeue->AddEvent(event);

    port->vblank_events.push_back(eq);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutDeleteVblankEvent(Kernel::OrbisKernelEqueue eq, s32 handle) {
    auto* port = driver->GetPort(handle);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    auto equeue = Kernel::GetEqueue(eq);
    if (equeue == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT_QUEUE;
    }
    equeue->RemoveEvent(MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Vblank, handle),
                        Kernel::OrbisKernelEvent::Filter::VideoOut);
    std::erase(port->vblank_events, eq);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutRegisterBuffers(s32 handle, s32 startIndex, void* const* addresses,
                                            s32 bufferNum, const BufferAttribute* attribute) {
    if (!addresses || !attribute) {
        LOG_ERROR(Lib_VideoOut, "Addresses are null");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        LOG_ERROR(Lib_VideoOut, "Invalid handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    return driver->RegisterBuffers(port, startIndex, addresses, bufferNum, attribute);
}

s32 PS4_SYSV_ABI sceVideoOutSetFlipRate(s32 handle, s32 rate) {
    LOG_TRACE(Lib_VideoOut, "called");
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    port->flip_rate = rate;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutIsFlipPending(s32 handle) {
    LOG_TRACE(Lib_VideoOut, "called");
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    std::unique_lock lock{port->port_mutex};
    s32 pending = port->flip_status.flip_pending_num;
    return pending;
}

s32 PS4_SYSV_ABI sceVideoOutSubmitFlip(s32 handle, s32 bufferIndex, s32 flipMode, s64 flipArg) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        LOG_ERROR(Lib_VideoOut, "Invalid handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    if (flipMode != 1) {
        LOG_WARNING(Lib_VideoOut, "flipmode = {}", flipMode);
    }

    if (bufferIndex < -1 || bufferIndex > 15) {
        LOG_ERROR(Lib_VideoOut, "Invalid bufferIndex = {}", bufferIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_INDEX;
    }

    if (bufferIndex != -1 && port->buffer_slots[bufferIndex].group_index < 0) {
        LOG_ERROR(Lib_VideoOut, "Slot in bufferIndex = {} is not registered", bufferIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_INDEX;
    }

    LOG_DEBUG(Lib_VideoOut, "bufferIndex = {}, flipMode = {}, flipArg = {}", bufferIndex, flipMode,
              flipArg);

    if (!driver->SubmitFlip(port, bufferIndex, flipArg)) {
        LOG_ERROR(Lib_VideoOut, "Flip queue is full");
        return ORBIS_VIDEO_OUT_ERROR_FLIP_QUEUE_FULL;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetEventId(const Kernel::OrbisKernelEvent* ev) {
    if (ev == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (ev->filter != Kernel::OrbisKernelEvent::Filter::VideoOut) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }

    const u16 raw_id = static_cast<u16>(ev->ident >> 48);
    const auto internal_event_id =
        static_cast<OrbisVideoOutInternalEventId>(raw_id != 0 ? raw_id : ev->ident);
    switch (internal_event_id) {
    case OrbisVideoOutInternalEventId::Flip:
        return static_cast<s32>(OrbisVideoOutEventId::Flip);
    case OrbisVideoOutInternalEventId::Vblank:
    case OrbisVideoOutInternalEventId::SysVblank:
        return static_cast<s32>(OrbisVideoOutEventId::Vblank);
    case OrbisVideoOutInternalEventId::PreVblankStart:
        return static_cast<s32>(OrbisVideoOutEventId::PreVblankStart);
    case OrbisVideoOutInternalEventId::SetMode:
        return static_cast<s32>(OrbisVideoOutEventId::SetMode);
    case OrbisVideoOutInternalEventId::Position:
        return static_cast<s32>(OrbisVideoOutEventId::Position);
    default: {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }
    }
}

s32 PS4_SYSV_ABI sceVideoOutGetEventData(const Kernel::OrbisKernelEvent* ev, s64* data) {
    if (ev == nullptr || data == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (ev->filter != Kernel::OrbisKernelEvent::Filter::VideoOut) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }

    const u16 raw_id = static_cast<u16>(ev->ident >> 48);
    const auto internal_id =
        static_cast<OrbisVideoOutInternalEventId>(raw_id != 0 ? raw_id : ev->ident);
    const auto event_data = ev->data >> 0x10;
    if (internal_id != OrbisVideoOutInternalEventId::Flip || static_cast<s64>(ev->data) >= 0) {
        *data = event_data;
    } else {
        *data = event_data | 0xffff000000000000ULL;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetEventCount(const Kernel::OrbisKernelEvent* ev) {
    if (ev == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (ev->filter != Kernel::OrbisKernelEvent::Filter::VideoOut) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_EVENT;
    }

    return static_cast<s32>((ev->data >> 12) & 0xf);
}

s32 PS4_SYSV_ABI sceVideoOutGetFlipStatus(s32 handle, FlipStatus* status) {
    if (!status) {
        LOG_ERROR(Lib_VideoOut, "Flip status is null");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port) {
        LOG_ERROR(Lib_VideoOut, "Invalid port handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    {
        std::unique_lock lock{port->port_mutex};
        *status = port->flip_status;
    }

    LOG_TRACE(Lib_VideoOut,
              "count = {}, processTime = {}, tsc = {}, submitTsc = {}, flipArg = {}, gcQueueNum = "
              "{}, flipPendingNum = {}, currentBuffer = {}",
              status->count, status->process_time, status->tsc, status->submit_tsc,
              status->flip_arg, status->gc_queue_num, status->flip_pending_num,
              status->current_buffer);

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetVblankStatus(int handle, SceVideoOutVblankStatus* status) {
    if (status == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port) {
        LOG_ERROR(Lib_VideoOut, "Invalid port handle = {}", handle);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    std::unique_lock lock{port->vo_mutex};
    *status = port->vblank_status;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutSysGetVblankStatus(s32 busType, SceVideoOutVblankStatus* status) {
    if (status == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (busType != 0 && busType != 2) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    auto* port = driver->GetPort(1);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_FATAL;
    }

    std::unique_lock lock{port->vo_mutex};
    *status = port->vblank_status;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetResolutionStatus(s32 handle, SceVideoOutResolutionStatus* status) {
    LOG_INFO(Lib_VideoOut, "called");
    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    *status = port->resolution;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutSysGetResolutionStatus(s32 busType,
                                                   SceVideoOutResolutionStatus* status) {
    if (status == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (busType != 0 && busType != 2) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    LOG_INFO(Lib_VideoOut, "called, busType = {}", busType);
    auto* port = driver->GetPort(1);
    if (port == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_FATAL;
    }

    *status = port->resolution;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutOpen(Libraries::UserService::OrbisUserServiceUserId userId, s32 busType,
                                 s32 index, const void* param) {
    LOG_INFO(Lib_VideoOut, "called");
    ASSERT(busType == SCE_VIDEO_OUT_BUS_TYPE_MAIN);

    if (index != 0) {
        LOG_ERROR(Lib_VideoOut, "Index != 0");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto* params = reinterpret_cast<const ServiceThreadParams*>(param);
    int handle = driver->Open(params);

    if (handle < 0) {
        LOG_ERROR(Lib_VideoOut, "All available handles are open");
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }

    return handle;
}

s32 PS4_SYSV_ABI sceVideoOutClose(s32 handle) {
    driver->Close(handle);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutUnregisterBuffers(s32 handle, s32 attributeIndex) {
    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    return driver->UnregisterBuffers(port, attributeIndex);
}

s32 PS4_SYSV_ABI sceVideoOutGetBufferLabelAddress(s32 handle, uintptr_t* label_addr) {
    if (label_addr == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }
    *label_addr = reinterpret_cast<uintptr_t>(port->buffer_labels.data());
    return 16;
}

s32 sceVideoOutSubmitEopFlip(s32 handle, u32 buf_id, u32 mode, s64 flip_arg, void** unk) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    Platform::IrqC::Instance()->RegisterOnce(
        Platform::InterruptId::GfxFlip, [=](Platform::InterruptId irq) {
            ASSERT_MSG(irq == Platform::InterruptId::GfxFlip, "An unexpected IRQ occured");
            ASSERT_MSG(port->buffer_labels[buf_id] == 1, "Out of order flip IRQ");
            const auto result = driver->SubmitFlip(port, buf_id, flip_arg, true);
            ASSERT_MSG(result, "EOP flip submission failed");
        });

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetDeviceCapabilityInfo(
    s32 handle, SceVideoOutDeviceCapabilityInfo* pDeviceCapabilityInfo) {
    pDeviceCapabilityInfo->capability = 0;
    if (presenter->IsHDRSupported()) {
        auto& game_info = Common::ElfInfo::Instance();
        if (game_info.GetPSFAttributes().support_hdr) {
            pDeviceCapabilityInfo->capability |= ORBIS_VIDEO_OUT_DEVICE_CAPABILITY_BT2020_PQ;
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutWaitVblank(s32 handle) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        if (Kernel::IsCurrentProcessTerminating()) {
            Kernel::PthreadTestCancel();
        }
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    bool open = false;
    {
        std::unique_lock lock{port->vo_mutex};
        const auto prev_counter = port->vblank_status.count;
        Kernel::ScopedSafeSuspend safe_suspend;
        port->vblank_cv.wait(lock, [&]() {
            return prev_counter != port->vblank_status.count || !port->is_open ||
                   Kernel::IsCurrentProcessTerminating();
        });
        open = port->is_open;
    }
    if (Kernel::IsCurrentProcessTerminating()) {
        Kernel::PthreadTestCancel();
    }
    return open ? ORBIS_OK : ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
}

s32 PS4_SYSV_ABI sceVideoOutColorSettingsSetGamma(SceVideoOutColorSettings* settings, float gamma) {
    if (gamma < 0.1f || gamma > 2.0f) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    settings->gamma = gamma;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutAdjustColor(s32 handle, const SceVideoOutColorSettings* settings) {
    if (settings == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }

    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    presenter->GetPPSettingsRef().gamma = settings->gamma;
    return ORBIS_OK;
}

struct Mode {
    u32 size;
    u8 encoding;
    u8 range;
    u8 colorimetry;
    u8 depth;
    u64 refresh_rate;
    u64 resolution;
    u8 reserved[8];
};

void PS4_SYSV_ABI sceVideoOutModeSetAny_(Mode* mode, u32 size) {
    std::memset(mode, 0xff, size);
    mode->size = size;
}

s32 PS4_SYSV_ABI sceVideoOutConfigureOutputMode_(s32 handle, u32 reserved, const Mode* mode,
                                                 const void* options, u32 size_mode,
                                                 u32 size_options) {
    auto* port = driver->GetPort(handle);
    if (!port) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    if (reserved != 0) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    switch (mode->colorimetry) {
    case OrbisVideoOutColorimetry::Any:
        port->is_hdr = false;
        break;
    case OrbisVideoOutColorimetry::Bt2020PQ:
        if (Common::ElfInfo::Instance().GetPSFAttributes().support_hdr) {
            port->is_hdr = true;
        }
        break;
    default:
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutSubmitChangeBufferAttribute(s32 handle, s32 attributeIndex,
                                                        const BufferAttribute* attribute) {
    auto* port = driver->GetPort(handle);
    if (!port || !port->is_open) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_HANDLE;
    }

    return driver->ChangeBufferAttribute(port, attributeIndex, attribute);
}

s32 PS4_SYSV_ABI sceVideoOutSetWindowModeMargins(s32 handle, s32 top, s32 bottom) {
    LOG_ERROR(Lib_VideoOut, "(STUBBED) called top = {}, bottom = {}", top, bottom);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceVideoOutGetVideoOutModeByBusSpecifier_(s32 busType, s32 unk1, s32 unk2,
                                                           void* modeOut, u64 unk3, u64 unk4,
                                                           u64 modeSize) {
    if (modeOut == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ADDRESS;
    }
    if (busType != 0xff || unk1 != 0 || unk2 != 0 || unk3 != 0 || unk4 != 0 ||
        (modeSize | 8) != 0x28) {
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    std::memset(modeOut, 0, modeSize);
    auto* mode = static_cast<Mode*>(modeOut);
    mode->size = sizeof(Mode);
    mode->refresh_rate = SCE_VIDEO_OUT_REFRESH_RATE_59_94HZ;
    if (auto* port = driver->GetPort(1)) {
        mode->resolution = (static_cast<u64>(port->resolution.full_width) << 32) |
                           static_cast<u32>(port->resolution.full_height);
    }
    return ORBIS_OK;
}

namespace {

struct CompositorSlotEntry {
    VAddr address{};
    BufferAttribute attrib{};
    s32 group_index{-1};
};

struct CompositorPortState {
    std::array<CompositorSlotEntry, MaxDisplayBufferGroups> slots{};
    u32 next_slot{0};
    s32 handle{-1};
};

std::mutex g_compositor_vo_mutex;
CompositorPortState g_compositor_port{};
std::unordered_map<s32, CompositorPortState> g_client_composite_ports;
std::atomic<bool> g_compositor_visible{true};

bool SameAttribute(const BufferAttribute& a, const BufferAttribute& b) {
    return a.pixel_format == b.pixel_format && a.tiling_mode == b.tiling_mode &&
           a.width == b.width && a.height == b.height && a.pitch_in_pixel == b.pitch_in_pixel &&
           a.aspect_ratio == b.aspect_ratio && a.option == b.option;
}

} // namespace

void EnsureCompositorPortOpen() {
    std::scoped_lock lock{g_compositor_vo_mutex};
    auto* port = g_compositor_port.handle > 0 ? driver->GetPort(g_compositor_port.handle) : nullptr;
    if (port == nullptr || !port->is_open) {
        g_compositor_port.handle = driver->Open(nullptr, /*is_compositor=*/true);
    }
}

void SubmitCompositorFlip(VAddr address, const BufferAttribute& attribute, s64 flip_arg,
                          bool is_overlay_layer) {
    if (address == 0) {
        return;
    }

    VideoOutPort* port = nullptr;
    s32 slot_to_flip = -1;
    {
        std::scoped_lock lock{g_compositor_vo_mutex};
        const auto* proc = Core::TryCurProc();
        const s32 pid = proc ? proc->pid : 0;
        CompositorPortState& port_state =
            is_overlay_layer ? g_compositor_port : g_client_composite_ports[pid];
        port = port_state.handle > 0 ? driver->GetPort(port_state.handle) : nullptr;
        if (port == nullptr || !port->is_open) {
            port_state = CompositorPortState{};
            port_state.handle = driver->Open(nullptr, is_overlay_layer);
            port = port_state.handle > 0 ? driver->GetPort(port_state.handle) : nullptr;
        }
        if (port == nullptr || !port->is_open) {
            return;
        }

        for (u32 i = 0; i < port_state.slots.size(); ++i) {
            const auto& entry = port_state.slots[i];
            if (entry.group_index >= 0 && entry.address == address &&
                SameAttribute(entry.attrib, attribute)) {
                slot_to_flip = static_cast<s32>(i);
                break;
            }
        }

        if (slot_to_flip < 0) {
            const u32 slot = port_state.next_slot % port_state.slots.size();
            ++port_state.next_slot;
            auto& entry = port_state.slots[slot];
            if (entry.group_index >= 0) {
                driver->UnregisterBuffers(port, entry.group_index);
                entry.group_index = -1;
            }
            void* addr_ptr = reinterpret_cast<void*>(address);
            const s32 group_idx =
                driver->RegisterBuffers(port, static_cast<s32>(slot), &addr_ptr, 1, &attribute);
            if (group_idx < 0) {
                return;
            }
            entry.address = address;
            entry.attrib = attribute;
            entry.group_index = group_idx;
            slot_to_flip = static_cast<s32>(slot);
        }
    }

    {
        std::unique_lock lock{port->port_mutex};
        Kernel::ScopedSafeSuspend safe_suspend;
        port->flip_cv.wait(lock, [&] {
            return port->flip_status.flip_pending_num == 0 || !port->is_open ||
                   Kernel::IsCurrentProcessTerminating();
        });
        if (!port->is_open || Kernel::IsCurrentProcessTerminating()) {
            return;
        }
    }
    driver->SubmitFlip(port, slot_to_flip, flip_arg);
}

void SetCompositorVisible(bool visible) {
    g_compositor_visible.store(visible, std::memory_order_relaxed);
}

bool IsCompositorVisible() {
    return g_compositor_visible.load(std::memory_order_relaxed);
}

bool IsCompositorPresenting() {
    return driver == nullptr || driver->IsCompositorPresenting();
}

void WakeProcessVideoOut(s32 pid) {
    if (driver != nullptr) {
        driver->WakeProcessPorts(pid);
    }
}

void CleanupProcessVideoOut(s32 pid) {
    {
        std::scoped_lock lock{g_compositor_vo_mutex};
        g_client_composite_ports.erase(pid);
    }
    if (driver != nullptr) {
        driver->CloseProcessPorts(pid);
    }
}

void RegisterLib(HleModuleDefinition& module) {
    if (!driver) {
        driver = std::make_unique<VideoOutDriver>(EmulatorSettings.GetInternalScreenWidth(),
                                                  EmulatorSettings.GetInternalScreenHeight());
    }

    auto& lib = module.AddLibrary("libSceVideoOut", 1, "libSceVideoOut");
    lib.Export<&sceVideoOutGetFlipStatus>("SbU3dwp80lQ");
    lib.Export<&sceVideoOutSubmitFlip>("U46NwOiJpys");
    lib.Export<&sceVideoOutRegisterBuffers>("w3BY+tAEiQY");
    lib.Export<&sceVideoOutAddFlipEvent>("HXzjK9yI30k");
    lib.Export<&sceVideoOutAddVblankEvent>("Xru92wHJRmg");
    lib.Export<&sceVideoOutSetFlipRate>("CBiu4mCE1DA");
    lib.Export<&sceVideoOutSetBufferAttribute>("i6-sR91Wt-4");
    lib.Export<&sceVideoOutGetResolutionStatus>("6kPnj51T62Y");
    lib.Export<&sceVideoOutSysGetResolutionStatus>("8XGijEoThE0");
    lib.Export<&sceVideoOutSysAddVblankEvent>("Ek+VR4lcJQI");
    lib.Export<&sceVideoOutSysAddSetModeEvent>("X8FN-5Nk-yE");
    lib.Export<&sceVideoOutOpen>("Up36PTk687E");
    lib.Export<&sceVideoOutIsFlipPending>("zgXifHT9ErY");
    lib.Export<&sceVideoOutUnregisterBuffers>("N5KDtkIjjJ4");
    lib.Export<&sceVideoOutGetBufferLabelAddress>("OcQybQejHEY");
    lib.Export<&sceVideoOutClose>("uquVH4-Du78");
    lib.Export<&sceVideoOutGetVblankStatus>("1FZBKy8HeNU");
    lib.Export<&sceVideoOutSysGetVblankStatus>("d1AjT2uZJn0");
    lib.Export<&sceVideoOutGetDeviceCapabilityInfo>("kGVLc3htQE8");
    lib.Export<&sceVideoOutWaitVblank>("j6RaAUlaLv0");
    lib.Export<&sceVideoOutGetEventId>("U2JJtSqNKZI");
    lib.Export<&sceVideoOutGetEventData>("rWUTcKdkUzQ");
    lib.Export<&sceVideoOutGetEventCount>("Mt4QHHkxkOc");
    lib.Export<&sceVideoOutColorSettingsSetGamma>("DYhhWbJSeRg");
    lib.Export<&sceVideoOutAdjustColor>("pv9CI5VC+R0");
    lib.Export<&sceVideoOutDeleteFlipEvent>("-Ozn0F1AFRg");
    lib.Export<&sceVideoOutDeleteVblankEvent>("oNOQn3knW6s");
    lib.Export<&sceVideoOutModeSetAny_>("pjkDsgxli6c");
    lib.Export<&sceVideoOutConfigureOutputMode_>("N1bEoJ4SRw4");
    lib.Export<&sceVideoOutSetWindowModeMargins>("MTxxrOCeSig");
    lib.Export<&sceVideoOutSubmitChangeBufferAttribute>("IOdgHlCGU-k");
    lib.Export<&sceVideoOutGetVideoOutModeByBusSpecifier_>("UazrNFzZPRU");
}

} // namespace Libraries::VideoOut
