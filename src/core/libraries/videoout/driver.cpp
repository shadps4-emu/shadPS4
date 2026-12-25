// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <optional>
#include "common/assert.h"
#include "common/debug.h"
#include "common/thread.h"
#include "core/debug_state.h"
#include "core/emulator_settings.h"
#include "core/kernel/dynlib.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/kernel/time.h"
#include "core/libraries/system/systemservice.h"
#include "core/libraries/videoout/driver.h"
#include "core/libraries/videoout/videoout_error.h"
#include "imgui/renderer/imgui_core.h"
#include "video_core/amdgpu/liverpool.h"
#include "video_core/renderer_vulkan/vk_presenter.h"

extern std::unique_ptr<Vulkan::Presenter> presenter;
extern std::unique_ptr<AmdGpu::Liverpool> liverpool;

namespace Libraries::VideoOut {

constexpr static bool Is32BppPixelFormat(PixelFormat format) {
    switch (format) {
    case PixelFormat::A8R8G8B8Srgb:
    case PixelFormat::A8B8G8R8Srgb:
    case PixelFormat::A2R10G10B10:
    case PixelFormat::A2R10G10B10Srgb:
    case PixelFormat::A2R10G10B10Bt2020Pq:
        return true;
    default:
        return false;
    }
}

constexpr u32 PixelFormatBpp(PixelFormat pixel_format) {
    switch (pixel_format) {
    case PixelFormat::A16R16G16B16Float:
        return 8;
    default:
        return 4;
    }
}

VideoOutDriver::VideoOutDriver(u32 width, u32 height) {
    for (std::size_t i = 0; i < ports.size(); ++i) {
        auto& port = ports[i];
        port.handle = static_cast<s32>(i + 1);
        port.resolution.full_width = width;
        port.resolution.full_height = height;
        port.resolution.pane_width = width;
        port.resolution.pane_height = height;
    }
    if (liverpool != nullptr) {
        liverpool->SetVoPorts(ports);
    }
    present_thread = std::jthread([&](std::stop_token token) { PresentThread(token); });
}

VideoOutDriver::~VideoOutDriver() = default;

int VideoOutDriver::Open(const ServiceThreadParams* params, bool is_compositor) {
    std::scoped_lock lock{mutex};
    const auto* proc = is_compositor ? nullptr : Core::TryCurProc();
    const s32 caller_pid = proc != nullptr ? proc->pid : 0;
    const s32 caller_app_id = proc != nullptr ? proc->app_id : 0;

    if (is_compositor) {
        for (const auto& port : ports) {
            if (port.is_open && port.is_compositor) {
                return port.handle;
            }
        }
    } else if (caller_pid != 0) {
        for (const auto& port : ports) {
            if (port.is_open && !port.is_compositor && port.owner_pid == caller_pid) {
                return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
            }
        }
    }

    VideoOutPort* selected = nullptr;
    for (auto& port : ports) {
        if (!port.is_open) {
            selected = &port;
            break;
        }
    }
    if (selected == nullptr) {
        return ORBIS_VIDEO_OUT_ERROR_RESOURCE_BUSY;
    }

    selected->is_open = true;
    selected->is_compositor = is_compositor;
    selected->owner_pid = caller_pid;
    selected->owner_app_id = caller_app_id;
    if (liverpool != nullptr) {
        liverpool->SetVoPorts(ports);
        if (!is_compositor) {
            liverpool->SetVoPort(selected);
        }
    }
    return selected->handle;
}

void VideoOutDriver::ClosePortLocked(VideoOutPort& port,
                                     std::vector<Vulkan::Frame*>& discarded_frames) {
    if (!requests.empty()) {
        std::queue<Request> remaining;
        while (!requests.empty()) {
            auto req = requests.front();
            requests.pop();
            if (req.port == &port) {
                if (req.frame != nullptr) {
                    discarded_frames.push_back(req.frame);
                }
            } else {
                remaining.push(req);
            }
        }
        requests = std::move(remaining);
    }

    port.is_open = false;
    port.is_compositor = false;
    port.owner_pid = 0;
    port.owner_app_id = 0;
    port.flip_rate = 0;
    port.prev_index = -1;
    port.is_hdr = false;

    std::memset(port.buffer_labels.data(), 0, sizeof(port.buffer_labels));
    std::memset(port.groups.data(), 0, sizeof(port.groups));
    std::memset(&port.vblank_status, 0, sizeof(port.vblank_status));
    port.flip_status = FlipStatus{};

    std::memset(port.buffer_slots.data(), 0, sizeof(port.buffer_slots));
    for (auto& buffer : port.buffer_slots) {
        buffer.group_index = -1;
    }

    for (auto event : port.flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(
                MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Flip, port.handle),
                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    port.flip_events.clear();
    for (auto event : port.vblank_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->RemoveEvent(
                MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Vblank, port.handle),
                Kernel::OrbisKernelEvent::Filter::VideoOut);
        }
    }
    port.vblank_events.clear();
    port.vo_cv.notify_all();
    port.vblank_cv.notify_all();

