// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

#include <gtest/gtest.h>

#include "core/libraries/error_codes.h"
#include "core/libraries/ngs2/ngs2.h"
#include "core/libraries/ngs2/ngs2_error.h"
#include "core/libraries/ngs2/ngs2_impl.h"
#include "core/libraries/ngs2/ngs2_mastering.h"
#include "core/libraries/ngs2/ngs2_runtime.h"
#include "core/libraries/ngs2/ngs2_sampler.h"
#include "core/libraries/ngs2/ngs2_submixer.h"

namespace Libraries::Ngs2 {
namespace {

constexpr u32 SamplerRackId = 0x1000;

TEST(Ngs2Test, RackQueryBufferSizeInitializesSuccessfulOutput) {
    OrbisNgs2ContextBufferInfo info;
    std::memset(&info, 0xA5, sizeof(info));
    const size_t poisoned_size = info.hostBufferSize;
    const uintptr_t poisoned_user_data = info.userData;

    ASSERT_EQ(Impl::RackQueryBufferSize(SamplerRackId, nullptr, &info), ORBIS_OK);
    EXPECT_EQ(info.hostBuffer, nullptr);
    EXPECT_GT(info.hostBufferSize, 0);
    EXPECT_NE(info.hostBufferSize, poisoned_size);
    for (const auto value : info.reserved) {
        EXPECT_EQ(value, 0);
    }
    EXPECT_EQ(info.userData, poisoned_user_data);
}

TEST(Ngs2Test, RackQueryBufferSizeRejectsInvalidArguments) {
    EXPECT_EQ(Impl::RackQueryBufferSize(SamplerRackId, nullptr, nullptr),
              ORBIS_NGS2_ERROR_INVALID_OUT_ADDRESS);

    OrbisNgs2RackOption option{};
    option.size = sizeof(option) - 1;
    OrbisNgs2ContextBufferInfo info{};
    EXPECT_EQ(Impl::RackQueryBufferSize(SamplerRackId, &option, &info),
              ORBIS_NGS2_ERROR_INVALID_OPTION_SIZE);
}

TEST(Ngs2Test, SystemQueryBufferSizeRejectsUnsupportedSampleRate) {
    OrbisNgs2SystemOption option{};
    option.size = sizeof(option);
    option.maxGrainSamples = 512;
    option.numGrainSamples = 256;
    option.sampleRate = 44000;

    OrbisNgs2ContextBufferInfo info{};
    EXPECT_EQ(Impl::SystemQueryBufferSize(&option, &info), ORBIS_NGS2_ERROR_INVALID_SAMPLE_RATE);
}

TEST(Ngs2Test, SystemQueryBufferSizeRejectsMisalignedMaxGrainSamples) {
    OrbisNgs2SystemOption option{};
    option.size = sizeof(option);
    option.maxGrainSamples = 500;
    option.numGrainSamples = 256;
    option.sampleRate = 48000;

    OrbisNgs2ContextBufferInfo info{};
    EXPECT_EQ(Impl::SystemQueryBufferSize(&option, &info),
              ORBIS_NGS2_ERROR_INVALID_MAX_GRAIN_SAMPLES);
}

TEST(Ngs2Test, SystemCreateDoesNotHandOutAHandleForAnInvalidOption) {
    OrbisNgs2SystemOption option{};
    option.size = sizeof(option);
    option.maxGrainSamples = 512;
    option.numGrainSamples = 256;
    option.sampleRate = 44000;

    u8 storage[256]{};
    OrbisNgs2ContextBufferInfo info{};
    info.hostBuffer = storage;
    info.hostBufferSize = sizeof(storage);

    OrbisNgs2Handle handle = 0;
    EXPECT_EQ(Impl::SystemCreate(&option, &info, &handle), ORBIS_NGS2_ERROR_INVALID_SAMPLE_RATE);
    EXPECT_EQ(handle, 0);
}

TEST(Ngs2Test, SystemQueryBufferSizeWithDefaultOption) {
    OrbisNgs2ContextBufferInfo info{};
    ASSERT_EQ(Impl::SystemQueryBufferSize(nullptr, &info), ORBIS_OK);
    EXPECT_EQ(info.hostBuffer, nullptr);
    EXPECT_GT(info.hostBufferSize, 0);
}

TEST(Ngs2Test, HevagSamplerDecodesNonZeroPcm) {
    SamplerVoice voice;
    OrbisNgs2WaveformFormat fmt{};
    fmt.waveformType = static_cast<u32>(WaveformType::Hevag);
    fmt.numChannels = 1;
    fmt.sampleRate = 48000;
    ASSERT_EQ(voice.Setup(fmt), ORBIS_OK);

    std::array<u8, 16> vagBlock{};
    vagBlock[0] = 0x10;
    vagBlock[1] = 0x00;
    std::fill(vagBlock.begin() + 2, vagBlock.end(), 0x22);

    OrbisNgs2WaveformBlock block{};
    block.dataOffset = 0;
    block.dataSize = static_cast<u32>(vagBlock.size());
    block.numSamples = 28;
    ASSERT_EQ(voice.AddBlocks(vagBlock.data(), 1, &block), ORBIS_OK);
    voice.playing = true;

    std::array<float, 28> out{};
    voice.Render(out, 28, 48000);

    float peak = 0.0f;
    for (float s : out) {
        EXPECT_TRUE(std::isfinite(s));
        peak = std::max(peak, std::abs(s));
    }
    EXPECT_GT(peak, 0.01f);
}

TEST(Ngs2Test, Atrac9SetupAcceptsValidAndRejectsInvalidConfig) {
    SamplerVoice voice;
    OrbisNgs2WaveformFormat fmt{};
    fmt.waveformType = static_cast<u32>(WaveformType::Atrac9);
    fmt.numChannels = 2;
    fmt.sampleRate = 48000;
    fmt.configData = 0x00000000;
    EXPECT_EQ(voice.Setup(fmt), ORBIS_NGS2_ERROR_INVALID_WAVEFORM_CONFIG);

    const std::array<u8, 4> cfgLe{0xFE, 0x74, 0x1F, 0xE0};
    std::memcpy(&fmt.configData, cfgLe.data(), 4);
    EXPECT_EQ(voice.Setup(fmt), ORBIS_OK);
    voice.Reset();

    const std::array<u8, 4> cfgBe{0xE0, 0x1F, 0x74, 0xFE};
    std::memcpy(&fmt.configData, cfgBe.data(), 4);
    EXPECT_EQ(voice.Setup(fmt), ORBIS_OK);
    voice.Reset();

    fmt.numChannels = 4;
    fmt.configData = 0xfe7a17f0;
    EXPECT_EQ(voice.Setup(fmt), ORBIS_OK);
}

TEST(Ngs2Test, SamplerRoutesThroughSubmixerToMastering) {
    constexpr u32 SubmixerRackId = 0x2000;
    constexpr u32 MasteringRackId = 0x3000;

    OrbisNgs2ContextBufferInfo sysBuf{};
    ASSERT_EQ(Impl::SystemQueryBufferSize(nullptr, &sysBuf), ORBIS_OK);
    std::vector<u8> sysStorage(sysBuf.hostBufferSize);
    sysBuf.hostBuffer = sysStorage.data();
    OrbisNgs2Handle sys = 0;
    ASSERT_EQ(Impl::SystemCreate(nullptr, &sysBuf, &sys), ORBIS_OK);

    auto createRack = [sys](u32 rackId, std::vector<u8>& storage, OrbisNgs2Handle& outRack) {
        OrbisNgs2ContextBufferInfo buf{};
        ASSERT_EQ(Impl::RackQueryBufferSize(rackId, nullptr, &buf), ORBIS_OK);
        storage.resize(buf.hostBufferSize);
        buf.hostBuffer = storage.data();
        ASSERT_EQ(Impl::RackCreate(sys, rackId, nullptr, &buf, &outRack), ORBIS_OK);
    };

    std::vector<u8> samplerMem, submixerMem, masterMem;
    OrbisNgs2Handle samplerRack = 0, submixerRack = 0, masterRack = 0;
    createRack(SamplerRackId, samplerMem, samplerRack);
    createRack(SubmixerRackId, submixerMem, submixerRack);
    createRack(MasteringRackId, masterMem, masterRack);

    OrbisNgs2Handle samplerVoice = 0, submixerVoice = 0, masterVoice = 0;
    ASSERT_EQ(Impl::RackGetVoiceHandle(samplerRack, 0, &samplerVoice), ORBIS_OK);
    ASSERT_EQ(Impl::RackGetVoiceHandle(submixerRack, 0, &submixerVoice), ORBIS_OK);
    ASSERT_EQ(Impl::RackGetVoiceHandle(masterRack, 0, &masterVoice), ORBIS_OK);

    OrbisNgs2MasteringVoiceSetupParam masterSetup{};
    masterSetup.header.id = static_cast<u32>(VoiceParamId::MasteringSetup);
    masterSetup.header.size = sizeof(masterSetup);
    masterSetup.numInputChannels = 2;
    ASSERT_EQ(Impl::VoiceControl(masterVoice, &masterSetup.header), ORBIS_OK);

    OrbisNgs2SubmixerVoiceSetupParam subSetup{};
    subSetup.header.id = static_cast<u32>(VoiceParamId::SubmixerSetup);
    subSetup.header.size = sizeof(subSetup);
    subSetup.numIoChannels = 2;
    ASSERT_EQ(Impl::VoiceControl(submixerVoice, &subSetup.header), ORBIS_OK);

    OrbisNgs2VoicePatchParam subPatch{};
    subPatch.header.id = static_cast<u32>(VoiceParamId::Patch);
    subPatch.header.size = sizeof(subPatch);
    subPatch.port = 0;
    subPatch.destHandle = masterVoice;
    ASSERT_EQ(Impl::VoiceControl(submixerVoice, &subPatch.header), ORBIS_OK);

    OrbisNgs2SamplerVoiceSetupParam smpSetup{};
    smpSetup.header.id = static_cast<u32>(VoiceParamId::SamplerSetup);
    smpSetup.header.size = sizeof(smpSetup);
    smpSetup.format.waveformType = static_cast<u32>(WaveformType::Hevag);
    smpSetup.format.numChannels = 1;
    smpSetup.format.sampleRate = 48000;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &smpSetup.header), ORBIS_OK);

