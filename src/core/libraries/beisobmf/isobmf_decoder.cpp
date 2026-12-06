// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <limits>
#include <span>

#include "core/libraries/beisobmf/isobmf_decoder.h"

namespace Libraries::Beisobmf {

namespace {

constexpr u64 MaxPayloadSize = 256_MB;
constexpr u64 MaxReservedSize = 16_MB;

constexpr u32 FourCC(const char (&s)[5]) {
    return (static_cast<u32>(static_cast<u8>(s[0])) << 24) |
           (static_cast<u32>(static_cast<u8>(s[1])) << 16) |
           (static_cast<u32>(static_cast<u8>(s[2])) << 8) | static_cast<u32>(static_cast<u8>(s[3]));
}

u32 NameToFourCC(const std::array<char, 4>& name) {
    return (static_cast<u32>(static_cast<u8>(name[0])) << 24) |
           (static_cast<u32>(static_cast<u8>(name[1])) << 16) |
           (static_cast<u32>(static_cast<u8>(name[2])) << 8) |
           static_cast<u32>(static_cast<u8>(name[3]));
}

u32 ReadBe32(const u8* p) {
    return (static_cast<u32>(p[0]) << 24) | (static_cast<u32>(p[1]) << 16) |
           (static_cast<u32>(p[2]) << 8) | static_cast<u32>(p[3]);
}

u64 ReadBe64(const u8* p) {
    return (static_cast<u64>(ReadBe32(p)) << 32) | ReadBe32(p + 4);
}

size_t MemberSize(MemberType type) {
    switch (type) {
    case MemberType::U8:
        return 1;
    case MemberType::S16:
    case MemberType::U16:
        return 2;
    case MemberType::U24:
        return 3;
    case MemberType::S32:
    case MemberType::U32:
        return 4;
    case MemberType::U64:
        return 8;
    default:
        return 0;
    }
}

class Reader {
public:
    Reader(const u8* bytes, size_t byte_count) : data(bytes), size(byte_count) {}

    size_t Remaining() const {
        return size - position;
    }

    bool Read(size_t count, u64& value) {
        if (Remaining() < count) {
            return false;
        }
        value = 0;
        for (size_t i = 0; i < count; i++) {
            value = (value << 8) | data[position + i];
        }
        position += count;
        return true;
    }

    const u8* Take(size_t count) {
        if (Remaining() < count) {
            return nullptr;
        }
        const u8* result = data + position;
        position += count;
        return result;
    }

