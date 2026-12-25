// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/alignment.h"
#include "common/singleton.h"
#include "common/thread.h"
#include "core/file_sys/fs.h"
#include "core/kernel/kernel.h"
#include "core/libraries/avplayer/avplayer_error.h"
#include "core/libraries/avplayer/avplayer_file_streamer.h"
#include "core/libraries/avplayer/avplayer_handle_streamer.h"
#include "core/libraries/avplayer/avplayer_source.h"
#include "core/libraries/videodec/video_utils.h"

#include <magic_enum/magic_enum.hpp>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavformat/avio.h>
#include <libavutil/mathematics.h>
#include <libswresample/swresample.h>
#include <libswscale/swscale.h>
}

#include "common/support/avdec.h"

namespace Libraries::AvPlayer {

static AvPlayerStreamType CodecTypeToStreamType(AVMediaType codec_type) {
    switch (codec_type) {
    case AVMediaType::AVMEDIA_TYPE_VIDEO:
        return AvPlayerStreamType::Video;
    case AVMediaType::AVMEDIA_TYPE_AUDIO:
        return AvPlayerStreamType::Audio;
    case AVMediaType::AVMEDIA_TYPE_SUBTITLE:
        return AvPlayerStreamType::TimedText;
    default:
        LOG_ERROR(Lib_AvPlayer, "Unexpected AVMediaType {}", magic_enum::enum_name(codec_type));
        return AvPlayerStreamType::Unknown;
    }
}

static bool IsStreamSupported(AVStream* stream) {
    const auto codec_id = stream->codecpar->codec_id;
    return codec_id == AV_CODEC_ID_H264 || codec_id == AV_CODEC_ID_HEVC ||
           codec_id == AV_CODEC_ID_AAC;
}

static constexpr size_t AvSourceThreadStackSize = 1_MB;

static void StartPthread(Kernel::PthreadT& thread, std::stop_source& stop,
                         Kernel::PthreadEntryFunc entry, void* arg) {
    stop = std::stop_source{};
    Kernel::PthreadAttrT attr{};
    g_libkernel->posix_pthread_attr_init(&attr);
    g_libkernel->posix_pthread_attr_setstacksize(&attr, AvSourceThreadStackSize);
    g_libkernel->posix_pthread_create(&thread, &attr, entry, arg);
    g_libkernel->posix_pthread_attr_destroy(&attr);
}

static void JoinPthread(Kernel::PthreadT& thread) {
    if (thread) {
        g_libkernel->posix_pthread_join(thread, nullptr);
        thread = nullptr;
    }
}

static void StopPthread(Kernel::PthreadT& thread, std::stop_source& stop) {
    if (thread) {
        stop.request_stop();
        JoinPthread(thread);
    }
    stop = std::stop_source{};
}

void* PS4_SYSV_ABI AvPlayerSource::DemuxerThreadEntry(void* arg) {
    auto* self = static_cast<AvPlayerSource*>(arg);
    self->DemuxerThread(self->m_demuxer_stop.get_token());
    return nullptr;
}

void* PS4_SYSV_ABI AvPlayerSource::VideoDecoderThreadEntry(void* arg) {
    auto* self = static_cast<AvPlayerSource*>(arg);
    self->VideoDecoderThread(self->m_video_decoder_stop.get_token());
    return nullptr;
}

void* PS4_SYSV_ABI AvPlayerSource::AudioDecoderThreadEntry(void* arg) {
    auto* self = static_cast<AvPlayerSource*>(arg);
    self->AudioDecoderThread(self->m_audio_decoder_stop.get_token());
    return nullptr;
}

AvPlayerSource::AvPlayerSource(AvPlayerStateCallback& state) : m_state(state) {}

AvPlayerSource::~AvPlayerSource() {
    if (HasRunningThreads()) {
        Stop();
    }
}

bool AvPlayerSource::Init(const AvPlayerInitData& init_data, std::string_view path) {
    m_memory_replacement = init_data.memory_replacement;
    m_max_num_video_framebuffers =
        std::min(std::max(2, init_data.num_output_video_framebuffers), 16);

    AVFormatContext* context = avformat_alloc_context();
    if (context == nullptr) {
        LOG_ERROR(Lib_AvPlayer, "Could not allocate AVFormatContext for {}", path);
        return false;
    }

    const auto attach_custom_io = [&]() {
        context->pb = m_up_data_streamer->GetContext();
        context->flags |= AVFMT_FLAG_CUSTOM_IO;
    };

    if (init_data.file_replacement.open != nullptr) {
        LOG_INFO(Lib_AvPlayer, "Opening {} through the game-provided file replacement", path);
        m_up_data_streamer = std::make_unique<AvPlayerFileStreamer>(init_data.file_replacement);
        if (!m_up_data_streamer->Init(path)) {
            avformat_free_context(context);
            return false;
        }
        attach_custom_io();
        if (AVPLAYER_IS_ERROR(avformat_open_input(&context, nullptr, nullptr, nullptr))) {
            return false;
        }
    } else {
        const auto mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
        auto handle = mnt->Open(path, /*writable=*/false);
        if (handle) {
            if (auto host = handle->GetHostPath(); host.has_value()) {
                LOG_INFO(Lib_AvPlayer, "Opening {} directly from host path {}", path,
                         host->string());
                if (AVPLAYER_IS_ERROR(
                        avformat_open_input(&context, host->string().c_str(), nullptr, nullptr))) {
                    return false;
                }
            } else {
                LOG_INFO(Lib_AvPlayer, "Opening {} through a non-host backend handle", path);
                m_up_data_streamer = std::make_unique<AvPlayerHandleStreamer>(std::move(handle));
                if (!m_up_data_streamer->Init(path)) {
                    avformat_free_context(context);
                    return false;
                }
                attach_custom_io();
                if (AVPLAYER_IS_ERROR(avformat_open_input(&context, nullptr, nullptr, nullptr))) {
                    return false;
                }
            }
        } else {
            const auto filepath = mnt->GetHostPath(path);
            LOG_INFO(Lib_AvPlayer, "Opening {} via GetHostPath fallback {}", path,
                     filepath.string());
            if (AVPLAYER_IS_ERROR(
                    avformat_open_input(&context, filepath.string().c_str(), nullptr, nullptr))) {
                return false;
            }
        }
    }
    m_avformat_context = AVFormatContextPtr(context, &ReleaseAVFormatContext);

    return true;
}

bool AvPlayerSource::FindStreams() {
    if (avformat_find_stream_info(m_avformat_context.get(), nullptr) >= 0) {
        m_streams.reserve(m_avformat_context->nb_streams);
        for (u32 idx = 0; idx < m_avformat_context->nb_streams; ++idx) {
            if (!IsStreamSupported(m_avformat_context->streams[idx])) {
                continue;
            }
            m_streams.push_back({idx, CreateStreamInfo(idx)});
        }
    }
    m_duration = DurationMillis();
    return m_streams.size() > 0;
}

s32 AvPlayerSource::GetStreamCount() {
    LOG_INFO(Lib_AvPlayer, "Stream Count: {}", m_streams.size());
    return m_streams.size();
}

static u64 TimestampToMillis(s64 timestamp, AVRational time_base) {
    if (timestamp == AV_NOPTS_VALUE || timestamp <= 0 || time_base.num <= 0 || time_base.den <= 0) {
        return 0;
    }

    const auto millis = av_rescale_q(timestamp, time_base, AVRational{1, 1000});
    return millis > 0 ? u64(millis) : 0;
}

static u64 StreamDurationMillis(const AVFormatContext& context, const AVStream& stream) {
    const auto stream_duration = TimestampToMillis(stream.duration, stream.time_base);
    if (stream_duration != 0) {
        return stream_duration;
    }
    return TimestampToMillis(context.duration, AVRational{1, AV_TIME_BASE});
}

AvPlayerStreamInfo AvPlayerSource::CreateStreamInfo(u32 stream_index) {
    AvPlayerStreamInfo info = {};
    const auto p_stream = m_avformat_context->streams[stream_index];
    info.type = CodecTypeToStreamType(p_stream->codecpar->codec_type);
    info.start_time = 0; // start_time is currently unused and defaults to 0.
    info.duration = StreamDurationMillis(*m_avformat_context, *p_stream);
    const auto p_lang_node = av_dict_get(p_stream->metadata, "language", nullptr, 0);
    if (p_lang_node != nullptr) {
        LOG_INFO(Lib_AvPlayer, "Stream {} language = {}", stream_index, p_lang_node->value);
    } else {
        LOG_WARNING(Lib_AvPlayer, "Stream {} language is unknown", stream_index);
    }
    switch (info.type) {
    case AvPlayerStreamType::Video: {
        LOG_INFO(Lib_AvPlayer, "Stream {} is a video stream.", stream_index);
        info.details.video.aspect_ratio =
            f32(p_stream->codecpar->width) / p_stream->codecpar->height;
        const auto width = Common::AlignUp<u32>(p_stream->codecpar->width, 16);
        const auto height = Common::AlignUp<u32>(p_stream->codecpar->height, 16);
        info.details.video.width = width;
        info.details.video.height = height;
        if (p_lang_node != nullptr) {
            std::memcpy(info.details.video.language_code, p_lang_node->value,
                        std::min(strlen(p_lang_node->value), size_t(3)));
        }
        break;
    }
    case AvPlayerStreamType::Audio: {
        LOG_INFO(Lib_AvPlayer, "Stream {} is an audio stream.", stream_index);
        info.details.audio.channel_count = p_stream->codecpar->ch_layout.nb_channels;
        info.details.audio.sample_rate = p_stream->codecpar->sample_rate;
        info.details.audio.size = 0; // sceAvPlayerGetStreamInfo() is expected to set this to 0
        if (p_lang_node != nullptr) {
            std::memcpy(info.details.audio.language_code, p_lang_node->value,
                        std::min(strlen(p_lang_node->value), size_t(3)));
        }
        break;
    }
    case AvPlayerStreamType::TimedText: {
        info.details.subs.font_size = 12;
        info.details.subs.text_size = 12;
        if (p_lang_node != nullptr) {
            std::memcpy(info.details.subs.language_code, p_lang_node->value,
                        std::min(strlen(p_lang_node->value), size_t(3)));
        }
        break;
    }
    default: {
        UNREACHABLE_MSG("Unknown stream type, codec id {}",
                        magic_enum::enum_name(p_stream->codecpar->codec_type));
    }
    }
    return info;
}

bool AvPlayerSource::GetStreamInfo(u32 stream_index, AvPlayerStreamInfo& info) {
    if (stream_index >= m_streams.size()) {
        LOG_ERROR(Lib_AvPlayer, "Could not get stream {} info.", stream_index);
        return false;
    }
    info = m_streams[stream_index].info;
    return true;
}

bool AvPlayerSource::EnableStream(u32 stream_index) {
    if (m_avformat_context == nullptr || stream_index >= m_streams.size()) {
        return false;
    }
    stream_index = m_streams[stream_index].ffmpeg_index;
    const auto stream = m_avformat_context->streams[stream_index];
    switch (stream->codecpar->codec_type) {
    case AVMediaType::AVMEDIA_TYPE_VIDEO: {
        m_video_stream_index = stream_index;
        LOG_INFO(Lib_AvPlayer, "Video stream {} enabled", stream_index);
        break;
    }
    case AVMediaType::AVMEDIA_TYPE_AUDIO: {
        m_audio_stream_index = stream_index;
        LOG_INFO(Lib_AvPlayer, "Audio stream {} enabled", stream_index);
        break;
    }
    default:
        LOG_WARNING(Lib_AvPlayer, "Unknown stream type {} for stream {}",
                    magic_enum::enum_name(stream->codecpar->codec_type), stream_index);
        break;
    }
    return true;
}

void AvPlayerSource::SetLooping(bool is_looping) {
    m_is_looping = is_looping;
}

std::optional<bool> AvPlayerSource::HasFrames(u32 num_frames) {
    return m_video_packets.Size() > num_frames || m_is_eof;
}

bool AvPlayerSource::Start() {
    std::unique_lock lock(m_state_mutex);

    if (!m_video_stream_index && !m_audio_stream_index) {
        LOG_ERROR(Lib_AvPlayer, "Could not start playback. No streams.");
        return false;
    }
    if (m_video_stream_index) {
        const auto stream_index = m_streams[m_video_stream_index.value()].ffmpeg_index;
        const auto stream = m_avformat_context->streams[stream_index];
        avformat_seek_file(m_avformat_context.get(), m_video_stream_index.value(), 0, 0,
                           stream->duration, 0);
        const auto decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (decoder == nullptr) {
            return false;
        }
        m_video_codec_context =
            AVCodecContextPtr(avcodec_alloc_context3(decoder), &ReleaseAVCodecContext);
        if (avcodec_parameters_to_context(m_video_codec_context.get(), stream->codecpar) < 0) {
            LOG_ERROR(Lib_AvPlayer, "Could not copy stream {} avcodec parameters to context.",
                      m_video_stream_index.value());
            return false;
        }
        if (avcodec_open2(m_video_codec_context.get(), decoder, nullptr) < 0) {
            LOG_ERROR(Lib_AvPlayer, "Could not open avcodec for video stream {}.",
                      m_video_stream_index.value());
            return false;
        }
        const auto pitch = Common::AlignUp<u32>(m_video_codec_context->width, 64);
        const auto height = Common::AlignUp<u32>(m_video_codec_context->height, 16);
        const auto size = (pitch * height * 3) / 2;
        for (u64 index = 0; index < m_max_num_video_framebuffers; ++index) {
            m_video_buffers.Push(GuestBuffer(m_memory_replacement, 0x100, size, true));
        }
    }
    if (m_audio_stream_index) {
        const auto stream_index = m_streams[m_audio_stream_index.value()].ffmpeg_index;
        const auto stream = m_avformat_context->streams[stream_index];
        avformat_seek_file(m_avformat_context.get(), m_audio_stream_index.value(), 0, 0,
                           stream->duration, 0);
        const auto decoder = avcodec_find_decoder(stream->codecpar->codec_id);
        if (decoder == nullptr) {
            return false;
        }
        m_audio_codec_context =
            AVCodecContextPtr(avcodec_alloc_context3(decoder), &ReleaseAVCodecContext);
        if (avcodec_parameters_to_context(m_audio_codec_context.get(), stream->codecpar) < 0) {
            LOG_ERROR(Lib_AvPlayer, "Could not copy stream {} avcodec parameters to context.",
                      m_audio_stream_index.value());
            return false;
        }
        if (avcodec_open2(m_audio_codec_context.get(), decoder, nullptr) < 0) {
            LOG_ERROR(Lib_AvPlayer, "Could not open avcodec for audio stream {}.",
                      m_audio_stream_index.value());
            return false;
        }
        constexpr u8 max_channels = 8;
        constexpr size_t max_sample_size = sizeof(s32);
        const auto size = max_channels * max_sample_size * 1024;
        for (u64 index = 0; index < (m_max_num_video_framebuffers * 2); ++index) {
            m_audio_buffers.Push(GuestBuffer(m_memory_replacement, 0x10, size, false));
        }
    }
    StartPthread(m_demuxer_thread, m_demuxer_stop, DemuxerThreadEntry, this);
    StartPthread(m_video_decoder_thread, m_video_decoder_stop, VideoDecoderThreadEntry, this);
    StartPthread(m_audio_decoder_thread, m_audio_decoder_stop, AudioDecoderThreadEntry, this);
    m_start_time = std::chrono::high_resolution_clock::now();
    return true;
}

bool AvPlayerSource::Stop() {
    std::unique_lock lock(m_state_mutex);

    if (!HasRunningThreads()) {
        LOG_WARNING(Lib_AvPlayer, "Could not stop playback: already stopped.");
        return false;
    }

    if (m_up_data_streamer) {
        m_up_data_streamer->Reset();
    }

    StopPthread(m_video_decoder_thread, m_video_decoder_stop);
    StopPthread(m_audio_decoder_thread, m_audio_decoder_stop);
    StopPthread(m_demuxer_thread, m_demuxer_stop);

    m_current_audio_frame.reset();
    m_current_video_frame.reset();

    m_video_buffers.Clear();
    m_audio_buffers.Clear();
    m_audio_packets.Clear();
    m_video_packets.Clear();
    m_audio_frames.Clear();
    m_video_frames.Clear();

    m_last_audio_ts.reset();
    m_last_data_time.reset();
    m_start_time.reset();
    m_pause_time = {};
    m_pause_duration = {};

    m_is_paused = false;
    m_is_eof = false;
    m_pause_jump_frame_pending = false;
    m_jump_complete_pending = false;
    m_video_skip_until = std::nullopt;
    m_audio_skip_until = std::nullopt;

    return true;
}

void AvPlayerSource::Pause() {
    m_pause_time = std::chrono::high_resolution_clock::now();
    m_is_paused = true;
}

void AvPlayerSource::Resume() {
    m_pause_duration += std::chrono::high_resolution_clock::now() - m_pause_time;
    m_is_paused = false;
    m_pause_jump_frame_pending = false;
}

bool AvPlayerSource::JumpToTime(u64 time) {
    std::unique_lock lock(m_state_mutex);

    if (!HasRunningThreads()) {
        LOG_ERROR(Lib_AvPlayer, "Could not jump to {} ms. Playback is not running.", time);
        return false;
    }
    if (m_duration != 0 && time > m_duration) {
        LOG_ERROR(Lib_AvPlayer, "Could not jump to {} ms. Source duration is {} ms.", time,
                  m_duration);
        return false;
    }

    LOG_INFO(Lib_AvPlayer, "Jumping to {} ms", time);

    // Worker threads must not report EOF to the state machine while they are being restarted.
    m_is_jumping = true;
    StopPthread(m_video_decoder_thread, m_video_decoder_stop);
    StopPthread(m_audio_decoder_thread, m_audio_decoder_stop);
    StopPthread(m_demuxer_thread, m_demuxer_stop);

    // Keep the guest buffers: frames that were never delivered go back to the free lists.
    while (auto frame = m_video_frames.Pop()) {
        m_video_buffers.Push(std::move(frame->buffer));
    }
    while (auto frame = m_audio_frames.Pop()) {
        m_audio_buffers.Push(std::move(frame->buffer));
    }
    m_video_packets.Clear();
    m_audio_packets.Clear();

    bool result = true;
    // Enabled stream indices already are FFmpeg stream indices (see EnableStream).
    const auto ffmpeg_index = m_video_stream_index.has_value() ? m_video_stream_index.value()
                                                               : m_audio_stream_index.value();
    const auto stream = m_avformat_context->streams[ffmpeg_index];
    const auto timestamp = av_rescale_q(s64(time), AVRational{1, 1000}, stream->time_base);
    if (av_seek_frame(m_avformat_context.get(), ffmpeg_index, timestamp, AVSEEK_FLAG_BACKWARD) <
        0) {
        LOG_ERROR(Lib_AvPlayer, "Could not seek the source to {} ms.", time);
        result = false;
    } else {
        // The seek lands on a key frame before the requested time. Decoded frames that precede
        // the requested time are dropped by the decoder threads.
        if (m_video_stream_index.has_value()) {
            m_video_skip_until = time;
        }
        if (m_audio_stream_index.has_value()) {
            m_audio_skip_until = time;
        }
    }
    if (m_video_codec_context != nullptr) {
        avcodec_flush_buffers(m_video_codec_context.get());
    }
    if (m_audio_codec_context != nullptr) {
        avcodec_flush_buffers(m_audio_codec_context.get());
    }

    // Playback clock continues from the requested time.
    const auto now = std::chrono::high_resolution_clock::now();
    const auto reference = m_is_paused ? m_pause_time : now;
    m_start_time = reference - std::chrono::milliseconds(time);
    m_pause_duration = {};
    if (m_audio_stream_index.has_value()) {
        m_last_audio_ts = time;
        m_last_data_time = reference;
    } else {
        m_last_audio_ts.reset();
        m_last_data_time.reset();
    }

    // While paused the player still delivers the first frame after the jump, so that
    // the game can show the new position.
    m_pause_jump_frame_pending = m_is_paused.load();
    // The game is notified once the first data after the jump has been delivered.
    m_jump_complete_pending = result;
    m_is_eof = false;

    StartPthread(m_demuxer_thread, m_demuxer_stop, DemuxerThreadEntry, this);
    StartPthread(m_video_decoder_thread, m_video_decoder_stop, VideoDecoderThreadEntry, this);
    StartPthread(m_audio_decoder_thread, m_audio_decoder_stop, AudioDecoderThreadEntry, this);
    m_is_jumping = false;

    // A paused audio-only source has no frame to deliver, so the jump is already complete.
    if (result && m_is_paused && !m_video_stream_index.has_value() &&
        m_jump_complete_pending.exchange(false)) {
        m_state.OnWarning(ORBIS_AVPLAYER_ERROR_WAR_JUMP_COMPLETE);
    }

    return result;
}

bool AvPlayerSource::GetVideoData(AvPlayerFrameInfo& video_info) {
    AvPlayerFrameInfoEx info{};
    if (!GetVideoData(info)) {
        return false;
    }
    video_info = {};
    video_info.timestamp = u64(info.timestamp);
    video_info.p_data = reinterpret_cast<u8*>(info.p_data);
    video_info.details.video.aspect_ratio = info.details.video.aspect_ratio;
    video_info.details.video.width = info.details.video.width;
    video_info.details.video.height = info.details.video.height;
    return true;
}

bool AvPlayerSource::GetVideoData(AvPlayerFrameInfoEx& video_info) {
    if (!IsActive()) {
        return false;
    }

    // A paused player only delivers the frame that follows a jump.
    const bool is_jump_frame = m_is_paused && m_pause_jump_frame_pending;
    if (m_is_paused && !is_jump_frame) {
        return false;
    }

    if (m_video_frames.Size() == 0) {
        return false;
    }

    const auto current_time = CurrentTime();
    const auto& new_frame = m_video_frames.Front();
    if (!is_jump_frame && m_state.GetSyncMode() == AvPlayerAvSyncMode::Default) {
        if (new_frame.info.timestamp > current_time) {
            return false;
        }
    }

    if (m_current_video_frame.has_value()) {
        m_video_buffers.Push(std::move(m_current_video_frame->buffer));
        m_current_video_frame.reset();
        m_video_buffers_cv.Notify();
    }

    auto frame = m_video_frames.Pop();
    video_info = frame->info;

    m_current_video_frame = std::move(frame);
    if (is_jump_frame) {
        m_pause_jump_frame_pending = false;
    }
    if (m_jump_complete_pending.exchange(false)) {
        m_state.OnWarning(ORBIS_AVPLAYER_ERROR_WAR_JUMP_COMPLETE);
    }
    return true;
}

bool AvPlayerSource::GetAudioData(AvPlayerFrameInfo& audio_info) {
    if (!IsActive() || m_is_paused) {
        return false;
    }

    if (m_audio_frames.Size() == 0) {
        return false;
    }

    if (m_current_audio_frame.has_value()) {
        m_audio_buffers.Push(std::move(m_current_audio_frame->buffer));
        m_current_audio_frame.reset();
        m_audio_buffers_cv.Notify();
    }

    auto frame = m_audio_frames.Pop();
    m_last_audio_ts = frame->info.timestamp;
    m_last_data_time = std::chrono::high_resolution_clock::now();
    m_pause_duration = std::chrono::high_resolution_clock::duration(0);

    audio_info = {};
    audio_info.timestamp = frame->info.timestamp;
    audio_info.p_data = reinterpret_cast<u8*>(frame->info.p_data);
    audio_info.details.audio.sample_rate = frame->info.details.audio.sample_rate;
    audio_info.details.audio.size = frame->info.details.audio.size;
    audio_info.details.audio.channel_count = frame->info.details.audio.channel_count;
    m_current_audio_frame = std::move(frame);
    if (!m_video_stream_index.has_value() && m_jump_complete_pending.exchange(false)) {
        m_state.OnWarning(ORBIS_AVPLAYER_ERROR_WAR_JUMP_COMPLETE);
    }
    return true;
}

u64 AvPlayerSource::DurationMillis() const {
    if (m_avformat_context == nullptr) {
        return 0;
    }

    u64 duration = 0;
    const auto add_stream_duration = [&](std::optional<s32> stream_index) {
        if (!stream_index.has_value()) {
            return;
        }
        if (stream_index.value() < 0) {
            return;
        }
        const auto index = m_streams[stream_index.value()].ffmpeg_index;
        if (index >= m_streams.size()) {
            return;
        }
        const auto stream = m_avformat_context->streams[index];
        if (stream == nullptr) {
            return;
        }
        duration = std::max(duration, StreamDurationMillis(*m_avformat_context, *stream));
    };

    add_stream_duration(m_video_stream_index);
    add_stream_duration(m_audio_stream_index);

    if (duration == 0) {
        for (u32 index = 0; index < m_avformat_context->nb_streams; ++index) {
            const auto stream = m_avformat_context->streams[index];
            if (stream != nullptr) {
                duration = std::max(duration, StreamDurationMillis(*m_avformat_context, *stream));
            }
        }
    }

    return duration;
}

u64 AvPlayerSource::CurrentTime() {
    if (!m_start_time.has_value()) {
        return 0;
    }

    if (m_is_eof && !IsActive()) {
        return m_duration;
    }
    if (!IsActive()) {
        return 0;
    }

    using namespace std::chrono;
    const auto now = m_is_paused.load() ? m_pause_time : high_resolution_clock::now();
    if (m_audio_stream_index) {
        const auto last_audio = m_last_data_time.value_or(now);
        const auto elapsed =
            duration_cast<milliseconds>(now - last_audio - m_pause_duration).count();
        return m_last_audio_ts.value_or(0) + elapsed;
    }

    const auto elapsed =
        duration_cast<milliseconds>(now - m_start_time.value() - m_pause_duration).count();
    if (elapsed <= 0) {
        return 0;
    }
    const auto current_time = u64(elapsed);
    return m_duration != 0 && current_time > m_duration ? m_duration : current_time;
}

bool AvPlayerSource::IsActive() {
    return !m_is_eof || m_audio_packets.Size() != 0 || m_video_packets.Size() != 0 ||
           m_video_frames.Size() != 0 || m_audio_frames.Size() != 0;
}

void AvPlayerSource::ReleaseAVPacket(AVPacket* packet) {
    if (packet != nullptr) {
        av_packet_free(&packet);
    }
}

void AvPlayerSource::ReleaseAVFrame(AVFrame* frame) {
    if (frame != nullptr) {
        av_frame_free(&frame);
    }
}

void AvPlayerSource::ReleaseAVCodecContext(AVCodecContext* context) {
    if (context != nullptr) {
        avcodec_free_context(&context);
    }
}

void AvPlayerSource::ReleaseSWRContext(SwrContext* context) {
    if (context != nullptr) {
        swr_free(&context);
    }
}

void AvPlayerSource::ReleaseSWSContext(SwsContext* context) {
    if (context != nullptr) {
        sws_freeContext(context);
    }
}

void AvPlayerSource::ReleaseAVFormatContext(AVFormatContext* context) {
    if (context != nullptr) {
        avformat_close_input(&context);
    }
}

void AvPlayerSource::DemuxerThread(std::stop_token stop) {
    using namespace std::chrono;
    Common::SetCurrentThreadName("shadPS4:AvDemuxer");

    if (!m_audio_stream_index.has_value() && !m_video_stream_index.has_value()) {
        LOG_WARNING(Lib_AvPlayer, "Could not start DEMUXER thread. No streams enabled.");
        return;
    }
    LOG_INFO(Lib_AvPlayer, "Demuxer Thread started");

    while (!stop.stop_requested()) {
        if (m_video_packets.Size() > 30 &&
            (!m_audio_stream_index.has_value() || m_audio_packets.Size() > 8)) {
            std::this_thread::sleep_for(milliseconds(5));
            continue;
        }
        AVPacketPtr up_packet(av_packet_alloc(), &ReleaseAVPacket);
        const auto res = av_read_frame(m_avformat_context.get(), up_packet.get());
        if (res < 0) {
            if (res == AVERROR_EOF) {
                if (m_is_looping) {
                    LOG_INFO(Lib_AvPlayer, "EOF reached in demuxer. Looping the source...");
                    m_state.OnWarning(ORBIS_AVPLAYER_ERROR_WAR_LOOPING_BACK);
                    m_video_skip_until = std::nullopt;
                    m_audio_skip_until = std::nullopt;
                    avio_seek(m_avformat_context->pb, 0, SEEK_SET);
                    if (m_video_stream_index.has_value()) {
                        const auto index = m_streams[m_video_stream_index.value()].ffmpeg_index;
                        const auto stream = m_avformat_context->streams[index];
                        avformat_seek_file(m_avformat_context.get(), index, 0, 0, stream->duration,
                                           0);
                    }
                    if (m_audio_stream_index.has_value()) {
                        const auto index = m_streams[m_audio_stream_index.value()].ffmpeg_index;
                        const auto stream = m_avformat_context->streams[index];
                        avformat_seek_file(m_avformat_context.get(), index, 0, 0, stream->duration,
                                           0);
                    }
                    continue;
                } else {
                    LOG_INFO(Lib_AvPlayer, "EOF reached in demuxer. Exiting.");
                    break;
                }
            } else {
                LOG_ERROR(Lib_AvPlayer, "Could not read AV frame: error = {}", res);
                m_state.OnError();
                return;
            }
            break;
        }
        if (up_packet->stream_index == m_video_stream_index) {
            m_video_packets.Push(std::move(up_packet));
            m_video_packets_cv.Notify();
        } else if (up_packet->stream_index == m_audio_stream_index) {
            m_audio_packets.Push(std::move(up_packet));
            m_audio_packets_cv.Notify();
        }
    }

    m_is_eof = true;

    m_video_packets_cv.Notify();
    m_audio_packets_cv.Notify();
    m_video_frames_cv.Notify();
    m_audio_frames_cv.Notify();
    m_video_buffers_cv.Notify();
    m_audio_buffers_cv.Notify();

    JoinPthread(m_video_decoder_thread);
    JoinPthread(m_audio_decoder_thread);
    if (!m_is_jumping) {
        m_state.OnEOF();
    }

    LOG_INFO(Lib_AvPlayer, "Demuxer Thread exited normally");
    JoinPthread(m_demuxer_thread);
}

AvPlayerSource::AVFramePtr AvPlayerSource::ConvertVideoFrame(const AVFrame& frame) {
    auto nv12_frame = AVFramePtr{av_frame_alloc(), &ReleaseAVFrame};
    nv12_frame->best_effort_timestamp = frame.best_effort_timestamp;
    nv12_frame->pts = frame.pts;
    nv12_frame->pkt_dts = frame.pkt_dts < 0 ? 0 : frame.pkt_dts;
    nv12_frame->format = AV_PIX_FMT_NV12;
    nv12_frame->width = frame.width;
    nv12_frame->height = frame.height;
    nv12_frame->sample_aspect_ratio = frame.sample_aspect_ratio;
    nv12_frame->crop_top = frame.crop_top;
    nv12_frame->crop_bottom = frame.crop_bottom;
    nv12_frame->crop_left = frame.crop_left;
    nv12_frame->crop_right = frame.crop_right;

    av_frame_get_buffer(nv12_frame.get(), 0);

    if (m_sws_context == nullptr) {
        m_sws_context =
            SWSContextPtr(sws_getContext(frame.width, frame.height, AVPixelFormat(frame.format),
                                         nv12_frame->width, nv12_frame->height, AV_PIX_FMT_NV12,
                                         SWS_FAST_BILINEAR, nullptr, nullptr, nullptr),
                          &ReleaseSWSContext);
    }
    const auto res = sws_scale(m_sws_context.get(), frame.data, frame.linesize, 0, frame.height,
                               nv12_frame->data, nv12_frame->linesize);
    if (res < 0) {
        LOG_ERROR(Lib_AvPlayer, "Could not convert to NV12: {}", av_err2str(res));
        return AVFramePtr{nullptr, &ReleaseAVFrame};
    }
    return nv12_frame;
}

static u64 FrameTimestampMillis(const AVFrame& frame, AVRational time_base) {
    auto timestamp = frame.best_effort_timestamp;
    if (timestamp == AV_NOPTS_VALUE) {
        timestamp = frame.pts;
    }
    if (timestamp == AV_NOPTS_VALUE) {
        timestamp = frame.pkt_dts;
    }
    if (timestamp == AV_NOPTS_VALUE || timestamp < 0 || time_base.den <= 0) {
        return 0;
    }

    const auto millis = av_rescale_q(timestamp, time_base, AVRational{1, 1000});
    return millis > 0 ? u64(millis) : 0;
}

// Returns true for frames decoded after a jump that precede the requested time.
static bool IsFrameBeforeJumpTarget(const AVFrame& frame, AVRational time_base,
                                    std::atomic<std::optional<u64>>& skip_until) {
    const auto target = skip_until.load();
    if (!target.has_value()) {
        return false;
    }
    if (frame.best_effort_timestamp == AV_NOPTS_VALUE && frame.pts == AV_NOPTS_VALUE &&
        frame.pkt_dts == AV_NOPTS_VALUE) {
        skip_until = std::nullopt;
        return false;
    }
    if (FrameTimestampMillis(frame, time_base) < target.value()) {
        return true;
    }
    skip_until = std::nullopt;
    return false;
}

Frame AvPlayerSource::PrepareVideoFrame(GuestBuffer buffer, const AVFrame& frame) {
    ASSERT(frame.format == AV_PIX_FMT_NV12);

    auto p_buffer = buffer.GetBuffer();
    Videodec::CopyNV12Data(p_buffer, buffer.Size(), frame);

    const auto stream_index = m_streams[m_video_stream_index.value()].ffmpeg_index;
    const auto stream = m_avformat_context->streams[stream_index];
    const auto timestamp = FrameTimestampMillis(frame, stream->time_base);

    const auto width = Common::AlignUp<u32>(frame.width, 16);
    const auto pitch = Common::AlignUp<u32>(frame.width, 64);
    const auto height = Common::AlignUp<u32>(frame.height, 16);
    Core::Memory::Instance()->InvalidateMemory(reinterpret_cast<VAddr>(p_buffer),
                                               (width * height * 3) / 2);

    return Frame{
        .buffer = std::move(buffer),
        .info =
            {
                .p_data = p_buffer,
                .timestamp = timestamp,
                .details =
                    {
                        .video =
                            {
                                .width = width,
                                .height = height,
                                .aspect_ratio = (float)av_q2d(frame.sample_aspect_ratio),
                                .crop_left_offset = u32(frame.crop_left),
                                .crop_right_offset = u32(frame.crop_right + (pitch - frame.width)),
                                .crop_top_offset = u32(frame.crop_top),
                                .crop_bottom_offset =
                                    u32(frame.crop_bottom + (height - frame.height)),
                                .pitch = pitch,
                                .luma_bit_depth = 8,
                                .chroma_bit_depth = 8,
                            },
                    },
            },
    };
}

void AvPlayerSource::VideoDecoderThread(std::stop_token stop) {
    using namespace std::chrono;
    Common::SetCurrentThreadName("shadPS4:AvVideoDecoder");

    LOG_INFO(Lib_AvPlayer, "Video Decoder Thread started");
    while ((!m_is_eof || m_video_packets.Size() != 0) && !stop.stop_requested()) {
        if (m_video_packets.Size() == 0 &&
            !m_video_packets_cv.Wait(stop, [this] { return m_video_packets.Size() != 0; })) {
            continue;
        }
        const auto packet = m_video_packets.Pop();
        if (!packet.has_value()) {
            continue;
        }

        auto res = avcodec_send_packet(m_video_codec_context.get(), packet->get());
        if (res < 0 && res != AVERROR(EAGAIN)) {
            m_state.OnError();
            LOG_ERROR(Lib_AvPlayer, "Could not send packet to the video codec. Error = {}",
                      av_err2str(res));
            return;
        }
        while (res >= 0) {
            if (m_video_buffers.Size() == 0 &&
                !m_video_buffers_cv.Wait(stop, [this] { return m_video_buffers.Size() != 0; })) {
                break;
            }
            auto up_frame = AVFramePtr(av_frame_alloc(), &ReleaseAVFrame);
            res = avcodec_receive_frame(m_video_codec_context.get(), up_frame.get());
            if (res < 0) {
                if (res == AVERROR_EOF) {
                    LOG_INFO(Lib_AvPlayer, "EOF reached in video decoder");
                    return;
                } else if (res != AVERROR(EAGAIN)) {
                    LOG_ERROR(Lib_AvPlayer,
                              "Could not receive frame from the video codec. Error = {}",
                              av_err2str(res));
                    m_state.OnError();
                    return;
                }
            } else {
                const auto time_base =
                    m_avformat_context->streams[m_video_stream_index.value()]->time_base;
                if (IsFrameBeforeJumpTarget(*up_frame, time_base, m_video_skip_until)) {
                    continue;
                }
                auto buffer = m_video_buffers.Pop();
                if (!buffer.has_value()) {
                    // Video buffers queue was cleared. This means that player was stopped.
                    break;
                }
                if (up_frame->format != AV_PIX_FMT_NV12) {
                    const auto nv12_frame = ConvertVideoFrame(*up_frame);
                    if (nv12_frame == nullptr) {
                        m_state.OnError();
                        return;
                    }
                    m_video_frames.Push(PrepareVideoFrame(std::move(buffer.value()), *nv12_frame));
                } else {
                    m_video_frames.Push(PrepareVideoFrame(std::move(buffer.value()), *up_frame));
                }
                m_video_frames_cv.Notify();
            }
        }
    }

    LOG_INFO(Lib_AvPlayer, "Video Decoder Thread exited normally");
    JoinPthread(m_video_decoder_thread);
}

AvPlayerSource::AVFramePtr AvPlayerSource::ConvertAudioFrame(const AVFrame& frame) {
    auto pcm16_frame = AVFramePtr{av_frame_alloc(), &ReleaseAVFrame};
    pcm16_frame->best_effort_timestamp = frame.best_effort_timestamp;
    pcm16_frame->pts = frame.pts;
    pcm16_frame->pkt_dts = frame.pkt_dts < 0 ? 0 : frame.pkt_dts;
    pcm16_frame->format = AV_SAMPLE_FMT_S16;
    pcm16_frame->ch_layout = frame.ch_layout;
    pcm16_frame->sample_rate = frame.sample_rate;

    if (m_swr_context == nullptr) {
        SwrContext* swr_context = nullptr;
        AVChannelLayout in_ch_layout = frame.ch_layout;
        AVChannelLayout out_ch_layout = frame.ch_layout;
        swr_alloc_set_opts2(&swr_context, &out_ch_layout, AV_SAMPLE_FMT_S16, frame.sample_rate,
                            &in_ch_layout, AVSampleFormat(frame.format), frame.sample_rate, 0,
                            nullptr);
        m_swr_context = SWRContextPtr(swr_context, &ReleaseSWRContext);
        swr_init(m_swr_context.get());
    }
    const auto res = swr_convert_frame(m_swr_context.get(), pcm16_frame.get(), &frame);
    if (res < 0) {
        LOG_ERROR(Lib_AvPlayer, "Could not convert to NV12: {}", av_err2str(res));
        return AVFramePtr{nullptr, &ReleaseAVFrame};
    }
    return pcm16_frame;
}

Frame AvPlayerSource::PrepareAudioFrame(GuestBuffer buffer, const AVFrame& frame) {
    ASSERT(frame.format == AV_SAMPLE_FMT_S16);
    ASSERT(frame.nb_samples <= 1024);

    auto p_buffer = buffer.GetBuffer();
    const auto size = frame.ch_layout.nb_channels * frame.nb_samples * sizeof(u16);
    std::memcpy(p_buffer, frame.data[0], size);

    const auto stream_index = m_streams[m_audio_stream_index.value()].ffmpeg_index;
    const auto stream = m_avformat_context->streams[stream_index];
    const auto timestamp = FrameTimestampMillis(frame, stream->time_base);

    return Frame{
        .buffer = std::move(buffer),
        .info =
            {
                .p_data = p_buffer,
                .timestamp = timestamp,
                .details =
                    {
                        .audio =
                            {
                                .channel_count = u16(frame.ch_layout.nb_channels),
                                .sample_rate = u32(frame.sample_rate),
                                .size = u32(size),
                            },
                    },
            },
    };
}

void AvPlayerSource::AudioDecoderThread(std::stop_token stop) {
    using namespace std::chrono;
    Common::SetCurrentThreadName("shadPS4:AvAudioDecoder");

    LOG_INFO(Lib_AvPlayer, "Audio Decoder Thread started");
    while ((!m_is_eof || m_audio_packets.Size() != 0) && !stop.stop_requested()) {
        if (m_audio_packets.Size() == 0 &&
            !m_audio_packets_cv.Wait(stop, [this] { return m_audio_packets.Size() != 0; })) {
            continue;
        }
        const auto packet = m_audio_packets.Pop();
        if (!packet.has_value()) {
            continue;
        }
        auto res = avcodec_send_packet(m_audio_codec_context.get(), packet->get());
        if (res < 0 && res != AVERROR(EAGAIN)) {
            m_state.OnError();
            LOG_ERROR(Lib_AvPlayer, "Could not send packet to the audio codec. Error = {}",
                      av_err2str(res));
            return;
        }
        while (res >= 0) {
            if (m_audio_buffers.Size() == 0 &&
                !m_audio_buffers_cv.Wait(stop, [this] { return m_audio_buffers.Size() != 0; })) {
                break;
            }

            auto up_frame = AVFramePtr(av_frame_alloc(), &ReleaseAVFrame);
            res = avcodec_receive_frame(m_audio_codec_context.get(), up_frame.get());
            if (res < 0) {
                if (res == AVERROR_EOF) {
                    LOG_INFO(Lib_AvPlayer, "EOF reached in audio decoder");
                    return;
                } else if (res != AVERROR(EAGAIN)) {
                    m_state.OnError();
                    LOG_ERROR(Lib_AvPlayer,
                              "Could not receive frame from the audio codec. Error = {}",
                              av_err2str(res));
                    return;
                }
            } else {
                const auto time_base =
                    m_avformat_context->streams[m_audio_stream_index.value()]->time_base;
                if (IsFrameBeforeJumpTarget(*up_frame, time_base, m_audio_skip_until)) {
                    continue;
                }
                auto buffer = m_audio_buffers.Pop();
                if (!buffer.has_value()) {
                    // Audio buffers queue was cleared. This means that player was stopped.
                    break;
                }
                if (up_frame->format != AV_SAMPLE_FMT_S16) {
                    const auto pcm16_frame = ConvertAudioFrame(*up_frame);
                    m_audio_frames.Push(PrepareAudioFrame(std::move(buffer.value()), *pcm16_frame));
                } else {
                    m_audio_frames.Push(PrepareAudioFrame(std::move(buffer.value()), *up_frame));
                }
                m_audio_frames_cv.Notify();
            }
        }
    }

    LOG_INFO(Lib_AvPlayer, "Audio Decoder Thread exited normally");
    JoinPthread(m_audio_decoder_thread);
}

bool AvPlayerSource::HasRunningThreads() const {
    return m_demuxer_thread != nullptr || m_video_decoder_thread != nullptr ||
           m_audio_decoder_thread != nullptr;
}

} // namespace Libraries::AvPlayer
