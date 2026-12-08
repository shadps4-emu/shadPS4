// SPDX-FileCopyrightText: 2012 SAURAV MOHAPATRA <mohaps@gmail.com>
// SPDX-License-Identifier: MIT

#pragma once

#include <array>
#include <span>
#include <string_view>

#include "common/types.h"

namespace sha1 {

/// Compute a SHA-1 digest in constant evaluation contexts.
constexpr std::array<u8, 20> ComputeDigest(std::string_view input,
                                           std::span<const u8> suffix = {}) {
    std::array<u32, 5> state{0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
    const std::size_t message_size = input.size() + suffix.size();
    const u64 bit_count = static_cast<u64>(message_size) * 8;
    const std::size_t block_count = (message_size + 9 + 63) / 64;

    for (std::size_t block_index = 0; block_index < block_count; ++block_index) {
        std::array<u32, 80> words{};
        const std::size_t block_start = block_index * 64;
        for (std::size_t i = 0; i < 64; ++i) {
            const std::size_t position = block_start + i;
            u8 byte = 0;
            if (position < input.size()) {
                byte = static_cast<u8>(input[position]);
            } else if (position < message_size) {
                byte = suffix[position - input.size()];
            } else if (position == message_size) {
                byte = 0x80;
            } else if (position >= block_count * 64 - 8) {
                const std::size_t length_byte = position - (block_count * 64 - 8);
                byte = static_cast<u8>(bit_count >> ((7 - length_byte) * 8));
            }
            words[i / 4] |= static_cast<u32>(byte) << ((3 - i % 4) * 8);
        }
        for (std::size_t i = 16; i < words.size(); ++i) {
            const u32 value = words[i - 3] ^ words[i - 8] ^ words[i - 14] ^ words[i - 16];
            words[i] = (value << 1) | (value >> 31);
        }

        auto a = state[0];
        auto b = state[1];
        auto c = state[2];
        auto d = state[3];
        auto e = state[4];
        for (std::size_t i = 0; i < words.size(); ++i) {
            u32 f;
            u32 k;
            if (i < 20) {
                f = (b & c) | (~b & d);
                k = 0x5A827999;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDC;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6;
            }
            const u32 rotated_a = (a << 5) | (a >> 27);
            const u32 rotated_b = (b << 30) | (b >> 2);
            const u32 temp = rotated_a + f + e + k + words[i];
            e = d;
            d = c;
            c = rotated_b;
            b = a;
            a = temp;
        }
        state[0] += a;
        state[1] += b;
        state[2] += c;
        state[3] += d;
        state[4] += e;
    }

    std::array<u8, 20> digest{};
    for (std::size_t i = 0; i < state.size(); ++i) {
        for (std::size_t j = 0; j < 4; ++j) {
            digest[i * 4 + j] = static_cast<u8>(state[i] >> ((3 - j) * 8));
        }
    }
    return digest;
}
} // namespace sha1
