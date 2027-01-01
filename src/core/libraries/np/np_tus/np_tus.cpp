// SPDX-FileCopyrightText: Copyright 2026-2027 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <cstring>
#include <map>
#include <fmt/format.h>
#include "common/logging.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_handler/np_handler.h"
#include "core/libraries/np/np_manager.h"
#include "core/libraries/np/np_tus/np_tus.h"
#include "core/libraries/np/np_types.h"
#include "core/libraries/system/userservice.h"
#include "np_tus_ctx.h"

namespace Libraries::Np::NpTus {

// Installment state for the TUS blob-data
struct NpTusDataXfer {
    bool active = false;
    s32 slotId = -1;
    s64 accountId = 0;
    std::string virtualUser;
    std::vector<u8> sendBuf; // SetData: accumulated payload
    u64 totalSize = 0;       // SetData: totalSize from the first call
    std::vector<u8> info;    // SetData: info from the first call
    u64 recvOffset = 0;      // GetData: bytes already handed to the game

    bool SameTarget(s32 slot, s64 account, const std::string& vuser) const {
        return active && slotId == slot && accountId == account && virtualUser == vuser;
    }
    void Begin(s32 slot, s64 account, const std::string& vuser) {
        *this = NpTusDataXfer{};
        active = true;
        slotId = slot;
        accountId = account;
        virtualUser = vuser;
    }
};

struct NpTusRequest {
    int titleCtxId = 0;
    std::shared_ptr<TusRequestCtx> ctx;
    NpTusDataXfer xfer;
};

struct NpTusTitleContext {
    u32 serviceLabel = 0;
    OrbisNpId npId{};
};

constexpr size_t TusMaxTitleCtx = 32;
constexpr size_t TusMaxRequests = 256;
constexpr int TusMaxSlotsPerRequest = 64;
constexpr int TusMaxSelectedFriends = 100;
constexpr u64 TssMaxSize = 64 * 1024U;
constexpr s32 TssMaxSlotId = 15;
constexpr int TusMaxUsersPerRequest = 101;

static std::mutex g_mutex;
static std::map<int, NpTusTitleContext> g_title_ctxs;
static std::map<int, NpTusRequest> g_requests;

static s32 FakeAsyncComplete(int reqId,
                             s32 result = ORBIS_OK) { // temp function to complete async requests
    std::lock_guard lock(g_mutex);
    auto it = g_requests.find(reqId);
    if (it == g_requests.end()) {
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    ctx->SetResult(result);
    it->second.ctx = std::move(ctx);
    return ORBIS_OK;
}
static int g_next_ctx_id = 1; // 0 stays invalid
static int g_next_req_id = 1;

s32 GetRequest(int requestId, NpTusRequest** out) {
    std::lock_guard lock(g_mutex);
    auto it = g_requests.find(requestId);
    if (it == g_requests.end()) {
        LOG_ERROR(Lib_NpTus, "Invalid requestId {}", requestId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    *out = &it->second;
    return ORBIS_OK;
}
static s32 ResolveTus(int requestId, NpTusRequest** req_out, u32* svc_out, s32* uid_out,
                      std::string* selfNpId_out) {
    OrbisNpId selfNp{};
    {
        std::lock_guard lock(g_mutex);
        auto rit = g_requests.find(requestId);
        if (rit == g_requests.end()) {
            LOG_ERROR(Lib_NpTus, "Invalid requestId {}", requestId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        auto cit = g_title_ctxs.find(rit->second.titleCtxId);
        if (cit == g_title_ctxs.end()) {
            LOG_ERROR(Lib_NpTus, " Invalid titleCtxId {} for request {}", rit->second.titleCtxId,
                      requestId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        *req_out = &rit->second;
        *svc_out = cit->second.serviceLabel;
        selfNp = cit->second.npId;
    }
    *uid_out = Libraries::Np::NpHandler::GetInstance().GetUserIdByOnlineId(selfNp.handle);
    if (selfNpId_out) {
        *selfNpId_out = std::string(selfNp.handle.data);
    }
    return ORBIS_OK;
}

//***********************************
// Title context management functions
//***********************************
s32 PS4_SYSV_ABI sceNpTusCreateNpTitleCtx(OrbisNpServiceLabel serviceLabel, OrbisNpId* npId) {
    if (!npId) {
        LOG_ERROR(Lib_NpTus, "npId is null");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (serviceLabel == ORBIS_NP_INVALID_SERVICE_LABEL) {
        LOG_ERROR(Lib_NpTus, "Invalid serviceLabel {}", serviceLabel);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    LOG_INFO(Lib_NpTus, "serviceLabel = {}, npId->data = {}", serviceLabel, npId->handle.data);

    std::lock_guard lock(g_mutex);
    if (g_title_ctxs.size() >= TusMaxTitleCtx) {
        LOG_ERROR(Lib_NpTus, "Max title contexts reached");
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const int id = g_next_ctx_id++;
    NpTusTitleContext tc;
    tc.serviceLabel = serviceLabel;
    tc.npId = *npId;
    g_title_ctxs.emplace(id, tc);
    return id;
}

s32 PS4_SYSV_ABI sceNpTssCreateNpTitleCtx(OrbisNpServiceLabel serviceLabel, OrbisNpId* npId) {
    LOG_INFO(Lib_NpTus, "redirecting to sceNpTusCreateNpTitleCtx");
    return sceNpTusCreateNpTitleCtx(serviceLabel, npId);
}

s32 PS4_SYSV_ABI sceNpTusCreateNpTitleCtxA(OrbisNpServiceLabel serviceLabel,
                                           Libraries::UserService::OrbisUserServiceUserId userId) {
    LOG_INFO(Lib_NpTus, "serviceLabel = {}, userId = {}", serviceLabel, userId);
    OrbisNpId npId;
    auto ret = Np::NpManager::sceNpGetNpId(userId, &npId);

    if (ret < 0) {
        return ret;
    }

    return sceNpTusCreateNpTitleCtx(serviceLabel, &npId);
}

s32 PS4_SYSV_ABI sceNpTssCreateNpTitleCtxA(OrbisNpServiceLabel serviceLabel,
                                           Libraries::UserService::OrbisUserServiceUserId userId) {
    LOG_INFO(Lib_NpTus, "redirecting to sceNpTusCreateNpTitleCtxA");
    return sceNpTusCreateNpTitleCtxA(serviceLabel, userId);
}

s32 PS4_SYSV_ABI sceNpTusDeleteNpTitleCtx(int ctxId) {
    LOG_INFO(Lib_NpTus, "ctxId = {}", ctxId);

    std::lock_guard lock(g_mutex);
    auto it = g_title_ctxs.find(ctxId);
    if (it == g_title_ctxs.end()) {
        LOG_ERROR(Lib_NpTus, "Invalid ctxId {}", ctxId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }

    for (auto rit = g_requests.begin(); rit != g_requests.end();) {
        if (rit->second.titleCtxId == ctxId) {
            if (rit->second.ctx) {
                LOG_ERROR(Lib_NpTus, "Cannot delete title context {}: request {} is still active",
                          ctxId, rit->first);
                rit->second.ctx->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
            }
            rit = g_requests.erase(rit);
        } else {
            ++rit;
        }
    }
    g_title_ctxs.erase(it);
    return ORBIS_OK;
}

//***********************************
// Request management functions
//***********************************
s32 PS4_SYSV_ABI sceNpTusCreateRequest(int libCtxId) {
    LOG_INFO(Lib_NpTus, "libCtxId = {}", libCtxId);

    std::lock_guard lock(g_mutex);
    if (!g_title_ctxs.count(libCtxId)) {
        LOG_ERROR(Lib_NpTus, "Invalid libCtxId {}", libCtxId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    if (g_requests.size() >= TusMaxRequests) {
        LOG_ERROR(Lib_NpTus, "Max requests reached");
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_OBJECTS;
    }
    const int id = g_next_req_id++;
    NpTusRequest r;
    r.titleCtxId = libCtxId;
    g_requests.emplace(id, std::move(r));
    return id;
}

s32 PS4_SYSV_ABI sceNpTusDeleteRequest(int requestId) {
    LOG_INFO(Lib_NpTus, "requestId = {:#x}", requestId);

    std::lock_guard lock(g_mutex);
    auto it = g_requests.find(requestId);
    if (it == g_requests.end()) {
        LOG_ERROR(Lib_NpTus, "Invalid requestId {}", requestId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
    }
    if (it->second.ctx) {
        if (!it->second.ctx->HasResult()) {
            LOG_INFO(Lib_NpTus, "request {} still in flight, aborting it", requestId);
        }
        it->second.ctx->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
    }
    g_requests.erase(it);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAbortRequest(int reqId) {
    LOG_INFO(Lib_NpTus, "reqId = {:#x}", reqId);

    std::shared_ptr<TusRequestCtx> ctx;
    {
        std::lock_guard lock(g_mutex);
        auto it = g_requests.find(reqId);
        if (it == g_requests.end()) {
            LOG_ERROR(Lib_NpTus, "Invalid requestId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        ctx = it->second.ctx;
    }
    if (ctx) {
        ctx->SetResult(ORBIS_NP_COMMUNITY_ERROR_ABORTED);
    }
    return ORBIS_OK;
}

//***********************************
// Async functions
//***********************************
s32 PS4_SYSV_ABI sceNpTusPollAsync(int reqId, int* result) {
    LOG_INFO(Lib_NpTus, "reqId = {:#x}", reqId);

    std::shared_ptr<TusRequestCtx> ctx;
    {
        std::lock_guard glock(g_mutex);
        auto it = g_requests.find(reqId);
        if (it == g_requests.end()) {
            LOG_ERROR(Lib_NpTus, "Invalid requestId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        ctx = it->second.ctx;
    }

    if (!ctx) {
        LOG_ERROR(Lib_NpTus, "request not started");
        return 1;
    }

    std::lock_guard lock(ctx->mutex);
    if (!ctx->result.has_value()) {
        return 1; // still running
    }
    const s32 res = *ctx->result;
    if (result) {
        *result = res;
    }
    if (res < 0) {
        LOG_ERROR(Lib_NpTus, "reqId = {:#x} finished with error {:#x}", reqId,
                  static_cast<u32>(res));
    } else {
        LOG_DEBUG(Lib_NpTus, "reqId = {:#x} finished, result = {}", reqId, res);
    }
    return 0;
}

s32 PS4_SYSV_ABI sceNpTusWaitAsync(int reqId, int* result) {
    LOG_INFO(Lib_NpTus, "reqId = {:#x}", reqId);

    std::shared_ptr<TusRequestCtx> ctx;
    {
        std::lock_guard glock(g_mutex);
        auto it = g_requests.find(reqId);
        if (it == g_requests.end()) {
            LOG_ERROR(Lib_NpTus, "Invalid requestId {}", reqId);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ID;
        }
        ctx = it->second.ctx;
    }

    if (!ctx) {
        LOG_ERROR(Lib_NpTus, "request not started");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    std::unique_lock lock(ctx->mutex);
    ctx->cv.wait(lock, [&] { return ctx->result.has_value(); });
    const s32 res = *ctx->result;
    if (result) {
        *result = res;
    }
    if (res < 0) {
        LOG_ERROR(Lib_NpTus, "reqId = {:#x} finished with error {:#x}", reqId,
                  static_cast<u32>(res));
    } else {
        LOG_DEBUG(Lib_NpTus, "reqId = {:#x} finished, result = {}", reqId, res);
    }
    return ORBIS_OK;
}

//***********************************
// TUS functions
//***********************************
s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableAsync(int reqId, OrbisNpId* npId, s32* slotIds,
                                                   OrbisNpTusVariable* variableArray,
                                                   u64 variablesSize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, npId = {}, slotIds = {}, variableArray = {}, variablesSize = {}, "
             "arrayLen = {}, option = {}",
             reqId, npId ? npId->handle.data : "", fmt::ptr(slotIds), fmt::ptr(variableArray),
             variablesSize, arrayLen, fmt::ptr(option));
    if (!slotIds || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variablesSize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: variablesSize={} but arrayLen {} * sizeof(OrbisNpTusVariable)={}",
                  variablesSize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        (npId && npId->handle.data[0]) ? std::string(npId->handle.data) : self;
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    const int n = arrayLen;
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotVariable(
        uid, static_cast<s32>(svc), owner, std::string(), slots, variableArray, static_cast<u64>(n),
        ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariable(int reqId, OrbisNpId* npId, s32* slotIds,
                                              OrbisNpTusVariable* variableArray, u64 variablesSize,
                                              int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotVariableAsync(reqId, npId, slotIds, variableArray, variablesSize,
                                                 arrayLen, option);
    if (ret < 0) {
        return ret;
    }

    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }

    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetMultiSlotVariableAsync(int reqId, OrbisNpId* npId, s32* slotIds,
                                                   s64* variables, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, npId = {}, slotIds = {}, variables = {}, arrayLen = {}, option = {}",
             reqId, npId ? npId->handle.data : "", fmt::ptr(slotIds), fmt::ptr(variables), arrayLen,
             fmt::ptr(option));

    if (!slotIds || !variables) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        (npId && npId->handle.data[0]) ? std::string(npId->handle.data) : self;
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    std::vector<s64> vals(variables, variables + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetMultiSlotVariable(
        uid, static_cast<s32>(svc), owner, std::string(), slots, vals, ctx);
    if (submit < 0) {
        return submit;
    }

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetMultiSlotVariable(int reqId, OrbisNpId* npId, s32* slotIds,
                                              s64* variables, int arrayLen, void* option) {
    auto ret = sceNpTusSetMultiSlotVariableAsync(reqId, npId, slotIds, variables, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* virtualUserId, s32* slotIds,
    OrbisNpTusVariableA* variableArray, u64 variablesSize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, virtualUserId = {}, slotIds = {}, variableArray = {}, "
             "variablesSize = {}, arrayLen = {}, option = {}",
             reqId, virtualUserId ? virtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(variableArray), variablesSize, arrayLen, fmt::ptr(option));
    if (!virtualUserId || !slotIds || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variablesSize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variablesSize={} but arrayLen {} * sizeof(OrbisNpTusVariableA)={}",
            variablesSize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(virtualUserId->data,
                                  strnlen(virtualUserId->data, sizeof(virtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid virtual user ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    const int n = arrayLen;
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, slots,
        /*variablesOut=*/nullptr, static_cast<u64>(n), ctx, /*variablesAOut=*/variableArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableAVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusVariableA* variables, u64 variablesSize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotVariableAVUserAsync(reqId, targetVirtualUserId, slotIds,
                                                       variables, variablesSize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetMultiSlotVariableVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* virtualUserId, s32* slotIds, const s64* variables,
    int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, virtualUserId = {}, slotIds = {}, variables = {}, arrayLen = {}, "
             "option = {}",
             reqId, virtualUserId ? virtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(variables), arrayLen, fmt::ptr(option));
    if (!virtualUserId || !slotIds || !variables) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(virtualUserId->data,
                                  strnlen(virtualUserId->data, sizeof(virtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid virtual user ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    std::vector<s64> values(variables, variables + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, slots, values, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceNpTusSetMultiSlotVariableVUser(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                  s32* slotIds, s64* variables, int arrayLen, void* option) {
    auto ret = sceNpTusSetMultiSlotVariableVUserAsync(reqId, targetVirtualUserId, slotIds,
                                                      variables, arrayLen, option);
    if (ret < 0) {
        return ret;
    }

    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }

    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetMultiSlotVariableAAsync(int reqId, OrbisNpAccountId targetAccountId,
                                                    s32* slotIds, const s64* variables,
                                                    int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, variables = {}, arrayLen = {}, "
             "option = {}",
             reqId, targetAccountId, fmt::ptr(slotIds), fmt::ptr(variables), arrayLen,
             fmt::ptr(option));
    if (!slotIds || !variables) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    std::vector<s64> vals(variables, variables + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        slots, vals, ctx, static_cast<s64>(targetAccountId));
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableAAsync(int reqId, OrbisNpAccountId targetAccountId,
                                                    s32* slotIds,
                                                    OrbisNpTusVariableA* variableArray,
                                                    u64 variablesSize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, variableArray = {}, "
             "variablesSize = {}, arrayLen = {}, option = {}",
             reqId, targetAccountId, fmt::ptr(slotIds), fmt::ptr(variableArray), variablesSize,
             arrayLen, fmt::ptr(option));
    if (!slotIds || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variablesSize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variablesSize={} but arrayLen {} * sizeof(OrbisNpTusVariableA)={}",
            variablesSize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    const int n = arrayLen;
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        slots, /*variablesOut=*/nullptr, static_cast<u64>(n), ctx, /*variablesAOut=*/variableArray,
        static_cast<s64>(targetAccountId));
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetDataAAsync(int reqId, OrbisNpAccountId targetAccountId, s32 slotId,
                                       OrbisNpTusDataStatusA* dataStatus, u64 dataStatusSize,
                                       void* data, u64 recvSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, dataStatus = {}, "
             "dataStatusSize = {}, data = {}, recvSize = {}, option = {}",
             reqId, targetAccountId, slotId, fmt::ptr(dataStatus), dataStatusSize, fmt::ptr(data),
             recvSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!dataStatus || dataStatusSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    const s64 account = static_cast<s64>(targetAccountId);
    u64 offset = 0;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, account, std::string())) {
            req->xfer.Begin(slotId, account, std::string());
        }
        offset = req->xfer.recvOffset;
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        account, slotId, dataStatus, dataStatusSize, data, data ? recvSize : 0, offset, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetDataAAsync(int reqId, OrbisNpAccountId targetAccountId, s32 slotId,
                                       u64 totalSize, u64 sendSize, const void* data,
                                       const OrbisNpTusDataInfo* info, u64 infoStructSize,
                                       const OrbisNpAccountId* isLastChangedAuthor,
                                       const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                       void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, totalSize = {}, sendSize = {}, "
             "data = {}, info = {}, infoStructSize = {}, option = {}",
             reqId, targetAccountId, slotId, totalSize, sendSize, fmt::ptr(data), fmt::ptr(info),
             infoStructSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid option provided");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!data || sendSize == 0) {
        LOG_ERROR(Lib_NpTus, "Insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0 || sendSize > totalSize) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    const s64 account = static_cast<s64>(targetAccountId);
    std::vector<u8> blob;
    std::vector<u8> infoBytes;
    bool complete = false;
    {
        std::lock_guard lock(g_mutex);
        auto& x = req->xfer;
        if (!x.SameTarget(slotId, account, std::string())) {
            x.Begin(slotId, account, std::string());
            x.totalSize = totalSize;
            x.sendBuf.reserve(totalSize);
            if (info && infoStructSize >= sizeof(OrbisNpTusDataInfo)) {
                const u64 n = std::min<u64>(info->size, sizeof(info->data));
                infoBytes.assign(info->data, info->data + n);
                x.info = infoBytes;
            }
        }
        const u8* src = static_cast<const u8*>(data);
        x.sendBuf.insert(x.sendBuf.end(), src, src + sendSize);
        if (x.sendBuf.size() >= x.totalSize) {
            blob = x.sendBuf;
            infoBytes = x.info;
            complete = true;
            x = NpTusDataXfer{};
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    if (!complete) {
        ctx->SetResult(ORBIS_OK);
        return ORBIS_OK;
    }

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        account, slotId, blob, infoBytes, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetDataAVUserAsync(int reqId,
                                            const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                            s32 slotId, OrbisNpTusDataStatusA* dataStatus,
                                            u64 dataStatusSize, void* data, u64 recvSize,
                                            void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, dataStatus = {}, "
             "dataStatusSize = {}, data = {}, recvSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId,
             fmt::ptr(dataStatus), dataStatusSize, fmt::ptr(data), recvSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid option provided");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!targetVirtualUserId || !dataStatus || dataStatusSize == 0) {
        LOG_ERROR(Lib_NpTus, "Insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid virtual user ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    u64 offset = 0;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, 0, virtualUser)) {
            req->xfer.Begin(slotId, 0, virtualUser);
        }
        offset = req->xfer.recvOffset;
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, /*ownerAccountId=*/0,
        slotId, dataStatus, dataStatusSize, data, data ? recvSize : 0, offset, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetDataAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, u64 totalSize,
    u64 sendSize, const void* data, const OrbisNpTusDataInfo* info, u64 infoStructSize,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, totalSize = {}, sendSize = {}, "
             "data = {}, info = {}, infoStructSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, totalSize,
             sendSize, fmt::ptr(data), fmt::ptr(info), infoStructSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid option provided");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!targetVirtualUserId || !data || sendSize == 0) {
        LOG_ERROR(Lib_NpTus, "Insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0 || sendSize > totalSize) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid virtual user ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    std::vector<u8> blob;
    std::vector<u8> infoBytes;
    bool complete = false;
    {
        std::lock_guard lock(g_mutex);
        auto& x = req->xfer;
        if (!x.SameTarget(slotId, 0, virtualUser)) {
            x.Begin(slotId, 0, virtualUser);
            x.totalSize = totalSize;
            x.sendBuf.reserve(totalSize);
            if (info && infoStructSize >= sizeof(OrbisNpTusDataInfo)) {
                const u64 n = std::min<u64>(info->size, sizeof(info->data));
                x.info.assign(info->data, info->data + n);
            }
        }
        const u8* src = static_cast<const u8*>(data);
        x.sendBuf.insert(x.sendBuf.end(), src, src + sendSize);
        if (x.sendBuf.size() >= x.totalSize) {
            blob = x.sendBuf;
            infoBytes = x.info;
            complete = true;
            x = NpTusDataXfer{};
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    if (!complete) {
        ctx->SetResult(ORBIS_OK);
        return ORBIS_OK;
    }

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, /*ownerAccountId=*/0,
        slotId, blob, infoBytes, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariable(int reqId, const OrbisNpId* targetNpId, s32 slotId,
                                           s64 inVariable, const OrbisNpId* isLastChangedAuthor,
                                           const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                           OrbisNpTusVariable* outVariable, u64 outVariableSize,
                                           void* option) {
    auto ret =
        sceNpTusAddAndGetVariableAsync(reqId, targetNpId, slotId, inVariable, isLastChangedAuthor,
                                       isLastChangedDate, outVariable, outVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination; the result value is in outVariable.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableAsync(
    int reqId, const OrbisNpId* targetNpId, s32 slotId, s64 inVariable,
    const OrbisNpId* isLastChangedAuthor, const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariable* outVariable, u64 outVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpId = {}, slotId = {}, inVariable = {}, outVariable = {}, "
             "outVariableSize = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", slotId, inVariable,
             fmt::ptr(outVariable), outVariableSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!outVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (outVariableSize != sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(Lib_NpTus, "size mismatch: outVariableSize={} but sizeof(OrbisNpTusVariable)={}",
                  outVariableSize, sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        (targetNpId && targetNpId->handle.data[0]) ? std::string(targetNpId->handle.data) : self;

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    const std::string authorNpId =
        hasAuthorCheck ? std::string(isLastChangedAuthor->handle.data) : std::string();

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusAddAndGetVariable(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slotId, inVariable, hasAuthorCheck, /*isLastChangedAuthor=*/0, authorNpId, hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/outVariable,
        /*variableAOut=*/nullptr, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s64 inVariable,
    const OrbisNpId* isLastChangedAuthor, const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariable* outVariable, u64 outVariableSize, void* option) {
    auto ret = sceNpTusAddAndGetVariableVUserAsync(reqId, targetVirtualUserId, slotId, inVariable,
                                                   isLastChangedAuthor, isLastChangedDate,
                                                   outVariable, outVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s64 inVariable,
    const OrbisNpId* isLastChangedAuthor, const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariable* outVariable, u64 outVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, inVariable = {}, "
             "outVariable = {}, outVariableSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, inVariable,
             fmt::ptr(outVariable), outVariableSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!targetVirtualUserId || !outVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0) {
        LOG_ERROR(Lib_NpTus, "Invalid slotId");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (outVariableSize != sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(Lib_NpTus, "size mismatch: outVariableSize={} but sizeof(OrbisNpTusVariable)={}",
                  outVariableSize, sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid vuser");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    const std::string authorNpId =
        hasAuthorCheck ? std::string(isLastChangedAuthor->handle.data) : std::string();

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusAddAndGetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slotId, inVariable, hasAuthorCheck, /*isLastChangedAuthor=*/0,
        authorNpId, hasDateCheck, hasDateCheck ? isLastChangedDate->tick : 0,
        /*variableOut=*/outVariable, /*variableAOut=*/nullptr, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetDataAsync(int reqId, const OrbisNpId* targetNpId, s32 slotId,
                                      OrbisNpTusDataStatus* dataStatus, u64 dataStatusSize,
                                      void* data, u64 recvSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpId = {}, slotId = {}, dataStatus = {}, dataStatusSize = {}, "
             "data = {}, recvSize = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", slotId, fmt::ptr(dataStatus),
             dataStatusSize, fmt::ptr(data), recvSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!dataStatus || dataStatusSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid slotId");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        (targetNpId && targetNpId->handle.data[0]) ? std::string(targetNpId->handle.data) : self;

    u64 offset = 0;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, 0, owner)) {
            req->xfer.Begin(slotId, 0, owner);
        }
        offset = req->xfer.recvOffset;
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetData(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slotId, /*statusAOut=*/nullptr, dataStatusSize, data, data ? recvSize : 0, offset, ctx,
        /*statusOut=*/dataStatus);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetDataVUserAsync(int reqId,
                                           const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                           s32 slotId, OrbisNpTusDataStatus* dataStatus,
                                           u64 dataStatusSize, void* data, u64 recvSize,
                                           void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, dataStatus = {}, "
             "dataStatusSize = {}, data = {}, recvSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId,
             fmt::ptr(dataStatus), dataStatusSize, fmt::ptr(data), recvSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!targetVirtualUserId || !dataStatus || dataStatusSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid slotId");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid vuser");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    u64 offset = 0;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, 0, virtualUser)) {
            req->xfer.Begin(slotId, 0, virtualUser);
        }
        offset = req->xfer.recvOffset;
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, /*ownerAccountId=*/0,
        slotId, /*statusAOut=*/nullptr, dataStatusSize, data, data ? recvSize : 0, offset, ctx,
        /*statusOut=*/dataStatus);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsDataStatus(int reqId, s32 slotId, s32 includeSelf, s32 sortType,
                                              OrbisNpTusDataStatus* statusArray,
                                              u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetFriendsDataStatusAsync(reqId, slotId, includeSelf, sortType, statusArray,
                                                 statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Result is the number of friend data statuses stored in statusArray.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsDataStatusAsync(int reqId, s32 slotId, s32 includeSelf,
                                                   s32 sortType, OrbisNpTusDataStatus* statusArray,
                                                   u64 statusArraySize, int arrayLen,
                                                   void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, slotId = {}, includeSelf = {}, sortType = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, slotId, includeSelf, sortType, fmt::ptr(statusArray), statusArraySize, arrayLen,
             fmt::ptr(option));
    if (!statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSelectedFriends) {
        LOG_ERROR(Lib_NpTus, "too many friends");
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    // Data statuses only sort by date (no value ordering).
    if (sortType < ORBIS_NP_TUS_DATASTATUS_SORTTYPE_DESCENDING_DATE ||
        sortType > ORBIS_NP_TUS_DATASTATUS_SORTTYPE_ASCENDING_DATE) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatus)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetFriendsDataStatus(
        uid, static_cast<s32>(svc), slotId, includeSelf != 0, sortType, static_cast<u32>(arrayLen),
        /*statusOut=*/statusArray, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsVariable(int reqId, s32 slotId, s32 includeSelf, s32 sortType,
                                            OrbisNpTusVariable* variableArray,
                                            u64 variableArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetFriendsVariableAsync(reqId, slotId, includeSelf, sortType, variableArray,
                                               variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Result is the number of friend variables stored in variableArray.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsVariableAsync(int reqId, s32 slotId, s32 includeSelf,
                                                 s32 sortType, OrbisNpTusVariable* variableArray,
                                                 u64 variableArraySize, int arrayLen,
                                                 void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, slotId = {}, includeSelf = {}, sortType = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, slotId, includeSelf, sortType, fmt::ptr(variableArray), variableArraySize,
             arrayLen, fmt::ptr(option));
    if (!variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSelectedFriends) {
        LOG_ERROR(Lib_NpTus, "too many friends");
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (sortType < ORBIS_NP_TUS_VARIABLE_SORTTYPE_DESCENDING_DATE ||
        sortType > ORBIS_NP_TUS_VARIABLE_SORTTYPE_ASCENDING_VALUE) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariable)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetFriendsVariable(
        uid, static_cast<s32>(svc), slotId, includeSelf != 0, sortType, static_cast<u32>(arrayLen),
        /*variablesOut=*/variableArray, /*variablesAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatus(int reqId, const OrbisNpId* targetNpId,
                                                s32* slotIds, OrbisNpTusDataStatus* statusArray,
                                                u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotDataStatusAsync(reqId, targetNpId, slotIds, statusArray,
                                                   statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of statuses obtained (>= 0) on success.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusAsync(int reqId, const OrbisNpId* targetNpId,
                                                     s32* slotIds,
                                                     OrbisNpTusDataStatus* statusArray,
                                                     u64 statusArraySize, int arrayLen,
                                                     void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpId = {}, slotIds = {}, statusArray = {}, statusArraySize = {}, "
             "arrayLen = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", fmt::ptr(slotIds),
             fmt::ptr(statusArray), statusArraySize, arrayLen, fmt::ptr(option));
    if (!targetNpId || !slotIds || !statusArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots per request");
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatus)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        targetNpId->handle.data[0] ? std::string(targetNpId->handle.data) : self;
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotDataStatus(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slots, /*statusOut=*/statusArray, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusDataStatus* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotDataStatusVUserAsync(
        reqId, targetVirtualUserId, slotIds, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusDataStatus* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotIds = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(statusArray), statusArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserId || !slotIds || !statusArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots per request");
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatus)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid vuser");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotDataStatus(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, /*ownerAccountId=*/0,
        slots, /*statusOut=*/statusArray, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetDataAsync(int reqId, const OrbisNpId* targetNpId, s32 slotId,
                                      u64 totalSize, u64 sendSize, const void* data,
                                      const OrbisNpTusDataInfo* info, u64 infoStructSize,
                                      const OrbisNpId* isLastChangedAuthor,
                                      const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                      void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpId = {}, slotId = {}, totalSize = {}, sendSize = {}, data = {}, "
             "info = {}, infoStructSize = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", slotId, totalSize, sendSize,
             fmt::ptr(data), fmt::ptr(info), infoStructSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!data || sendSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0 || sendSize > totalSize) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        (targetNpId && targetNpId->handle.data[0]) ? std::string(targetNpId->handle.data) : self;

    std::vector<u8> blob;
    std::vector<u8> infoBytes;
    bool complete = false;
    {
        std::lock_guard lock(g_mutex);
        auto& x = req->xfer;
        if (!x.SameTarget(slotId, 0, owner)) {
            x.Begin(slotId, 0, owner);
            x.totalSize = totalSize;
            x.sendBuf.reserve(totalSize);
            if (info && infoStructSize >= sizeof(OrbisNpTusDataInfo)) {
                const u64 n = std::min<u64>(info->size, sizeof(info->data));
                x.info.assign(info->data, info->data + n);
            }
        }
        const u8* src = static_cast<const u8*>(data);
        x.sendBuf.insert(x.sendBuf.end(), src, src + sendSize);
        if (x.sendBuf.size() >= x.totalSize) {
            blob = x.sendBuf;
            infoBytes = x.info;
            complete = true;
            x = NpTusDataXfer{};
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    if (!complete) {
        ctx->SetResult(ORBIS_OK);
        return ORBIS_OK;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    const std::string authorNpId =
        hasAuthorCheck ? std::string(isLastChangedAuthor->handle.data) : std::string();
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetData(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slotId, blob, infoBytes, hasAuthorCheck, /*isLastChangedAuthor=*/0, authorNpId,
        hasDateCheck, hasDateCheck ? isLastChangedDate->tick : 0, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetDataVUserAsync(int reqId,
                                           const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                           s32 slotId, u64 totalSize, u64 sendSize,
                                           const void* data, const OrbisNpTusDataInfo* info,
                                           u64 infoStructSize, const OrbisNpId* isLastChangedAuthor,
                                           const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                           void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, totalSize = {}, sendSize = {}, "
             "data = {}, info = {}, infoStructSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, totalSize,
             sendSize, fmt::ptr(data), fmt::ptr(info), infoStructSize, fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!targetVirtualUserId || !data || sendSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (slotId < 0 || sendSize > totalSize) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid vuser");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    std::vector<u8> blob;
    std::vector<u8> infoBytes;
    bool complete = false;
    {
        std::lock_guard lock(g_mutex);
        auto& x = req->xfer;
        if (!x.SameTarget(slotId, 0, virtualUser)) {
            x.Begin(slotId, 0, virtualUser);
            x.totalSize = totalSize;
            x.sendBuf.reserve(totalSize);
            if (info && infoStructSize >= sizeof(OrbisNpTusDataInfo)) {
                const u64 n = std::min<u64>(info->size, sizeof(info->data));
                x.info.assign(info->data, info->data + n);
            }
        }
        const u8* src = static_cast<const u8*>(data);
        x.sendBuf.insert(x.sendBuf.end(), src, src + sendSize);
        if (x.sendBuf.size() >= x.totalSize) {
            blob = x.sendBuf;
            infoBytes = x.info;
            complete = true;
            x = NpTusDataXfer{};
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    if (!complete) {
        ctx->SetResult(ORBIS_OK);
        return ORBIS_OK;
    }

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    const std::string authorNpId =
        hasAuthorCheck ? std::string(isLastChangedAuthor->handle.data) : std::string();
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusSetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, /*ownerAccountId=*/0,
        slotId, blob, infoBytes, hasAuthorCheck, /*isLastChangedAuthor=*/0, authorNpId,
        hasDateCheck, hasDateCheck ? isLastChangedDate->tick : 0, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariable(int reqId, const OrbisNpId* targetNpId, s32 slotId,
                                           s32 opeType, s64 variable, const s64* compareValue,
                                           const OrbisNpId* isLastChangedAuthor,
                                           const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                           OrbisNpTusVariable* resultVariable,
                                           u64 resultVariableSize, void* option) {
    auto ret = sceNpTusTryAndSetVariableAsync(reqId, targetNpId, slotId, opeType, variable,
                                              compareValue, isLastChangedAuthor, isLastChangedDate,
                                              resultVariable, resultVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    // 0 on normal termination, including when the condition was not met.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableAsync(
    int reqId, const OrbisNpId* targetNpId, s32 slotId, s32 opeType, s64 variable,
    const s64* compareValue, const OrbisNpId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariable* resultVariable,
    u64 resultVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpId = {}, slotId = {}, opeType = {}, variable = {}, "
             "compareValue = {}, resultVariable = {}, resultVariableSize = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", slotId, opeType, variable,
             fmt::ptr(compareValue), fmt::ptr(resultVariable), resultVariableSize,
             fmt::ptr(option));
    if (!targetNpId || !resultVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (opeType < ORBIS_NP_TUS_OPETYPE_EQUAL || opeType > ORBIS_NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (resultVariableSize != sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: resultVariableSize={} but sizeof(OrbisNpTusVariable)={}",
                  resultVariableSize, sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        targetNpId->handle.data[0] ? std::string(targetNpId->handle.data) : self;

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    const std::string authorNpId =
        hasAuthorCheck ? std::string(isLastChangedAuthor->handle.data) : std::string();

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusTryAndSetVariable(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slotId, opeType, variable, compareValue != nullptr, compareValue ? *compareValue : variable,
        hasAuthorCheck, /*isLastChangedAuthor=*/0, authorNpId, hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0,
        /*variableOut=*/resultVariable, /*variableAOut=*/nullptr, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s32 opeType,
    s64 variable, const s64* compareValue, const OrbisNpId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariable* resultVariable,
    u64 resultVariableSize, void* option) {
    auto ret = sceNpTusTryAndSetVariableVUserAsync(
        reqId, targetVirtualUserId, slotId, opeType, variable, compareValue, isLastChangedAuthor,
        isLastChangedDate, resultVariable, resultVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s32 opeType,
    s64 variable, const s64* compareValue, const OrbisNpId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariable* resultVariable,
    u64 resultVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, opeType = {}, variable = {}, "
             "compareValue = {}, resultVariable = {}, resultVariableSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, opeType, variable,
             fmt::ptr(compareValue), fmt::ptr(resultVariable), resultVariableSize,
             fmt::ptr(option));
    if (!targetVirtualUserId || !resultVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (opeType < ORBIS_NP_TUS_OPETYPE_EQUAL || opeType > ORBIS_NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (resultVariableSize != sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: resultVariableSize={} but sizeof(OrbisNpTusVariable)={}",
                  resultVariableSize, sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid vuser");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;
    const std::string authorNpId =
        hasAuthorCheck ? std::string(isLastChangedAuthor->handle.data) : std::string();

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusTryAndSetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slotId, opeType, variable, compareValue != nullptr,
        compareValue ? *compareValue : variable, hasAuthorCheck, /*isLastChangedAuthor=*/0,
        authorNpId, hasDateCheck, hasDateCheck ? isLastChangedDate->tick : 0,
        /*variableOut=*/resultVariable, /*variableAOut=*/nullptr, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableA(int reqId, OrbisNpAccountId targetAccountId, s32 slotId,
                                            s64 inVariable,
                                            const OrbisNpAccountId* isLastChangedAuthor,
                                            const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                            OrbisNpTusVariableA* outVariable, u64 outVariableSize,
                                            void* option) {
    auto ret = sceNpTusAddAndGetVariableAAsync(reqId, targetAccountId, slotId, inVariable,
                                               isLastChangedAuthor, isLastChangedDate, outVariable,
                                               outVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination; the result value is in outVariable.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableAAsync(
    int reqId, OrbisNpAccountId targetAccountId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariableA* outVariable,
    u64 outVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, inVariable = {}, outVariable = {}, "
             "outVariableSize = {}, option = {}",
             reqId, targetAccountId, slotId, inVariable, fmt::ptr(outVariable), outVariableSize,
             fmt::ptr(option));
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!outVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (outVariableSize != sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(Lib_NpTus, "size mismatch: outVariableSize={} but sizeof(OrbisNpTusVariableA)={}",
                  outVariableSize, sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusAddAndGetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slotId, inVariable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/outVariable, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableAVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariableA* outVariable,
    u64 outVariableSize, void* option) {
    auto ret = sceNpTusAddAndGetVariableAVUserAsync(reqId, targetVirtualUserId, slotId, inVariable,
                                                    isLastChangedAuthor, isLastChangedDate,
                                                    outVariable, outVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariableA* outVariable,
    u64 outVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, inVariable = {}, "
             "outVariable = {}, outVariableSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, inVariable,
             fmt::ptr(outVariable), outVariableSize, fmt::ptr(option));
    if (!targetVirtualUserId || !outVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (outVariableSize != sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(Lib_NpTus, "size mismatch: outVariableSize={} but sizeof(OrbisNpTusVariableA)={}",
                  outVariableSize, sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusAddAndGetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slotId, inVariable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/outVariable, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotData(int reqId, const OrbisNpId* targetNpId, s32* slotIds,
                                             int arrayLen, void* option) {
    auto ret = sceNpTusDeleteMultiSlotDataAsync(reqId, targetNpId, slotIds, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotDataAsync(int reqId, const OrbisNpId* targetNpId,
                                                  s32* slotIds, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus, "reqId = {}, targetNpId = {}, slotIds = {}, arrayLen = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", fmt::ptr(slotIds), arrayLen,
             fmt::ptr(option));
    if (!targetNpId || !slotIds || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        targetNpId->handle.data[0] ? std::string(targetNpId->handle.data) : self;
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusDeleteMultiSlotData(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slots, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceNpTusDeleteMultiSlotDataVUser(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                 s32* slotIds, int arrayLen, void* option) {
    auto ret = sceNpTusDeleteMultiSlotDataVUserAsync(reqId, targetVirtualUserId, slotIds, arrayLen,
                                                     option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI
sceNpTusDeleteMultiSlotDataVUserAsync(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                      s32* slotIds, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotIds = {}, arrayLen = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", fmt::ptr(slotIds),
             arrayLen, fmt::ptr(option));
    if (!targetVirtualUserId || !slotIds || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusDeleteMultiSlotData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slots, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotVariable(int reqId, const OrbisNpId* targetNpId,
                                                 s32* slotIds, int arrayLen, void* option) {
    auto ret = sceNpTusDeleteMultiSlotVariableAsync(reqId, targetNpId, slotIds, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotVariableAsync(int reqId, const OrbisNpId* targetNpId,
                                                      s32* slotIds, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus, "reqId = {}, targetNpId = {}, slotIds = {}, arrayLen = {}, option = {}",
             reqId, targetNpId ? targetNpId->handle.data : "", fmt::ptr(slotIds), arrayLen,
             fmt::ptr(option));
    if (!targetNpId || !slotIds || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const std::string owner =
        targetNpId->handle.data[0] ? std::string(targetNpId->handle.data) : self;
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusDeleteMultiSlotVariable(
        uid, static_cast<s32>(svc), owner, /*virtualUser=*/std::string(), /*ownerAccountId=*/0,
        slots, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceNpTusDeleteMultiSlotVariableVUser(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                     s32* slotIds, int arrayLen, void* option) {
    auto ret = sceNpTusDeleteMultiSlotVariableVUserAsync(reqId, targetVirtualUserId, slotIds,
                                                         arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotVariableVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotIds = {}, arrayLen = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", fmt::ptr(slotIds),
             arrayLen, fmt::ptr(option));
    if (!targetVirtualUserId || !slotIds || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusDeleteMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slots, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetData(int reqId, const OrbisNpId* targetNpId, s32 slotId,
                                 OrbisNpTusDataStatus* dataStatus, u64 dataStatusSize, void* data,
                                 u64 recvSize, void* option) {
    auto ret = sceNpTusGetDataAsync(reqId, targetNpId, slotId, dataStatus, dataStatusSize, data,
                                    recvSize, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the size of the received data (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetDataA(int reqId, OrbisNpAccountId targetAccountId, s32 slotId,
                                  OrbisNpTusDataStatusA* dataStatus, u64 dataStatusSize, void* data,
                                  u64 recvSize, void* option) {
    auto ret = sceNpTusGetDataAAsync(reqId, targetAccountId, slotId, dataStatus, dataStatusSize,
                                     data, recvSize, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the size of the received data (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetDataAVUser(int reqId,
                                       const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                       s32 slotId, OrbisNpTusDataStatusA* dataStatus,
                                       u64 dataStatusSize, void* data, u64 recvSize, void* option) {
    auto ret = sceNpTusGetDataAVUserAsync(reqId, targetVirtualUserId, slotId, dataStatus,
                                          dataStatusSize, data, recvSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetDataVUser(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                      s32 slotId, OrbisNpTusDataStatus* dataStatus,
                                      u64 dataStatusSize, void* data, u64 recvSize, void* option) {
    auto ret = sceNpTusGetDataVUserAsync(reqId, targetVirtualUserId, slotId, dataStatus,
                                         dataStatusSize, data, recvSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusA(int reqId, OrbisNpAccountId targetAccountId,
                                                 s32* slotIds, OrbisNpTusDataStatusA* statusArray,
                                                 u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotDataStatusAAsync(reqId, targetAccountId, slotIds, statusArray,
                                                    statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of statuses obtained (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusAAsync(int reqId, OrbisNpAccountId targetAccountId,
                                                      s32* slotIds,
                                                      OrbisNpTusDataStatusA* statusArray,
                                                      u64 statusArraySize, int arrayLen,
                                                      void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, targetAccountId, fmt::ptr(slotIds), fmt::ptr(statusArray), statusArraySize,
             arrayLen, fmt::ptr(option));
    if (!slotIds || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatusA)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotDataStatus(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slots, /*statusOut=*/nullptr,
        /*statusAOut=*/statusArray, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusAVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusDataStatusA* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotDataStatusAVUserAsync(
        reqId, targetVirtualUserId, slotIds, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusDataStatusA* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotIds = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(statusArray), statusArraySize, arrayLen, fmt::ptr(option));
    // NULL targetVirtualUserId is explicitly INSUFFICIENT_ARGUMENT for this variant.
    if (!targetVirtualUserId || !slotIds || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatusA)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotDataStatus(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slots, /*statusOut=*/nullptr, /*statusAOut=*/statusArray,
        static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableA(int reqId, OrbisNpAccountId targetAccountId,
                                               s32* slotIds, OrbisNpTusVariableA* variableArray,
                                               u64 variablesSize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotVariableAAsync(reqId, targetAccountId, slotIds, variableArray,
                                                  variablesSize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of variables read (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatus(int reqId, const OrbisNpId* targetNpIdArray,
                                                s32 slotId, OrbisNpTusDataStatus* statusArray,
                                                u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserDataStatusAsync(reqId, targetNpIdArray, slotId, statusArray,
                                                   statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of statuses obtained (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusAsync(int reqId, const OrbisNpId* targetNpIdArray,
                                                     s32 slotId, OrbisNpTusDataStatus* statusArray,
                                                     u64 statusArraySize, int arrayLen,
                                                     void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpIdArray = {}, slotId = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetNpIdArray), slotId, fmt::ptr(statusArray), statusArraySize,
             arrayLen, fmt::ptr(option));
    if (!targetNpIdArray || !statusArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatus)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<std::string> npids;
    npids.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* h = targetNpIdArray[i].handle.data;
        npids.emplace_back(h[0] ? std::string(h, strnlen(h, sizeof(targetNpIdArray[i].handle.data)))
                                : self);
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserDataStatus(
        uid, static_cast<s32>(svc), slotId, npids, /*virtualUsers=*/{}, /*ownerAccountIds=*/{},
        /*statusOut=*/statusArray, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusDataStatus* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserDataStatusVUserAsync(
        reqId, targetVirtualUserIdArray, slotId, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusDataStatus* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserIdArray = {}, slotId = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetVirtualUserIdArray), slotId, fmt::ptr(statusArray),
             statusArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserIdArray || !statusArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatus)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatus));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    std::vector<std::string> vusers;
    vusers.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* d = targetVirtualUserIdArray[i].data;
        std::string name(d, strnlen(d, sizeof(targetVirtualUserIdArray[i].data)));
        if (name.empty()) {
            // An empty entry would silently fall through to account targeting.
            LOG_ERROR(Lib_NpTus, "invalid argument");
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
        }
        vusers.emplace_back(std::move(name));
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserDataStatus(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, vusers, /*ownerAccountIds=*/{},
        /*statusOut=*/statusArray, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariable(int reqId, const OrbisNpId* targetNpIdArray,
                                              s32 slotId, OrbisNpTusVariable* variableArray,
                                              u64 variableArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserVariableAsync(reqId, targetNpIdArray, slotId, variableArray,
                                                 variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of variables read (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableAsync(int reqId, const OrbisNpId* targetNpIdArray,
                                                   s32 slotId, OrbisNpTusVariable* variableArray,
                                                   u64 variableArraySize, int arrayLen,
                                                   void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetNpIdArray = {}, slotId = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetNpIdArray), slotId, fmt::ptr(variableArray), variableArraySize,
             arrayLen, fmt::ptr(option));
    if (!targetNpIdArray || !variableArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariable)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<std::string> npids;
    npids.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* h = targetNpIdArray[i].handle.data;
        npids.emplace_back(h[0] ? std::string(h, strnlen(h, sizeof(targetNpIdArray[i].handle.data)))
                                : self);
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserVariable(
        uid, static_cast<s32>(svc), slotId, npids, /*virtualUsers=*/{}, /*ownerAccountIds=*/{},
        /*variablesOut=*/variableArray, /*variablesAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusVariable* variableArray, u64 variableArraySize, int arrayLen, void* option) {
    auto ret =
        sceNpTusGetMultiUserVariableVUserAsync(reqId, targetVirtualUserIdArray, slotId,
                                               variableArray, variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusVariable* variableArray, u64 variableArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserIdArray = {}, slotId = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetVirtualUserIdArray), slotId, fmt::ptr(variableArray),
             variableArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserIdArray || !variableArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "missing required argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariable)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    std::vector<std::string> vusers;
    vusers.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* d = targetVirtualUserIdArray[i].data;
        std::string name(d, strnlen(d, sizeof(targetVirtualUserIdArray[i].data)));
        if (name.empty()) {
            LOG_ERROR(Lib_NpTus, "invalid argument");
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
        }
        vusers.emplace_back(std::move(name));
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserVariable(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, vusers, /*ownerAccountIds=*/{},
        /*variablesOut=*/variableArray, /*variablesAOut=*/nullptr, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetData(int reqId, const OrbisNpId* targetNpId, s32 slotId, u64 totalSize,
                                 u64 sendSize, const void* data, const OrbisNpTusDataInfo* info,
                                 u64 infoStructSize, const OrbisNpId* isLastChangedAuthor,
                                 const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                 void* option) {
    auto ret = sceNpTusSetDataAsync(reqId, targetNpId, slotId, totalSize, sendSize, data, info,
                                    infoStructSize, isLastChangedAuthor, isLastChangedDate, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetDataA(int reqId, OrbisNpAccountId targetAccountId, s32 slotId,
                                  u64 totalSize, u64 sendSize, const void* data,
                                  const OrbisNpTusDataInfo* info, u64 infoStructSize,
                                  const OrbisNpAccountId* isLastChangedAuthor,
                                  const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                  void* option) {
    auto ret =
        sceNpTusSetDataAAsync(reqId, targetAccountId, slotId, totalSize, sendSize, data, info,
                              infoStructSize, isLastChangedAuthor, isLastChangedDate, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetDataAVUser(int reqId,
                                       const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                       s32 slotId, u64 totalSize, u64 sendSize, const void* data,
                                       const OrbisNpTusDataInfo* info, u64 infoStructSize,
                                       const OrbisNpAccountId* isLastChangedAuthor,
                                       const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                       void* option) {
    auto ret = sceNpTusSetDataAVUserAsync(reqId, targetVirtualUserId, slotId, totalSize, sendSize,
                                          data, info, infoStructSize, isLastChangedAuthor,
                                          isLastChangedDate, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetDataVUser(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                      s32 slotId, u64 totalSize, u64 sendSize, const void* data,
                                      const OrbisNpTusDataInfo* info, u64 infoStructSize,
                                      const OrbisNpId* isLastChangedAuthor,
                                      const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                      void* option) {
    auto ret = sceNpTusSetDataVUserAsync(reqId, targetVirtualUserId, slotId, totalSize, sendSize,
                                         data, info, infoStructSize, isLastChangedAuthor,
                                         isLastChangedDate, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusSetMultiSlotVariableA(int reqId, OrbisNpAccountId targetAccountId,
                                               s32* slotIds, const s64* variables, int arrayLen,
                                               void* option) {
    auto ret = sceNpTusSetMultiSlotVariableAAsync(reqId, targetAccountId, slotIds, variables,
                                                  arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableA(int reqId, OrbisNpAccountId targetAccountId, s32 slotId,
                                            s32 opeType, s64 variable, const s64* compareValue,
                                            const OrbisNpAccountId* isLastChangedAuthor,
                                            const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
                                            OrbisNpTusVariableA* resultVariable,
                                            u64 resultVariableSize, void* option) {
    auto ret = sceNpTusTryAndSetVariableAAsync(reqId, targetAccountId, slotId, opeType, variable,
                                               compareValue, isLastChangedAuthor, isLastChangedDate,
                                               resultVariable, resultVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    // 0 on normal termination, including when the condition was not met.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableAAsync(
    int reqId, OrbisNpAccountId targetAccountId, s32 slotId, s32 opeType, s64 variable,
    const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariableA* resultVariable,
    u64 resultVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, opeType = {}, variable = {}, "
             "compareValue = {}, resultVariable = {}, resultVariableSize = {}, option = {}",
             reqId, targetAccountId, slotId, opeType, variable, fmt::ptr(compareValue),
             fmt::ptr(resultVariable), resultVariableSize, fmt::ptr(option));
    if (!resultVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (opeType < ORBIS_NP_TUS_OPETYPE_EQUAL || opeType > ORBIS_NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        LOG_ERROR(Lib_NpTus, "undefined opeType {}", opeType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_TYPE;
    }
    if (resultVariableSize != sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: resultVariableSize={} but sizeof(OrbisNpTusVariableA)={}",
                  resultVariableSize, sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusTryAndSetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slotId, opeType, variable, compareValue != nullptr,
        compareValue ? *compareValue : variable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/resultVariable, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableAVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s32 opeType,
    s64 variable, const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariableA* resultVariable,
    u64 resultVariableSize, void* option) {
    auto ret = sceNpTusTryAndSetVariableAVUserAsync(
        reqId, targetVirtualUserId, slotId, opeType, variable, compareValue, isLastChangedAuthor,
        isLastChangedDate, resultVariable, resultVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s32 opeType,
    s64 variable, const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate, OrbisNpTusVariableA* resultVariable,
    u64 resultVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, opeType = {}, variable = {}, "
             "compareValue = {}, resultVariable = {}, resultVariableSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, opeType, variable,
             fmt::ptr(compareValue), fmt::ptr(resultVariable), resultVariableSize,
             fmt::ptr(option));
    if (!targetVirtualUserId || !resultVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (opeType < ORBIS_NP_TUS_OPETYPE_EQUAL || opeType > ORBIS_NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        LOG_ERROR(Lib_NpTus, "undefined opeType {}", opeType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_TYPE;
    }
    if (resultVariableSize != sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: resultVariableSize={} but sizeof(OrbisNpTusVariableA)={}",
                  resultVariableSize, sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusTryAndSetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slotId, opeType, variable, compareValue != nullptr,
        compareValue ? *compareValue : variable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/resultVariable, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotDataAAsync(int reqId, OrbisNpAccountId targetAccountId,
                                                   s32* slotIds, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, arrayLen = {}, option = {}", reqId,
             targetAccountId, fmt::ptr(slotIds), arrayLen, fmt::ptr(option));
    if (!slotIds) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusDeleteMultiSlotData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slots, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotDataA(int reqId, OrbisNpAccountId targetAccountId,
                                              s32* slotIds, int arrayLen, void* option) {
    auto ret = sceNpTusDeleteMultiSlotDataAAsync(reqId, targetAccountId, slotIds, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotVariableA(int reqId, OrbisNpAccountId targetAccountId,
                                                  s32* slotIds, int arrayLen, void* option) {
    auto ret =
        sceNpTusDeleteMultiSlotVariableAAsync(reqId, targetAccountId, slotIds, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusDeleteMultiSlotVariableAAsync(int reqId, OrbisNpAccountId targetAccountId,
                                                       s32* slotIds, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, arrayLen = {}, option = {}", reqId,
             targetAccountId, fmt::ptr(slotIds), arrayLen, fmt::ptr(option));
    if (!slotIds) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusDeleteMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slots, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsDataStatusA(int reqId, s32 slotId, s32 includeSelf, s32 sortType,
                                               OrbisNpTusDataStatusA* statusArray,
                                               u64 statusArraySize, int arrayLen,
                                               OrbisNpTusGetFriendsDataStatusOptParam* option) {
    auto ret = sceNpTusGetFriendsDataStatusAAsync(reqId, slotId, includeSelf, sortType, statusArray,
                                                  statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of data statuses read (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsDataStatusAAsync(
    int reqId, s32 slotId, s32 includeSelf, s32 sortType, OrbisNpTusDataStatusA* statusArray,
    u64 statusArraySize, int arrayLen, OrbisNpTusGetFriendsDataStatusOptParam* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, slotId = {}, includeSelf = {}, sortType = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, slotId, includeSelf, sortType, fmt::ptr(statusArray), statusArraySize, arrayLen,
             fmt::ptr(option));
    if (!statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSelectedFriends) {
        LOG_ERROR(Lib_NpTus, "too many entries: arrayLen={} (max {})", arrayLen,
                  TusMaxSelectedFriends);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    // Data statuses only sort by date (no value ordering).
    if (sortType < ORBIS_NP_TUS_DATASTATUS_SORTTYPE_DESCENDING_DATE ||
        sortType > ORBIS_NP_TUS_DATASTATUS_SORTTYPE_ASCENDING_DATE) {
        LOG_ERROR(Lib_NpTus, "invalid sortType {}", sortType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatusA)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    u32 startOffset = 0;
    u32* hitsOut = nullptr;
    if (option) {
        if (option->size != sizeof(OrbisNpTusGetFriendsDataStatusOptParam)) {
            LOG_ERROR(Lib_NpTus,
                      "size mismatch: option->size={} but "
                      "sizeof(OrbisNpTusGetFriendsDataStatusOptParam)={}",
                      option->size, sizeof(OrbisNpTusGetFriendsDataStatusOptParam));
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
        }
        // startSerialRank is a 1-based rank
        if (option->startSerialRank) {
            const u32 rank = *option->startSerialRank;
            if (rank == 0) {
                LOG_ERROR(Lib_NpTus, "startSerialRank must be 1-based");
                return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
            }
            startOffset = rank - 1;
        }
        hitsOut = option->hits;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetFriendsDataStatus(
        uid, static_cast<s32>(svc), slotId, includeSelf != 0, sortType, static_cast<u32>(arrayLen),
        /*statusOut=*/nullptr, /*statusAOut=*/statusArray, static_cast<u64>(arrayLen), ctx,
        startOffset, hitsOut);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsVariableA(int reqId, s32 slotId, s32 includeSelf, s32 sortType,
                                             OrbisNpTusVariableA* variableArray,
                                             u64 variableArraySize, int arrayLen,
                                             OrbisNpTusGetFriendsVariableOptParam* option) {
    auto ret = sceNpTusGetFriendsVariableAAsync(reqId, slotId, includeSelf, sortType, variableArray,
                                                variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of variables read (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsVariableAAsync(int reqId, s32 slotId, s32 includeSelf,
                                                  s32 sortType, OrbisNpTusVariableA* variableArray,
                                                  u64 variableArraySize, int arrayLen,
                                                  OrbisNpTusGetFriendsVariableOptParam* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, slotId = {}, includeSelf = {}, sortType = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, slotId, includeSelf, sortType, fmt::ptr(variableArray), variableArraySize,
             arrayLen, fmt::ptr(option));
    if (!variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSelectedFriends) {
        LOG_ERROR(Lib_NpTus, "too many entries: arrayLen={} (max {})", arrayLen,
                  TusMaxSelectedFriends);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (sortType < ORBIS_NP_TUS_VARIABLE_SORTTYPE_DESCENDING_DATE ||
        sortType > ORBIS_NP_TUS_VARIABLE_SORTTYPE_ASCENDING_VALUE) {
        LOG_ERROR(Lib_NpTus, "invalid sortType {}", sortType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariableA)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    u32 startOffset = 0;
    u32* hitsOut = nullptr;
    if (option) {
        if (option->size != sizeof(OrbisNpTusGetFriendsVariableOptParam)) {
            LOG_ERROR(Lib_NpTus,
                      "size mismatch: option->size={} but "
                      "sizeof(OrbisNpTusGetFriendsVariableOptParam)={}",
                      option->size, sizeof(OrbisNpTusGetFriendsVariableOptParam));
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
        }
        // startSerialRank is a 1-based rank
        if (option->startSerialRank) {
            const u32 rank = *option->startSerialRank;
            if (rank == 0) {
                LOG_ERROR(Lib_NpTus, "startSerialRank must be 1-based");
                return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
            }
            startOffset = rank - 1;
        }
        hitsOut = option->hits;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetFriendsVariable(
        uid, static_cast<s32>(svc), slotId, includeSelf != 0, sortType, static_cast<u32>(arrayLen),
        /*variablesOut=*/nullptr, /*variablesAOut=*/variableArray, static_cast<u64>(arrayLen), ctx,
        startOffset, hitsOut);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusVariable* variableArray, u64 variableArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotVariableVUserAsync(
        reqId, targetVirtualUserId, slotIds, variableArray, variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of variables read (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusVariable* variableArray, u64 variableArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotIds = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(variableArray), variableArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserId || !slotIds || !variableArray || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariable)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariable));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, slots,
        /*variablesOut=*/variableArray, static_cast<u64>(arrayLen), ctx,
        /*variablesAOut=*/nullptr, /*ownerAccountId=*/0);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusA(int reqId,
                                                 const OrbisNpAccountId* targetAccountIdArray,
                                                 s32 slotId, OrbisNpTusDataStatusA* statusArray,
                                                 u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserDataStatusAAsync(reqId, targetAccountIdArray, slotId,
                                                    statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of statuses obtained (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusAAsync(
    int reqId, const OrbisNpAccountId* targetAccountIdArray, s32 slotId,
    OrbisNpTusDataStatusA* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountIdArray = {}, slotId = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetAccountIdArray), slotId, fmt::ptr(statusArray), statusArraySize,
             arrayLen, fmt::ptr(option));
    if (!targetAccountIdArray || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatusA)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    // Account ids map straight to the server's owner key, no npid resolution.
    std::vector<s64> accounts;
    accounts.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        accounts.push_back(static_cast<s64>(targetAccountIdArray[i]));
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserDataStatus(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, /*virtualUsers=*/{}, accounts,
        /*statusOut=*/nullptr, /*statusAOut=*/statusArray, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusAVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusDataStatusA* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserDataStatusAVUserAsync(
        reqId, targetVirtualUserIdArray, slotId, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusDataStatusA* statusArray, u64 statusArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserIdArray = {}, slotId = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetVirtualUserIdArray), slotId, fmt::ptr(statusArray),
             statusArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserIdArray || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: statusArraySize={} but arrayLen {} * sizeof(OrbisNpTusDataStatusA)={}",
            statusArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    std::vector<std::string> vusers;
    vusers.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* d = targetVirtualUserIdArray[i].data;
        std::string name(d, strnlen(d, sizeof(targetVirtualUserIdArray[i].data)));
        if (name.empty()) {
            // An empty entry would silently fall through to account targeting.
            LOG_ERROR(Lib_NpTus, "empty virtual user at index {}", i);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
        }
        vusers.emplace_back(std::move(name));
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserDataStatus(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, vusers, /*ownerAccountIds=*/{},
        /*statusOut=*/nullptr, /*statusAOut=*/statusArray, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableA(int reqId,
                                               const OrbisNpAccountId* targetAccountIdArray,
                                               s32 slotId, OrbisNpTusVariableA* variableArray,
                                               u64 variableArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserVariableAAsync(
        reqId, targetAccountIdArray, slotId, variableArray, variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the number of variables read (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableAAsync(int reqId,
                                                    const OrbisNpAccountId* targetAccountIdArray,
                                                    s32 slotId, OrbisNpTusVariableA* variableArray,
                                                    u64 variableArraySize, int arrayLen,
                                                    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountIdArray = {}, slotId = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetAccountIdArray), slotId, fmt::ptr(variableArray),
             variableArraySize, arrayLen, fmt::ptr(option));
    if (!targetAccountIdArray || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariableA)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    // Account ids map straight to the server's owner key, no npid resolution.
    std::vector<s64> accounts;
    accounts.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        accounts.push_back(static_cast<s64>(targetAccountIdArray[i]));
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserVariable(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, /*virtualUsers=*/{}, accounts,
        /*variablesOut=*/nullptr, /*variablesAOut=*/variableArray, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableAVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusVariableA* variableArray, u64 variableArraySize, int arrayLen, void* option) {
    auto ret =
        sceNpTusGetMultiUserVariableAVUserAsync(reqId, targetVirtualUserIdArray, slotId,
                                                variableArray, variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableAVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusVariableA* variableArray, u64 variableArraySize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserIdArray = {}, slotId = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetVirtualUserIdArray), slotId, fmt::ptr(variableArray),
             variableArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserIdArray || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: variableArraySize={} but arrayLen {} * sizeof(OrbisNpTusVariableA)={}",
            variableArraySize, arrayLen, static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableA));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    std::vector<std::string> vusers;
    vusers.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* d = targetVirtualUserIdArray[i].data;
        std::string name(d, strnlen(d, sizeof(targetVirtualUserIdArray[i].data)));
        if (name.empty()) {
            // An empty entry would silently fall through to account targeting.
            LOG_ERROR(Lib_NpTus, "empty virtual user at index {}", i);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
        }
        vusers.emplace_back(std::move(name));
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserVariable(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, vusers, /*ownerAccountIds=*/{},
        /*variablesOut=*/nullptr, /*variablesAOut=*/variableArray, static_cast<u64>(arrayLen), ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableForCrossSave(
    int reqId, OrbisNpAccountId targetAccountId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* outVariable, u64 outVariableSize, void* option) {
    auto ret = sceNpTusAddAndGetVariableForCrossSaveAsync(
        reqId, targetAccountId, slotId, inVariable, isLastChangedAuthor, isLastChangedDate,
        outVariable, outVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableForCrossSaveAsync(
    int reqId, OrbisNpAccountId targetAccountId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* outVariable, u64 outVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, inVariable = {}, outVariable = {}, "
             "outVariableSize = {}, option = {}",
             reqId, targetAccountId, slotId, inVariable, fmt::ptr(outVariable), outVariableSize,
             fmt::ptr(option));
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!outVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (outVariableSize != sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: outVariableSize={} but sizeof(OrbisNpTusVariableForCrossSave)={}",
                  outVariableSize, sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusAddAndGetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slotId, inVariable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/nullptr, ctx, /*variableCSOut=*/outVariable);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableForCrossSaveVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* outVariable, u64 outVariableSize, void* option) {
    auto ret = sceNpTusAddAndGetVariableForCrossSaveVUserAsync(
        reqId, targetVirtualUserId, slotId, inVariable, isLastChangedAuthor, isLastChangedDate,
        outVariable, outVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusAddAndGetVariableForCrossSaveVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s64 inVariable,
    const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* outVariable, u64 outVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, inVariable = {}, "
             "outVariable = {}, outVariableSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, inVariable,
             fmt::ptr(outVariable), outVariableSize, fmt::ptr(option));
    if (!targetVirtualUserId || !outVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (outVariableSize != sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: outVariableSize={} but sizeof(OrbisNpTusVariableForCrossSave)={}",
                  outVariableSize, sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusAddAndGetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slotId, inVariable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/nullptr, ctx, /*variableCSOut=*/outVariable);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetDataForCrossSave(int reqId, OrbisNpAccountId targetAccountId,
                                             s32 slotId,
                                             OrbisNpTusDataStatusForCrossSave* dataStatus,
                                             u64 dataStatusSize, void* data, u64 recvSize,
                                             void* option) {
    auto ret = sceNpTusGetDataForCrossSaveAsync(reqId, targetAccountId, slotId, dataStatus,
                                                dataStatusSize, data, recvSize, option);
    if (ret < 0) {
        return ret;
    }
    // Returns the size of the received data (>= 0).
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetDataForCrossSaveAsync(int reqId, OrbisNpAccountId targetAccountId,
                                                  s32 slotId,
                                                  OrbisNpTusDataStatusForCrossSave* dataStatus,
                                                  u64 dataStatusSize, void* data, u64 recvSize,
                                                  void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, dataStatus = {}, "
             "dataStatusSize = {}, data = {}, recvSize = {}, option = {}",
             reqId, targetAccountId, slotId, fmt::ptr(dataStatus), dataStatusSize, fmt::ptr(data),
             recvSize, fmt::ptr(option));
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (!dataStatus || dataStatusSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (dataStatusSize != sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: dataStatusSize={} but "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  dataStatusSize, sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    const s64 account = static_cast<s64>(targetAccountId);
    u64 offset = 0;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, account, std::string())) {
            req->xfer.Begin(slotId, account, std::string());
        }
        offset = req->xfer.recvOffset;
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        account, slotId, /*statusAOut=*/nullptr, dataStatusSize, data, data ? recvSize : 0, offset,
        ctx, /*statusOut=*/nullptr, /*statusCSOut=*/dataStatus);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceNpTusGetDataForCrossSaveVUser(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                 s32 slotId, OrbisNpTusDataStatusForCrossSave* dataStatus,
                                 u64 dataStatusSize, void* data, u64 recvSize, void* option) {
    auto ret = sceNpTusGetDataForCrossSaveVUserAsync(reqId, targetVirtualUserId, slotId, dataStatus,
                                                     dataStatusSize, data, recvSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI
sceNpTusGetDataForCrossSaveVUserAsync(int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId,
                                      s32 slotId, OrbisNpTusDataStatusForCrossSave* dataStatus,
                                      u64 dataStatusSize, void* data, u64 recvSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, dataStatus = {}, "
             "dataStatusSize = {}, data = {}, recvSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId,
             fmt::ptr(dataStatus), dataStatusSize, fmt::ptr(data), recvSize, fmt::ptr(option));
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    // NULL targetVirtualUserId is explicitly INSUFFICIENT_ARGUMENT.
    if (!targetVirtualUserId || !dataStatus || dataStatusSize == 0) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (dataStatusSize != sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: dataStatusSize={} but "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  dataStatusSize, sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    u64 offset = 0;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, 0, virtualUser)) {
            req->xfer.Begin(slotId, 0, virtualUser);
        }
        offset = req->xfer.recvOffset;
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetData(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, /*ownerAccountId=*/0,
        slotId, /*statusAOut=*/nullptr, dataStatusSize, data, data ? recvSize : 0, offset, ctx,
        /*statusOut=*/nullptr, /*statusCSOut=*/dataStatus);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsDataStatusForCrossSave(
    int reqId, s32 slotId, s32 includeSelf, s32 sortType,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    OrbisNpTusGetFriendsDataStatusOptParam* option) {
    auto ret = sceNpTusGetFriendsDataStatusForCrossSaveAsync(
        reqId, slotId, includeSelf, sortType, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsDataStatusForCrossSaveAsync(
    int reqId, s32 slotId, s32 includeSelf, s32 sortType,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    OrbisNpTusGetFriendsDataStatusOptParam* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, slotId = {}, includeSelf = {}, sortType = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, slotId, includeSelf, sortType, fmt::ptr(statusArray), statusArraySize, arrayLen,
             fmt::ptr(option));
    if (!statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSelectedFriends) {
        LOG_ERROR(Lib_NpTus, "too many entries: arrayLen={} (max {})", arrayLen,
                  TusMaxSelectedFriends);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    // Data statuses only sort by date (no value ordering).
    if (sortType < ORBIS_NP_TUS_DATASTATUS_SORTTYPE_DESCENDING_DATE ||
        sortType > ORBIS_NP_TUS_DATASTATUS_SORTTYPE_ASCENDING_DATE) {
        LOG_ERROR(Lib_NpTus, "invalid sortType {}", sortType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: statusArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  statusArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    u32 startOffset = 0;
    u32* hitsOut = nullptr;
    if (option) {
        if (option->size != sizeof(OrbisNpTusGetFriendsDataStatusOptParam)) {
            LOG_ERROR(Lib_NpTus,
                      "size mismatch: option->size={} but "
                      "sizeof(OrbisNpTusGetFriendsDataStatusOptParam)={}",
                      option->size, sizeof(OrbisNpTusGetFriendsDataStatusOptParam));
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
        }
        // startSerialRank is a 1-based rank
        if (option->startSerialRank) {
            const u32 rank = *option->startSerialRank;
            if (rank == 0) {
                LOG_ERROR(Lib_NpTus, "startSerialRank must be 1-based");
                return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
            }
            startOffset = rank - 1;
        }
        hitsOut = option->hits;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetFriendsDataStatus(
        uid, static_cast<s32>(svc), slotId, includeSelf != 0, sortType, static_cast<u32>(arrayLen),
        /*statusOut=*/nullptr, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx, startOffset,
        hitsOut, /*statusCSOut=*/statusArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsVariableForCrossSave(
    int reqId, s32 slotId, s32 includeSelf, s32 sortType,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variableArraySize, int arrayLen,
    OrbisNpTusGetFriendsVariableOptParam* option) {
    auto ret = sceNpTusGetFriendsVariableForCrossSaveAsync(
        reqId, slotId, includeSelf, sortType, variableArray, variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetFriendsVariableForCrossSaveAsync(
    int reqId, s32 slotId, s32 includeSelf, s32 sortType,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variableArraySize, int arrayLen,
    OrbisNpTusGetFriendsVariableOptParam* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, slotId = {}, includeSelf = {}, sortType = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, slotId, includeSelf, sortType, fmt::ptr(variableArray), variableArraySize,
             arrayLen, fmt::ptr(option));
    if (!variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSelectedFriends) {
        LOG_ERROR(Lib_NpTus, "too many entries: arrayLen={} (max {})", arrayLen,
                  TusMaxSelectedFriends);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (sortType < ORBIS_NP_TUS_VARIABLE_SORTTYPE_DESCENDING_DATE ||
        sortType > ORBIS_NP_TUS_VARIABLE_SORTTYPE_ASCENDING_VALUE) {
        LOG_ERROR(Lib_NpTus, "invalid sortType {}", sortType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: variableArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusVariableForCrossSave)={}",
                  variableArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    u32 startOffset = 0;
    u32* hitsOut = nullptr;
    if (option) {
        if (option->size != sizeof(OrbisNpTusGetFriendsVariableOptParam)) {
            LOG_ERROR(Lib_NpTus,
                      "size mismatch: option->size={} but "
                      "sizeof(OrbisNpTusGetFriendsVariableOptParam)={}",
                      option->size, sizeof(OrbisNpTusGetFriendsVariableOptParam));
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
        }
        // startSerialRank is a 1-based rank
        if (option->startSerialRank) {
            const u32 rank = *option->startSerialRank;
            if (rank == 0) {
                LOG_ERROR(Lib_NpTus, "startSerialRank must be 1-based");
                return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
            }
            startOffset = rank - 1;
        }
        hitsOut = option->hits;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetFriendsVariable(
        uid, static_cast<s32>(svc), slotId, includeSelf != 0, sortType, static_cast<u32>(arrayLen),
        /*variablesOut=*/nullptr, /*variablesAOut=*/nullptr, static_cast<u64>(arrayLen), ctx,
        startOffset, hitsOut, /*variablesCSOut=*/variableArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusForCrossSave(
    int reqId, OrbisNpAccountId targetAccountId, s32* slotIds,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    auto ret = sceNpTusGetMultiSlotDataStatusForCrossSaveAsync(
        reqId, targetAccountId, slotIds, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusForCrossSaveAsync(
    int reqId, OrbisNpAccountId targetAccountId, s32* slotIds,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, targetAccountId, fmt::ptr(slotIds), fmt::ptr(statusArray), statusArraySize,
             arrayLen, fmt::ptr(option));
    if (!slotIds || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: statusArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  statusArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotDataStatus(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slots, /*statusOut=*/nullptr,
        /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx, /*statusCSOut=*/statusArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusForCrossSaveVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    auto ret = sceNpTusGetMultiSlotDataStatusForCrossSaveVUserAsync(
        reqId, targetVirtualUserId, slotIds, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotDataStatusForCrossSaveVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32* slotIds,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotIds = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(statusArray), statusArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserId || !slotIds || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many slots: arrayLen={} (max {})", arrayLen,
                  TusMaxSlotsPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: statusArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  statusArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotDataStatus(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slots, /*statusOut=*/nullptr, /*statusAOut=*/nullptr,
        static_cast<u64>(arrayLen), ctx, /*statusCSOut=*/statusArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableForCrossSave(
    int reqId, OrbisNpAccountId targetAccountId, s32* slotIds,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variablesSize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotVariableForCrossSaveAsync(
        reqId, targetAccountId, slotIds, variableArray, variablesSize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableForCrossSaveAsync(
    int reqId, OrbisNpAccountId targetAccountId, s32* slotIds,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variablesSize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotIds = {}, variableArray = {}, "
             "variablesSize = {}, arrayLen = {}, option = {}",
             reqId, targetAccountId, fmt::ptr(slotIds), fmt::ptr(variableArray), variablesSize,
             arrayLen, fmt::ptr(option));
    if (!slotIds || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variablesSize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: variablesSize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusVariableForCrossSave)={}",
                  variablesSize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    const int n = arrayLen;
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        slots, /*variablesOut=*/nullptr, static_cast<u64>(n), ctx, /*variablesAOut=*/nullptr,
        static_cast<s64>(targetAccountId), /*variablesCSOut=*/variableArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableForCrossSaveVUser(
    int reqId, const OrbisNpTusVirtualUserId* virtualUserId, s32* slotIds,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variablesSize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiSlotVariableForCrossSaveVUserAsync(
        reqId, virtualUserId, slotIds, variableArray, variablesSize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiSlotVariableForCrossSaveVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* virtualUserId, s32* slotIds,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variablesSize, int arrayLen, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, virtualUserId = {}, slotIds = {}, variableArray = {}, "
             "variablesSize = {}, arrayLen = {}, option = {}",
             reqId, virtualUserId ? virtualUserId->data : "", fmt::ptr(slotIds),
             fmt::ptr(variableArray), variablesSize, arrayLen, fmt::ptr(option));
    if (!virtualUserId || !slotIds || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (arrayLen < 1 || option) {
        LOG_ERROR(Lib_NpTus, "Invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxSlotsPerRequest) {
        LOG_ERROR(Lib_NpTus, "Too many slots requested: {}", arrayLen);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_SLOTID;
    }
    if (std::any_of(slotIds, slotIds + arrayLen, [](s32 id) { return id < 0; })) {
        LOG_ERROR(Lib_NpTus, "Invalid slot ID found");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (variablesSize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: variablesSize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusVariableForCrossSave)={}",
                  variablesSize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(virtualUserId->data,
                                  strnlen(virtualUserId->data, sizeof(virtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "Invalid virtual user ID");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s32> slots(slotIds, slotIds + arrayLen);
    const int n = arrayLen;
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiSlotVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser, slots,
        /*variablesOut=*/nullptr, static_cast<u64>(n), ctx, /*variablesAOut=*/nullptr,
        /*ownerAccountId=*/0, /*variablesCSOut=*/variableArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusForCrossSave(
    int reqId, const OrbisNpAccountId* targetAccountIdArray, s32 slotId,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    auto ret = sceNpTusGetMultiUserDataStatusForCrossSaveAsync(
        reqId, targetAccountIdArray, slotId, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusForCrossSaveAsync(
    int reqId, const OrbisNpAccountId* targetAccountIdArray, s32 slotId,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountIdArray = {}, slotId = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetAccountIdArray), slotId, fmt::ptr(statusArray), statusArraySize,
             arrayLen, fmt::ptr(option));
    if (!targetAccountIdArray || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: statusArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  statusArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    // Account ids map straight to the server's owner key, no npid resolution.
    std::vector<s64> accounts;
    accounts.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        accounts.push_back(static_cast<s64>(targetAccountIdArray[i]));
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserDataStatus(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, /*virtualUsers=*/{}, accounts,
        /*statusOut=*/nullptr, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx,
        /*statusCSOut=*/statusArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusForCrossSaveVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    auto ret = sceNpTusGetMultiUserDataStatusForCrossSaveVUserAsync(
        reqId, targetVirtualUserIdArray, slotId, statusArray, statusArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserDataStatusForCrossSaveVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusDataStatusForCrossSave* statusArray, u64 statusArraySize, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserIdArray = {}, slotId = {}, statusArray = {}, "
             "statusArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetVirtualUserIdArray), slotId, fmt::ptr(statusArray),
             statusArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserIdArray || !statusArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (statusArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: statusArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusDataStatusForCrossSave)={}",
                  statusArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusDataStatusForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    std::vector<std::string> vusers;
    vusers.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* d = targetVirtualUserIdArray[i].data;
        std::string name(d, strnlen(d, sizeof(targetVirtualUserIdArray[i].data)));
        if (name.empty()) {
            // An empty entry would silently fall through to account targeting.
            LOG_ERROR(Lib_NpTus, "empty virtual user at index {}", i);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
        }
        vusers.emplace_back(std::move(name));
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserDataStatus(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, vusers, /*ownerAccountIds=*/{},
        /*statusOut=*/nullptr, /*statusAOut=*/nullptr, static_cast<u64>(arrayLen), ctx,
        /*statusCSOut=*/statusArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI
sceNpTusGetMultiUserVariableForCrossSave(int reqId, const OrbisNpAccountId* targetAccountIdArray,
                                         s32 slotId, OrbisNpTusVariableForCrossSave* variableArray,
                                         u64 variableArraySize, int arrayLen, void* option) {
    auto ret = sceNpTusGetMultiUserVariableForCrossSaveAsync(
        reqId, targetAccountIdArray, slotId, variableArray, variableArraySize, arrayLen, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableForCrossSaveAsync(
    int reqId, const OrbisNpAccountId* targetAccountIdArray, s32 slotId,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variableArraySize, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountIdArray = {}, slotId = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetAccountIdArray), slotId, fmt::ptr(variableArray),
             variableArraySize, arrayLen, fmt::ptr(option));
    if (!targetAccountIdArray || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: variableArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusVariableForCrossSave)={}",
                  variableArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    std::vector<s64> accounts;
    accounts.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        accounts.push_back(static_cast<s64>(targetAccountIdArray[i]));
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserVariable(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, /*virtualUsers=*/{}, accounts,
        /*variablesOut=*/nullptr, /*variablesAOut=*/nullptr, static_cast<u64>(arrayLen), ctx,
        /*variablesCSOut=*/variableArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableForCrossSaveVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variableArraySize, int arrayLen,
    void* option) {
    auto ret = sceNpTusGetMultiUserVariableForCrossSaveVUserAsync(
        reqId, targetVirtualUserIdArray, slotId, variableArray, variableArraySize, arrayLen,
        option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusGetMultiUserVariableForCrossSaveVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserIdArray, s32 slotId,
    OrbisNpTusVariableForCrossSave* variableArray, u64 variableArraySize, int arrayLen,
    void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserIdArray = {}, slotId = {}, variableArray = {}, "
             "variableArraySize = {}, arrayLen = {}, option = {}",
             reqId, fmt::ptr(targetVirtualUserIdArray), slotId, fmt::ptr(variableArray),
             variableArraySize, arrayLen, fmt::ptr(option));
    if (!targetVirtualUserIdArray || !variableArray) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || arrayLen < 1 || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (arrayLen > TusMaxUsersPerRequest) {
        LOG_ERROR(Lib_NpTus, "too many users: arrayLen={} (max {})", arrayLen,
                  TusMaxUsersPerRequest);
        return ORBIS_NP_COMMUNITY_ERROR_TOO_MANY_NPID;
    }
    if (variableArraySize != static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(Lib_NpTus,
                  "size mismatch: variableArraySize={} but arrayLen {} * "
                  "sizeof(OrbisNpTusVariableForCrossSave)={}",
                  variableArraySize, arrayLen,
                  static_cast<u64>(arrayLen) * sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    std::vector<std::string> vusers;
    vusers.reserve(arrayLen);
    for (int i = 0; i < arrayLen; ++i) {
        const char* d = targetVirtualUserIdArray[i].data;
        std::string name(d, strnlen(d, sizeof(targetVirtualUserIdArray[i].data)));
        if (name.empty()) {
            LOG_ERROR(Lib_NpTus, "empty virtual user at index {}", i);
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
        }
        vusers.emplace_back(std::move(name));
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusGetMultiUserVariable(
        uid, static_cast<s32>(svc), slotId, /*ownerNpIds=*/{}, vusers, /*ownerAccountIds=*/{},
        /*variablesOut=*/nullptr, /*variablesAOut=*/nullptr, static_cast<u64>(arrayLen), ctx,
        /*variablesCSOut=*/variableArray);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableForCrossSave(
    int reqId, OrbisNpAccountId targetAccountId, s32 slotId, s32 opeType, s64 variable,
    const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* resultVariable, u64 resultVariableSize, void* option) {
    auto ret = sceNpTusTryAndSetVariableForCrossSaveAsync(
        reqId, targetAccountId, slotId, opeType, variable, compareValue, isLastChangedAuthor,
        isLastChangedDate, resultVariable, resultVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableForCrossSaveAsync(
    int reqId, OrbisNpAccountId targetAccountId, s32 slotId, s32 opeType, s64 variable,
    const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* resultVariable, u64 resultVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetAccountId = {}, slotId = {}, opeType = {}, variable = {}, "
             "compareValue = {}, resultVariable = {}, resultVariableSize = {}, option = {}",
             reqId, targetAccountId, slotId, opeType, variable, fmt::ptr(compareValue),
             fmt::ptr(resultVariable), resultVariableSize, fmt::ptr(option));
    if (!resultVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (opeType < ORBIS_NP_TUS_OPETYPE_EQUAL || opeType > ORBIS_NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        LOG_ERROR(Lib_NpTus, "undefined opeType {}", opeType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_TYPE;
    }
    if (resultVariableSize != sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: resultVariableSize={} but sizeof(OrbisNpTusVariableForCrossSave)={}",
            resultVariableSize, sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusTryAndSetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), /*virtualUser=*/std::string(),
        static_cast<s64>(targetAccountId), slotId, opeType, variable, compareValue != nullptr,
        compareValue ? *compareValue : variable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/nullptr, ctx, /*variableCSOut=*/resultVariable);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableForCrossSaveVUser(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s32 opeType,
    s64 variable, const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* resultVariable, u64 resultVariableSize, void* option) {
    auto ret = sceNpTusTryAndSetVariableForCrossSaveVUserAsync(
        reqId, targetVirtualUserId, slotId, opeType, variable, compareValue, isLastChangedAuthor,
        isLastChangedDate, resultVariable, resultVariableSize, option);
    if (ret < 0) {
        return ret;
    }
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTusTryAndSetVariableForCrossSaveVUserAsync(
    int reqId, const OrbisNpTusVirtualUserId* targetVirtualUserId, s32 slotId, s32 opeType,
    s64 variable, const s64* compareValue, const OrbisNpAccountId* isLastChangedAuthor,
    const Libraries::Rtc::OrbisRtcTick* isLastChangedDate,
    OrbisNpTusVariableForCrossSave* resultVariable, u64 resultVariableSize, void* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {}, targetVirtualUserId = {}, slotId = {}, opeType = {}, variable = {}, "
             "compareValue = {}, resultVariable = {}, resultVariableSize = {}, option = {}",
             reqId, targetVirtualUserId ? targetVirtualUserId->data : "", slotId, opeType, variable,
             fmt::ptr(compareValue), fmt::ptr(resultVariable), resultVariableSize,
             fmt::ptr(option));
    if (!targetVirtualUserId || !resultVariable) {
        LOG_ERROR(Lib_NpTus, "insufficient argument");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (option || slotId < 0) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (opeType < ORBIS_NP_TUS_OPETYPE_EQUAL || opeType > ORBIS_NP_TUS_OPETYPE_LESS_OR_EQUAL) {
        LOG_ERROR(Lib_NpTus, "undefined opeType {}", opeType);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_TYPE;
    }
    if (resultVariableSize != sizeof(OrbisNpTusVariableForCrossSave)) {
        LOG_ERROR(
            Lib_NpTus,
            "size mismatch: resultVariableSize={} but sizeof(OrbisNpTusVariableForCrossSave)={}",
            resultVariableSize, sizeof(OrbisNpTusVariableForCrossSave));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    const std::string virtualUser(
        targetVirtualUserId->data,
        strnlen(targetVirtualUserId->data, sizeof(targetVirtualUserId->data)));
    if (virtualUser.empty()) {
        LOG_ERROR(Lib_NpTus, "invalid argument");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }
    const bool hasAuthorCheck = isLastChangedAuthor != nullptr;
    const bool hasDateCheck = isLastChangedDate != nullptr;

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TusTryAndSetVariable(
        uid, static_cast<s32>(svc), /*ownerNpId=*/std::string(), virtualUser,
        /*ownerAccountId=*/0, slotId, opeType, variable, compareValue != nullptr,
        compareValue ? *compareValue : variable, hasAuthorCheck,
        hasAuthorCheck ? static_cast<s64>(*isLastChangedAuthor) : 0,
        /*isLastChangedAuthorNpId=*/std::string(), hasDateCheck,
        hasDateCheck ? isLastChangedDate->tick : 0, /*variableOut=*/nullptr,
        /*variableAOut=*/nullptr, ctx, /*variableCSOut=*/resultVariable);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

//***********************************
// TSS functions
//***********************************
s32 PS4_SYSV_ABI sceNpTssGetDataAsync(int reqId, s32 slotId, OrbisNpTssDataStatus* dataStatus,
                                      u64 dataStatusSize, void* data, u64 recvSize,
                                      OrbisNpTssGetDataOptParam* option) {
    LOG_INFO(Lib_NpTus,
             "reqId = {:#x}, slotId = {}, dataStatus = {}, dataStatusSize = {}, data = {}, "
             "recvSize = {}, option = {}",
             reqId, slotId, fmt::ptr(dataStatus), dataStatusSize, fmt::ptr(data), recvSize,
             fmt::ptr(option));
    if (!dataStatus) {
        LOG_ERROR(Lib_NpTus, "insufficient argument: dataStatus is NULL");
        return ORBIS_NP_COMMUNITY_ERROR_INSUFFICIENT_ARGUMENT;
    }
    if (dataStatusSize != sizeof(OrbisNpTssDataStatus)) {
        LOG_ERROR(Lib_NpTus, "size mismatch: dataStatusSize={} but sizeof(OrbisNpTssDataStatus)={}",
                  dataStatusSize, sizeof(OrbisNpTssDataStatus));
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
    }
    if (slotId < 0 || slotId > TssMaxSlotId) {
        LOG_ERROR(Lib_NpTus, "invalid slot id {} (valid 0-{})", slotId, TssMaxSlotId);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    bool hasOffset = false, hasLastByte = false, hasIfParam = false;
    u64 offset = 0, lastByte = 0, ifLastModified = 0;
    s32 ifType = 0;
    if (option) {
        if (option->size != sizeof(OrbisNpTssGetDataOptParam)) {
            LOG_ERROR(Lib_NpTus,
                      "size mismatch: option->size={} but sizeof(OrbisNpTssGetDataOptParam)={}",
                      option->size, sizeof(OrbisNpTssGetDataOptParam));
            return ORBIS_NP_COMMUNITY_ERROR_INVALID_ALIGNMENT;
        }
        if (option->offset) {
            hasOffset = true;
            offset = *option->offset;
        }
        if (option->lastByte) {
            hasLastByte = true;
            lastByte = *option->lastByte;
        }
        if (option->ifParam) {
            hasIfParam = true;
            ifType = static_cast<s32>(option->ifParam->ifType);
            ifLastModified = option->ifParam->lastModified.tick;
        }
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    u64 startOffset = offset;
    {
        std::lock_guard lock(g_mutex);
        if (!req->xfer.SameTarget(slotId, 0, std::string())) {
            req->xfer.Begin(slotId, 0, std::string());
        } else if (!hasOffset) {
            hasOffset = true;
            startOffset = req->xfer.recvOffset;
        }
        if (data) {
            req->xfer.recvOffset += recvSize;
        }
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TssGetData(
        uid, static_cast<s32>(svc), slotId, hasOffset, startOffset, hasLastByte, lastByte,
        hasIfParam, ifType, ifLastModified, dataStatus, data, data ? recvSize : 0, ctx);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTssGetData(int reqId, s32 slotId, OrbisNpTssDataStatus* dataStatus,
                                 u64 dataStatusSize, void* data, u64 recvSize,
                                 OrbisNpTssGetDataOptParam* option) {
    auto ret =
        sceNpTssGetDataAsync(reqId, slotId, dataStatus, dataStatusSize, data, recvSize, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTssGetSmallStorageAsync(int reqId, void* data, u64 maxSize,
                                              u64* contentLength, void* option) {
    LOG_INFO(Lib_NpTus, "reqId = {:#x}, data = {}, maxSize = {}, contentLength = {}, option = {}",
             reqId, fmt::ptr(data), maxSize, fmt::ptr(contentLength), fmt::ptr(option));
    if (option) {
        LOG_ERROR(Lib_NpTus, "invalid argument: option must be NULL");
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }
    if (maxSize > TssMaxSize) {
        LOG_ERROR(Lib_NpTus, "maxSize {} exceeds SCE_NP_TSS_MAX_SIZE {}", maxSize, TssMaxSize);
        return ORBIS_NP_COMMUNITY_ERROR_INVALID_ARGUMENT;
    }

    NpTusRequest* req = nullptr;
    u32 svc = 0;
    s32 uid = -1;
    std::string self;
    if (auto ret = ResolveTus(reqId, &req, &svc, &uid, &self); ret < 0) {
        return ret;
    }

    auto ctx = std::make_shared<TusRequestCtx>();
    req->ctx = ctx;
    s32 submit = Libraries::Np::NpHandler::GetInstance().TssGetData(
        uid, static_cast<s32>(svc), /*slotId=*/0, /*hasOffset=*/false, 0, /*hasLastByte=*/false, 0,
        /*hasIfParam=*/false, 0, 0, /*statusOut=*/nullptr, data, data ? maxSize : 0, ctx,
        /*contentLengthOut=*/contentLength);
    if (submit < 0) {
        return submit;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTssGetSmallStorage(int reqId, void* data, u64 maxSize, u64* contentLength,
                                         void* option) {
    auto ret = sceNpTssGetSmallStorageAsync(reqId, data, maxSize, contentLength, option);
    if (ret < 0) {
        return ret;
    }
    // Returns 0 on normal termination.
    if (auto wait = sceNpTusWaitAsync(reqId, &ret); wait < 0) {
        return wait;
    }
    return ret;
}

s32 PS4_SYSV_ABI sceNpTssGetStorageAsync(int reqId) {
    LOG_ERROR(Lib_NpTus, "(STUBBED) called, faking async completion");
    return FakeAsyncComplete(reqId);
}

s32 PS4_SYSV_ABI sceNpTssGetStorage() {
    LOG_ERROR(Lib_NpTus, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusChangeModeForOtherSaveDataOwners() {
    LOG_ERROR(Lib_NpTus, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusCreateTitleCtx() {
    LOG_ERROR(Lib_NpTus, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetThreadParam() {
    LOG_ERROR(Lib_NpTus, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpTusSetTimeout() {
    LOG_ERROR(Lib_NpTus, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceNpTus", 1, "libSceNpTus");
    lib.Export<&sceNpTssCreateNpTitleCtx>("sRVb2Cf0GHg");
    lib.Export<&sceNpTssCreateNpTitleCtxA>("lBtrk+7lk14");
    lib.Export<&sceNpTssGetData>("-SUR+UoLS6c");
    lib.Export<&sceNpTssGetDataAsync>("DS2yu3Sjj1o");
    lib.Export<&sceNpTssGetSmallStorage>("lL+Z3zCKNTs");
    lib.Export<&sceNpTssGetSmallStorageAsync>("f2Pe4LGS2II");
    lib.Export<&sceNpTssGetStorage>("IVSbAEOxJ6I");
    lib.Export<&sceNpTssGetStorageAsync>("k5NZIzggbuk");
    lib.Export<&sceNpTusAbortRequest>("2eq1bMwgZYo");
    lib.Export<&sceNpTusAddAndGetVariable>("cRVmNrJDbG8");
    lib.Export<&sceNpTusAddAndGetVariableA>("wPFah4-5Xec");
    lib.Export<&sceNpTusAddAndGetVariableAAsync>("2dB427dT3Iw");
    lib.Export<&sceNpTusAddAndGetVariableAsync>("Q2UmHdK04c8");
    lib.Export<&sceNpTusAddAndGetVariableAVUser>("Nt1runsPVJc");
    lib.Export<&sceNpTusAddAndGetVariableAVUserAsync>("GjlEgLCh4DY");
    lib.Export<&sceNpTusAddAndGetVariableForCrossSave>("EPeq43CQKxY");
    lib.Export<&sceNpTusAddAndGetVariableForCrossSaveAsync>("mXZi1D2xwZE");
    lib.Export<&sceNpTusAddAndGetVariableForCrossSaveVUser>("4VLlu7EIjzk");
    lib.Export<&sceNpTusAddAndGetVariableForCrossSaveVUserAsync>("6Lu9geO5TiA");
    lib.Export<&sceNpTusAddAndGetVariableVUser>("ukr6FBSrkJw");
    lib.Export<&sceNpTusAddAndGetVariableVUserAsync>("lliK9T6ylJg");
    lib.Export<&sceNpTusChangeModeForOtherSaveDataOwners>("wjNhItL2wzg");
    lib.Export<&sceNpTusCreateNpTitleCtx>("BIkMmUfNKWM");
    lib.Export<&sceNpTusCreateNpTitleCtxA>("1n-dGukBgnY");
    lib.Export<&sceNpTusCreateRequest>("3bh2aBvvmvM");
    lib.Export<&sceNpTusCreateTitleCtx>("hhy8+oecGac");
    lib.Export<&sceNpTusDeleteMultiSlotData>("0DT5bP6YzBo");
    lib.Export<&sceNpTusDeleteMultiSlotDataA>("iXzUOM9sXU0");
    lib.Export<&sceNpTusDeleteMultiSlotDataAAsync>("6-+Yqc-NppQ");
    lib.Export<&sceNpTusDeleteMultiSlotDataAsync>("OCozl1ZtxRY");
    lib.Export<&sceNpTusDeleteMultiSlotDataVUser>("xutwCvsydkk");
    lib.Export<&sceNpTusDeleteMultiSlotDataVUserAsync>("zDeH4tr+0cQ");
    lib.Export<&sceNpTusDeleteMultiSlotVariable>("mYhbiRtkE1Y");
    lib.Export<&sceNpTusDeleteMultiSlotVariableA>("pwnE9Oa1uF8");
    lib.Export<&sceNpTusDeleteMultiSlotVariableAAsync>("NQIw7tzo0Ow");
    lib.Export<&sceNpTusDeleteMultiSlotVariableAsync>("0nDVqcYECoM");
    lib.Export<&sceNpTusDeleteMultiSlotVariableVUser>("o02Mtf8G6V0");
    lib.Export<&sceNpTusDeleteMultiSlotVariableVUserAsync>("WCzd3cxhubo");
    lib.Export<&sceNpTusDeleteNpTitleCtx>("H3uq7x0sZOI");
    lib.Export<&sceNpTusDeleteRequest>("CcIH40dYS88");
    lib.Export<&sceNpTusGetData>("XOzszO4ONWU");
    lib.Export<&sceNpTusGetDataA>("yWEHUFkY1qI");
    lib.Export<&sceNpTusGetDataAAsync>("xzG8mG9YlKY");
    lib.Export<&sceNpTusGetDataAsync>("uHtKS5V1T5k");
    lib.Export<&sceNpTusGetDataAVUser>("iaH+Sxlw32k");
    lib.Export<&sceNpTusGetDataAVUserAsync>("uoFvgzwawAY");
    lib.Export<&sceNpTusGetDataForCrossSave>("1TE3OvH61qo");
    lib.Export<&sceNpTusGetDataForCrossSaveAsync>("CFPx3eyaT34");
    lib.Export<&sceNpTusGetDataForCrossSaveVUser>("-LxFGYCJwww");
    lib.Export<&sceNpTusGetDataForCrossSaveVUserAsync>("B7rBR0CoYLI");
    lib.Export<&sceNpTusGetDataVUser>("GQHCksS7aLs");
    lib.Export<&sceNpTusGetDataVUserAsync>("5R6kI-8f+Hk");
    lib.Export<&sceNpTusGetFriendsDataStatus>("DXigwIBTjWE");
    lib.Export<&sceNpTusGetFriendsDataStatusA>("yixh7HDKWfk");
    lib.Export<&sceNpTusGetFriendsDataStatusAAsync>("OheijxY5RYE");
    lib.Export<&sceNpTusGetFriendsDataStatusAsync>("LUwvy0MOSqw");
    lib.Export<&sceNpTusGetFriendsDataStatusForCrossSave>("TDoqRD+CE+M");
    lib.Export<&sceNpTusGetFriendsDataStatusForCrossSaveAsync>("68B6XDgSANk");
    lib.Export<&sceNpTusGetFriendsVariable>("cy+pAALkHp8");
    lib.Export<&sceNpTusGetFriendsVariableA>("C8TY-UnQoXg");
    lib.Export<&sceNpTusGetFriendsVariableAAsync>("wrImtTqUSGM");
    lib.Export<&sceNpTusGetFriendsVariableAsync>("YFYWOwYI6DY");
    lib.Export<&sceNpTusGetFriendsVariableForCrossSave>("mD6s8HtMdpk");
    lib.Export<&sceNpTusGetFriendsVariableForCrossSaveAsync>("FabW3QpY3gQ");

    lib.Export<&sceNpTusGetMultiSlotDataStatus>("pgcNwFHoOL4");
    lib.Export<&sceNpTusGetMultiSlotDataStatusA>("833Y2TnyonE");
    lib.Export<&sceNpTusGetMultiSlotDataStatusAAsync>("7uLPqiNvNLc");
    lib.Export<&sceNpTusGetMultiSlotDataStatusAsync>("Qyek420uZmM");
    lib.Export<&sceNpTusGetMultiSlotDataStatusAVUser>("azmjx3jBAZA");
    lib.Export<&sceNpTusGetMultiSlotDataStatusAVUserAsync>("668Ij9MYKEU");
    lib.Export<&sceNpTusGetMultiSlotDataStatusForCrossSave>("DgpRToHWN40");
    lib.Export<&sceNpTusGetMultiSlotDataStatusForCrossSaveAsync>("LQ6CoHcp+ug");
    lib.Export<&sceNpTusGetMultiSlotDataStatusForCrossSaveVUser>("KBfBmtxCdmI");
    lib.Export<&sceNpTusGetMultiSlotDataStatusForCrossSaveVUserAsync>("4UF2uu2eDCo");
    lib.Export<&sceNpTusGetMultiSlotDataStatusVUser>("NGCeFUl5ckM");
    lib.Export<&sceNpTusGetMultiSlotDataStatusVUserAsync>("bHWFSg6jvXc");
    lib.Export<&sceNpTusGetMultiSlotVariable>("F+eQlfcka98");
    lib.Export<&sceNpTusGetMultiSlotVariableA>("GDXlRTxgd+M");
    lib.Export<&sceNpTusGetMultiSlotVariableAAsync>("2BnPSY1Oxd8");
    lib.Export<&sceNpTusGetMultiSlotVariableAsync>("bcPB2rnhQqo");
    lib.Export<&sceNpTusGetMultiSlotVariableAVUser>("AsziNQ9X2uk");
    lib.Export<&sceNpTusGetMultiSlotVariableAVUserAsync>("y-DJK+d+leg");
    lib.Export<&sceNpTusGetMultiSlotVariableForCrossSave>("m9XZnxw9AmE");
    lib.Export<&sceNpTusGetMultiSlotVariableForCrossSaveAsync>("DFlBYT+Lm2I");
    lib.Export<&sceNpTusGetMultiSlotVariableForCrossSaveVUser>("wTuuw4-6HI8");
    lib.Export<&sceNpTusGetMultiSlotVariableForCrossSaveVUserAsync>("DPcu0qWsd7Q");
    lib.Export<&sceNpTusGetMultiSlotVariableVUser>("uFxVYJEkcmc");
    lib.Export<&sceNpTusGetMultiSlotVariableVUserAsync>("qp-rTrq1klk");
    lib.Export<&sceNpTusGetMultiUserDataStatus>("NvHjFkx2rnU");
    lib.Export<&sceNpTusGetMultiUserDataStatusA>("lxNDPDnWfMc");
    lib.Export<&sceNpTusGetMultiUserDataStatusAAsync>("kt+k6jegYZ8");
    lib.Export<&sceNpTusGetMultiUserDataStatusAsync>("0zkr0T+NYvI");
    lib.Export<&sceNpTusGetMultiUserDataStatusAVUser>("fJU2TZId210");
    lib.Export<&sceNpTusGetMultiUserDataStatusAVUserAsync>("WBh3zfrjS38");
    lib.Export<&sceNpTusGetMultiUserDataStatusForCrossSave>("cVeBif6zdZ4");
    lib.Export<&sceNpTusGetMultiUserDataStatusForCrossSaveAsync>("lq0Anwhj0wY");
    lib.Export<&sceNpTusGetMultiUserDataStatusForCrossSaveVUser>("w-c7U0MW2KY");
    lib.Export<&sceNpTusGetMultiUserDataStatusForCrossSaveVUserAsync>("H6sQJ99usfE");
    lib.Export<&sceNpTusGetMultiUserDataStatusVUser>("xwJIlK0bHgA");
    lib.Export<&sceNpTusGetMultiUserDataStatusVUserAsync>("I5dlIKkHNkQ");
    lib.Export<&sceNpTusGetMultiUserVariable>("6G9+4eIb+cY");
    lib.Export<&sceNpTusGetMultiUserVariableA>("Gjixv5hqRVY");
    lib.Export<&sceNpTusGetMultiUserVariableAAsync>("eGunerNP9n0");
    lib.Export<&sceNpTusGetMultiUserVariableAsync>("YRje5yEXS0U");
    lib.Export<&sceNpTusGetMultiUserVariableAVUser>("fVvocpq4mG4");
    lib.Export<&sceNpTusGetMultiUserVariableAVUserAsync>("V8ZA3hHrAbw");
    lib.Export<&sceNpTusGetMultiUserVariableForCrossSave>("Q5uQeScvTPE");
    lib.Export<&sceNpTusGetMultiUserVariableForCrossSaveAsync>("oZ8DMeTU-50");
    lib.Export<&sceNpTusGetMultiUserVariableForCrossSaveVUser>("Djuj2+1VNL0");
    lib.Export<&sceNpTusGetMultiUserVariableForCrossSaveVUserAsync>("82RP7itI-zI");
    lib.Export<&sceNpTusGetMultiUserVariableVUser>("zB0vaHTzA6g");
    lib.Export<&sceNpTusGetMultiUserVariableVUserAsync>("xZXQuNSTC6o");
    lib.Export<&sceNpTusPollAsync>("t7b6dmpQNiI");
    lib.Export<&sceNpTusSetData>("4NrufkNCkiE");
    lib.Export<&sceNpTusSetDataA>("VzxN3tOouj8");
    lib.Export<&sceNpTusSetDataAAsync>("4u58d6g6uwU");
    lib.Export<&sceNpTusSetDataAsync>("G68xdfQuiyU");
    lib.Export<&sceNpTusSetDataAVUser>("kbWqOt3QjKU");
    lib.Export<&sceNpTusSetDataAVUserAsync>("Fmx4tapJGzo");
    lib.Export<&sceNpTusSetDataVUser>("+RhzSuuXwxo");
    lib.Export<&sceNpTusSetDataVUserAsync>("E4BCVfx-YfM");
    lib.Export<&sceNpTusSetMultiSlotVariable>("c6aYoa47YgI");
    lib.Export<&sceNpTusSetMultiSlotVariableA>("cf-WMA0jYCc");
    lib.Export<&sceNpTusSetMultiSlotVariableAAsync>("ypMObSwfcns");
    lib.Export<&sceNpTusSetMultiSlotVariableAsync>("5J9GGMludxY");
    lib.Export<&sceNpTusSetMultiSlotVariableVUser>("1Cz0hTJFyh4");
    lib.Export<&sceNpTusSetMultiSlotVariableVUserAsync>("CJAxTxQdwHM");
    lib.Export<&sceNpTusSetThreadParam>("6GKDdRCFx8c");

    lib.Export<&sceNpTusSetTimeout>("KMlHj+tgfdQ");
    lib.Export<&sceNpTusTryAndSetVariable>("ukC55HsotJ4");
    lib.Export<&sceNpTusTryAndSetVariableA>("0up4MP1wNtc");
    lib.Export<&sceNpTusTryAndSetVariableAAsync>("bGTjTkHPHTE");
    lib.Export<&sceNpTusTryAndSetVariableAsync>("xQfR51i4kck");
    lib.Export<&sceNpTusTryAndSetVariableAVUser>("oGIcxlUabSA");
    lib.Export<&sceNpTusTryAndSetVariableAVUserAsync>("uf77muc5Bog");
    lib.Export<&sceNpTusTryAndSetVariableForCrossSave>("MGvSJEHwyL8");
    lib.Export<&sceNpTusTryAndSetVariableForCrossSaveAsync>("JKGYZ2F1yT8");
    lib.Export<&sceNpTusTryAndSetVariableForCrossSaveVUser>("fcCwKpi4CbU");
    lib.Export<&sceNpTusTryAndSetVariableForCrossSaveVUserAsync>("CjVIpztpTNc");
    lib.Export<&sceNpTusTryAndSetVariableVUser>("ZbitD262GhY");
    lib.Export<&sceNpTusTryAndSetVariableVUserAsync>("trZ6QGW6jHs");
    lib.Export<&sceNpTusWaitAsync>("hYPJFWzFPjA");

    auto& lib_compat = module.AddLibrary("libSceNpTusCompat", 1, "libSceNpTus");
    lib_compat.Export<&sceNpTssCreateNpTitleCtx>("sRVb2Cf0GHg");
    lib_compat.Export<&sceNpTusAddAndGetVariable>("cRVmNrJDbG8");
    lib_compat.Export<&sceNpTusAddAndGetVariableAsync>("Q2UmHdK04c8");
    lib_compat.Export<&sceNpTusAddAndGetVariableVUser>("ukr6FBSrkJw");
    lib_compat.Export<&sceNpTusAddAndGetVariableVUserAsync>("lliK9T6ylJg");
    lib_compat.Export<&sceNpTusCreateNpTitleCtx>("BIkMmUfNKWM");
    lib_compat.Export<&sceNpTusDeleteMultiSlotData>("0DT5bP6YzBo");
    lib_compat.Export<&sceNpTusDeleteMultiSlotDataAsync>("OCozl1ZtxRY");
    lib_compat.Export<&sceNpTusDeleteMultiSlotVariable>("mYhbiRtkE1Y");
    lib_compat.Export<&sceNpTusDeleteMultiSlotVariableAsync>("0nDVqcYECoM");
    lib_compat.Export<&sceNpTusGetData>("XOzszO4ONWU");
    lib_compat.Export<&sceNpTusGetDataAsync>("uHtKS5V1T5k");
    lib_compat.Export<&sceNpTusGetDataVUser>("GQHCksS7aLs");
    lib_compat.Export<&sceNpTusGetDataVUserAsync>("5R6kI-8f+Hk");
    lib_compat.Export<&sceNpTusGetFriendsDataStatus>("DXigwIBTjWE");
    lib_compat.Export<&sceNpTusGetFriendsDataStatusAsync>("LUwvy0MOSqw");
    lib_compat.Export<&sceNpTusGetFriendsVariable>("cy+pAALkHp8");
    lib_compat.Export<&sceNpTusGetFriendsVariableAsync>("YFYWOwYI6DY");
    lib_compat.Export<&sceNpTusGetMultiSlotDataStatus>("pgcNwFHoOL4");
    lib_compat.Export<&sceNpTusGetMultiSlotDataStatusAsync>("Qyek420uZmM");
    lib_compat.Export<&sceNpTusGetMultiSlotDataStatusVUser>("NGCeFUl5ckM");
    lib_compat.Export<&sceNpTusGetMultiSlotDataStatusVUserAsync>("bHWFSg6jvXc");
    lib_compat.Export<&sceNpTusGetMultiSlotVariable>("F+eQlfcka98");
    lib_compat.Export<&sceNpTusGetMultiSlotVariableAsync>("bcPB2rnhQqo");
    lib_compat.Export<&sceNpTusGetMultiSlotVariableVUser>("uFxVYJEkcmc");
    lib_compat.Export<&sceNpTusGetMultiSlotVariableVUserAsync>("qp-rTrq1klk");
    lib_compat.Export<&sceNpTusGetMultiUserDataStatus>("NvHjFkx2rnU");
    lib_compat.Export<&sceNpTusGetMultiUserDataStatusAsync>("0zkr0T+NYvI");
    lib_compat.Export<&sceNpTusGetMultiUserDataStatusVUser>("xwJIlK0bHgA");
    lib_compat.Export<&sceNpTusGetMultiUserDataStatusVUserAsync>("I5dlIKkHNkQ");
    lib_compat.Export<&sceNpTusGetMultiUserVariable>("6G9+4eIb+cY");
    lib_compat.Export<&sceNpTusGetMultiUserVariableAsync>("YRje5yEXS0U");
    lib_compat.Export<&sceNpTusGetMultiUserVariableVUser>("zB0vaHTzA6g");
    lib_compat.Export<&sceNpTusGetMultiUserVariableVUserAsync>("xZXQuNSTC6o");
    lib_compat.Export<&sceNpTusSetData>("4NrufkNCkiE");
    lib_compat.Export<&sceNpTusSetDataAsync>("G68xdfQuiyU");
    lib_compat.Export<&sceNpTusSetDataVUser>("+RhzSuuXwxo");
    lib_compat.Export<&sceNpTusSetDataVUserAsync>("E4BCVfx-YfM");
    lib_compat.Export<&sceNpTusSetMultiSlotVariable>("c6aYoa47YgI");
    lib_compat.Export<&sceNpTusSetMultiSlotVariableAsync>("5J9GGMludxY");
    lib_compat.Export<&sceNpTusTryAndSetVariable>("ukC55HsotJ4");
    lib_compat.Export<&sceNpTusTryAndSetVariableAsync>("xQfR51i4kck");
    lib_compat.Export<&sceNpTusTryAndSetVariableVUser>("ZbitD262GhY");
    lib_compat.Export<&sceNpTusTryAndSetVariableVUserAsync>("trZ6QGW6jHs");
}

} // namespace Libraries::Np::NpTus