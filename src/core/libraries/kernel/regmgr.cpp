// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
#include <fmt/format.h>

#include "common/alignment.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/regmgr.h"

namespace Libraries::Kernel {

namespace {

constexpr u32 RegIdxHeaderSize = 0x24;
constexpr u32 RegIdxEntrySize = 0x10;
constexpr u32 RegIdxDefaultSize = 0x14000;
constexpr u32 RegDatHeaderSize = 0x10;
constexpr u32 RegDatDefaultSize = 0x50000;
constexpr u32 RegDatRegion1Base = 0x1e000;
constexpr u32 RegDatMagic = 0x2a2a2a2a;
constexpr u32 RegIdxDefaultVersion = 0x00990004;
constexpr u32 RegDatDefaultVersion = 0x01200004;

enum RegEntryType : u8 {
    RegTypeInt = 0,
    RegTypeStr = 1,
    RegTypeBin = 2,
};

u64 CalcRegHash(std::span<const u8> data, u32 hash_size) {
    constexpr u64 Seed = 0x89bb1ce061850272ULL;
    u64 iv = Seed;
    size_t idx = 0;
    while (idx < data.size()) {
        for (u32 i = 0; i < 8 && idx < data.size(); ++i, ++idx) {
            const u8 b = data[idx];
            iv += (((Seed >> (8 * i)) & 0xffULL) ^ b) << (8 * i);
            iv *= (b != 0) ? static_cast<u64>(b) : 3ULL;
        }
    }
    return iv >> (64 - 8 * hash_size);
}

template <typename T>
T ReadLe(std::span<const u8> buf, size_t offset) {
    T val{};
    std::memcpy(&val, buf.data() + offset, sizeof(T));
    return val;
}

template <typename T>
void WriteLe(std::vector<u8>& buf, size_t offset, T val) {
    std::memcpy(buf.data() + offset, &val, sizeof(T));
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<u8>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const auto sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
}

bool WriteFileAtomic(const std::filesystem::path& path, std::span<const u8> data) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    auto tmp = path;
    tmp += ".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return false;
        }
        ofs.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size()));
        ofs.flush();
        if (!ofs.good()) {
            return false;
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
    }
    return !ec;
}

struct RegSlot {
    u32 idx_index{};
    u32 offset{};
    u16 slot_size{};
    u8 type{};
};

struct RegMgrStore {
    bool loaded{false};
    u16 entry_count{0};
    u32 region1_used{0};
    std::filesystem::path settings_dir;
    std::vector<u8> idx_buf;
    std::vector<u8> dat_buf;
    std::unordered_map<u32, RegSlot> slots;
    std::unordered_map<u32, s32> ints;
    std::unordered_map<u32, std::string> strs;
    std::unordered_map<u32, std::vector<u8>> bins;