    if (liverpool != nullptr) {
        VideoOutPort* fallback = &ports[0];
        for (auto& candidate : ports) {
            if (candidate.is_open && !candidate.is_compositor) {
                fallback = &candidate;
                break;
            }
        }
        liverpool->SetVoPort(fallback);
    }
}

void VideoOutDriver::Close(s32 handle) {
    std::vector<Vulkan::Frame*> discarded_frames;
    {
        std::scoped_lock lock{mutex};
        auto* port = GetPort(handle);
        if (port == nullptr) {
            return;
        }
        ClosePortLocked(*port, discarded_frames);
    }
    for (auto* frame : discarded_frames) {
        presenter->DiscardFrame(frame);
    }
}

void VideoOutDriver::WakeProcessPorts(s32 pid) {
    if (pid == 0) {
        return;
    }
    std::scoped_lock lock{mutex};
    for (auto& port : ports) {
        if (port.is_open && !port.is_compositor && port.owner_pid == pid) {
            std::scoped_lock vo_lock{port.vo_mutex};
            port.vo_cv.notify_all();
            port.vblank_cv.notify_all();
        }
    }
}

void VideoOutDriver::CloseProcessPorts(s32 pid) {
    if (pid == 0) {
        return;
    }
    std::vector<Vulkan::Frame*> discarded_frames;
    {
        std::scoped_lock lock{mutex};
        for (auto& port : ports) {
            if (port.is_open && !port.is_compositor && port.owner_pid == pid) {
                ClosePortLocked(port, discarded_frames);
            }
        }
    }
    for (auto* frame : discarded_frames) {
        presenter->DiscardFrame(frame);
    }
}

bool VideoOutDriver::HasPresentedNonCompositorPortLocked(s32 app_id) const {
    if (app_id == 0) {
        return false;
    }
    for (const auto& candidate : ports) {
        if (candidate.is_open && !candidate.is_compositor && candidate.owner_app_id == app_id &&
            (candidate.flip_status.count > 0 || candidate.flip_status.flip_pending_num > 0)) {
            return true;
        }
    }
    return false;
}

bool VideoOutDriver::IsOverlayAllowedLocked() const {
    const s32 focused_app_id = Libraries::Kernel::GetApplicationFocusAppId();
    if (!HasPresentedNonCompositorPortLocked(focused_app_id)) {
        return false;
    }
    return IsCompositorVisible() && Libraries::SystemService::IsImposeScreenOverlaid();
}

VideoOutDriver::PresentTarget VideoOutDriver::GetPortPresentTargetLocked(
    const VideoOutPort* port) const {
    if (port == nullptr || !port->is_open) {
        return PresentTarget::None;
    }
    const s32 focused_app_id = Libraries::Kernel::GetApplicationFocusAppId();
    if (focused_app_id == 0) {
        return PresentTarget::Fullscreen;
    }
    if (!port->is_compositor) {
        return port->owner_app_id == focused_app_id ? PresentTarget::Fullscreen
                                                    : PresentTarget::None;
    }
    if (!HasPresentedNonCompositorPortLocked(focused_app_id)) {
        return PresentTarget::Fullscreen;
    }
    if (IsCompositorVisible() && Libraries::SystemService::IsImposeScreenOverlaid()) {
        return PresentTarget::Overlay;
    }
    return PresentTarget::None;
}

bool VideoOutDriver::IsCompositorPresenting() {
    std::scoped_lock lock{mutex};
    const s32 focused_app_id = Libraries::Kernel::GetApplicationFocusAppId();
    if (focused_app_id == 0 || !HasPresentedNonCompositorPortLocked(focused_app_id)) {
        return true;
    }
    return IsCompositorVisible() && Libraries::SystemService::IsImposeScreenOverlaid();
}