    const u8* Rest(size_t& count) {
        count = Remaining();
        const u8* result = data + position;
        position = size;
        return result;
    }

private:
    const u8* data;
    size_t size;
    size_t position = 0;
};

bool Scalar(Box& box, Reader& reader, const char* name, MemberType type) {
    u64 value;
    if (!reader.Read(MemberSize(type), value)) {
        return false;
    }
    box.AddUnsigned(name, type, value);
    return true;
}

bool Array(Box& box, Reader& reader, const char* name, MemberType type, size_t count) {
    const u8* data = reader.Take(count);
    if (!data) {
        return false;
    }
    box.AddBytes(name, type, data, count);
    return true;
}

bool FullBox(Box& box, Reader& reader, u8& version) {
    u64 value;
    if (!reader.Read(1, value)) {
        return false;
    }
    version = static_cast<u8>(value);
    box.AddUnsigned("version", MemberType::U8, value);
    return Scalar(box, reader, "flags", MemberType::U24);
}

MemberType WideType(u8 version) {
    return version == 1 ? MemberType::U64 : MemberType::U32;
}

void ParseFtyp(Box& box, Reader& reader) {
    Array(box, reader, "major_brand", MemberType::Bytes, 4) &&
        Scalar(box, reader, "minor_version", MemberType::U32);
}

void ParseMvhd(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    const MemberType time_type = WideType(version);
    Scalar(box, reader, "creation_time", time_type) &&
        Scalar(box, reader, "modification_time", time_type) &&
        Scalar(box, reader, "timescale", MemberType::U32) &&
        Scalar(box, reader, "duration", time_type) &&
        Scalar(box, reader, "rate", MemberType::S32) &&
        Scalar(box, reader, "volume", MemberType::S16) &&
        Array(box, reader, "bit", MemberType::U16Array, 2) &&
        Array(box, reader, "reserved", MemberType::U16Array, 8) &&
        Array(box, reader, "matrix", MemberType::U32Array, 36) &&
        Array(box, reader, "pre_defined", MemberType::U32Array, 24) &&
        Scalar(box, reader, "next_track_ID", MemberType::U32);
}

void ParseTkhd(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    const MemberType time_type = WideType(version);
    Scalar(box, reader, "creation_time", time_type) &&
        Scalar(box, reader, "modification_time", time_type) &&
        Scalar(box, reader, "track_ID", MemberType::U32) &&
        Scalar(box, reader, "reserved0", MemberType::U32) &&
        Scalar(box, reader, "duration", time_type) &&
        Array(box, reader, "reserved", MemberType::U32Array, 8) &&
        Scalar(box, reader, "layer", MemberType::U16) &&
        Scalar(box, reader, "alternate_group", MemberType::U16) &&
        Scalar(box, reader, "volume", MemberType::U16) &&
        Scalar(box, reader, "reserved1", MemberType::U16) &&
        Array(box, reader, "matrix", MemberType::U32Array, 36) &&
        Scalar(box, reader, "width", MemberType::U32) &&
        Scalar(box, reader, "height", MemberType::U32);
}

void ParseMdhd(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    const MemberType time_type = WideType(version);
    Scalar(box, reader, "creation_time", time_type) &&
        Scalar(box, reader, "modification_time", time_type) &&
        Scalar(box, reader, "timescale", MemberType::U32) &&
        Scalar(box, reader, "duration", time_type) &&
        Array(box, reader, "pad_language", MemberType::U16Array, 2) &&
        Array(box, reader, "pre_defined", MemberType::U16Array, 2);
}

void ParseHdlr(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    if (Scalar(box, reader, "pre_defined", MemberType::U32) &&
        Array(box, reader, "handler_type", MemberType::Bytes, 4) &&
        Array(box, reader, "reserved", MemberType::U32Array, 12)) {
        size_t count;
        const u8* name = reader.Rest(count);
        box.AddBytes("name", MemberType::Bytes, name, count);
    }
}

void ParseVmhd(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    Scalar(box, reader, "graphicsmode", MemberType::U16) &&
        Array(box, reader, "opcolor", MemberType::U16Array, 6);
}

void ParseSmhd(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    Scalar(box, reader, "balance", MemberType::U16) &&
        Array(box, reader, "reserved", MemberType::U16Array, 2);
}

void ParseCountedFullBox(Box& box, Reader& reader) {
    u8 version;
    if (FullBox(box, reader, version)) {
        Scalar(box, reader, "entry_count", MemberType::U32);
    }
}

void ParseFullBoxOnly(Box& box, Reader& reader) {
    u8 version;
    FullBox(box, reader, version);
}

void ParseVisualSampleEntry(Box& box, Reader& reader) {
    Array(box, reader, "reserved0", MemberType::Bytes, 6) &&
        Scalar(box, reader, "data_reference_index", MemberType::U16) &&
        Scalar(box, reader, "pre_defined0", MemberType::U16) &&
        Scalar(box, reader, "reserved1", MemberType::U16) &&
        Array(box, reader, "pre_defined1", MemberType::U32Array, 12) &&
        Scalar(box, reader, "width", MemberType::U16) &&
        Scalar(box, reader, "height", MemberType::U16) &&
        Scalar(box, reader, "horizresolution", MemberType::U32) &&
        Scalar(box, reader, "vertresolution", MemberType::U32) &&
        Scalar(box, reader, "reserved2", MemberType::U32) &&
        Scalar(box, reader, "frame_count", MemberType::U16) &&
        Array(box, reader, "compressorname", MemberType::Bytes, 32) &&
        Scalar(box, reader, "depth", MemberType::U16) &&
        Scalar(box, reader, "pre_defined2", MemberType::S16);
}

void ParseAudioSampleEntry(Box& box, Reader& reader) {
    Array(box, reader, "reserved0", MemberType::Bytes, 6) &&
        Scalar(box, reader, "data_reference_index", MemberType::U16) &&
        Array(box, reader, "reserved1", MemberType::U32Array, 8) &&
        Scalar(box, reader, "channelcount", MemberType::U16) &&
        Scalar(box, reader, "samplesize", MemberType::U16) &&
        Scalar(box, reader, "pre_defined", MemberType::U16) &&
        Scalar(box, reader, "reserved2", MemberType::U16) &&
        Scalar(box, reader, "samplerate", MemberType::U32);
}

void ParseAvcC(Box& box, Reader& reader) {
    if (!(Scalar(box, reader, "configurationVersion", MemberType::U8) &&
          Scalar(box, reader, "AVCProfileIndication", MemberType::U8) &&
          Scalar(box, reader, "profile_compatibility", MemberType::U8) &&
          Scalar(box, reader, "AVCLevelIndication", MemberType::U8) &&
          Scalar(box, reader, "reserved_lengthSizeMinuxOne", MemberType::U8))) {
        return;
    }
    u64 sps_count;
    if (!reader.Read(1, sps_count)) {
        return;
    }
    box.AddUnsigned("reserved_numOfSequenceParameterSets", MemberType::U8, sps_count);
    for (u64 i = 0; i < (sps_count & 0x1f); i++) {
        u64 length;
        if (!reader.Read(2, length) || !reader.Take(length)) {
            return;
        }
    }
    Scalar(box, reader, "numOfPictureParameterSets", MemberType::U8);
}

void ParsePasp(Box& box, Reader& reader) {
    Scalar(box, reader, "hSpacing", MemberType::U32) &&
        Scalar(box, reader, "vSpacing", MemberType::U32);
}

void ParseBtrt(Box& box, Reader& reader) {
    Scalar(box, reader, "bufferSizeDB", MemberType::U32) &&
        Scalar(box, reader, "maxBitrate", MemberType::U32) &&
        Scalar(box, reader, "avgBitrate", MemberType::U32);
}

void ParseEsds(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    size_t count;
    const u8* descriptor = reader.Rest(count);
    box.AddBytes("ES_Descriptor", MemberType::Bytes, descriptor, count);
}

void ParseTable(Box& box, Reader& reader, const char* member, MemberType type, size_t entry_size) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    u64 entry_count;
    if (!reader.Read(4, entry_count)) {
        return;
    }
    box.AddUnsigned("entry_count", MemberType::U32, entry_count);
    const size_t count = std::min<u64>(entry_count * entry_size, reader.Remaining());
    Array(box, reader, member, type, count);
}

void ParseSbgp(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version) ||
        !Array(box, reader, "grouping_type", MemberType::Bytes, 4)) {
        return;
    }
    if (version == 1 && !Scalar(box, reader, "grouping_type_parameter", MemberType::U32)) {
        return;
    }
    u64 entry_count;
    if (!reader.Read(4, entry_count)) {
        return;
    }
    box.AddUnsigned("entry_count", MemberType::U32, entry_count);
    const size_t count = std::min<u64>(entry_count * 8, reader.Remaining());
    Array(box, reader, "Struct_sample_count", MemberType::U32Array, count);
}

