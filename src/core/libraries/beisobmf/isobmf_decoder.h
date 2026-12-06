// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/types.h"

namespace Libraries::Beisobmf {

enum class BoxState : s32 {
    None = 0,
    Open = 2,
    Complete = 3,
};

enum class MemberType : s32 {
    U8 = 2,
    S16 = 3,
    U16 = 4,
    U24 = 6,
    S32 = 7,
    U32 = 8,
    U64 = 10,
    Bytes = 11,
    U16Array = 12,
    U32Array = 13,
    U64Array = 14,
};

enum class BoxType : s32 {
    Generic = 0,
    Btrt = 3,
    Pasp = 7,
    VisualSampleEntry = 10,
    AvcC = 11,
    AudioSampleEntry = 12,
    Url = 13,
    Moov = 15,
    Mvhd = 16,
    Trak = 18,
    Tkhd = 19,
    Edts = 21,
    Elst = 22,
    Mdia = 23,
    Mdhd = 24,
    Hdlr = 25,
    Minf = 26,
    Vmhd = 27,
    Smhd = 28,
    Nmhd = 30,
    Dinf = 32,
    Dref = 33,
    Stbl = 34,
    Stts = 35,
    Ctts = 36,
    Stss = 37,
    Stsd = 38,
    Stsz = 39,
    Stsc = 40,
    Stco = 41,
    Co64 = 42,
    Udta = 48,
    Ftyp = 49,
    Stz2 = 50,
    Sbgp = 65,
    Sgpd = 66,
    Meta = 69,
    Esds = 82,
};

struct Member {
    std::string name;
    MemberType type;
    std::vector<u8> data;
};

struct Box {
    std::array<char, 4> name{};
    BoxType type = BoxType::Generic;
    BoxState state = BoxState::None;
    u64 disk_offset = 0;
    u64 end_offset = 0;
    Box* parent = nullptr;
    Box* next = nullptr;
    std::vector<std::unique_ptr<Box>> children;
    std::vector<Member> members;

    Member* FindMember(std::string_view member_name);
    Box* FirstChild() const;
    void AddUnsigned(std::string member_name, MemberType member_type, u64 value);
    void AddBytes(std::string member_name, MemberType member_type, const u8* bytes,
                  size_t byte_count);
    void AddStructArray(std::string member_name, MemberType member_type, const u8* bytes,
                        size_t byte_count, std::span<const u8> field_widths);
};

class Decoder {
public:
    Decoder();

    void Clear();
    s32 Decode(const u8* data, u32 size, u64 offset);
    u64 NextDiskOffset() const {
        return next_disk_offset;
    }
    s32 Query(std::string_view query);
    void* QueryData() const {
        return query_data;
    }
    Box* Tree() const {
        return root.get();
    }

private:
    enum class Phase {
        Header,
        Payload,
        DeferredActivate,
        DeferredAttach,
    };

    enum class Kind {
        Skip,
        Container,
        PrefixContainer,
        Leaf,
    };

    struct Classification {
        Kind kind = Kind::Skip;
        BoxType type = BoxType::Generic;
        u64 prefix = 0;
    };

    void ResetParser();
    void Attach(std::unique_ptr<Box> box);
    void AddTerminator();
    void CompleteHeader(u32 header_bytes);
    void Activate(Box* box, const Classification& classification, u32 header_bytes);
    void FinishPayload();
    void CloseFinishedBoxes();
    Classification Classify(const std::array<char, 4>& name) const;
    Box* ResolvePath(std::string_view path) const;
    s32 QueryCount(std::string_view arguments);

    std::unique_ptr<Box> root;
    Box* current = nullptr;
    Phase phase = Phase::Header;
    std::array<u8, 16> header{};
    u32 header_length = 0;
    u64 header_offset = 0;
    u64 position = 0;
    u64 next_disk_offset = 0;
    std::unique_ptr<Box> staged;
    Box* pending = nullptr;
    Classification pending_class;
    u64 payload_size = 0;
    std::vector<u8> payload;
    std::array<char, 4> handler{};
    u32 count_slot = 0;
    void* query_data = nullptr;
};

} // namespace Libraries::Beisobmf