VideoOutPort* VideoOutDriver::GetPort(int handle) {
    if (handle < 1 || static_cast<std::size_t>(handle) > ports.size()) [[unlikely]] {
        return nullptr;
    }
    return &ports[static_cast<std::size_t>(handle - 1)];
}

int VideoOutDriver::RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses,
                                    s32 bufferNum, const BufferAttribute* attribute) {
    const s32 group_index = port->FindFreeGroup();
    if (group_index >= MaxDisplayBufferGroups) {
        return ORBIS_VIDEO_OUT_ERROR_NO_EMPTY_SLOT;
    }

    if (startIndex + bufferNum > MaxDisplayBuffers || startIndex > MaxDisplayBuffers ||
        bufferNum > MaxDisplayBuffers) {
        LOG_ERROR(Lib_VideoOut,
                  "Attempted to register too many buffers startIndex = {}, bufferNum = {}",
                  startIndex, bufferNum);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    const s32 end_index = startIndex + bufferNum;
    if (bufferNum > 0 &&
        std::any_of(port->buffer_slots.begin() + startIndex, port->buffer_slots.begin() + end_index,
                    [](auto& buffer) { return buffer.group_index != -1; })) {
        return ORBIS_VIDEO_OUT_ERROR_SLOT_OCCUPIED;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "startIndex = {}, bufferNum = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             startIndex, bufferNum, GetPixelFormatString(attribute->pixel_format),
             attribute->aspect_ratio, static_cast<u32>(attribute->tiling_mode), attribute->width,
             attribute->height, attribute->pitch_in_pixel, attribute->option);

    auto& group = port->groups[group_index];
    std::memcpy(&group.attrib, attribute, sizeof(BufferAttribute));
    group.is_occupied = true;

    for (u32 i = 0; i < bufferNum; i++) {
        const uintptr_t address = reinterpret_cast<uintptr_t>(addresses[i]);
        port->buffer_slots[startIndex + i] = VideoOutBuffer{
            .group_index = group_index,
            .address_left = address,
            .address_right = 0,
        };

        // Reset flip label also when registering buffer
        port->buffer_labels[startIndex + i] = 0;
        port->SignalVoLabel();

        liverpool->SendCommand<true>(
            [this, group, address] { presenter->RegisterVideoOutSurface(group, address); });
        LOG_INFO(Lib_VideoOut, "buffers[{}] = {:#x}", i + startIndex, address);
    }

    return group_index;
}

int VideoOutDriver::UnregisterBuffers(VideoOutPort* port, s32 attributeIndex) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    auto& group = port->groups[attributeIndex];
    group.is_occupied = false;

    for (auto& buffer : port->buffer_slots) {
        if (buffer.group_index != attributeIndex) {
            continue;
        }
        buffer.group_index = -1;
    }

    return ORBIS_OK;
}

int VideoOutDriver::ChangeBufferAttribute(VideoOutPort* port, s32 attributeIndex,
                                          const BufferAttribute* attribute) {
    if (attributeIndex >= MaxDisplayBufferGroups || !port->groups[attributeIndex].is_occupied) {
        LOG_ERROR(Lib_VideoOut, "Invalid attribute index {}", attributeIndex);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }

    if (attribute->reserved0 != 0 || attribute->reserved1 != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid reserved members");
        return ORBIS_VIDEO_OUT_ERROR_INVALID_VALUE;
    }
    if (attribute->aspect_ratio != 0) {
        LOG_ERROR(Lib_VideoOut, "Invalid aspect ratio = {}", attribute->aspect_ratio);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_ASPECT_RATIO;
    }
    if (attribute->width > attribute->pitch_in_pixel) {
        LOG_ERROR(Lib_VideoOut, "Buffer width {} is larger than pitch {}", attribute->width,
                  attribute->pitch_in_pixel);
        return ORBIS_VIDEO_OUT_ERROR_INVALID_PITCH;
    }
    if (attribute->tiling_mode < TilingMode::Tile || attribute->tiling_mode > TilingMode::Linear) {
        LOG_ERROR(Lib_VideoOut, "Invalid tilingMode = {}",
                  static_cast<u32>(attribute->tiling_mode));
        return ORBIS_VIDEO_OUT_ERROR_INVALID_TILING_MODE;
    }

    LOG_INFO(Lib_VideoOut,
             "attributeIndex = {}, pixelFormat = {}, aspectRatio = {}, "
             "tilingMode = {}, width = {}, height = {}, pitchInPixel = {}, option = {:#x}",
             attributeIndex, GetPixelFormatString(attribute->pixel_format), attribute->aspect_ratio,
             static_cast<u32>(attribute->tiling_mode), attribute->width, attribute->height,
             attribute->pitch_in_pixel, attribute->option);

    std::unique_lock lock{port->port_mutex};
    std::memcpy(&port->groups[attributeIndex].attrib, attribute, sizeof(BufferAttribute));
    return 0;
}