    OrbisNgs2VoicePatchParam smpPatch{};
    smpPatch.header.id = static_cast<u32>(VoiceParamId::Patch);
    smpPatch.header.size = sizeof(smpPatch);
    smpPatch.port = 0;
    smpPatch.destHandle = submixerVoice;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &smpPatch.header), ORBIS_OK);

    std::array<u8, 16 * 16> vagData{};
    for (size_t i = 0; i < 16; ++i) {
        vagData[i * 16] = 0x10;
        std::fill(vagData.begin() + i * 16 + 2, vagData.begin() + (i + 1) * 16, 0x33);
    }
    OrbisNgs2WaveformBlock block{};
    block.dataSize = static_cast<u32>(vagData.size());
    block.numSamples = 16 * 28;
    OrbisNgs2SamplerVoiceWaveformBlocksParam blkParam{};
    blkParam.header.id = static_cast<u32>(VoiceParamId::SamplerWaveformBlocks);
    blkParam.header.size = sizeof(blkParam);
    blkParam.data = vagData.data();
    blkParam.numBlocks = 1;
    blkParam.aBlock = &block;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &blkParam.header), ORBIS_OK);

    auto playVoice = [](OrbisNgs2Handle vh) {
        OrbisNgs2VoiceEventParam ev{};
        ev.header.id = static_cast<u32>(VoiceParamId::Event);
        ev.header.size = sizeof(ev);
        ev.eventId = static_cast<u32>(VoiceEvent::Play);
        ASSERT_EQ(Impl::VoiceControl(vh, &ev.header), ORBIS_OK);
    };
    playVoice(masterVoice);
    playVoice(submixerVoice);
    playVoice(samplerVoice);

    std::vector<float> renderOut(256 * 2, 0.0f);
    OrbisNgs2RenderBufferInfo bufInfo{};
    bufInfo.buffer = renderOut.data();
    bufInfo.bufferSize = static_cast<u32>(renderOut.size() * sizeof(float));
    bufInfo.waveformType = static_cast<u32>(WaveformType::PcmF32LittleEndian);
    bufInfo.numChannels = 2;
    ASSERT_EQ(Impl::SystemRender(sys, &bufInfo, 1), ORBIS_OK);

    float peak = 0.0f;
    for (float s : renderOut) {
        EXPECT_TRUE(std::isfinite(s));
        peak = std::max(peak, std::abs(s));
    }
    EXPECT_GT(peak, 0.01f);

    Impl::RackDestroy(samplerRack, nullptr);
    Impl::RackDestroy(submixerRack, nullptr);
    Impl::RackDestroy(masterRack, nullptr);
    Impl::SystemDestroy(sys, nullptr);
}

