// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string_view>

#include "common/logging/log.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_web_api2/np_web_api2_push_event.h"

namespace Libraries::Np::NpWebApi2 {

s64 g_current_push_event_push_context_id{};

s32 PushEventFilter::Initialize(PushEventHandle* handle,
                                const OrbisNpWebApi2PushEventFilterParameter* filter_param,
                                u64 filter_param_num) {
    if (handle->IsDeleted()) {
        LOG_ERROR(Lib_NpWebApi2, "handle {:#x} is invalid", handle->GetId());
        return ORBIS_NP_WEBAPI2_ERROR_HANDLE_NOT_FOUND;
    }
    if (handle->IsTimedout()) {
        LOG_ERROR(Lib_NpWebApi2, "handle {:#x} has timed out", handle->GetId());
        return ORBIS_NP_WEBAPI2_ERROR_TIMEOUT;
    }
    if (handle->IsAborted()) {
        LOG_ERROR(Lib_NpWebApi2, "handle {:#x} was aborted", handle->GetId());
        return ORBIS_NP_WEBAPI2_ERROR_ABORTED;
    }

    for (u64 i = 0; i < filter_param_num; i++) {
        OrbisNpWebApi2PushEventFilterParameter new_param = filter_param[i];
        if (new_param.extd_data_key != nullptr && new_param.extd_data_key_num != 0) {
            auto& data_keys = this->data_key_copy_storage.emplace_back(
                new_param.extd_data_key, new_param.extd_data_key + new_param.extd_data_key_num);
            new_param.extd_data_key = data_keys.data();
        } else {
            new_param.extd_data_key = nullptr;
            new_param.extd_data_key_num = 0;
        }
        this->filter_params.emplace_back(new_param);
    }

    return ORBIS_OK;
}

const OrbisNpWebApi2PushEventFilterParameter* PushEventFilter::GetMatchingParameter(
    const std::string& service_name, const std::string& data_type) {
    if (!service_name.empty() && service_name != this->np_service_name) {
        return nullptr;
    }
    const auto param_type = [](const OrbisNpWebApi2PushEventFilterParameter& param) {
        return std::string_view(param.data_type.val,
                                strnlen(param.data_type.val, sizeof(param.data_type.val)));
    };
    const auto normalize = [](std::string_view type) {
        std::string out;
        out.reserve(type.size());
        for (const char c : type) {
            if (std::isalnum(static_cast<unsigned char>(c))) {
                out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            }
        }
        return out;
    };
    const bool has_candidates = data_type.find('|') != std::string::npos;
    std::vector<std::string_view> candidates;
    size_t start = 0;
    while (start <= data_type.size()) {
        const size_t end = data_type.find('|', start);
        const size_t len = (end == std::string::npos ? data_type.size() : end) - start;
        if (len > 0) {
            candidates.emplace_back(data_type.data() + start, len);
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
    for (const std::string_view candidate : candidates) {
        for (const auto& param : this->filter_params) {
            if (candidate == param_type(param)) {
                return &param;
            }
        }
    }
    if (!has_candidates) {
        return nullptr;
    }
    for (const std::string_view candidate : candidates) {
        const std::string wanted = normalize(candidate);
        if (wanted.empty()) {
            continue;
        }
        for (const auto& param : this->filter_params) {
            const std::string registered = normalize(param_type(param));
            if (registered.size() >= wanted.size() &&
                registered.compare(registered.size() - wanted.size(), wanted.size(), wanted) == 0) {
                return &param;
            }
        }
    }
    return nullptr;
}

void PushEventPushContext::Initialize() {
    // Titles serialize id.uuid into JSON requests, so it must be a printable UUID while keeping
    // the leading 8 bytes unique as map keys.
    static std::mutex id_mutex;
    static std::mt19937_64 rng{std::random_device{}()};
    u64 counter{};
    u64 random_a{};
    u64 random_b{};
    {
        std::scoped_lock lk{id_mutex};
        ++g_current_push_event_push_context_id;
        if (g_current_push_event_push_context_id < 0 ||
            g_current_push_event_push_context_id > 0xffffffffll) {
            g_current_push_event_push_context_id = 1;
        }
        counter = static_cast<u64>(g_current_push_event_push_context_id);
        random_a = rng();
        random_b = rng();
    }

    char uuid[37]{};
    std::snprintf(uuid, sizeof(uuid), "%08x-%04x-4%03x-%x%03x-%012llx", static_cast<u32>(counter),
                  static_cast<u32>(random_a & 0xffff), static_cast<u32>((random_a >> 16) & 0xfff),
                  static_cast<u32>(8 + ((random_a >> 28) & 3)),
                  static_cast<u32>((random_a >> 32) & 0xfff),
                  static_cast<unsigned long long>(random_b & 0xffffffffffffull));
    std::memset(&this->id, 0, sizeof(this->id));
    std::memcpy(this->id.uuid, uuid, 36);
}

}; // namespace Libraries::Np::NpWebApi2