void ParseSgpd(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version) ||
        !Array(box, reader, "grouping_type", MemberType::Bytes, 4)) {
        return;
    }
    if (version >= 1 && !Scalar(box, reader, "default_length", MemberType::U32)) {
        return;
    }
    Scalar(box, reader, "entry_count", MemberType::U32);
}

void ParseStsz(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    u64 sample_size;
    u64 sample_count;
    if (!reader.Read(4, sample_size) || !reader.Read(4, sample_count)) {
        return;
    }
    box.AddUnsigned("sample_size", MemberType::U32, sample_size);
    box.AddUnsigned("sample_count", MemberType::U32, sample_count);
    if (sample_size == 0) {
        const size_t count = std::min<u64>(sample_count * 4, reader.Remaining());
        Array(box, reader, "Struct_entry_size", MemberType::U32Array, count);
    }
}

void ParseStz2(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version) || !Scalar(box, reader, "reserved", MemberType::U24)) {
        return;
    }
    u64 field_size;
    u64 sample_count;
    if (!reader.Read(1, field_size) || !reader.Read(4, sample_count)) {
        return;
    }
    box.AddUnsigned("field_size", MemberType::U8, field_size);
    box.AddUnsigned("sample_count", MemberType::U32, sample_count);
    const u64 bits = sample_count * field_size;
    const size_t count = std::min<u64>((bits + 7) / 8, reader.Remaining());
    Array(box, reader, "Struct_entry_size", MemberType::Bytes, count);
}