    void EnsureLoaded() {
        if (loaded) {
            return;
        }
        loaded = true;
        settings_dir =
            Common::FS::GetUserPath(Common::FS::PathType::UserDir) / "system_data" / "settings";

        std::vector<u8> idx_raw;
        std::vector<u8> dat_raw;
        const bool have_idx = ReadFileBytes(settings_dir / "system.idx", idx_raw);
        const bool have_dat = ReadFileBytes(settings_dir / "system.dat", dat_raw) ||
                              ReadFileBytes(settings_dir / "system2.dat", dat_raw);
        if (!have_idx || !have_dat || idx_raw.size() < RegIdxHeaderSize ||
            dat_raw.size() < RegDatHeaderSize) {
            return;
        }

        const u32 version = ReadLe<u32>(idx_raw, 0x00);
        const u32 magic = ReadLe<u32>(dat_raw, 0x04);
        if (version > 0x999999 || magic != RegDatMagic) {
            LOG_WARNING(Lib_Kernel, "Unsupported registry format (version={:#x}, magic={:#x})",
                        version, magic);
            return;
        }

        idx_buf = std::move(idx_raw);
        dat_buf = std::move(dat_raw);
        entry_count = ReadLe<u16>(idx_buf, 0x04);
        region1_used = ReadLe<u32>(idx_buf, 0x10);

        u32 parsed = 0;
        for (u32 i = 0; i < entry_count; ++i) {
            const size_t ioff = RegIdxHeaderSize + static_cast<size_t>(i) * RegIdxEntrySize;
            if (ioff + RegIdxEntrySize > idx_buf.size()) {
                entry_count = static_cast<u16>(i);
                break;
            }
            const u32 reg_id = ReadLe<u32>(idx_buf, ioff + 0x00);
            const u16 size = ReadLe<u16>(idx_buf, ioff + 0x04);
            const u8 type = idx_buf[ioff + 0x06];
            const u8 flag = idx_buf[ioff + 0x07];
            const u32 offset = ReadLe<u32>(idx_buf, ioff + 0x08);
            if (flag != 0) {
                continue;
            }
            const size_t pos = RegDatHeaderSize + static_cast<size_t>(offset);
            if (pos + 8 + size > dat_buf.size()) {
                continue;
            }
            const u32 dat_id = ReadLe<u32>(dat_buf, pos + 0x00);
            const u16 dat_size = ReadLe<u16>(dat_buf, pos + 0x04);
            if (dat_id != reg_id || dat_size != size) {
                continue;
            }
            if (offset >= RegDatRegion1Base) {
                const u32 end = Common::AlignUp(offset - RegDatRegion1Base + 8u + size, 4u);
                region1_used = std::max(region1_used, end);
            }
            slots[reg_id] = RegSlot{
                .idx_index = i,
                .offset = offset,
                .slot_size = size,
                .type = type,
            };
            const u8* val = dat_buf.data() + pos + 8;
            if (type == RegTypeInt && size >= sizeof(s32)) {
                s32 v{};
                std::memcpy(&v, val, sizeof(s32));
                ints[reg_id] = v;
            } else if (type == RegTypeStr) {
                const auto* s = reinterpret_cast<const char*>(val);
                strs[reg_id] = std::string(s, strnlen(s, size));
            } else if (type == RegTypeBin) {
                bins[reg_id].assign(val, val + size);
            }
            ++parsed;
        }
        LOG_INFO(Lib_Kernel, "Loaded {} registry entries from {}", parsed,
                 (settings_dir / "system.dat").string());
    }

    void EnsureBuffers() {
        if (idx_buf.size() < RegIdxHeaderSize) {
            idx_buf.assign(RegIdxDefaultSize, 0);
            WriteLe<u32>(idx_buf, 0x00, RegIdxDefaultVersion);
            WriteLe<u16>(idx_buf, 0x04, 0);
            WriteLe<u16>(idx_buf, 0x06, 1);
            WriteLe<u32>(idx_buf, 0x18, 1);
            WriteLe<u32>(idx_buf, 0x1c, 0x300);
            entry_count = 0;
            region1_used = 0;
        }
        if (dat_buf.size() < RegDatHeaderSize) {
            dat_buf.assign(RegDatDefaultSize, 0);
            WriteLe<u32>(dat_buf, 0x00, 1);
            WriteLe<u32>(dat_buf, 0x04, RegDatMagic);
            WriteLe<u32>(dat_buf, 0x0c, RegDatDefaultVersion);
        }
    }

