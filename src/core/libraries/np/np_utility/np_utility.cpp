// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_utility/np_utility.h"
#include "core/libraries/np/np_utility/np_utility_ctx.h"

namespace Libraries::Np::NpUtility {

std::mutex g_lookup_mutex;
std::map<OrbisNpLookupTitleCtxId, LookupTitleCtx> g_lookup_title_ctxs;
std::map<OrbisNpLookupRequestId, std::shared_ptr<LookupRequestCtx>> g_lookup_requests;
OrbisNpLookupTitleCtxId g_lookup_next_ctx_id = 1;
OrbisNpLookupRequestId g_lookup_next_req_id = 1;

std::mutex g_word_filter_mutex;
std::map<OrbisNpWordFilterTitleCtxId, WordFilterTitleCtx> g_word_filter_title_ctxs;
std::map<OrbisNpWordFilterRequestId, std::shared_ptr<WordFilterRequestCtx>> g_word_filter_requests;
OrbisNpWordFilterTitleCtxId g_word_filter_next_ctx_id =
    ORBIS_NP_WORD_FILTER_TITLE_CTX_ID_OFFSET + 1;
OrbisNpWordFilterRequestId g_word_filter_next_req_id = ORBIS_NP_WORD_FILTER_REQUEST_ID_OFFSET + 1;

std::string_view OnlineIdView(const OrbisNpOnlineId& id) {
    return std::string_view(id.data, strnlen(id.data, ORBIS_NP_ONLINEID_MAX_LENGTH));
}

//***********************************
// NpLookup: title context management
//***********************************
s32 PS4_SYSV_ABI sceNpLookupCreateTitleCtx(const OrbisNpId* selfNpId) {
    if (selfNpId == nullptr) {
        LOG_ERROR(Lib_NpUtility, "selfNpId is null");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    std::lock_guard lock(g_lookup_mutex);
    if (static_cast<s32>(g_lookup_title_ctxs.size()) >= ORBIS_NP_LOOKUP_MAX_CTX_NUM) {
        LOG_ERROR(Lib_NpUtility, "too many title contexts ({})", g_lookup_title_ctxs.size());
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const s32 userId =
        Libraries::Np::NpHandler::GetInstance().GetUserIdByOnlineId(selfNpId->handle);
    const OrbisNpLookupTitleCtxId id = g_lookup_next_ctx_id++;
    g_lookup_title_ctxs[id] = LookupTitleCtx{.userId = userId, .selfNpId = *selfNpId};
    LOG_INFO(Lib_NpUtility, "id={} userId={} onlineId='{}'", id, userId,
             OnlineIdView(selfNpId->handle));
    return id;
}

s32 PS4_SYSV_ABI sceNpLookupCreateTitleCtxA(UserService::OrbisUserServiceUserId userId) {
    std::lock_guard lock(g_lookup_mutex);
    if (static_cast<s32>(g_lookup_title_ctxs.size()) >= ORBIS_NP_LOOKUP_MAX_CTX_NUM) {
        LOG_ERROR(Lib_NpUtility, "too many title contexts ({})", g_lookup_title_ctxs.size());
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const OrbisNpId selfNpId = Libraries::Np::NpHandler::GetInstance().GetNpId(userId);
    const OrbisNpLookupTitleCtxId id = g_lookup_next_ctx_id++;
    g_lookup_title_ctxs[id] = LookupTitleCtx{.userId = userId, .selfNpId = selfNpId};
    LOG_INFO(Lib_NpUtility, "id={} userId={}", id, userId);
    return id;
}

s32 PS4_SYSV_ABI sceNpLookupDeleteTitleCtx(OrbisNpLookupTitleCtxId titleCtxId) {
    std::lock_guard lock(g_lookup_mutex);
    if (!g_lookup_title_ctxs.contains(titleCtxId)) {
        LOG_ERROR(Lib_NpUtility, "Invalid titleCtxId {}", titleCtxId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    for (auto it = g_lookup_requests.begin(); it != g_lookup_requests.end();) {
        if (it->second->titleCtxId == titleCtxId) {
            it->second->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
            it = g_lookup_requests.erase(it);
        } else {
            ++it;
        }
    }
    g_lookup_title_ctxs.erase(titleCtxId);
    LOG_INFO(Lib_NpUtility, "id={}", titleCtxId);
    return ORBIS_OK;
}

//***********************************
// NpLookup: request management
//***********************************
static s32 CreateLookupRequest(OrbisNpLookupTitleCtxId titleCtxId, bool isAsync) {
    std::lock_guard lock(g_lookup_mutex);
    auto ctx_it = g_lookup_title_ctxs.find(titleCtxId);
    if (ctx_it == g_lookup_title_ctxs.end()) {
        LOG_ERROR(Lib_NpUtility, "Invalid titleCtxId {}", titleCtxId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    if (static_cast<s32>(g_lookup_requests.size()) >= ORBIS_NP_LOOKUP_MAX_REQUEST_NUM) {
        LOG_ERROR(Lib_NpUtility, "too many requests ({})", g_lookup_requests.size());
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const OrbisNpLookupRequestId id = g_lookup_next_req_id++;
    auto req = std::make_shared<LookupRequestCtx>();
    req->titleCtxId = titleCtxId;
    req->isAsync = isAsync;
    req->timeouts = ctx_it->second.timeouts;
    g_lookup_requests[id] = std::move(req);
    LOG_INFO(Lib_NpUtility, "id={} titleCtxId={} async={}", id, titleCtxId, isAsync);
    return id;
}

s32 PS4_SYSV_ABI sceNpLookupCreateRequest(OrbisNpLookupTitleCtxId titleCtxId) {
    return CreateLookupRequest(titleCtxId, /*isAsync=*/false);
}

s32 PS4_SYSV_ABI sceNpLookupCreateAsyncRequest(
    OrbisNpLookupTitleCtxId titleCtxId, const OrbisNpLookupCreateAsyncRequestParameter* param) {
    return CreateLookupRequest(titleCtxId, /*isAsync=*/true);
}

s32 PS4_SYSV_ABI sceNpLookupDeleteRequest(OrbisNpLookupRequestId reqId) {
    std::lock_guard lock(g_lookup_mutex);
    auto it = g_lookup_requests.find(reqId);
    if (it == g_lookup_requests.end()) {
        LOG_ERROR(Lib_NpUtility, "Invalid reqId {}", reqId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    {
        std::lock_guard rlock(it->second->mutex);
        it->second->aborted = true;
    }
    it->second->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
    g_lookup_requests.erase(it);
    LOG_INFO(Lib_NpUtility, "reqId={}", reqId);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupAbortRequest(OrbisNpLookupRequestId reqId) {
    std::shared_ptr<LookupRequestCtx> req;
    {
        std::lock_guard lock(g_lookup_mutex);
        auto it = g_lookup_requests.find(reqId);
        if (it == g_lookup_requests.end()) {
            LOG_ERROR(Lib_NpUtility, "Invalid reqId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        req = it->second;
    }
    {
        std::lock_guard rlock(req->mutex);
        req->aborted = true;
    }
    req->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
    LOG_INFO(Lib_NpUtility, "reqId={}", reqId);
    return ORBIS_OK;
}

//***********************************
// NpLookup: search + async completion
//***********************************
s32 PS4_SYSV_ABI sceNpLookupNpId(OrbisNpLookupRequestId reqId, const OrbisNpOnlineId* onlineId,
                                 OrbisNpId* npId, void* option) {
    LOG_INFO(Lib_NpUtility, "reqId={} onlineId='{}' npId={} option={}", reqId,
             onlineId != nullptr ? OnlineIdView(*onlineId) : std::string_view("(null)"),
             static_cast<const void*>(npId), static_cast<const void*>(option));
    if (option != nullptr) {
        LOG_ERROR(Lib_NpUtility, "option is not supported (option={})", option);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (onlineId == nullptr || npId == nullptr) {
        LOG_ERROR(Lib_NpUtility, "onlineId or npId is null");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }

    std::shared_ptr<LookupRequestCtx> req;
    s32 searching_user_id = -1;
    {
        std::lock_guard lock(g_lookup_mutex);
        auto it = g_lookup_requests.find(reqId);
        if (it == g_lookup_requests.end()) {
            LOG_ERROR(Lib_NpUtility, "invalid reqId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        req = it->second;
        if (auto ctx_it = g_lookup_title_ctxs.find(req->titleCtxId);
            ctx_it != g_lookup_title_ctxs.end()) {
            searching_user_id = ctx_it->second.userId;
        }
    }
    {
        std::lock_guard rlock(req->mutex);
        if (req->aborted) {
            LOG_ERROR(Lib_NpUtility, "reqId {} was aborted", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_ABORTED;
        }
        if (req->used) {
            LOG_ERROR(Lib_NpUtility, "reqId {} was already used", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_TYPE;
        }
        req->used = true;
    }

    // Global online ID to account ID resolution
    const std::string targetOnlineId(OnlineIdView(*onlineId));
    Libraries::Np::NpHandler::GetInstance().ResolveOnlineId(
        searching_user_id, targetOnlineId,
        [req, npId](s32 result, u64 /*accountId*/, const std::string& canonicalOnlineId) {
            if (result == ORBIS_OK && npId != nullptr) {
                SetNpId(*npId, canonicalOnlineId);
            }
            req->SetResult(result);
        });

    if (!req->isAsync) {
        return req->Wait();
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupPollAsync(OrbisNpLookupRequestId reqId, s32* result) {
    std::shared_ptr<LookupRequestCtx> req;
    {
        std::lock_guard lock(g_lookup_mutex);
        auto it = g_lookup_requests.find(reqId);
        if (it == g_lookup_requests.end()) {
            LOG_ERROR(Lib_NpUtility, "Invalid reqId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        req = it->second;
    }
    std::lock_guard rlock(req->mutex);
    if (!req->result.has_value()) {
        return ORBIS_NP_LOOKUP_POLL_ASYNC_RET_RUNNING;
    }
    if (result != nullptr) {
        *result = *req->result;
    }
    LOG_INFO(Lib_NpUtility, "reqId={} completed (result={:#x})", reqId,
             static_cast<u32>(*req->result));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupSetTimeout(s32 id, s32 resolveRetry, u32 resolveTimeout,
                                       u32 connTimeout, u32 sendTimeout, u32 recvTimeout) {
    LOG_INFO(Lib_NpUtility,
             "id={} resolveRetry={} resolveTimeout={} connTimeout={} "
             "sendTimeout={} recvTimeout={}",
             id, resolveRetry, resolveTimeout, connTimeout, sendTimeout, recvTimeout);

    if (resolveRetry < 0) {
        LOG_ERROR(Lib_NpUtility, "resolveRetry < 0");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (resolveTimeout != ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT && resolveTimeout < 1'000'000) {
        LOG_ERROR(Lib_NpUtility, "resolveTimeout < 1'000'000");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (connTimeout != ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT && connTimeout < 10'000'000) {
        LOG_ERROR(Lib_NpUtility, "connTimeout < 10'000'000");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (sendTimeout != ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT && sendTimeout < 10'000'000) {
        LOG_ERROR(Lib_NpUtility, "sendTimeout < 10'000'000");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (recvTimeout != ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT && recvTimeout < 10'000'000) {
        LOG_ERROR(Lib_NpUtility, "recvTimeout < 10'000'000");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (resolveRetry == 0 && resolveTimeout == ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT &&
        connTimeout == ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT &&
        sendTimeout == ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT &&
        recvTimeout == ORBIS_NP_LOOKUP_TIMEOUT_NO_EFFECT) {
        LOG_ERROR(Lib_NpUtility, "all timeouts are no effect");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    const LookupTimeouts timeouts{
        .resolveRetry = resolveRetry,
        .resolveTimeout = resolveTimeout,
        .connTimeout = connTimeout,
        .sendTimeout = sendTimeout,
        .recvTimeout = recvTimeout,
    };

    std::lock_guard lock(g_lookup_mutex);
    if (auto ctx_it = g_lookup_title_ctxs.find(id); ctx_it != g_lookup_title_ctxs.end()) {
        ctx_it->second.timeouts = timeouts;
        return ORBIS_OK;
    }
    if (auto req_it = g_lookup_requests.find(id); req_it != g_lookup_requests.end()) {
        std::lock_guard rlock(req_it->second->mutex);
        req_it->second->timeouts = timeouts;
        return ORBIS_OK;
    }
    LOG_ERROR(Lib_NpUtility, "invalid id {}", id);
    return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceNpLookupWaitAsync(OrbisNpLookupRequestId reqId, s32* result) {
    std::shared_ptr<LookupRequestCtx> req;
    {
        std::lock_guard lock(g_lookup_mutex);
        auto it = g_lookup_requests.find(reqId);
        if (it == g_lookup_requests.end()) {
            LOG_ERROR(Lib_NpUtility, "Invalid reqId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        req = it->second;
    }
    const s32 r = req->Wait();
    if (result != nullptr) {
        *result = r;
    }
    LOG_INFO(Lib_NpUtility, "reqId={} completed (result={:#x})", reqId, static_cast<u32>(r));
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckAvailability() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckAvailabilityA() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckAvailabilityAll() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckAvailabilityAllA() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckServiceAvailability() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckServiceAvailabilityA() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckServiceAvailabilityAll() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCheckServiceAvailabilityAllA() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntDestroyRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntFinalize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppInfoIntInitialize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntDestroyRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntFinalize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntGetCompatibleTitleIdList() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntGetCompatibleTitleIdNum() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLink2IntInitialize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntDestroyRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntFinalize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntGetCompatibleTitleIdList() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntGetCompatibleTitleIdNum() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpAppLaunchLinkIntInitialize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestAbort() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestDownloadOnlyInitStart() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestGetStatus() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestInitStart() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestInitStartDownload() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestInitStartUpload() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestShutdown() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestShutdownWithDetailedInfo() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpBandwidthTestUploadOnlyInitStart() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetCensorComment() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetConvertJidToNpId() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetConvertNpIdToJid() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetCreateTitleCtx() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetDeleteRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetDeleteTitleCtx() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetInit() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetInitWithFunctionPointer() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetInitWithMemoryPool() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetIsInit() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetNpId() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetSanitizeComment() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetSetTimeout() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpLookupNetTerm() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntDestroyRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntFinalize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntGetServiceAvailability() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntGetServiceAvailabilityA() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntInitialize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceChecker2IntIsSetServiceType() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntDestroyRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntFinalize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntGetAvailability() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntGetAvailabilityList() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntInitialize() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpServiceCheckerIntIsCached() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTitleMetadataIntAbortRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTitleMetadataIntCreateRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTitleMetadataIntDeleteRequest() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTitleMetadataIntGetInfo() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTitleMetadataIntGetNpTitleId() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpUtilityInit() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpUtilityTerm() {
    LOG_ERROR(Lib_NpUtility, "(STUBBED) called");
    return ORBIS_OK;
}

// The below are effectively stubbed as they don't have a true implementation yet.
// Word filtering is a NP Community server provided service.
// We would eventually want to replace the below with proper handling via a shadnet command.
// The library sends requests to check input against a stored XML list of censored words.

static std::shared_ptr<WordFilterRequestCtx> GetWordFilterRequest(
    OrbisNpWordFilterRequestId reqId) {
    std::lock_guard lock(g_word_filter_mutex);
    const auto it = g_word_filter_requests.find(reqId);
    return it != g_word_filter_requests.end() ? it->second : nullptr;
}

static s32 StartWordFilterRequest(const std::shared_ptr<WordFilterRequestCtx>& req) {
    std::lock_guard lock(req->mutex);
    if (req->aborted) {
        return ORBIS_NP_COMMUNITY_ERROR_ABORTED;
    }
    if (req->used) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_TYPE;
    }
    req->used = true;
    return ORBIS_OK;
}

static s32 CompleteWordFilterRequest(const std::shared_ptr<WordFilterRequestCtx>& req, s32 result) {
    req->SetResult(result);
    return req->isAsync ? ORBIS_OK : result;
}

s32 PS4_SYSV_ABI sceNpWordFilterAbortRequest(OrbisNpWordFilterRequestId reqId) {
    const auto req = GetWordFilterRequest(reqId);
    if (!req) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    {
        std::lock_guard lock(req->mutex);
        req->aborted = true;
    }
    req->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWordFilterCensorComment(OrbisNpWordFilterRequestId reqId, const char* comment,
                                              void* option) {
    // Requests and reports result of censorship
    if (comment == nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option != nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const size_t length = strnlen(comment, ORBIS_NP_WORD_FILTER_COMMENT_MAX_LENGTH + 1);
    if (length > ORBIS_NP_WORD_FILTER_COMMENT_MAX_LENGTH) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const auto req = GetWordFilterRequest(reqId);
    if (!req) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    const s32 result = StartWordFilterRequest(req);
    if (result < 0) {
        return result;
    }
    LOG_INFO(Lib_NpUtility, "reqId={} len={}", reqId, length);
    // Insert shadnet request
    // ORBIS_NP_COMMUNITY_SERVER_ERROR_CENSORED would imply rejection
    // Rejection would possibly lead to sanitize call depending on the title.
    return CompleteWordFilterRequest(req, ORBIS_OK);
}

static s32 CreateWordFilterRequest(OrbisNpWordFilterTitleCtxId titleCtxId, bool isAsync) {
    std::lock_guard lock(g_word_filter_mutex);
    const auto ctx_it = g_word_filter_title_ctxs.find(titleCtxId);
    if (ctx_it == g_word_filter_title_ctxs.end()) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    if (static_cast<s32>(g_word_filter_requests.size()) >= ORBIS_NP_WORD_FILTER_MAX_REQUEST_NUM) {
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const OrbisNpWordFilterRequestId id = g_word_filter_next_req_id++;
    auto req = std::make_shared<WordFilterRequestCtx>();
    req->titleCtxId = titleCtxId;
    req->isAsync = isAsync;
    req->timeouts = ctx_it->second.timeouts;
    g_word_filter_requests.emplace(id, std::move(req));
    LOG_INFO(Lib_NpUtility, "id={} titleCtxId={} async={}", id, titleCtxId, isAsync);
    return id;
}

s32 PS4_SYSV_ABI
sceNpWordFilterCreateAsyncRequest(OrbisNpWordFilterTitleCtxId titleCtxId,
                                  const OrbisNpWordFilterCreateAsyncRequestParameter* param) {
    if (param == nullptr || param->size != sizeof(OrbisNpWordFilterCreateAsyncRequestParameter)) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    return CreateWordFilterRequest(titleCtxId, true);
}

s32 PS4_SYSV_ABI sceNpWordFilterCreateRequest(OrbisNpWordFilterTitleCtxId titleCtxId) {
    return CreateWordFilterRequest(titleCtxId, false);
}

static s32 CreateWordFilterTitleCtx(s32 userId, const OrbisNpId& selfNpId) {
    std::lock_guard lock(g_word_filter_mutex);
    if (static_cast<s32>(g_word_filter_title_ctxs.size()) >= ORBIS_NP_WORD_FILTER_MAX_CTX_NUM) {
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const OrbisNpWordFilterTitleCtxId id = g_word_filter_next_ctx_id++;
    g_word_filter_title_ctxs.emplace(id,
                                     WordFilterTitleCtx{.userId = userId, .selfNpId = selfNpId});
    LOG_INFO(Lib_NpUtility, "id={} userId={} onlineId='{}'", id, userId,
             OnlineIdView(selfNpId.handle));
    return id;
}

s32 PS4_SYSV_ABI sceNpWordFilterCreateTitleCtx(const OrbisNpId* selfNpId) {
    if (selfNpId == nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    const s32 userId = NpHandler::GetInstance().GetUserIdByOnlineId(selfNpId->handle);
    return CreateWordFilterTitleCtx(userId, *selfNpId);
}

s32 PS4_SYSV_ABI sceNpWordFilterCreateTitleCtxA(UserService::OrbisUserServiceUserId userId) {
    return CreateWordFilterTitleCtx(userId, NpHandler::GetInstance().GetNpId(userId));
}

s32 PS4_SYSV_ABI sceNpWordFilterDeleteRequest(OrbisNpWordFilterRequestId reqId) {
    std::shared_ptr<WordFilterRequestCtx> req;
    {
        std::lock_guard lock(g_word_filter_mutex);
        const auto it = g_word_filter_requests.find(reqId);
        if (it == g_word_filter_requests.end()) {
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        req = it->second;
        g_word_filter_requests.erase(it);
    }
    {
        std::lock_guard lock(req->mutex);
        req->aborted = true;
    }
    req->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWordFilterDeleteTitleCtx(OrbisNpWordFilterTitleCtxId titleCtxId) {
    std::lock_guard lock(g_word_filter_mutex);
    if (!g_word_filter_title_ctxs.contains(titleCtxId)) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    for (auto it = g_word_filter_requests.begin(); it != g_word_filter_requests.end();) {
        if (it->second->titleCtxId == titleCtxId) {
            {
                std::lock_guard req_lock(it->second->mutex);
                it->second->aborted = true;
            }
            it->second->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
            it = g_word_filter_requests.erase(it);
        } else {
            ++it;
        }
    }
    g_word_filter_title_ctxs.erase(titleCtxId);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpWordFilterPollAsync(OrbisNpWordFilterRequestId reqId, s32* result) {
    if (result == nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const auto req = GetWordFilterRequest(reqId);
    if (!req || !req->isAsync) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    std::lock_guard lock(req->mutex);
    if (!req->result.has_value()) {
        return ORBIS_NP_WORD_FILTER_POLL_ASYNC_RET_RUNNING;
    }
    *result = *req->result;
    return ORBIS_NP_WORD_FILTER_POLL_ASYNC_RET_FINISHED;
}

s32 PS4_SYSV_ABI sceNpWordFilterSanitizeComment(OrbisNpWordFilterRequestId reqId,
                                                const char* comment, char* sanitizedComment,
                                                void* option) {
    // Replace nono word with non-nono word
    if (comment == nullptr || sanitizedComment == nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option != nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const size_t length = strnlen(comment, ORBIS_NP_WORD_FILTER_COMMENT_MAX_LENGTH + 1);
    if (length > ORBIS_NP_WORD_FILTER_COMMENT_MAX_LENGTH) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const auto req = GetWordFilterRequest(reqId);
    if (!req) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    const s32 result = StartWordFilterRequest(req);
    if (result < 0) {
        return result;
    }
    // Insert shadnet request for word replacement, store as sanitizedComment
    // Copy it over and process completion or failure.
    // Invalid response would return ORBIS_NP_COMMUNITY_ERROR_BAD_RESPONSE
    std::memcpy(sanitizedComment, comment, length + 1);
    LOG_INFO(Lib_NpUtility, "reqId={} len={}", reqId, length);
    return CompleteWordFilterRequest(req, ORBIS_OK);
}

s32 PS4_SYSV_ABI sceNpWordFilterSetTimeout(s32 id, s32 resolveRetry, u32 resolveTimeout,
                                           u32 connTimeout, u32 sendTimeout, u32 recvTimeout) {
    if (resolveRetry < 0 || (resolveTimeout != 0 && resolveTimeout < 1'000'000) ||
        (connTimeout != 0 && connTimeout < 10'000'000) ||
        (sendTimeout != 0 && sendTimeout < 10'000'000) ||
        (recvTimeout != 0 && recvTimeout < 10'000'000) ||
        (resolveRetry == 0 && resolveTimeout == 0 && connTimeout == 0 && sendTimeout == 0 &&
         recvTimeout == 0)) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const LookupTimeouts timeouts{
        .resolveRetry = resolveRetry,
        .resolveTimeout = resolveTimeout,
        .connTimeout = connTimeout,
        .sendTimeout = sendTimeout,
        .recvTimeout = recvTimeout,
    };
    std::lock_guard lock(g_word_filter_mutex);
    if (auto ctx_it = g_word_filter_title_ctxs.find(id); ctx_it != g_word_filter_title_ctxs.end()) {
        ctx_it->second.timeouts = timeouts;
        return ORBIS_OK;
    }
    if (auto req_it = g_word_filter_requests.find(id); req_it != g_word_filter_requests.end()) {
        std::lock_guard req_lock(req_it->second->mutex);
        req_it->second->timeouts = timeouts;
        return ORBIS_OK;
    }
    return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceNpWordFilterWaitAsync(OrbisNpWordFilterRequestId reqId, s32* result) {
    if (result == nullptr) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const auto req = GetWordFilterRequest(reqId);
    if (!req || !req->isAsync) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    *result = req->Wait();
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceNpUtility", 1, "libSceNpUtility");
    lib.Export<&sceNpAppInfoIntAbortRequest>("Y797Sw9-jqY");
    lib.Export<&sceNpAppInfoIntCheckAvailability>("UUhI+IUMrcE");
    lib.Export<&sceNpAppInfoIntCheckAvailabilityA>("ASonnwltwEk");
    lib.Export<&sceNpAppInfoIntCheckAvailabilityAll>("jXx0+2Wd1q8");
    lib.Export<&sceNpAppInfoIntCheckAvailabilityAllA>("f1OwQ7jdqn0");
    lib.Export<&sceNpAppInfoIntCheckServiceAvailability>("1mfDBl40Dms");
    lib.Export<&sceNpAppInfoIntCheckServiceAvailabilityA>("XAmDowAQhFs");
    lib.Export<&sceNpAppInfoIntCheckServiceAvailabilityAll>("BaihFa8LBw0");
    lib.Export<&sceNpAppInfoIntCheckServiceAvailabilityAllA>("JcqdKidhuK0");
    lib.Export<&sceNpAppInfoIntCreateRequest>("cXpyESo49ko");
    lib.Export<&sceNpAppInfoIntDestroyRequest>("pRgpBtHx8P4");
    lib.Export<&sceNpAppInfoIntFinalize>("s9+zoKE8cBA");
    lib.Export<&sceNpAppInfoIntInitialize>("l6Dl+2zlua0");
    lib.Export<&sceNpAppLaunchLink2IntAbortRequest>("OHCO6MMFvdQ");
    lib.Export<&sceNpAppLaunchLink2IntCreateRequest>("B6IXdHGBL-g");
    lib.Export<&sceNpAppLaunchLink2IntDestroyRequest>("0H0JBpVp03o");
    lib.Export<&sceNpAppLaunchLink2IntFinalize>("FWonlDV6d5k");
    lib.Export<&sceNpAppLaunchLink2IntGetCompatibleTitleIdList>("PdYx470F6B8");
    lib.Export<&sceNpAppLaunchLink2IntGetCompatibleTitleIdNum>("tesM6ViaX6M");
    lib.Export<&sceNpAppLaunchLink2IntInitialize>("DK6xpBP1gxw");
    lib.Export<&sceNpAppLaunchLinkIntAbortRequest>("AQV4A8YFx44");
    lib.Export<&sceNpAppLaunchLinkIntCreateRequest>("9YhwG4DhwtU");
    lib.Export<&sceNpAppLaunchLinkIntDestroyRequest>("-8Wn4YKZLMM");
    lib.Export<&sceNpAppLaunchLinkIntFinalize>("TnQqJsyek5o");
    lib.Export<&sceNpAppLaunchLinkIntGetCompatibleTitleIdList>("GB7Fhk5SUaA");
    lib.Export<&sceNpAppLaunchLinkIntGetCompatibleTitleIdNum>("X4elOoiAtB4");
    lib.Export<&sceNpAppLaunchLinkIntInitialize>("1F4yweQoqgg");
    lib.Export<&sceNpBandwidthTestAbort>("kvdMF48mB3Y");
    lib.Export<&sceNpBandwidthTestDownloadOnlyInitStart>("DWWW02MbKdk");
    lib.Export<&sceNpBandwidthTestGetStatus>("BYIZGKm6bO4");
    lib.Export<&sceNpBandwidthTestInitStart>("jktww3yJXnc");
    lib.Export<&sceNpBandwidthTestInitStartDownload>("hqzi1IHdQQQ");
    lib.Export<&sceNpBandwidthTestInitStartUpload>("mA0zsbqm+kA");
    lib.Export<&sceNpBandwidthTestShutdown>("pLr1fEQS1z8");
    lib.Export<&sceNpBandwidthTestShutdownWithDetailedInfo>("tyArYWj+1QE");
    lib.Export<&sceNpBandwidthTestUploadOnlyInitStart>("oXOyqxO8dX8");
    lib.Export<&sceNpLookupAbortRequest>("eYz4v5Uek9U");
    lib.Export<&sceNpLookupCreateAsyncRequest>("JA4+sS39GMs");
    lib.Export<&sceNpLookupCreateRequest>("iQr9UxPHUFs");
    lib.Export<&sceNpLookupCreateTitleCtx>("8533Q+LU7EQ");
    lib.Export<&sceNpLookupCreateTitleCtxA>("vT9xhqPO6+0");
    lib.Export<&sceNpLookupDeleteRequest>("wLaxchvEEnk");
    lib.Export<&sceNpLookupDeleteTitleCtx>("mtqDK9zkoIE");
    lib.Export<&sceNpLookupNetAbortRequest>("1O96muPzhgU");
    lib.Export<&sceNpLookupNetCensorComment>("N0iF180VjGk");
    lib.Export<&sceNpLookupNetConvertJidToNpId>("UI5t6Rx6s5I");
    lib.Export<&sceNpLookupNetConvertNpIdToJid>("ieROYX4vspk");
    lib.Export<&sceNpLookupNetCreateRequest>("KUIRsku7EPk");
    lib.Export<&sceNpLookupNetCreateTitleCtx>("8DPEdJh9RkE");
    lib.Export<&sceNpLookupNetDeleteRequest>("HL-venrRcnQ");
    lib.Export<&sceNpLookupNetDeleteTitleCtx>("dxpUx7z9StY");
    lib.Export<&sceNpLookupNetInit>("zVZE+fAhgFY");
    lib.Export<&sceNpLookupNetInitWithFunctionPointer>("DiUk6-mq--0");
    lib.Export<&sceNpLookupNetInitWithMemoryPool>("cpnwZeVIq8E");
    lib.Export<&sceNpLookupNetIsInit>("ZXlTj9RRCFo");
    lib.Export<&sceNpLookupNetNpId>("2nEVmFiV6OI");
    lib.Export<&sceNpLookupNetSanitizeComment>("jJH2P7KA4XU");
    lib.Export<&sceNpLookupNetSetTimeout>("NWtf77WCXJs");
    lib.Export<&sceNpLookupNetTerm>("Dbd5BY0QjG0");
    lib.Export<&sceNpLookupNpId>("T6tnM1Uti4g");
    lib.Export<&sceNpLookupPollAsync>("V4EVrruHuy8");
    lib.Export<&sceNpLookupSetTimeout>("0MV72WO7V34");
    lib.Export<&sceNpLookupWaitAsync>("YX9dAus6baE");
    lib.Export<&sceNpServiceChecker2IntAbortRequest>("Kq+ftR9LHlE");

    lib.Export<&sceNpServiceChecker2IntCreateRequest>("IG1Kd+k6U3s");
    lib.Export<&sceNpServiceChecker2IntDestroyRequest>("hBsBswrAiGM");
    lib.Export<&sceNpServiceChecker2IntFinalize>("cvZrmlSlwn8");
    lib.Export<&sceNpServiceChecker2IntGetServiceAvailability>("aUgLCb3pSOo");
    lib.Export<&sceNpServiceChecker2IntGetServiceAvailabilityA>("Yp2yK5YXb78");
    lib.Export<&sceNpServiceChecker2IntInitialize>("-Afi-JoRZ-U");
    lib.Export<&sceNpServiceChecker2IntIsSetServiceType>("ukBq62OPAYA");
    lib.Export<&sceNpServiceCheckerIntAbortRequest>("waeEzwwYfZY");
    lib.Export<&sceNpServiceCheckerIntCreateRequest>("YLXt-vGw4Kg");
    lib.Export<&sceNpServiceCheckerIntDestroyRequest>("85ZWdzWYgas");
    lib.Export<&sceNpServiceCheckerIntFinalize>("LSQ3xApEoxY");
    lib.Export<&sceNpServiceCheckerIntGetAvailability>("wIX00Brskoc");
    lib.Export<&sceNpServiceCheckerIntGetAvailabilityList>("MjOFdwXYRKY");
    lib.Export<&sceNpServiceCheckerIntInitialize>("rT9Yk55JGho");
    lib.Export<&sceNpServiceCheckerIntIsCached>("az7fl9snOqw");
    lib.Export<&sceNpTitleMetadataIntAbortRequest>("rei4kjOSiyc");
    lib.Export<&sceNpTitleMetadataIntCreateRequest>("A1XQslLAA-Y");
    lib.Export<&sceNpTitleMetadataIntDeleteRequest>("tynva-9jrtI");
    lib.Export<&sceNpTitleMetadataIntGetInfo>("-McDhX8tnWE");
    lib.Export<&sceNpTitleMetadataIntGetNpTitleId>("LXHkrCV453o");
    lib.Export<&sceNpUtilityInit>("W6iWw8aUQtA");
    lib.Export<&sceNpUtilityTerm>("M5Jyo9TKYPI");
    lib.Export<&sceNpWordFilterAbortRequest>("rAOOqDAxBIk");
    lib.Export<&sceNpWordFilterCensorComment>("1dMndqL-QgE");
    lib.Export<&sceNpWordFilterCreateAsyncRequest>("IEB+vgVoQbw");
    lib.Export<&sceNpWordFilterCreateRequest>("iCq5xW5KQW4");
    lib.Export<&sceNpWordFilterCreateTitleCtx>("r9BgI0PfJZg");
    lib.Export<&sceNpWordFilterCreateTitleCtxA>("6p9jvljuvsw");
    lib.Export<&sceNpWordFilterDeleteRequest>("PYFS1H70bDs");
    lib.Export<&sceNpWordFilterDeleteTitleCtx>("t0P5z5yuFPA");
    lib.Export<&sceNpWordFilterPollAsync>("ur5SShyG0dk");
    lib.Export<&sceNpWordFilterSanitizeComment>("Jj4mkpFO2gE");
    lib.Export<&sceNpWordFilterSetTimeout>("Fa4dVWgmffk");
    lib.Export<&sceNpWordFilterWaitAsync>("87ivWj5yKzg");

    auto& lib_compat = module.AddLibrary("libSceNpUtilityCompat", 1, "libSceNpUtility");
    lib_compat.Export<&sceNpLookupCreateTitleCtx>("8533Q+LU7EQ");
    lib_compat.Export<&sceNpLookupNpId>("T6tnM1Uti4g");
    lib_compat.Export<&sceNpWordFilterCreateTitleCtx>("r9BgI0PfJZg");
}

} // namespace Libraries::Np::NpUtility