void ParseElst(Box& box, Reader& reader) {
    u8 version;
    if (!FullBox(box, reader, version)) {
        return;
    }
    u64 entry_count;
    if (!reader.Read(4, entry_count)) {
        return;
    }
    box.AddUnsigned("entry_count", MemberType::U32, entry_count);
    constexpr std::array<u8, 4> v0_fields{4, 4, 2, 2};
    constexpr std::array<u8, 4> v1_fields{8, 8, 2, 2};
    const size_t entry_size = version == 1 ? 20 : 12;
    const size_t count = std::min<u64>(entry_count * entry_size, reader.Remaining());
    if (const u8* entries = reader.Take(count)) {
        box.AddStructArray("Struct_segment_duration", MemberType::Bytes, entries, count,
                           version == 1 ? v1_fields : v0_fields);
    }
}

void ParseBox(Box& box, const u8* data, size_t size) {
    Reader reader(data, size);
    switch (box.type) {
    case BoxType::Ftyp:
        return ParseFtyp(box, reader);
    case BoxType::Mvhd:
        return ParseMvhd(box, reader);
    case BoxType::Tkhd:
        return ParseTkhd(box, reader);
    case BoxType::Elst:
        return ParseElst(box, reader);
    case BoxType::Mdhd:
        return ParseMdhd(box, reader);
    case BoxType::Hdlr:
        return ParseHdlr(box, reader);
    case BoxType::Vmhd:
        return ParseVmhd(box, reader);
    case BoxType::Smhd:
        return ParseSmhd(box, reader);
    case BoxType::Url:
    case BoxType::Nmhd:
    case BoxType::Meta:
        return ParseFullBoxOnly(box, reader);
    case BoxType::Dref:
    case BoxType::Stsd:
        return ParseCountedFullBox(box, reader);
    case BoxType::Stts:
    case BoxType::Ctts:
        return ParseTable(box, reader, "Struct_sample_count", MemberType::U32Array, 8);
    case BoxType::Stss:
        return ParseTable(box, reader, "Struct_sample_number", MemberType::U32Array, 4);
    case BoxType::Stsz:
        return ParseStsz(box, reader);
    case BoxType::Sbgp:
        return ParseSbgp(box, reader);
    case BoxType::Sgpd:
        return ParseSgpd(box, reader);
    case BoxType::Stz2:
        return ParseStz2(box, reader);
    case BoxType::Stsc:
        return ParseTable(box, reader, "Struct_first_chunk", MemberType::U32Array, 12);
    case BoxType::Stco:
        return ParseTable(box, reader, "Struct_chunk_offset", MemberType::U32Array, 4);
    case BoxType::Co64:
        return ParseTable(box, reader, "Struct_chunk_offset", MemberType::U64Array, 8);
    case BoxType::VisualSampleEntry:
        return ParseVisualSampleEntry(box, reader);
    case BoxType::AudioSampleEntry:
        return ParseAudioSampleEntry(box, reader);
    case BoxType::AvcC:
        return ParseAvcC(box, reader);
    case BoxType::Pasp:
        return ParsePasp(box, reader);
    case BoxType::Btrt:
        return ParseBtrt(box, reader);
    case BoxType::Esds:
        return ParseEsds(box, reader);
    default:
        return;
    }
}

} // namespace

Member* Box::FindMember(std::string_view member_name) {
    for (Member& member : members) {
        if (member.name == member_name) {
            return &member;
        }
    }
    return nullptr;
}

Box* Box::FirstChild() const {
    return children.empty() ? nullptr : children.front().get();
}

void Box::AddUnsigned(std::string member_name, MemberType member_type, u64 value) {
    Member member{std::move(member_name), member_type, {}};
    const size_t width = MemberSize(member_type);
    member.data.resize(width);
    for (size_t i = 0; i < width; i++) {
        member.data[i] = static_cast<u8>(value >> (8 * i));
    }
    members.push_back(std::move(member));
}

void Box::AddStructArray(std::string member_name, MemberType member_type, const u8* bytes,
                         size_t byte_count, std::span<const u8> field_widths) {
    Member member{std::move(member_name), member_type, std::vector<u8>(bytes, bytes + byte_count)};
    size_t entry_size = 0;
    for (const u8 width : field_widths) {
        entry_size += width;
    }
    for (size_t base = 0; entry_size != 0 && base + entry_size <= byte_count; base += entry_size) {
        size_t field = base;
        for (const u8 width : field_widths) {
            std::reverse(member.data.data() + field, member.data.data() + field + width);
            field += width;
        }
    }
    members.push_back(std::move(member));
}