TEST(Ngs2Test, MasteringOutputRoutesToSelectedBufferIndex) {
    constexpr u32 MasteringRackId = 0x3000;

    OrbisNgs2ContextBufferInfo sysBuf{};
    ASSERT_EQ(Impl::SystemQueryBufferSize(nullptr, &sysBuf), ORBIS_OK);
    std::vector<u8> sysStorage(sysBuf.hostBufferSize);
    sysBuf.hostBuffer = sysStorage.data();
    OrbisNgs2Handle sys = 0;
    ASSERT_EQ(Impl::SystemCreate(nullptr, &sysBuf, &sys), ORBIS_OK);

    auto createRack = [sys](u32 rackId, std::vector<u8>& storage, OrbisNgs2Handle& outRack) {
        OrbisNgs2ContextBufferInfo buf{};
        ASSERT_EQ(Impl::RackQueryBufferSize(rackId, nullptr, &buf), ORBIS_OK);
        storage.resize(buf.hostBufferSize);
        buf.hostBuffer = storage.data();
        ASSERT_EQ(Impl::RackCreate(sys, rackId, nullptr, &buf, &outRack), ORBIS_OK);
    };

    std::vector<u8> samplerMem, masterMem;
    OrbisNgs2Handle samplerRack = 0, masterRack = 0;
    createRack(SamplerRackId, samplerMem, samplerRack);
    createRack(MasteringRackId, masterMem, masterRack);

    OrbisNgs2Handle samplerVoice = 0, masterVoice = 0;
    ASSERT_EQ(Impl::RackGetVoiceHandle(samplerRack, 0, &samplerVoice), ORBIS_OK);
    ASSERT_EQ(Impl::RackGetVoiceHandle(masterRack, 0, &masterVoice), ORBIS_OK);

    OrbisNgs2MasteringVoiceSetupParam masterSetup{};
    masterSetup.header.id = static_cast<u32>(VoiceParamId::MasteringSetup);
    masterSetup.header.size = sizeof(masterSetup);
    masterSetup.numInputChannels = 2;
    ASSERT_EQ(Impl::VoiceControl(masterVoice, &masterSetup.header), ORBIS_OK);

    OrbisNgs2MasteringVoiceOutputParam masterOut{};
    masterOut.header.id = static_cast<u32>(VoiceParamId::MasteringOutput);
    masterOut.header.size = sizeof(masterOut);
    masterOut.outputId = 1;
    ASSERT_EQ(Impl::VoiceControl(masterVoice, &masterOut.header), ORBIS_OK);

    OrbisNgs2SamplerVoiceSetupParam smpSetup{};
    smpSetup.header.id = static_cast<u32>(VoiceParamId::SamplerSetup);
    smpSetup.header.size = sizeof(smpSetup);
    smpSetup.format.waveformType = static_cast<u32>(WaveformType::Hevag);
    smpSetup.format.numChannels = 1;
    smpSetup.format.sampleRate = 48000;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &smpSetup.header), ORBIS_OK);

    OrbisNgs2VoicePatchParam smpPatch{};
    smpPatch.header.id = static_cast<u32>(VoiceParamId::Patch);
    smpPatch.header.size = sizeof(smpPatch);
    smpPatch.port = 0;
    smpPatch.destHandle = masterVoice;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &smpPatch.header), ORBIS_OK);

    std::array<u8, 16 * 16> vagData{};
    for (size_t i = 0; i < 16; ++i) {
        vagData[i * 16] = 0x10;
        std::fill(vagData.begin() + i * 16 + 2, vagData.begin() + (i + 1) * 16, 0x33);
    }
    OrbisNgs2WaveformBlock block{};
    block.dataSize = static_cast<u32>(vagData.size());
    block.numSamples = 16 * 28;
    OrbisNgs2SamplerVoiceWaveformBlocksParam blkParam{};
    blkParam.header.id = static_cast<u32>(VoiceParamId::SamplerWaveformBlocks);
    blkParam.header.size = sizeof(blkParam);
    blkParam.data = vagData.data();
    blkParam.numBlocks = 1;
    blkParam.aBlock = &block;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &blkParam.header), ORBIS_OK);

    auto playVoice = [](OrbisNgs2Handle vh) {
        OrbisNgs2VoiceEventParam ev{};
        ev.header.id = static_cast<u32>(VoiceParamId::Event);
        ev.header.size = sizeof(ev);
        ev.eventId = static_cast<u32>(VoiceEvent::Play);
        ASSERT_EQ(Impl::VoiceControl(vh, &ev.header), ORBIS_OK);
    };
    playVoice(masterVoice);
    playVoice(samplerVoice);

    std::vector<float> buf0(256 * 2, 0.0f);
    std::vector<float> buf1(256 * 2, 0.0f);
    std::array<OrbisNgs2RenderBufferInfo, 2> bufs{};
    bufs[0] = {buf0.data(), static_cast<u32>(buf0.size() * sizeof(float)),
               static_cast<u32>(WaveformType::PcmF32LittleEndian), 2};
    bufs[1] = {buf1.data(), static_cast<u32>(buf1.size() * sizeof(float)),
               static_cast<u32>(WaveformType::PcmF32LittleEndian), 2};
    ASSERT_EQ(Impl::SystemRender(sys, bufs.data(), static_cast<u32>(bufs.size())), ORBIS_OK);

    float peak0 = 0.0f;
    for (float s : buf0) {
        peak0 = std::max(peak0, std::abs(s));
    }
    float peak1 = 0.0f;
    for (float s : buf1) {
        peak1 = std::max(peak1, std::abs(s));
    }
    EXPECT_EQ(peak0, 0.0f);
    EXPECT_GT(peak1, 0.01f);

    Impl::RackDestroy(samplerRack, nullptr);
    Impl::RackDestroy(masterRack, nullptr);
    Impl::SystemDestroy(sys, nullptr);
}