    void PersistEntry(u32 key, u8 type, std::span<const u8> payload, u16 hash_len) {
        if (payload.size() > 0xffff) {
            return;
        }
        EnsureBuffers();

        const u16 slot_payload_size = static_cast<u16>(payload.size());
        const u16 clamped_hash_len = std::min(hash_len, slot_payload_size);
        const u16 checksum_be =
            std::byteswap(static_cast<u16>(CalcRegHash(payload.first(clamped_hash_len), 2)));

        bool idx_dirty = false;
        auto it = slots.find(key);
        if (it != slots.end() && it->second.type == type &&
            slot_payload_size <= it->second.slot_size) {
            const size_t pos = RegDatHeaderSize + static_cast<size_t>(it->second.offset);
            WriteLe<u16>(dat_buf, pos + 0x06, checksum_be);
            std::memset(dat_buf.data() + pos + 8, 0, it->second.slot_size);
            if (!payload.empty()) {
                std::memcpy(dat_buf.data() + pos + 8, payload.data(), payload.size());
            }
        } else {
            const u32 offset = RegDatRegion1Base + Common::AlignUp(region1_used, 4u);
            const size_t pos = RegDatHeaderSize + static_cast<size_t>(offset);
            const u32 rec_size = Common::AlignUp(8u + slot_payload_size, 4u);
            if (pos + rec_size > dat_buf.size()) {
                dat_buf.resize(Common::AlignUp(pos + rec_size, 0x10000ULL), 0);
            }
            WriteLe<u32>(dat_buf, pos + 0x00, key);
            WriteLe<u16>(dat_buf, pos + 0x04, slot_payload_size);
            WriteLe<u16>(dat_buf, pos + 0x06, checksum_be);
            if (!payload.empty()) {
                std::memcpy(dat_buf.data() + pos + 8, payload.data(), payload.size());
            }
            region1_used = (offset - RegDatRegion1Base) + rec_size;

            u32 idx_index{};
            if (it != slots.end()) {
                idx_index = it->second.idx_index;
                it->second.offset = offset;
                it->second.slot_size = slot_payload_size;
                it->second.type = type;
            } else {
                idx_index = entry_count++;
                slots[key] = RegSlot{
                    .idx_index = idx_index,
                    .offset = offset,
                    .slot_size = slot_payload_size,
                    .type = type,
                };
            }

            const size_t ioff = RegIdxHeaderSize + static_cast<size_t>(idx_index) * RegIdxEntrySize;
            if (ioff + RegIdxEntrySize > idx_buf.size()) {
                idx_buf.resize(Common::AlignUp(ioff + RegIdxEntrySize, 0x4000ULL), 0);
            }
            WriteLe<u32>(idx_buf, ioff + 0x00, key);
            WriteLe<u16>(idx_buf, ioff + 0x04, slot_payload_size);
            idx_buf[ioff + 0x06] = type;
            idx_buf[ioff + 0x07] = 0;
            WriteLe<u32>(idx_buf, ioff + 0x08, offset);

            WriteLe<u16>(idx_buf, 0x04, entry_count);
            WriteLe<u16>(idx_buf, 0x06, static_cast<u16>(ReadLe<u16>(idx_buf, 0x06) + 1));
            WriteLe<u32>(idx_buf, 0x10, region1_used);
            idx_dirty = true;
        }

        WriteLe<u32>(dat_buf, 0x00, ReadLe<u32>(dat_buf, 0x00) + 1);
        WriteFileAtomic(settings_dir / "system2.dat", dat_buf);
        WriteFileAtomic(settings_dir / "system.dat", dat_buf);
        if (idx_dirty) {
            WriteFileAtomic(settings_dir / "system.idx", idx_buf);
        }
    }

    void ResetEntry(u32 key) {
        ints.erase(key);
        strs.erase(key);
        bins.erase(key);
        const auto it = slots.find(key);
        if (it == slots.end()) {
            return;
        }
        std::vector<u8> zeros(it->second.slot_size, 0);
        const u16 hash_len = (it->second.type == RegTypeStr && !zeros.empty())
                                 ? static_cast<u16>(1)
                                 : it->second.slot_size;
        PersistEntry(key, it->second.type, zeros, hash_len);
    }
};

s32 RegionFromPsCode(u32 pscode) {
    switch (pscode) {
    case 0x181:
    case 0x182:
        return 11; // TOOL
    case 0x183:
    case 0x18e:
        return 1; // J1
    case 0x184:
        return 2; // UC2
    case 0x185:
        return 5; // CEL
    case 0x186:
        return 6; // KR2
    case 0x187:
        return 4; // CEK
    case 0x188:
        return 10; // MX2
    case 0x189:
        return 3; // AU3
    case 0x18a:
        return 7; // E12
    case 0x18b:
        return 8; // TW1
    case 0x18c:
        return 9; // RU3
    case 0x18d:
        return 13; // CN9
    case 0x18f:
        return 12; // BR2
    default:
        return 0;
    }
}

std::string_view RegionIdToStr(u32 region_id) {
    static constexpr std::array<std::string_view, 14> kRegionStrs = {
        "",    "J1",  "UC2", "AU3", "CEK",  "CEL", "KR2",
        "E12", "TW1", "RU3", "MX2", "TOOL", "BR2", "CN9",
    };
    if (region_id == 0 || region_id >= kRegionStrs.size()) {
        return {};
    }
    return kRegionStrs[region_id];
}

} // namespace