void Box::AddBytes(std::string member_name, MemberType member_type, const u8* bytes,
                   size_t byte_count) {
    Member member{std::move(member_name), member_type, std::vector<u8>(bytes, bytes + byte_count)};
    size_t width = 1;
    if (member_type == MemberType::U16Array) {
        width = 2;
    } else if (member_type == MemberType::U32Array) {
        width = 4;
    } else if (member_type == MemberType::U64Array) {
        width = 8;
    }
    if (width > 1) {
        for (size_t i = 0; i + width <= byte_count; i += width) {
            std::reverse(member.data.data() + i, member.data.data() + i + width);
        }
    }
    members.push_back(std::move(member));
}

Decoder::Decoder() {
    ResetParser();
}

void Decoder::ResetParser() {
    root = std::make_unique<Box>();
    current = root.get();
    phase = Phase::Header;
    header_length = 0;
    staged.reset();
    pending = nullptr;
    payload.clear();
    handler = {};
    query_data = nullptr;
}

void Decoder::Clear() {
    ResetParser();
}

Decoder::Classification Decoder::Classify(const std::array<char, 4>& name) const {
    switch (NameToFourCC(name)) {
    case FourCC("moov"):
        return {Kind::Container, BoxType::Moov};
    case FourCC("trak"):
        return {Kind::Container, BoxType::Trak};
    case FourCC("edts"):
        return {Kind::Container, BoxType::Edts};
    case FourCC("mdia"):
        return {Kind::Container, BoxType::Mdia};
    case FourCC("minf"):
        return {Kind::Container, BoxType::Minf};
    case FourCC("dinf"):
        return {Kind::Container, BoxType::Dinf};
    case FourCC("stbl"):
        return {Kind::Container, BoxType::Stbl};
    case FourCC("udta"):
        return {Kind::Container, BoxType::Udta};
    case FourCC("meta"):
        return {Kind::PrefixContainer, BoxType::Meta, 4};
    case FourCC("dref"):
        return {Kind::PrefixContainer, BoxType::Dref, 8};
    case FourCC("stsd"):
        return {Kind::PrefixContainer, BoxType::Stsd, 8};
    case FourCC("ftyp"):
        return {Kind::Leaf, BoxType::Ftyp};
    case FourCC("mvhd"):
        return {Kind::Leaf, BoxType::Mvhd};
    case FourCC("tkhd"):
        return {Kind::Leaf, BoxType::Tkhd};
    case FourCC("elst"):
        return {Kind::Leaf, BoxType::Elst};
    case FourCC("mdhd"):
        return {Kind::Leaf, BoxType::Mdhd};
    case FourCC("hdlr"):
        return {Kind::Leaf, BoxType::Hdlr};
    case FourCC("vmhd"):
        return {Kind::Leaf, BoxType::Vmhd};
    case FourCC("smhd"):
        return {Kind::Leaf, BoxType::Smhd};
    case FourCC("url "):
        return {Kind::Leaf, BoxType::Url};
    case FourCC("nmhd"):
        return {Kind::Leaf, BoxType::Nmhd};
    case FourCC("stts"):
        return {Kind::Leaf, BoxType::Stts};
    case FourCC("ctts"):
        return {Kind::Leaf, BoxType::Ctts};
    case FourCC("stss"):
        return {Kind::Leaf, BoxType::Stss};
    case FourCC("stsz"):
        return {Kind::Leaf, BoxType::Stsz};
    case FourCC("sbgp"):
        return {Kind::Leaf, BoxType::Sbgp};
    case FourCC("sgpd"):
        return {Kind::Leaf, BoxType::Sgpd};
    case FourCC("stz2"):
        return {Kind::Leaf, BoxType::Stz2};
    case FourCC("stsc"):
        return {Kind::Leaf, BoxType::Stsc};
    case FourCC("stco"):
        return {Kind::Leaf, BoxType::Stco};
    case FourCC("co64"):
        return {Kind::Leaf, BoxType::Co64};
    case FourCC("avcC"):
        return {Kind::Leaf, BoxType::AvcC};
    case FourCC("pasp"):
        return {Kind::Leaf, BoxType::Pasp};
    case FourCC("btrt"):
        return {Kind::Leaf, BoxType::Btrt};
    case FourCC("esds"):
        return {Kind::Leaf, BoxType::Esds};
    default:
        break;
    }
    if (current->type == BoxType::Stsd) {
        switch (NameToFourCC(handler)) {
        case FourCC("vide"):
            return {Kind::PrefixContainer, BoxType::VisualSampleEntry, 78};
        case FourCC("soun"):
            return {Kind::PrefixContainer, BoxType::AudioSampleEntry, 28};
        default:
            break;
        }
    }
    return {};
}