void VideoOutDriver::Flip(const Request& req, bool present_frame) {
    if (req.frame != nullptr) {
        if (present_frame) {
            // Update HDR status before presenting.
            presenter->SetHDR(req.port->is_hdr);

            // Present the frame.
            presenter->Present(req.frame);
        } else {
            presenter->DiscardFrame(req.frame);
        }
    }

    // Update flip status and snapshot flip event listeners.
    auto* port = req.port;
    std::vector<Kernel::OrbisKernelEqueue> flip_events;
    {
        std::unique_lock lock{port->port_mutex};
        if (!port->is_open) {
            return;
        }
        auto& flip_status = port->flip_status;
        flip_status.count++;
        flip_status.process_time = Core::GetGuestProcessTime();
        flip_status.tsc = Core::ReadGuestTsc();
        flip_status.flip_arg = req.flip_arg;
        flip_status.current_buffer = req.index;
        if (req.eop) {
            --flip_status.gc_queue_num;
        }
        --flip_status.flip_pending_num;
        flip_events = port->flip_events;
    }

    // Trigger flip events for the port.
    for (auto event : flip_events) {
        auto equeue = Kernel::GetEqueue(event);
        if (equeue != nullptr) {
            equeue->TriggerEvent(
                MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Flip, port->handle),
                Kernel::OrbisKernelEvent::Filter::VideoOut,
                reinterpret_cast<void*>(static_cast<u64>(OrbisVideoOutInternalEventId::Flip) |
                                        (req.flip_arg << 16)));
        }
    }

    // Reset prev flip label
    if (port->prev_index != -1) {
        port->buffer_labels[port->prev_index] = 0;
        port->SignalVoLabel();
    }
    // save to prev buf index
    port->prev_index = req.index;
}

void VideoOutDriver::DrawBlankFrame() {
    const auto empty_frame = presenter->PrepareBlankFrame(true);
    presenter->Present(empty_frame, false, false);
}

bool VideoOutDriver::DrawLastFrame() {
    const auto frame = presenter->PrepareLastFrame();
    if (frame == nullptr) {
        return false;
    }
    presenter->Present(frame, true);
    return true;
}

bool VideoOutDriver::SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg,
                                bool is_eop /*= false*/) {
    {
        std::unique_lock lock{port->port_mutex};
        if (index != -1 && port->flip_status.flip_pending_num > 16) {
            LOG_ERROR(Lib_VideoOut, "Flip queue is full");
            return false;
        }

        if (is_eop) {
            ++port->flip_status.gc_queue_num;
        }
        ++port->flip_status.flip_pending_num; // integral GPU and CPU pending flips counter
        port->flip_status.submit_tsc = Core::ReadGuestTsc();
    }

    if (!is_eop) {
        // Non EOP flips can arrive from any thread so ask GPU thread to perform them
        liverpool->SendCommand([=, this]() { SubmitFlipInternal(port, index, flip_arg, is_eop); });
    } else {
        SubmitFlipInternal(port, index, flip_arg, is_eop);
    }

    return true;
}

void VideoOutDriver::SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop) {
    PresentTarget target = PresentTarget::None;
    {
        std::scoped_lock lock{mutex};
        target = GetPortPresentTargetLocked(port);
    }

    Vulkan::Frame* frame = nullptr;
    if (target != PresentTarget::None) {
        if (index == -1) {
            if (target == PresentTarget::Fullscreen) {
                frame = presenter->PrepareBlankFrame(false);
            }
        } else {
            const auto& buffer = port->buffer_slots[index];
            ASSERT_MSG(buffer.group_index >= 0, "Trying to flip an unregistered buffer!");
            const auto& group = port->groups[buffer.group_index];
            frame = (target == PresentTarget::Overlay)
                        ? presenter->PrepareOverlayFrame(group, buffer.address_left)
                        : presenter->PrepareFrame(group, buffer.address_left);
        }
    }

    std::scoped_lock lock{mutex};
    requests.push({
        .frame = frame,
        .port = port,
        .flip_arg = flip_arg,
        .index = index,
        .eop = is_eop,
        .is_overlay = (target == PresentTarget::Overlay),
    });
}