TEST(Ngs2Test, RackHandlePatchZeroBlockNoOpAndDestinationMajorMatrix) {
    constexpr u32 MasteringRackId = 0x3000;

    OrbisNgs2ContextBufferInfo sysBuf{};
    ASSERT_EQ(Impl::SystemQueryBufferSize(nullptr, &sysBuf), ORBIS_OK);
    std::vector<u8> sysStorage(sysBuf.hostBufferSize);
    sysBuf.hostBuffer = sysStorage.data();
    OrbisNgs2Handle sys = 0;
    ASSERT_EQ(Impl::SystemCreate(nullptr, &sysBuf, &sys), ORBIS_OK);

    auto createRack = [sys](u32 rackId, std::vector<u8>& storage, OrbisNgs2Handle& outRack) {
        OrbisNgs2ContextBufferInfo buf{};
        ASSERT_EQ(Impl::RackQueryBufferSize(rackId, nullptr, &buf), ORBIS_OK);
        storage.resize(buf.hostBufferSize);
        buf.hostBuffer = storage.data();
        ASSERT_EQ(Impl::RackCreate(sys, rackId, nullptr, &buf, &outRack), ORBIS_OK);
    };

    std::vector<u8> samplerMem, masterMem;
    OrbisNgs2Handle samplerRack = 0, masterRack = 0;
    createRack(SamplerRackId, samplerMem, samplerRack);
    createRack(MasteringRackId, masterMem, masterRack);

    OrbisNgs2Handle samplerVoice = 0, masterVoice = 0;
    ASSERT_EQ(Impl::RackGetVoiceHandle(samplerRack, 0, &samplerVoice), ORBIS_OK);
    ASSERT_EQ(Impl::RackGetVoiceHandle(masterRack, 0, &masterVoice), ORBIS_OK);

    OrbisNgs2MasteringVoiceSetupParam masterSetup{};
    masterSetup.header.id = static_cast<u32>(VoiceParamId::MasteringSetup);
    masterSetup.header.size = sizeof(masterSetup);
    masterSetup.numInputChannels = 2;
    ASSERT_EQ(Impl::VoiceControl(masterVoice, &masterSetup.header), ORBIS_OK);

    OrbisNgs2SamplerVoiceSetupParam smpSetup{};
    smpSetup.header.id = static_cast<u32>(VoiceParamId::SamplerSetup);
    smpSetup.header.size = sizeof(smpSetup);
    smpSetup.format.waveformType = static_cast<u32>(WaveformType::PcmF32LittleEndian);
    smpSetup.format.numChannels = 2;
    smpSetup.format.sampleRate = 48000;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &smpSetup.header), ORBIS_OK);

    OrbisNgs2VoicePatchParam rackPatch{};
    rackPatch.header.id = static_cast<u32>(VoiceParamId::Patch);
    rackPatch.header.size = sizeof(rackPatch);
    rackPatch.port = 0;
    rackPatch.destHandle = masterRack;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &rackPatch.header), ORBIS_OK);

    OrbisNgs2VoicePatchParam zeroPatch{};
    zeroPatch.header.id = static_cast<u32>(VoiceParamId::Patch);
    zeroPatch.header.size = sizeof(zeroPatch);
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &zeroPatch.header), ORBIS_OK);

    const std::array<float, 4> matrix{0.0f, 0.0f, 1.0f, 0.0f};
    OrbisNgs2VoiceMatrixLevelsParam matParam{};
    matParam.header.id = static_cast<u32>(VoiceParamId::MatrixLevels);
    matParam.header.size = sizeof(matParam);
    matParam.matrixId = 0;
    matParam.numLevels = 4;
    matParam.aLevel = matrix.data();
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &matParam.header), ORBIS_OK);

    OrbisNgs2VoicePortMatrixParam pmParam{};
    pmParam.header.id = static_cast<u32>(VoiceParamId::PortMatrix);
    pmParam.header.size = sizeof(pmParam);
    pmParam.port = 0;
    pmParam.matrixId = 0;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &pmParam.header), ORBIS_OK);

    std::vector<float> pcmIn(256 * 2);
    for (size_t f = 0; f < 256; ++f) {
        pcmIn[f * 2] = 0.5f;
        pcmIn[f * 2 + 1] = 0.25f;
    }
    OrbisNgs2WaveformBlock block{};
    block.dataSize = static_cast<u32>(pcmIn.size() * sizeof(float));
    block.numSamples = 256;
    OrbisNgs2SamplerVoiceWaveformBlocksParam blkParam{};
    blkParam.header.id = static_cast<u32>(VoiceParamId::SamplerWaveformBlocks);
    blkParam.header.size = sizeof(blkParam);
    blkParam.data = pcmIn.data();
    blkParam.numBlocks = 1;
    blkParam.aBlock = &block;
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &blkParam.header), ORBIS_OK);

    OrbisNgs2SamplerVoiceWaveformBlocksParam clearNoOp{};
    clearNoOp.header.id = static_cast<u32>(VoiceParamId::SamplerWaveformBlocks);
    clearNoOp.header.size = sizeof(clearNoOp);
    ASSERT_EQ(Impl::VoiceControl(samplerVoice, &clearNoOp.header), ORBIS_OK);

    auto playVoice = [](OrbisNgs2Handle vh) {
        OrbisNgs2VoiceEventParam ev{};
        ev.header.id = static_cast<u32>(VoiceParamId::Event);
        ev.header.size = sizeof(ev);
        ev.eventId = static_cast<u32>(VoiceEvent::Play);
        ASSERT_EQ(Impl::VoiceControl(vh, &ev.header), ORBIS_OK);
    };
    playVoice(masterVoice);
    playVoice(samplerVoice);

    std::vector<float> out(256 * 2, 0.0f);
    OrbisNgs2RenderBufferInfo bufInfo{out.data(), static_cast<u32>(out.size() * sizeof(float)),
                                      static_cast<u32>(WaveformType::PcmF32LittleEndian), 2};
    ASSERT_EQ(Impl::SystemRender(sys, &bufInfo, 1), ORBIS_OK);

    EXPECT_NEAR(out[0], 0.0f, 1e-5f);
    EXPECT_NEAR(out[1], 0.5f, 1e-5f);

    Impl::RackDestroy(samplerRack, nullptr);
    Impl::RackDestroy(masterRack, nullptr);
    Impl::SystemDestroy(sys, nullptr);
}

} // namespace
} // namespace Libraries::Ngs2