void Decoder::CloseFinishedBoxes() {
    while (current != root.get() && current->end_offset <= position) {
        current->state = BoxState::Complete;
        current = current->parent;
    }
}

void Decoder::Attach(std::unique_ptr<Box> box) {
    box->parent = current;
    if (!current->children.empty()) {
        current->children.back()->next = box.get();
    }
    current->children.push_back(std::move(box));
}

void Decoder::AddTerminator() {
    auto box = std::make_unique<Box>();
    box->state = BoxState::Complete;
    box->disk_offset = header_offset;
    box->end_offset = position;
    box->AddUnsigned("size", MemberType::U32, 0);
    box->AddBytes("type", MemberType::Bytes, reinterpret_cast<const u8*>(box->name.data()), 4);
    Attach(std::move(box));
    header_length = 0;
    CloseFinishedBoxes();
}

void Decoder::CompleteHeader(u32 header_bytes) {
    const u32 size32 = ReadBe32(header.data());
    std::array<char, 4> name;
    std::memcpy(name.data(), header.data() + 4, 4);
    const bool large = size32 == 1;
    const u64 box_size = large ? ReadBe64(header.data() + 8) : size32;
    header_length = 0;

    Classification classification = Classify(name);
    u64 end = box_size > std::numeric_limits<u64>::max() - header_offset
                  ? std::numeric_limits<u64>::max()
                  : header_offset + box_size;
    if (box_size < header_bytes || box_size - header_bytes > MaxPayloadSize) {
        classification = {};
    }
    if (classification.kind == Kind::Skip && box_size < header_bytes) {
        end = header_offset + (large ? header_bytes : box_size);
    }

    staged = std::make_unique<Box>();
    Box* box = staged.get();
    box->name = name;
    box->state = BoxState::Open;
    box->disk_offset = header_offset;
    box->end_offset = end;
    box->AddUnsigned("size", MemberType::U32, size32);
    if (large) {
        box->AddUnsigned("largesize", MemberType::U64, box_size);
    }
    box->AddBytes("type", MemberType::Bytes, header.data() + 4, 4);

    pending = box;
    pending_class = classification;
    if (large) {
        phase = Phase::DeferredActivate;
        return;
    }
    Activate(box, classification, header_bytes);
}

void Decoder::Activate(Box* box, const Classification& classification, u32 header_bytes) {
    pending = nullptr;
    phase = Phase::Header;
    switch (classification.kind) {
    case Kind::Skip:
        Attach(std::move(staged));
        next_disk_offset = box->end_offset;
        position = box->end_offset;
        CloseFinishedBoxes();
        return;
    case Kind::Container:
        box->type = classification.type;
        if (classification.type == BoxType::Trak) {
            handler = {};
        }
        Attach(std::move(staged));
        current = box;
        CloseFinishedBoxes();
        return;
    case Kind::PrefixContainer:
    case Kind::Leaf:
        box->type = classification.type;
        pending = box;
        pending_class = classification;
        payload_size = box->end_offset - box->disk_offset - header_bytes;
        if (classification.kind == Kind::PrefixContainer) {
            payload_size = std::min(payload_size, classification.prefix);
        }
        payload.clear();
        payload.reserve(std::min<u64>(payload_size, MaxReservedSize));
        phase = Phase::Payload;
        if (payload_size == 0) {
            FinishPayload();
        }
        return;
    }
}

