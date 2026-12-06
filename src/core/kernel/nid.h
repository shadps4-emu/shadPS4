// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <string>
#include <string_view>

#include "common/sha1.h"
#include "common/types.h"

namespace Core::Kernel {

inline constexpr std::array<u8, 16> NidSalt{
    0x51, 0x8D, 0x64, 0xA6, 0x35, 0xDE, 0xD8, 0xC1, 0xE6, 0xB0, 0x39, 0xB1, 0xC3, 0xE5, 0x52, 0x30,
};

/// Compute the PS4 NID for a raw symbol name.
constexpr std::array<char, 12> ComputeNid(std::string_view symbol) {
    constexpr std::string_view alphabet =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-";
    const auto digest = sha1::ComputeDigest(symbol, NidSalt);
    u64 first_eight{};
    for (std::size_t i = 0; i < sizeof(first_eight); ++i) {
        first_eight |= static_cast<u64>(digest[i]) << (i * 8);
    }

    std::array<char, 12> nid{};
    for (std::size_t i = 0; i < 10; ++i) {
        nid[i] = alphabet[(first_eight >> (58 - i * 6)) & 0x3f];
    }
    nid[10] = alphabet[(first_eight & 0xf) * 4];
    nid[11] = '\0';
    return nid;
}

inline std::string ComputeNidString(std::string_view symbol) {
    const auto nid = ComputeNid(symbol);
    return {nid.data(), nid.size() - 1};
}

} // namespace Core::Kernel
