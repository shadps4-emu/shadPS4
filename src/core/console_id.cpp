// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <nlohmann/json.hpp>

#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/console_id.h"

namespace Core {

namespace {

struct ConsoleIdentity {
    std::array<u8, 16> openpsid{};
    std::array<u8, 8> board_id{};
};

void FillRandomBytes(std::span<u8> dst) {
    std::random_device rd;
    size_t offset = 0;
    while (offset < dst.size()) {
        const u32 word = rd();
        const size_t chunk = std::min(sizeof(word), dst.size() - offset);
        std::memcpy(dst.data() + offset, &word, chunk);
        offset += chunk;
    }
}

std::string EncodeHex(std::span<const u8> bytes) {
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (const u8 b : bytes) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0f]);
    }
    return out;
}

bool TryDecodeHex(std::string_view hex, std::span<u8> out) {
    if (hex.size() != out.size() * 2) {
        return false;
    }
    const auto hex_val = [](char c) -> s32 {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return 10 + (c - 'a');
        }
        if (c >= 'A' && c <= 'F') {
            return 10 + (c - 'A');
        }
        return -1;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        const s32 hi = hex_val(hex[i * 2]);
        const s32 lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) {
            return false;
        }
        out[i] = static_cast<u8>((hi << 4) | lo);
    }
    return true;
}

const ConsoleIdentity& GetConsoleIdentity() {
    static ConsoleIdentity cached{};
    static std::once_flag once;
    std::call_once(once, [] {
        const auto id_path =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "console_id.json";
        bool has_psid = false;
        bool has_board = false;
        if (std::filesystem::exists(id_path)) {
            try {
                std::ifstream in(id_path);
                if (in.is_open()) {
                    nlohmann::json j;
                    in >> j;
                    has_psid = j.contains("openpsid") && j["openpsid"].is_string() &&
                               TryDecodeHex(j["openpsid"].get<std::string>(), cached.openpsid);
                    has_board = j.contains("board_id") && j["board_id"].is_string() &&
                                TryDecodeHex(j["board_id"].get<std::string>(), cached.board_id);
                }
            } catch (const std::exception& e) {
                LOG_WARNING(Core, "Failed to parse {}: {}", id_path.string(), e.what());
            }
        }
        if (!has_psid) {
            FillRandomBytes(cached.openpsid);
        }
        if (!has_board) {
            FillRandomBytes(cached.board_id);
        }
        if (!has_psid || !has_board) {
            try {
                const auto tmp_path = id_path.string() + ".tmp";
                nlohmann::json j{
                    {"openpsid", EncodeHex(cached.openpsid)},
                    {"board_id", EncodeHex(cached.board_id)},
                };
                {
                    std::ofstream out(tmp_path, std::ios::trunc);
                    out << j.dump(4) << '\n';
                    out.flush();
                }
                std::error_code ec;
                std::filesystem::rename(tmp_path, id_path, ec);
            } catch (const std::exception& e) {
                LOG_WARNING(Core, "Failed to write {}: {}", id_path.string(), e.what());
            }
        }
    });
    return cached;
}

} // namespace

std::array<u8, 16> GetPersistentOpenPsId() {
    return GetConsoleIdentity().openpsid;
}

std::array<u8, 16> GetPersistentDevKitIdPs(bool is_neo) {
    const auto& id = GetConsoleIdentity();
    std::array<u8, 16> idps{0x00, 0x00, 0x00, 0x01, 0x00, 0x80, 0x00, is_neo ? u8{0x07} : u8{0x01}};
    std::memcpy(idps.data() + 8, id.board_id.data(), id.board_id.size());
    return idps;
}

} // namespace Core
