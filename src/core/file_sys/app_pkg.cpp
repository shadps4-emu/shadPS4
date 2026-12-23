// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <fmt/format.h>
#include <openssl/sha.h>
#include <tsl/robin_map.h>

#include "common/io_file.h"
#include "common/logging/log.h"
#include "core/file_format/psf.h"
#include "core/file_sys/app_pkg.h"
#include "core/file_sys/fs.h"

namespace Core::FileSys {

namespace {

thread_local u32 t_virtual_pkg_verify_budget = 0;

struct VirtualPkgEntry {
    std::shared_ptr<const std::vector<u8>> data;
    FileStat stat{};
    u64 sfo_size{0};
    s64 sfo_mtime_sec{0};
};

std::mutex g_virtual_pkg_mutex;
tsl::robin_map<std::string, VirtualPkgEntry> g_virtual_pkgs;

class VirtualPkgFile final : public IFile {
public:
    VirtualPkgFile(std::shared_ptr<const std::vector<u8>> data, FileStat stat)
        : m_data{std::move(data)}, m_stat{stat} {}

    s64 Read(void* dst, u64 size) override {
        if (!m_data || dst == nullptr) {
            return -1;
        }
        // SceShellCore verifies CNT headers right after reading from offset 0.
        if (m_pos == 0 && size >= 0x2000) {
            t_virtual_pkg_verify_budget = 4;
        }
        if (m_pos >= m_data->size()) {
            return 0;
        }
        const u64 to_read = std::min<u64>(size, m_data->size() - m_pos);
        std::memcpy(dst, m_data->data() + m_pos, to_read);
        m_pos += to_read;
        return static_cast<s64>(to_read);
    }

    s64 Write(const void*, u64) override {
        return -1;
    }

    bool Seek(s64 offset, Common::FS::SeekOrigin origin) override {
        if (!m_data) {
            return false;
        }
        s64 target = 0;
        switch (origin) {
        case Common::FS::SeekOrigin::SetOrigin:
            target = offset;
            break;
        case Common::FS::SeekOrigin::CurrentPosition:
            target = static_cast<s64>(m_pos) + offset;
            break;
        case Common::FS::SeekOrigin::End:
            target = static_cast<s64>(m_data->size()) + offset;
            break;
        default:
            return false;
        }
        if (target < 0) {
            return false;
        }
        m_pos = static_cast<u64>(target);
        return true;
    }

    u64 Tell() const override {
        return m_pos;
    }

    u64 Size() const override {
        return m_data ? m_data->size() : 0;
    }

    bool Flush() override {
        return true;
    }

    bool IsOpen() const override {
        return m_data != nullptr;
    }

    bool IsReadOnly() const override {
        return true;
    }