void VideoOutDriver::PresentThread(std::stop_token token) {
    const std::chrono::nanoseconds vblank_period(1000000000 /
                                                 EmulatorSettings.GetVblankFrequency());

    Common::SetCurrentThreadName("shadPS4:PresentThread");
    Common::SetCurrentThreadRealtime(vblank_period);

    Common::AccurateTimer timer{vblank_period};

    struct DispatchItem {
        Request req;
        bool present;
    };

    while (!token.stop_requested()) {
        timer.Start();

        if (DebugState.IsGuestThreadsPaused()) {
            DrawLastFrame();
            timer.End();
            continue;
        }

        bool any_open = false;
        bool presented_focused = false;
        bool overlay_allowed = false;
        std::optional<std::size_t> latest_overlay_idx;
        std::vector<DispatchItem> batch;
        {
            std::scoped_lock lk{mutex};
            for (const auto& port : ports) {
                if (port.is_open) {
                    any_open = true;
                    break;
                }
            }
            overlay_allowed = IsOverlayAllowedLocked();

            if (!requests.empty()) {
                std::queue<Request> deferred;
                while (!requests.empty()) {
                    const auto req = requests.front();
                    requests.pop();
                    const PresentTarget target = GetPortPresentTargetLocked(req.port);
                    if (target == PresentTarget::None) {
                        batch.push_back({req, false});
                        continue;
                    }
                    if (target == PresentTarget::Overlay) {
                        batch.push_back({req, false});
                        if (req.is_overlay && req.frame != nullptr) {
                            latest_overlay_idx = batch.size() - 1;
                        }
                        continue;
                    }
                    if (req.is_overlay) {
                        batch.push_back({req, false});
                        continue;
                    }
                    const bool flip_due =
                        (req.port->vblank_status.count % (req.port->flip_rate + 1)) == 0;
                    if (!presented_focused && flip_due) {
                        presented_focused = true;
                        batch.push_back({req, true});
                    } else {
                        deferred.push(req);
                    }
                }
                requests = std::move(deferred);
            }
        }

        bool overlay_presented = false;
        bool cleared_overlay = false;
        if (!overlay_allowed) {
            cleared_overlay = presenter->HasOverlayFrame();
            presenter->ClearOverlayFrame();
        } else if (latest_overlay_idx.has_value()) {
            presenter->SetOverlayFrame(batch[*latest_overlay_idx].req.frame);
            batch[*latest_overlay_idx].req.frame = nullptr;
            overlay_presented = true;
        }

        for (const auto& item : batch) {
            Flip(item.req, item.present && item.req.frame != nullptr);
        }
        if (presented_focused) {
            FRAME_END;
        } else if (overlay_presented || cleared_overlay) {
            if (!any_open || !DrawLastFrame()) {
                DrawBlankFrame();
            }
            FRAME_END;
        } else if (timer.GetTotalWait().count() < 0) { // Dont draw too fast
            if (!any_open) {
                DrawBlankFrame();
            } else if (ImGui::Core::MustKeepDrawing()) {
                DrawLastFrame();
            }
        }

        for (std::size_t i = 0; i < ports.size(); ++i) {
            auto& port = ports[i];
            if (i != 0 && !port.is_open) {
                continue;
            }
            // Needs lock here as can be concurrently read by `sceVideoOutGetVblankStatus`
            std::scoped_lock lock{port.vo_mutex};

            // Trigger vblank events for the port
            for (auto event : port.vblank_events) {
                auto equeue = Kernel::GetEqueue(event);
                if (equeue != nullptr) {
                    equeue->TriggerEvent(
                        MakeVideoOutEventIdent(OrbisVideoOutInternalEventId::Vblank, port.handle),
                        Kernel::OrbisKernelEvent::Filter::VideoOut,
                        reinterpret_cast<void*>(
                            static_cast<u64>(OrbisVideoOutInternalEventId::Vblank) |
                            (port.vblank_status.count << 16)));
                }
            }

            // Update vblank status
            port.vblank_status.count++;
            port.vblank_status.process_time = Core::GetGuestProcessTime();
            port.vblank_status.tsc = Core::ReadGuestTsc();
            port.vblank_cv.notify_all();
        }

        timer.End();
    }
}

} // namespace Libraries::VideoOut
