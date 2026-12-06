// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/libraries/beisobmf/beisobmf.h"
#include "core/libraries/beisobmf/isobmf_decoder.h"
#include "core/libraries/libs.h"

namespace Libraries::Beisobmf {

void PS4_SYSV_ABI isobmf_memmanager_set(void*, void*, void*) {
    LOG_TRACE(Lib_Beisobmf, "called");
}

Decoder* PS4_SYSV_ABI isobmf_decoder_create() {
    LOG_TRACE(Lib_Beisobmf, "called");
    return new Decoder();
}

void PS4_SYSV_ABI isobmf_decoder_destroy(Decoder* decoder) {
    LOG_TRACE(Lib_Beisobmf, "called");
    delete decoder;
}

void PS4_SYSV_ABI isobmf_decoder_clear(Decoder* decoder) {
    LOG_TRACE(Lib_Beisobmf, "called");
    if (decoder) {
        decoder->Clear();
    }
}

s32 PS4_SYSV_ABI isobmf_decoder_decode(Decoder* decoder, const u8* data, u32 size, u64 offset) {
    LOG_TRACE(Lib_Beisobmf, "called size = {} offset = {:#x}", size, offset);
    if (!decoder || !data) {
        return 0;
    }
    return decoder->Decode(data, size, offset);
}

u64 PS4_SYSV_ABI isobmf_decoder_next_disk_offset(Decoder* decoder) {
    LOG_TRACE(Lib_Beisobmf, "called");
    if (!decoder) {
        return ~0ULL;
    }
    return decoder->NextDiskOffset();
}

s32 PS4_SYSV_ABI isobmf_decoder_query(Decoder* decoder, const char* query) {
    LOG_TRACE(Lib_Beisobmf, "called query = {}", query ? query : "(null)");
    if (!decoder || !query) {
        return 0;
    }
    return decoder->Query(query);
}

s32 PS4_SYSV_ABI isobmf_decoder_getquerydata(Decoder* decoder, void** data) {
    LOG_TRACE(Lib_Beisobmf, "called");
    if (!decoder || !data) {
        return 0;
    }
    *data = decoder->QueryData();
    return 1;
}

Box* PS4_SYSV_ABI isobmf_decoder_get_decoder_tree(Decoder* decoder) {
    LOG_TRACE(Lib_Beisobmf, "called");
    return decoder ? decoder->Tree() : nullptr;
}

void* PS4_SYSV_ABI isobmf_box_getmember_ptr(Box* box, const char* name) {
    LOG_TRACE(Lib_Beisobmf, "called name = {}", name ? name : "(null)");
    if (!box || !name) {
        return nullptr;
    }
    Member* member = box->FindMember(name);
    return member && !member->data.empty() ? member->data.data() : nullptr;
}

s32 PS4_SYSV_ABI isobmf_box_getmember_type(Box* box, const char* name) {
    LOG_TRACE(Lib_Beisobmf, "called name = {}", name ? name : "(null)");
    if (!box || !name) {
        return 0;
    }
    Member* member = box->FindMember(name);
    return member ? static_cast<s32>(member->type) : 0;
}

s32 PS4_SYSV_ABI isobmf_box_getmember_length(Box* box, const char* name) {
    LOG_TRACE(Lib_Beisobmf, "called name = {}", name ? name : "(null)");
    if (!box || !name) {
        return 0;
    }
    Member* member = box->FindMember(name);
    return member ? static_cast<s32>(member->data.size()) : 0;
}

u32 PS4_SYSV_ABI isobmf_box_getflags32b(Box* box) {
    LOG_TRACE(Lib_Beisobmf, "called");
    if (!box) {
        return 0;
    }
    Member* member = box->FindMember("flags");
    if (!member || member->data.size() != 3) {
        return 0;
    }
    return static_cast<u32>(member->data[0]) | (static_cast<u32>(member->data[1]) << 8) |
           (static_cast<u32>(member->data[2]) << 16);
}

s32 PS4_SYSV_ABI isobmf_box_gettype(Box* box) {
    LOG_TRACE(Lib_Beisobmf, "called");
    return box ? static_cast<s32>(box->type) : 0;
}

s32 PS4_SYSV_ABI isobmf_box_getstate(Box* box) {
    LOG_TRACE(Lib_Beisobmf, "called");
    return box ? static_cast<s32>(box->state) : 0;
}

u64 PS4_SYSV_ABI isobmf_box_getdiskoffset(Box* box) {
    LOG_TRACE(Lib_Beisobmf, "called");
    return box ? box->disk_offset : 0;
}

Box* PS4_SYSV_ABI isobmf_box_getchildbox(Box* box) {
    LOG_TRACE(Lib_Beisobmf, "called");
    return box ? box->FirstChild() : nullptr;
}

Box* PS4_SYSV_ABI isobmf_box_getnextbox(Box* box) {
    LOG_TRACE(Lib_Beisobmf, "called");
    return box ? box->next : nullptr;
}

void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("NlTtYet81fQ", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_memmanager_set);
    LIB_FUNCTION("i6cUWwgcRl4", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_decoder_create);
    LIB_FUNCTION("xfrFfxRfm0c", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_decoder_destroy);
    LIB_FUNCTION("UBEiRuWypeA", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_decoder_clear);
    LIB_FUNCTION("TwlpNb2TjhM", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_decoder_decode);
    LIB_FUNCTION("2WQSpbbBBUU", "libSceBeisobmf", 1, "libSceBeisobmf",
                 isobmf_decoder_next_disk_offset);
    LIB_FUNCTION("Qj2wX5hFDq8", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_decoder_query);
    LIB_FUNCTION("JKJK4IdI5DE", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_decoder_getquerydata);
    LIB_FUNCTION("uzXBOD-IILs", "libSceBeisobmf", 1, "libSceBeisobmf",
                 isobmf_decoder_get_decoder_tree);
    LIB_FUNCTION("bi7s+MGJqII", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getmember_ptr);
    LIB_FUNCTION("b9pVidwn2zU", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getmember_type);
    LIB_FUNCTION("mLOiEi-xKxY", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getmember_length);
    LIB_FUNCTION("uj8oGGu4uow", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getflags32b);
    LIB_FUNCTION("F0ZOyF38ynA", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_gettype);
    LIB_FUNCTION("3XaFUrB8Bns", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getstate);
    LIB_FUNCTION("lJxTpIpgTtg", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getdiskoffset);
    LIB_FUNCTION("0d9dtBvFgxg", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getchildbox);
    LIB_FUNCTION("Q4PE3rWPS6Y", "libSceBeisobmf", 1, "libSceBeisobmf", isobmf_box_getnextbox);
}

} // namespace Libraries::Beisobmf