s32 PS4_SYSV_ABI __sys_regmgr_call(u32 op, u32 key, void* result, void* value, u64 len) {
    struct RegMgrNonSysInt {
        u64 id;
        u32 index;
        s32 value;
    };
    struct RegMgrNonSysData {
        u64 id;
        u32 index;
        u32 pad;
        u64 size;
    };

    static std::mutex s_reg_mutex;
    static RegMgrStore s_reg;
    static std::map<std::pair<u64, u32>, s32> s_non_sys_ints;
    static std::map<std::pair<u64, u32>, std::string> s_non_sys_strs;
    static std::map<std::pair<u64, u32>, std::vector<u8>> s_non_sys_bins;

    auto set_res = [&](s32 r) {
        if (result != nullptr) {
            *static_cast<s32*>(result) = r;
        }
        return 0;
    };

    std::scoped_lock lk{s_reg_mutex};
    s_reg.EnsureLoaded();
    constexpr u32 RegKeySystemLanguage = 0x02020000;
    constexpr u32 RegKeySystemNickname = 0x02050000;
    constexpr u32 RegKeySystemButtonAssign = 0x020b0000;
    constexpr u32 RegKeySystemUpdatePsCode = 0x02800300;
    constexpr u32 RegKeyDateTimezone = 0x05010000;
    constexpr u32 RegKeyDateFormat = 0x05020000;
    constexpr u32 RegKeyTimeFormat = 0x05030000;
    constexpr u32 RegKeyDateSummerTime = 0x05040000;
    constexpr u32 RegKeyUserRecoverySlot = 0x07410000;
    constexpr u32 RegKeyDisplaySafeAreaConfigured = 0x0a0d0000;
    constexpr u32 RegKeyEnableExtHdd = 0x78408400;
    constexpr u32 RegKeyUserIdBase = 0x07800100;
    constexpr u32 RegKeyUserSlotMask = 0xfff0ffff;

    auto get_region = [&]() -> s32 {
        if (const auto it = s_reg.ints.find(RegKeySystemUpdatePsCode); it != s_reg.ints.end()) {
            if (const s32 region = RegionFromPsCode(static_cast<u32>(it->second)); region != 0) {
                return region;
            }
        }
        return EmulatorSettings.IsDevKit() ? 11 : 2;
    };

    auto get_reg_int_init_val = [&](u32 reg_key) -> s32 {
        if ((reg_key & RegKeyUserSlotMask) == RegKeyUserIdBase) {
            return -1;
        }
        switch (reg_key) {
        case RegKeySystemLanguage:
            return EmulatorSettings.GetConsoleLanguage();
        case RegKeySystemButtonAssign:
            return EmulatorSettings.IsCircleEnter() ? 0 : 1;
        case RegKeyDateTimezone:
            return 0xc;
        case RegKeyDateFormat:
            return 1;
        case RegKeyTimeFormat:
            return 1;
        case RegKeyUserRecoverySlot:
            // UserService interprets non-negative 0x7410000 as interrupted user recovery.
            return -1;
        case RegKeyDisplaySafeAreaConfigured:
            return 1;
        case RegKeyEnableExtHdd:
            return 1;
        default:
            return 0;
        }
    };

    auto get_reg_int = [&](u32 reg_key) -> s32 {
        if (const auto it = s_reg.ints.find(reg_key); it != s_reg.ints.end()) {
            return it->second;
        }
        return get_reg_int_init_val(reg_key);
    };

    switch (op) {
    case 1: { // SetInt
        if (value == nullptr || len < sizeof(s32)) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        const s32 new_val = *static_cast<const s32*>(value);
        if (const auto it = s_reg.ints.find(key); it == s_reg.ints.end() || it->second != new_val) {
            s_reg.ints[key] = new_val;
            std::array<u8, sizeof(s32)> bytes{};
            std::memcpy(bytes.data(), &new_val, sizeof(s32));
            s_reg.PersistEntry(key, RegTypeInt, bytes, sizeof(s32));
        }
        return set_res(ORBIS_OK);
    }
    case 2: // GetInt
        if (value == nullptr || len < sizeof(s32)) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        *static_cast<s32*>(value) = get_reg_int(key);
        return set_res(ORBIS_OK);
    case 7: // sceRegMgrGetIntInitVal
        if (value == nullptr || len < sizeof(s32)) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        *static_cast<s32*>(value) = get_reg_int_init_val(key);
        return set_res(ORBIS_OK);
    case 3: { // SetStr
        if (value == nullptr || len == 0) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        const std::string new_str(static_cast<const char*>(value),
                                  strnlen(static_cast<const char*>(value), len));
        if (const auto it = s_reg.strs.find(key); it == s_reg.strs.end() || it->second != new_str) {
            s_reg.strs[key] = new_str;
            const size_t slot_len =
                std::min<size_t>(std::max<size_t>(len, new_str.size() + 1), 0xffff);
            std::vector<u8> bytes(slot_len, 0);
            const size_t copy_len = std::min(new_str.size(), slot_len - 1);
            std::memcpy(bytes.data(), new_str.data(), copy_len);
            s_reg.PersistEntry(key, RegTypeStr, bytes, static_cast<u16>(copy_len + 1));
        }
        return set_res(ORBIS_OK);
    }
    case 4: // GetStr
    case 8: // sceRegMgrGetStrInitVal
        if (value == nullptr || len == 0) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        if (key == RegKeySystemNickname) {
            auto it = s_reg.strs.find(key);
            if (it == s_reg.strs.end() || it->second.empty()) {
                std::random_device rd;
                std::uniform_int_distribution<u32> dist(0, 999);
                const std::string generated = fmt::format("PS4-{:03d}", dist(rd));
                it = s_reg.strs.insert_or_assign(key, generated).first;
                constexpr size_t NicknameSlotSize = 0x41;
                std::vector<u8> bytes(NicknameSlotSize, 0);
                std::memcpy(bytes.data(), generated.data(), generated.size());
                s_reg.PersistEntry(key, RegTypeStr, bytes, static_cast<u16>(generated.size() + 1));
            }
            const size_t copy_len = std::min<size_t>(it->second.size(), len - 1);
            std::memcpy(value, it->second.data(), copy_len);
            static_cast<char*>(value)[copy_len] = '\0';
            return set_res(ORBIS_OK);
        }
        if (const auto it = s_reg.strs.find(key); it != s_reg.strs.end()) {
            const size_t copy_len = std::min<size_t>(it->second.size(), len - 1);
            std::memcpy(value, it->second.data(), copy_len);
            static_cast<char*>(value)[copy_len] = '\0';
        } else {
            static_cast<char*>(value)[0] = '\0';
        }
        return set_res(ORBIS_OK);
    case 5: { // SetBin
        if (value == nullptr && len > 0) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        std::vector<u8> new_bin(static_cast<const u8*>(value), static_cast<const u8*>(value) + len);
        if (const auto it = s_reg.bins.find(key); it == s_reg.bins.end() || it->second != new_bin) {
            s_reg.bins[key] = new_bin;
            s_reg.PersistEntry(key, RegTypeBin, new_bin,
                               static_cast<u16>(std::min<size_t>(new_bin.size(), 0xffff)));
        }
        return set_res(ORBIS_OK);
    }
    case 6: // GetBin
    case 9: // sceRegMgrGetBinInitVal
        if (value == nullptr && len > 0) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        std::memset(value, 0, len);
        if (const auto it = s_reg.bins.find(key); it != s_reg.bins.end()) {
            std::memcpy(value, it->second.data(), std::min<size_t>(it->second.size(), len));
        }
        return set_res(ORBIS_OK);
    case 0x11: // sceRegMgrIsInitOK
        return set_res(1);
    case 0x12: // sceRegMgrSrvGetRegion
        return set_res(get_region());
    case 0x13:   // sceRegMgrSrvGetRegionStr
    case 0x14: { // sceRegMgrSrvCnvRegionStr
        if (value == nullptr || len == 0) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        const u32 region_id = (op == 0x13) ? static_cast<u32>(get_region()) : key;
        const std::string_view region_str = RegionIdToStr(region_id);
        if (region_str.empty()) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        const size_t copy_len = std::min<size_t>(region_str.size(), len - 1);
        std::memcpy(value, region_str.data(), copy_len);
        static_cast<char*>(value)[copy_len] = '\0';
        return set_res(ORBIS_OK);
    }
    case 0x15: { // sceRegMgrSrvCnvRegionInt
        if (value == nullptr) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        const std::string_view target(static_cast<const char*>(value));
        for (u32 id = 1; id <= 13; ++id) {
            if (RegionIdToStr(id) == target) {
                return set_res(static_cast<s32>(id));
            }
        }
        return set_res(ORBIS_KERNEL_ERROR_EINVAL);
    }
    case 0x16: // sceRegMgrSrvGetMachineType
        return set_res(0);
    case 0x18:   // sceRegMgrNonSysSetInt
    case 0x19: { // sceRegMgrNonSysGetInt
        if (value == nullptr || len < sizeof(RegMgrNonSysInt)) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        auto* msg = static_cast<RegMgrNonSysInt*>(value);
        const std::pair<u64, u32> nkey{msg->id, msg->index};
        if (op == 0x18) {
            s_non_sys_ints[nkey] = msg->value;
        } else if (const auto it = s_non_sys_ints.find(nkey); it != s_non_sys_ints.end()) {
            msg->value = it->second;
        } else if (msg->index == 0) {
            switch (msg->id) {
            case 0x12356328ecf5617bULL:
                msg->value = get_reg_int(RegKeySystemLanguage);
                break;
            case 0x22666251fe7becffULL:
                msg->value = get_reg_int(RegKeySystemButtonAssign);
                break;
            case 0x596b60e8fda47e4cULL:
                msg->value = get_reg_int(RegKeyDateFormat);
                break;
            case 0x1bd16a3e9b03ed9aULL:
                msg->value = get_reg_int(RegKeyTimeFormat);
                break;
            case 0x123d6328eff5667bULL:
                msg->value = get_reg_int(RegKeyDateTimezone);
                break;
            case 0x03d261027dfff0a4ULL:
                msg->value = get_reg_int(RegKeyDateSummerTime);
                break;
            default:
                msg->value = 0;
                break;
            }
        } else {
            msg->value = 0;
        }
        return set_res(ORBIS_OK);
    }
    case 0x1a:   // sceRegMgrNonSysSetStr
    case 0x1b:   // sceRegMgrNonSysGetStr
    case 0x1c:   // sceRegMgrNonSysSetBin
    case 0x1d: { // sceRegMgrNonSysGetBin
        if (value == nullptr || len < sizeof(RegMgrNonSysData)) {
            return set_res(ORBIS_KERNEL_ERROR_EINVAL);
        }
        auto* hdr = static_cast<RegMgrNonSysData*>(value);
        auto* payload = static_cast<u8*>(value) + sizeof(RegMgrNonSysData);
        const size_t payload_len = std::min<size_t>(len - sizeof(RegMgrNonSysData), hdr->size);
        const std::pair<u64, u32> nkey{hdr->id, hdr->index};
        if (op == 0x1a) {
            const auto* str = reinterpret_cast<const char*>(payload);
            s_non_sys_strs[nkey] = std::string(str, strnlen(str, payload_len));
        } else if (op == 0x1b) {
            constexpr u64 RegKeyNpEnv = 0x6b976df7f847ea43ULL;
            std::memset(payload, 0, payload_len);
            if (const auto it = s_non_sys_strs.find(nkey);
                it != s_non_sys_strs.end() && payload_len > 0) {
                std::memcpy(payload, it->second.data(),
                            std::min(it->second.size(), payload_len - 1));
            } else if (hdr->id == RegKeyNpEnv && hdr->index == 0 && payload_len > 2) {
                std::memcpy(payload, "np", 2);
            }
        } else if (op == 0x1c) {
            s_non_sys_bins[nkey].assign(payload, payload + payload_len);
        } else {
            std::memset(payload, 0, payload_len);
            if (const auto it = s_non_sys_bins.find(nkey); it != s_non_sys_bins.end()) {
                std::memcpy(payload, it->second.data(),
                            std::min<size_t>(it->second.size(), payload_len));
            }
        }
        return set_res(ORBIS_OK);
    }
    case 0xb: // sceRegMgrResetVal
        s_reg.ResetEntry(key);
        return set_res(ORBIS_OK);
    case 0x31: // sceRegMgrEvtGetCnt
        return set_res(0);
    default:
        LOG_WARNING(Lib_Kernel, "Unhandled __sys_regmgr_call op={:#x}, key={:#x}, len={}", op, key,
                    len);
        SetPosixErrno(ENOSYS);
        return -1;
    }
}

} // namespace Libraries::Kernel
