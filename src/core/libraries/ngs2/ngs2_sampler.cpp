// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

#include "core/libraries/error_codes.h"
#include "core/libraries/ngs2/ngs2_error.h"
#include "core/libraries/ngs2/ngs2_runtime.h"

extern "C" {
#include <libatrac9.h>
}

namespace Libraries::Ngs2 {

namespace {

constexpr u32 MaxWaveformBlocks = 16;

constexpr std::array<std::array<s32, 2>, 5> VagFilter{{
    {0, 0},
    {60, 0},
    {115, -52},
    {98, -55},
    {122, -60},
}};

bool IsSupportedWaveformType(u32 type) {
    switch (static_cast<WaveformType>(type)) {
    case WaveformType::PcmI16LittleEndian:
    case WaveformType::PcmI16BigEndian:
    case WaveformType::PcmI24LittleEndian:
    case WaveformType::PcmI24BigEndian:
    case WaveformType::PcmI32LittleEndian:
    case WaveformType::PcmI32BigEndian:
    case WaveformType::PcmF32LittleEndian:
    case WaveformType::PcmF32BigEndian:
    case WaveformType::Vag:
    case WaveformType::Hevag:
    case WaveformType::Atrac9:
    case WaveformType::Atrac9Alt:
        return true;
    default:
        return false;
    }
}

void DecodeVagChunk(const u8* src, u32 channels, std::array<s32, MaxVoiceChannels>& hist1,
                    std::array<s32, MaxVoiceChannels>& hist2, std::vector<float>& out,
                    bool& endFlag) {
    constexpr u32 SamplesPerFrame = 28;
    const size_t base = out.size();
    out.resize(base + static_cast<size_t>(SamplesPerFrame) * channels, 0.0f);

    for (u32 ch = 0; ch < channels; ++ch) {
        const u8* frame = src + static_cast<size_t>(ch) * 16;
        const u8 predictShift = frame[0];
        const u8 flags = frame[1];
        if (flags == 0x07) {
            endFlag = true;
        }

        u32 shift = predictShift & 0x0F;
        if (shift > 12) {
            shift = 9;
        }
        const u32 filter = std::min<u32>((predictShift >> 4) & 0x0F, 4);
        const s32 f0 = VagFilter[filter][0];
        const s32 f1 = VagFilter[filter][1];

        for (u32 i = 0; i < 14; ++i) {
            const u8 byte = frame[2 + i];
            for (u32 n = 0; n < 2; ++n) {
                const u8 raw = (n == 0) ? (byte & 0x0F) : ((byte >> 4) & 0x0F);
                const s32 nibble = static_cast<s32>(static_cast<s8>(raw << 4)) >> 4;
                const s32 shifted = (nibble * (1 << 12)) >> shift;
                const s32 predicted = (hist1[ch] * f0 + hist2[ch] * f1 + 32) >> 6;
                const s32 sample = std::clamp(shifted + predicted, -32768, 32767);
                hist2[ch] = hist1[ch];
                hist1[ch] = sample;

                const u32 sampleIdx = i * 2 + n;
                out[base + static_cast<size_t>(sampleIdx) * channels + ch] =
                    static_cast<float>(sample) / 32768.0f;
            }
        }
    }
}

} // namespace

void Atrac9HandleDeleter::operator()(void* handle) const {
    if (handle) {
        Atrac9ReleaseHandle(handle);
    }
}

u32 WaveformSampleBytes(WaveformType type) {
    switch (type) {
    case WaveformType::PcmI16LittleEndian:
    case WaveformType::PcmI16BigEndian:
        return 2;
    case WaveformType::PcmI24LittleEndian:
    case WaveformType::PcmI24BigEndian:
        return 3;
    default:
        return 4;
    }
}

float ReadWaveformSample(const u8* sample, WaveformType type) {
    switch (type) {
    case WaveformType::PcmI16LittleEndian: {
        s16 value;
        std::memcpy(&value, sample, sizeof(value));
        return static_cast<float>(value) / 32768.0f;
    }
    case WaveformType::PcmI16BigEndian: {
        u16 value;
        std::memcpy(&value, sample, sizeof(value));
        return static_cast<float>(static_cast<s16>(std::byteswap(value))) / 32768.0f;
    }
    case WaveformType::PcmI24LittleEndian: {
        const s32 value = sample[0] | (sample[1] << 8) | (sample[2] << 16);
        return static_cast<float>((value ^ 0x800000) - 0x800000) / 8388608.0f;
    }
    case WaveformType::PcmI24BigEndian: {
        const s32 value = sample[2] | (sample[1] << 8) | (sample[0] << 16);
        return static_cast<float>((value ^ 0x800000) - 0x800000) / 8388608.0f;
    }
    case WaveformType::PcmI32LittleEndian: {
        s32 value;
        std::memcpy(&value, sample, sizeof(value));
        return static_cast<float>(static_cast<double>(value) / 2147483648.0);
    }
    case WaveformType::PcmI32BigEndian: {
        u32 value;
        std::memcpy(&value, sample, sizeof(value));
        return static_cast<float>(static_cast<double>(static_cast<s32>(std::byteswap(value))) /
                                  2147483648.0);
    }
    case WaveformType::PcmF32LittleEndian: {
        float value;
        std::memcpy(&value, sample, sizeof(value));
        return value;
    }
    case WaveformType::PcmF32BigEndian: {
        u32 bits;
        std::memcpy(&bits, sample, sizeof(bits));
        return std::bit_cast<float>(std::byteswap(bits));
    }
    default:
        return 0.0f;
    }
}

s32 SamplerVoice::Setup(const OrbisNgs2WaveformFormat& waveformFormat) {
    if (!IsSupportedWaveformType(waveformFormat.waveformType)) {
        return ORBIS_NGS2_ERROR_INVALID_WAVEFORM_TYPE;
    }
    if (waveformFormat.sampleRate == 0) {
        return ORBIS_NGS2_ERROR_INVALID_SAMPLE_RATE;
    }

    const auto type = static_cast<WaveformType>(waveformFormat.waveformType);
    if (type == WaveformType::Atrac9 || type == WaveformType::Atrac9Alt) {
        u32 cfg = waveformFormat.configData;
        u8 cfgBytes[4];
        std::memcpy(cfgBytes, &cfg, sizeof(cfgBytes));
        if (cfgBytes[0] != 0xFE && cfgBytes[3] == 0xFE) {
            cfg = std::byteswap(cfg);
            std::memcpy(cfgBytes, &cfg, sizeof(cfgBytes));
        }

        std::unique_ptr<void, Atrac9HandleDeleter> handle{Atrac9GetHandle()};
        if (!handle || Atrac9InitDecoder(handle.get(), cfgBytes) != 0) {
            return ORBIS_NGS2_ERROR_INVALID_WAVEFORM_CONFIG;
        }

        Atrac9CodecInfo info{};
        if (Atrac9GetCodecInfo(handle.get(), &info) != 0 || info.channels < 1 ||
            info.frameSamples < 1) {
            return ORBIS_NGS2_ERROR_INVALID_WAVEFORM_CONFIG;
        }

        const u32 channels = waveformFormat.numChannels ? waveformFormat.numChannels
                                                        : static_cast<u32>(info.channels);
        if (channels < 1 || channels > MaxVoiceChannels) {
            return ORBIS_NGS2_ERROR_INVALID_NUM_CHANNELS;
        }

        Reset();
        format = waveformFormat;
        format.numChannels = channels;
        at9Handle = std::move(handle);
        at9Channels = info.channels;
        at9FrameSamples = info.frameSamples;
        at9SuperframeSize = info.superframeSize;
        at9FramesInSuperframe = std::max(1, info.framesInSuperframe);
        at9FrameIndex = 0;
        at9SuperframeRemain = info.superframeSize;
        sampleBytes = sizeof(float);
        frameBytes = sampleBytes * channels;
        setup = true;
        return ORBIS_OK;
    }

    if (waveformFormat.numChannels < 1 || waveformFormat.numChannels > MaxVoiceChannels) {
        return ORBIS_NGS2_ERROR_INVALID_NUM_CHANNELS;
    }

    Reset();
    format = waveformFormat;
    if (type == WaveformType::Vag || type == WaveformType::Hevag) {
        sampleBytes = sizeof(float);
    } else {
        sampleBytes = WaveformSampleBytes(type);
    }
    frameBytes = sampleBytes * format.numChannels;
    setup = true;
    return ORBIS_OK;
}

void SamplerVoice::SetPitch(float ratio) {
    if (std::isfinite(ratio) && ratio > 0.0f) {
        pitchRatio = std::clamp(ratio, 0.0625f, 16.0f);
    }
}

s32 SamplerVoice::AddBlocks(const void* data, u32 numBlocks, const OrbisNgs2WaveformBlock* aBlock,
                            [[maybe_unused]] u32 flags) {
    if (!setup) {
        return ORBIS_NGS2_ERROR_UNINIT_VOICE;
    }
    if (numBlocks == 0) {
        return ORBIS_OK;
    }
    if (numBlocks > MaxWaveformBlocks) {
        return ORBIS_NGS2_ERROR_INVALID_NUM_WAVEFORM_BLOCKS;
    }
    if (!aBlock || !data) {
        return ORBIS_NGS2_ERROR_INVALID_WAVEFORM_BLOCK_ADDRESS;
    }

    waveformData = data;
    const auto type = static_cast<WaveformType>(format.waveformType);
    const u32 channels = format.numChannels;

    for (const auto& block : std::span{aBlock, numBlocks}) {
        const u8* src = static_cast<const u8*>(data) + block.dataOffset;

        if ((type == WaveformType::Atrac9 || type == WaveformType::Atrac9Alt) && at9Handle) {
            std::vector<float> decoded;
            if (at9SuperframeSize > 0 && at9FrameSamples > 0) {
                const size_t superframes =
                    (static_cast<size_t>(block.dataSize) + at9SuperframeSize - 1) /
                    at9SuperframeSize;
                decoded.reserve(superframes * at9FramesInSuperframe * at9FrameSamples * channels);
            }
            std::vector<float> framePcm(static_cast<size_t>(at9FrameSamples) * at9Channels);
            u32 offset = 0;
            while (offset < block.dataSize) {
                int bytesUsed = 0;
                const int status = Atrac9DecodeF32(at9Handle.get(), src + offset,
                                                   static_cast<int>(block.dataSize - offset),
                                                   framePcm.data(), &bytesUsed, 0);
                if (status != 0 || bytesUsed <= 0) {
                    break;
                }
                if (static_cast<u32>(at9Channels) == channels) {
                    decoded.insert(decoded.end(), framePcm.begin(), framePcm.end());
                } else {
                    const size_t base = decoded.size();
                    decoded.resize(base + static_cast<size_t>(at9FrameSamples) * channels, 0.0f);
                    const u32 copyCh = std::min(channels, static_cast<u32>(at9Channels));
                    for (int s = 0; s < at9FrameSamples; ++s) {
                        for (u32 ch = 0; ch < copyCh; ++ch) {
                            decoded[base + static_cast<size_t>(s) * channels + ch] =
                                framePcm[static_cast<size_t>(s) * at9Channels + ch];
                        }
                    }
                }
                offset += static_cast<u32>(bytesUsed);
                at9SuperframeRemain -= bytesUsed;
                ++at9FrameIndex;
                if (at9SuperframeSize > 0 && (at9FrameIndex % at9FramesInSuperframe) == 0) {
                    if (at9SuperframeRemain > 0) {
                        offset += static_cast<u32>(std::min<u32>(
                            static_cast<u32>(at9SuperframeRemain), block.dataSize - offset));
                    }
                    at9SuperframeRemain = at9SuperframeSize;
                    at9FrameIndex = 0;
                }
            }

            const u32 availableFrames = static_cast<u32>(decoded.size() / channels);
            const u32 skipFrames = std::min(block.numSkipSamples, availableFrames);
            const u32 numFrames =
                block.numSamples == 0 || block.numSamples == InfiniteRepeats
                    ? availableFrames
                    : static_cast<u32>(std::min<u64>(
                          static_cast<u64>(skipFrames) + block.numSamples, availableFrames));
            blocks.push_back({.data = src,
                              .decodedPcm = std::move(decoded),
                              .numFrames = numFrames,
                              .numRepeats = block.numRepeats,
                              .position = static_cast<double>(skipFrames),
                              .countedFrames = skipFrames});
            continue;
        }

        if (type == WaveformType::Vag || type == WaveformType::Hevag) {
            std::vector<float> decoded;
            const u32 chunkBytes = 16 * channels;
            decoded.reserve(static_cast<size_t>(block.dataSize / chunkBytes) * 28 * channels);
            bool endFlag = false;
            for (u32 offset = 0; offset + chunkBytes <= block.dataSize && !endFlag;
                 offset += chunkBytes) {
                DecodeVagChunk(src + offset, channels, vagHist1, vagHist2, decoded, endFlag);
            }

            const u32 availableFrames = static_cast<u32>(decoded.size() / channels);
            const u32 skipFrames = std::min(block.numSkipSamples, availableFrames);
            const u32 numFrames =
                block.numSamples == 0 || block.numSamples == InfiniteRepeats
                    ? availableFrames
                    : static_cast<u32>(std::min<u64>(
                          static_cast<u64>(skipFrames) + block.numSamples, availableFrames));
            blocks.push_back({.data = src,
                              .decodedPcm = std::move(decoded),
                              .numFrames = numFrames,
                              .numRepeats = block.numRepeats,
                              .position = static_cast<double>(skipFrames),
                              .countedFrames = skipFrames});
            continue;
        }

        const u32 availableFrames = block.dataSize / frameBytes;
        const u32 numFrames = block.numSamples == 0 || block.numSamples == InfiniteRepeats
                                  ? availableFrames
                                  : std::min(block.numSamples, availableFrames);
        const u32 skipFrames = std::min(block.numSkipSamples, numFrames);
        blocks.push_back({.data = src,
                          .numFrames = numFrames,
                          .numRepeats = block.numRepeats,
                          .position = static_cast<double>(skipFrames),
                          .countedFrames = skipFrames});
    }
    return ORBIS_OK;
}

void SamplerVoice::Reset() {
    setup = false;
    playing = false;
    paused = false;
    format = {};
    sampleBytes = 0;
    frameBytes = 0;
    numDecodedSamples = 0;
    waveformData = nullptr;
    pitchRatio = 1.0f;
    at9Handle.reset();
    at9Channels = 0;
    at9FrameSamples = 0;
    at9SuperframeSize = 0;
    at9FramesInSuperframe = 0;
    at9FrameIndex = 0;
    at9SuperframeRemain = 0;
    vagHist1.fill(0);
    vagHist2.fill(0);
    blocks.clear();
}

void SamplerVoice::Stop() {
    playing = false;
    paused = false;
    vagHist1.fill(0);
    vagHist2.fill(0);
    blocks.clear();
}

void SamplerVoice::Render(std::span<float> out, u32 numFrames, u32 systemSampleRate) {
    std::ranges::fill(out, 0.0f);
    if (!setup || !playing || paused || systemSampleRate == 0) {
        return;
    }

    const u32 channels = format.numChannels;
    const auto type = static_cast<WaveformType>(format.waveformType);
    const double step = (static_cast<double>(format.sampleRate) / systemSampleRate) *
                        static_cast<double>(pitchRatio);

    for (u32 frame = 0; frame < numFrames; ++frame) {
        while (!blocks.empty() && blocks.front().position >= blocks.front().numFrames) {
            auto& finished = blocks.front();
            const double carry = finished.position - finished.numFrames;
            if (finished.numFrames > 0 &&
                (finished.numRepeats == InfiniteRepeats || finished.numRepeats > 0)) {
                if (finished.numRepeats != InfiniteRepeats) {
                    --finished.numRepeats;
                }
                finished.position = carry;
                finished.countedFrames = 0;
            } else {
                blocks.pop_front();
                if (!blocks.empty()) {
                    blocks.front().position += carry;
                }
            }
        }
        if (blocks.empty()) {
            break;
        }

        auto& block = blocks.front();
        const u32 index = static_cast<u32>(block.position);
        const float fraction = static_cast<float>(block.position - index);
        const bool hasNext = index + 1 < block.numFrames;
        if (!block.decodedPcm.empty()) {
            const size_t base = static_cast<size_t>(index) * channels;
            const size_t nextBase = static_cast<size_t>(index + 1) * channels;
            for (u32 channel = 0; channel < channels; ++channel) {
                const float first = block.decodedPcm[base + channel];
                const float second = hasNext ? block.decodedPcm[nextBase + channel] : first;
                out[static_cast<size_t>(frame) * channels + channel] =
                    first + (second - first) * fraction;
            }
        } else {
            const u8* current = block.data + static_cast<size_t>(index) * frameBytes;
            for (u32 channel = 0; channel < channels; ++channel) {
                const float first = ReadWaveformSample(current + channel * sampleBytes, type);
                const float second =
                    hasNext ? ReadWaveformSample(current + frameBytes + channel * sampleBytes, type)
                            : first;
                out[static_cast<size_t>(frame) * channels + channel] =
                    first + (second - first) * fraction;
            }
        }

        block.position += step;
        const u32 reached = std::min(static_cast<u32>(block.position), block.numFrames);
        numDecodedSamples += reached - block.countedFrames;
        block.countedFrames = reached;
    }
}

} // namespace Libraries::Ngs2