    void Stat(FileStat& out) override {
        out = m_stat;
    }

private:
    std::shared_ptr<const std::vector<u8>> m_data;
    FileStat m_stat{};
    u64 m_pos{0};
};

struct VirtualAppFileTarget {
    std::string_view parent_guest;
    std::string_view tid;
    bool is_pbm{false};
};

std::optional<VirtualAppFileTarget> ParseVirtualAppFilePath(std::string_view guest_path) {
    bool is_pbm = false;
    if (guest_path.ends_with("/app.pkg")) {
        is_pbm = false;
    } else if (guest_path.ends_with("/app.pbm")) {
        is_pbm = true;
    } else {
        return std::nullopt;
    }
    const std::string_view parent = guest_path.substr(0, guest_path.size() - 8);
    constexpr std::array<std::string_view, 2> prefixes = {"/user/app/", "/mnt/ext0/user/app/"};
    for (const auto prefix : prefixes) {
        if (!parent.starts_with(prefix)) {
            continue;
        }
        const std::string_view tid = parent.substr(prefix.size());
        if (!tid.empty() && tid.find('/') == std::string_view::npos) {
            return VirtualAppFileTarget{parent, tid, is_pbm};
        }
    }
    return std::nullopt;
}

std::shared_ptr<const std::vector<u8>> GetVirtualAppPkg(MntPoints& mnt, std::string_view guest_path,
                                                        FileStat* out_stat) {
    const auto parsed = ParseVirtualAppFilePath(guest_path);
    if (!parsed || parsed->is_pbm) {
        return nullptr;
    }
    const std::string_view parent_guest = parsed->parent_guest;
    const std::string_view tid = parsed->tid;
    const auto game_dir = mnt.GetHostPath(parent_guest);
    if (game_dir.empty()) {
        return nullptr;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(game_dir / "eboot.bin", ec)) {
        return nullptr;
    }

    std::filesystem::path sfo_path;
    if (!MntPoints::ignore_game_patches) {
        for (const std::string_view suffix : {"-UPDATE", "-patch"}) {
            const auto candidate = OverlayPath(game_dir, suffix) / "sce_sys" / "param.sfo";
            if (std::filesystem::is_regular_file(candidate, ec)) {
                sfo_path = candidate;
                break;
            }
        }
    }
    if (sfo_path.empty()) {
        sfo_path = game_dir / "sce_sys" / "param.sfo";
        if (!std::filesystem::is_regular_file(sfo_path, ec)) {
            return nullptr;
        }
    }

    const auto sfo_info = Common::FS::GetFileInfo(sfo_path);
    if (!sfo_info || sfo_info->size == 0 || sfo_info->size > 0x100000) {
        return nullptr;
    }

    const std::string key{guest_path};
    {
        std::scoped_lock lock{g_virtual_pkg_mutex};
        if (const auto it = g_virtual_pkgs.find(key); it != g_virtual_pkgs.end()) {
            if (it->second.sfo_size == sfo_info->size &&
                it->second.sfo_mtime_sec == sfo_info->mtime_sec) {
                if (out_stat != nullptr) {
                    *out_stat = it->second.stat;
                }
                return it->second.data;
            }
        }
    }

    Common::FS::IOFile sfo_file{sfo_path, Common::FS::FileAccessMode::Read};
    if (!sfo_file.IsOpen()) {
        return nullptr;
    }
    std::vector<u8> sfo_bytes(sfo_info->size);
    if (sfo_file.Read(sfo_bytes) != sfo_bytes.size()) {
        return nullptr;
    }

    std::string content_id;
    PSF psf;
    if (psf.Open(sfo_bytes)) {
        if (const auto cid = psf.GetString("CONTENT_ID")) {
            content_id = std::string(*cid);
        }
    }
    if (content_id.empty()) {
        content_id = fmt::format("IV0000-{}_00-0000000000000000", tid);
    }

    constexpr u32 kTableOffset = 0x2000;
    constexpr u32 kEntryCount = 5;
    constexpr u32 kDigestsOffset = 0x2100;
    constexpr u32 kDigestsSize = kEntryCount * 0x20;
    constexpr u32 kEekpfsOffset = 0x2200;
    constexpr u32 kEekpfsSize = 0x100;
    constexpr u32 kParamSfoOffset = 0x2300;
    constexpr u32 kPlaygoDatSize = 0x180;
    const u32 playgo_dat_offset =
        static_cast<u32>((kParamSfoOffset + sfo_bytes.size() + 0xfULL) & ~0xfULL);
    const u32 playgo_sha_offset =
        static_cast<u32>((playgo_dat_offset + kPlaygoDatSize + 0xfULL) & ~0xfULL);
    constexpr u64 kPfsSize = 0x10000;
    const u64 est_pfs_offset =
        (std::max<u64>(0x10000,
                       kTableOffset +
                           (((playgo_sha_offset + 0x100 - kTableOffset) + 0xfffULL) & ~0xfffULL)) +
         0xffffULL) &
        ~0xffffULL;
    const u32 playgo_sha_size = static_cast<u32>(((est_pfs_offset + kPfsSize) >> 16) * 4);
    const u32 main_ent_size = static_cast<u32>(
        ((playgo_sha_offset + playgo_sha_size - kTableOffset) + 0xfffULL) & ~0xfffULL);
    const u64 pfs_offset =
        (std::max<u64>(0x10000, kTableOffset + main_ent_size) + 0xffffULL) & ~0xffffULL;
    const u64 total_size = pfs_offset + kPfsSize;

    // Single-chunk PlayGo descriptor matching total_size (verified against SceShellCore
    // 0xaa98f0 / 0xaa8bd0 / 0xa2b830) so all chunks report installed against virtual app.pbm.
    std::vector<u8> playgo_dat(kPlaygoDatSize, 0);
    const auto write_le16 = [&playgo_dat](size_t off, u16 val) {
        std::memcpy(playgo_dat.data() + off, &val, sizeof(val));
    };
    const auto write_le32 = [&playgo_dat](size_t off, u32 val) {
        std::memcpy(playgo_dat.data() + off, &val, sizeof(val));
    };
    const auto write_le64 = [&playgo_dat](size_t off, u64 val) {
        std::memcpy(playgo_dat.data() + off, &val, sizeof(val));
    };
    std::memcpy(playgo_dat.data() + 0x000, "plgo", 4);
    write_le16(0x004, 0x3000u);
    write_le16(0x008, 1u);
    write_le16(0x00a, 1u);
    write_le16(0x00c, 1u);
    write_le16(0x00e, 1u);
    write_le32(0x010, kPlaygoDatSize);
    std::memset(playgo_dat.data() + 0x020, 0xff, 0x20);
    std::memcpy(playgo_dat.data() + 0x040, content_id.data(),
                std::min<size_t>(content_id.size(), 36));
    write_le32(0x0c0, 0x100u);
    write_le32(0x0c4, 0x020u);
    write_le32(0x0c8, 0x120u);
    write_le32(0x0cc, 0x002u);
    write_le32(0x0d0, 0x130u);
    write_le32(0x0d4, 0x009u);
    write_le32(0x0d8, 0x140u);
    write_le32(0x0dc, 0x010u);
    write_le32(0x0e0, 0x150u);
    write_le32(0x0e4, 0x020u);
    write_le32(0x0e8, 0x170u);
    write_le32(0x0ec, 0x002u);
    write_le32(0x0f0, 0x174u);
    write_le32(0x0f4, 0x00cu);
    write_le32(0x0f8, 0x140u);
    write_le32(0x0fc, 0x010u);
    write_le16(0x100, 0x0080u);
    playgo_dat[0x102] = 3;
    write_le16(0x10e, 1u);
    write_le64(0x110, 0xffffffffffffffffULL);
    std::memcpy(playgo_dat.data() + 0x130, "Chunk #0", 9);
    write_le64(0x148, total_size);
    playgo_dat[0x150] = 1;
    write_le16(0x164, 1u);
    write_le16(0x166, 1u);
    std::memcpy(playgo_dat.data() + 0x174, "Scenario #0", 12);

    auto pkg = std::make_shared<std::vector<u8>>(total_size, 0);
    auto* buf = pkg->data();

    const auto write_be16 = [buf](size_t off, u16 val) {
        buf[off + 0] = static_cast<u8>((val >> 8) & 0xff);
        buf[off + 1] = static_cast<u8>(val & 0xff);
    };
    const auto write_be32 = [buf](size_t off, u32 val) {
        buf[off + 0] = static_cast<u8>((val >> 24) & 0xff);
        buf[off + 1] = static_cast<u8>((val >> 16) & 0xff);
        buf[off + 2] = static_cast<u8>((val >> 8) & 0xff);
        buf[off + 3] = static_cast<u8>(val & 0xff);
    };
    const auto write_be64 = [buf](size_t off, u64 val) {
        for (size_t i = 0; i < 8; ++i) {
            buf[off + i] = static_cast<u8>((val >> ((7 - i) * 8)) & 0xff);
        }
    };

    // CNT header fields verified against SceShellCore 0x16f520 / 0x16f830 / 0x16b270 / 0xa267a0.
    write_be32(0x000, 0x7f434e54u);
    write_be32(0x004, 0x00000001u);
    write_be32(0x010, kEntryCount);
    write_be16(0x014, 0u);
    write_be16(0x016, static_cast<u16>(kEntryCount));
    write_be32(0x018, kTableOffset);
    write_be32(0x01c, main_ent_size);
    write_be64(0x020, kTableOffset);
    write_be64(0x028, total_size - kTableOffset);
    std::memcpy(buf + 0x040, content_id.data(), std::min<size_t>(content_id.size(), 36));
    write_be32(0x070, 0xfu);
    write_be32(0x074, 0x1au);
    write_be32(0x078, 0x02000000u);

    write_be32(0x400, 1u);
    write_be32(0x404, 1u);
    write_be64(0x408, 0x8000000000000000ULL);
    write_be64(0x410, pfs_offset);
    write_be64(0x418, kPfsSize);
    write_be64(0x420, pfs_offset);
    write_be64(0x428, kPfsSize);
    write_be64(0x430, total_size);
    write_be32(0x438, static_cast<u32>(kPfsSize));
    write_be32(0x43c, static_cast<u32>(kPfsSize));

    const auto write_entry = [&](size_t idx, u32 id, u32 offset, u32 size) {
        const size_t base = kTableOffset + idx * 0x20;
        write_be32(base + 0x00, id);
        write_be32(base + 0x10, offset);
        write_be32(base + 0x14, size);
    };
    write_entry(0, 0x0001u, kDigestsOffset, kDigestsSize);
    write_entry(1, 0x0020u, kEekpfsOffset, kEekpfsSize);
    write_entry(2, 0x1000u, kParamSfoOffset, static_cast<u32>(sfo_bytes.size()));
    write_entry(3, 0x1001u, playgo_dat_offset, static_cast<u32>(playgo_dat.size()));
    write_entry(4, 0x1002u, playgo_sha_offset, playgo_sha_size);

    std::memcpy(buf + kParamSfoOffset, sfo_bytes.data(), sfo_bytes.size());
    std::memcpy(buf + playgo_dat_offset, playgo_dat.data(), playgo_dat.size());

    SHA256(buf + kEekpfsOffset, kEekpfsSize, buf + kDigestsOffset + 1 * 0x20);
    SHA256(buf + kParamSfoOffset, sfo_bytes.size(), buf + kDigestsOffset + 2 * 0x20);
    SHA256(buf + playgo_dat_offset, playgo_dat.size(), buf + kDigestsOffset + 3 * 0x20);
    SHA256(buf + playgo_sha_offset, playgo_sha_size, buf + kDigestsOffset + 4 * 0x20);
    SHA256(buf + kTableOffset, main_ent_size, buf + 0x100);
    SHA256(buf + kDigestsOffset, kDigestsSize, buf + 0x160);
    SHA256(buf + pfs_offset, kPfsSize, buf + 0x440);
    std::memcpy(buf + 0x460, buf + 0x440, 0x20);
    SHA256(buf, 0xfe0, buf + 0xfe0);

    FileStat fst{};
    fst.size = total_size;
    fst.inode = static_cast<u32>(sfo_info->identity.file_lo ^ 0x504b4701ULL);
    if (fst.inode == 0) {
        fst.inode = 0x504b4701u;
    }
    fst.mtime_sec = sfo_info->mtime_sec;
    fst.mtime_nsec = sfo_info->mtime_nsec;
    fst.atime_sec = sfo_info->atime_sec;
    fst.atime_nsec = sfo_info->atime_nsec;
    fst.ctime_sec = sfo_info->ctime_sec;
    fst.ctime_nsec = sfo_info->ctime_nsec;
    fst.is_directory = false;

    {
        std::scoped_lock lock{g_virtual_pkg_mutex};
        g_virtual_pkgs[key] = VirtualPkgEntry{
            .data = pkg,
            .stat = fst,
            .sfo_size = sfo_info->size,
            .sfo_mtime_sec = sfo_info->mtime_sec,
        };
    }
    if (out_stat != nullptr) {
        *out_stat = fst;
    }
    LOG_INFO(Kernel_Fs, "Synthesized virtual app.pkg for {} (cid={}, size={:#x})", guest_path,
             content_id, total_size);
    return pkg;
}

std::shared_ptr<const std::vector<u8>> GetVirtualAppFileData(MntPoints& mnt,
                                                             std::string_view guest_path,
                                                             FileStat* out_stat) {
    const auto parsed = ParseVirtualAppFilePath(guest_path);
    if (!parsed) {
        return nullptr;
    }
    if (!parsed->is_pbm) {
        return GetVirtualAppPkg(mnt, guest_path, out_stat);
    }
    FileStat pkg_stat{};
    const auto pkg =
        GetVirtualAppPkg(mnt, fmt::format("{}/app.pkg", parsed->parent_guest), &pkg_stat);
    if (!pkg) {
        return nullptr;
    }
    auto pbm = std::make_shared<std::vector<u8>>(BuildVirtualPpbmData(pkg->size()));
    if (out_stat != nullptr) {
        *out_stat = pkg_stat;
        out_stat->size = pbm->size();
        out_stat->inode = pkg_stat.inode ^ 0x10101u;
        if (out_stat->inode == 0) {
            out_stat->inode = 0x50424d01u;
        }
    }
    return pbm;
}

} // namespace

bool ConsumeVirtualPkgVerifyAllowance() {
    if (t_virtual_pkg_verify_budget == 0) {
        return false;
    }
    --t_virtual_pkg_verify_budget;
    return true;
}

void ClearVirtualPkgVerifyAllowance() {
    t_virtual_pkg_verify_budget = 0;
}

std::vector<u8> BuildVirtualPpbmData(u64 total_size) {
    constexpr size_t kPpbmSize = 0x200;
    constexpr size_t kBitmapOffset = 0x100;
    constexpr size_t kShaOffset = kPpbmSize - 0x20;
    std::vector<u8> pbm(kPpbmSize, 0);
    std::memcpy(pbm.data(), "ppbm", 4);
    pbm[0x14] = 0x00;
    pbm[0x15] = 0x10;
    constexpr u32 kBlockSize = 0x10000;
    std::memcpy(pbm.data() + 0x18, &kBlockSize, sizeof(kBlockSize));
    std::memcpy(pbm.data() + 0x20, &total_size, sizeof(total_size));
    // pfs.pbm outer/inner extents verified against SceShellCore 0xaafd90 / 0xab0880.
    std::memcpy(pbm.data() + 0x30, &total_size, sizeof(total_size));
    std::memcpy(pbm.data() + 0x38, &total_size, sizeof(total_size));
    std::memset(pbm.data() + kBitmapOffset, 0xff, kShaOffset - kBitmapOffset);
    SHA256(pbm.data(), kShaOffset, pbm.data() + kShaOffset);
    return pbm;
}

void ClearVirtualPkgCache() {
    std::scoped_lock lock{g_virtual_pkg_mutex};
    g_virtual_pkgs.clear();
}

bool IsVirtualAppPkgPath(std::string_view guest_path) {
    const auto parsed = ParseVirtualAppFilePath(guest_path);
    return parsed.has_value() && !parsed->is_pbm;
}

bool StatVirtualAppFile(MntPoints& mnt, std::string_view guest_path, FileStat* out_stat) {
    return GetVirtualAppFileData(mnt, guest_path, out_stat) != nullptr;
}

std::unique_ptr<IFile> OpenVirtualAppFile(MntPoints& mnt, std::string_view guest_path,
                                          bool writable) {
    const auto virtual_target = ParseVirtualAppFilePath(guest_path);
    // SceShellCore BGFT (0xacd930 -> 0xa10020) opens app.pkg with O_WRONLY before checking
    // app.pbm; serve the virtual handle without exposing the read-only game mount for writes.
    if (!virtual_target || (writable && virtual_target->is_pbm)) {
        return nullptr;
    }
    FileStat fst{};
    if (auto pkg = GetVirtualAppFileData(mnt, guest_path, &fst)) {
        return std::make_unique<VirtualPkgFile>(std::move(pkg), fst);
    }
    return nullptr;
}

} // namespace Core::FileSys