void Decoder::FinishPayload() {
    Box* box = pending;
    ParseBox(*box, payload.data(), payload.size());
    pending = nullptr;
    payload.clear();
    phase = Phase::Header;
    if (pending_class.kind == Kind::Leaf) {
        box->state = BoxState::Complete;
        if (box->type == BoxType::Hdlr && current->type == BoxType::Mdia) {
            if (const Member* type = box->FindMember("handler_type")) {
                std::memcpy(handler.data(), type->data.data(), 4);
            }
        }
        Attach(std::move(staged));
    } else if (pending_class.type == BoxType::AudioSampleEntry) {
        Attach(std::move(staged));
        current = box;
    } else {
        pending = box;
        phase = Phase::DeferredAttach;
        return;
    }
    CloseFinishedBoxes();
}

s32 Decoder::Decode(const u8* data, u32 size, u64 offset) {
    next_disk_offset = 0;
    position = offset;
    u32 consumed = 0;

    if (phase == Phase::DeferredActivate) {
        Activate(pending, pending_class, 16);
        return static_cast<s32>(size);
    }

    if (phase == Phase::DeferredAttach) {
        Attach(std::move(staged));
        current = pending;
        pending = nullptr;
        phase = Phase::Header;
        CloseFinishedBoxes();
        return static_cast<s32>(size);
    }

    while (consumed < size) {
        if (phase == Phase::Payload) {
            const u64 take = std::min<u64>(size - consumed, payload_size - payload.size());
            payload.insert(payload.end(), data + consumed, data + consumed + take);
            consumed += static_cast<u32>(take);
            position += take;
            if (payload.size() == payload_size) {
                FinishPayload();
            }
            break;
        }
        if (header_length == 0) {
            header_offset = position;
        }
        header[header_length++] = data[consumed++];
        position++;
        if (header_length == 4 && ReadBe32(header.data()) == 0) {
            AddTerminator();
            break;
        }
        if ((header_length == 8 && ReadBe32(header.data()) != 1) || header_length == 16) {
            CompleteHeader(header_length);
            if (phase != Phase::Payload) {
                break;
            }
        }
    }
    return static_cast<s32>(size - consumed);
}

Box* Decoder::ResolvePath(std::string_view path) const {
    Box* box = root.get();
    if (path.starts_with('/')) {
        path.remove_prefix(1);
    }
    if (path.empty()) {
        return box;
    }
    while (true) {
        const size_t slash = path.find('/');
        std::string_view component = path.substr(0, slash);
        const size_t colon = component.find(':');
        std::string_view name = component.substr(0, colon);
        u32 index = 0;
        if (colon != std::string_view::npos) {
            for (const char c : component.substr(colon + 1)) {
                if (c < '0' || c > '9') {
                    break;
                }
                index = index * 10 + static_cast<u32>(c - '0');
            }
        }
        if (name.empty()) {
            return nullptr;
        }
        std::array<char, 4> wanted{};
        std::memcpy(wanted.data(), name.data(), std::min<size_t>(name.size(), 4));
        Box* match = nullptr;
        u32 seen = 0;
        for (const auto& child : box->children) {
            if (child->name == wanted && seen++ == index) {
                match = child.get();
                break;
            }
        }
        if (!match) {
            return nullptr;
        }
        box = match;
        if (slash == std::string_view::npos) {
            return box;
        }
        path.remove_prefix(slash + 1);
    }
}

s32 Decoder::QueryCount(std::string_view arguments) {
    query_data = &count_slot;
    count_slot = 0;
    const size_t space = arguments.find(' ');
    if (space == std::string_view::npos) {
        return 0;
    }
    const std::string_view name = arguments.substr(space + 1);
    if (name.find(' ') != std::string_view::npos) {
        return 0;
    }
    const Box* parent = ResolvePath(arguments.substr(0, space));
    if (!parent) {
        return 1;
    }
    std::array<char, 4> wanted{};
    std::memcpy(wanted.data(), name.data(), std::min<size_t>(name.size(), 4));
    for (const auto& child : parent->children) {
        if (child->name == wanted) {
            count_slot++;
        }
    }
    return 1;
}

s32 Decoder::Query(std::string_view query) {
    constexpr std::string_view box_command = "GetBox path ";
    constexpr std::string_view count_command = "GetCount ";
    if (query.starts_with(box_command)) {
        Box* box = ResolvePath(query.substr(box_command.size()));
        query_data = box;
        return box ? 1 : 0;
    }
    if (query.starts_with(count_command)) {
        return QueryCount(query.substr(count_command.size()));
    }
    return 0;
}

} // namespace Libraries::Beisobmf
