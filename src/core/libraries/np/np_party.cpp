// SPDX-FileCopyrightText: Copyright 2025-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "common/logging/log.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/np/np_error.h"
#include "core/libraries/np/np_party.h"

namespace Libraries::Np::NpParty {

s32 PS4_SYSV_ABI sceNpPartyCheckCallback() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyCreate() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyCreateA() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetId() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetMemberInfo() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_NP_PARTY_ERROR_NOT_IN_PARTY;
}

s32 PS4_SYSV_ABI sceNpPartyGetMemberInfoA() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_NP_PARTY_ERROR_NOT_IN_PARTY;
}

s32 PS4_SYSV_ABI sceNpPartyGetMembers() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_NP_PARTY_ERROR_NOT_IN_PARTY;
}

s32 PS4_SYSV_ABI sceNpPartyGetMembersA() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_NP_PARTY_ERROR_NOT_IN_PARTY;
}

s32 PS4_SYSV_ABI sceNpPartyGetMemberSessionInfo() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetMemberVoiceInfo() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetState(OrbisNpPartyState* state) {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    *state = OrbisNpPartyState::NotInParty;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetStateAsUser() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetStateAsUserA() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyGetVoiceChatPriority() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyInitialize() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyJoin() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyLeave() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyRegisterHandler() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyRegisterHandlerA() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyRegisterPrivateHandler() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartySendBinaryMessage() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartySetVoiceChatPriority() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyShowInvitationList() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyShowInvitationListA() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyTerminate() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceNpPartyUnregisterPrivateHandler() {
    LOG_ERROR(Lib_NpParty, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceNpParty", 1, "libSceNpParty");
    lib.Export<&sceNpPartyCheckCallback>("3e4k2mzLkmc");
    lib.Export<&sceNpPartyCreate>("nOZRy-slBoA");
    lib.Export<&sceNpPartyCreateA>("XQSUbbnpPBA");
    lib.Export<&sceNpPartyGetId>("DRA3ay-1DFQ");
    lib.Export<&sceNpPartyGetMemberInfo>("F1P+-wpxQow");
    lib.Export<&sceNpPartyGetMemberInfoA>("v2RYVGrJDkM");
    lib.Export<&sceNpPartyGetMembers>("T2UOKf00ZN0");
    lib.Export<&sceNpPartyGetMembersA>("TaNw7W25QJw");
    lib.Export<&sceNpPartyGetMemberSessionInfo>("4gOMfNYzllw");
    lib.Export<&sceNpPartyGetMemberVoiceInfo>("EKi1jx59SP4");
    lib.Export<&sceNpPartyGetState>("aEzKdJzATZ0");
    lib.Export<&sceNpPartyGetStateAsUser>("o7grRhiGHYI");
    lib.Export<&sceNpPartyGetStateAsUserA>("EjyAI+QNgFw");
    lib.Export<&sceNpPartyGetVoiceChatPriority>("-lc6XZnQXvM");
    lib.Export<&sceNpPartyInitialize>("lhYCTQmBkds");
    lib.Export<&sceNpPartyJoin>("RXNCDw2GDEg");
    lib.Export<&sceNpPartyLeave>("J8jAi-tfJHc");
    lib.Export<&sceNpPartyRegisterHandler>("kA88gbv71ao");
    lib.Export<&sceNpPartyRegisterHandlerA>("+v4fVHMwFWc");
    lib.Export<&sceNpPartyRegisterPrivateHandler>("zo4G5WWYpKg");
    lib.Export<&sceNpPartySendBinaryMessage>("U6VdUe-PNAY");
    lib.Export<&sceNpPartySetVoiceChatPriority>("nazKyHygHhY");
    lib.Export<&sceNpPartyShowInvitationList>("-MFiL7hEnPE");
    lib.Export<&sceNpPartyShowInvitationListA>("yARHEYLajs0");
    lib.Export<&sceNpPartyTerminate>("oLYkibiHqRA");
    lib.Export<&sceNpPartyUnregisterPrivateHandler>("zQ7gIvt11Pc");

    auto& lib_compat = module.AddLibrary("libSceNpPartyCompat", 1, "libSceNpParty");
    lib_compat.Export<&sceNpPartyCreate>("nOZRy-slBoA");
    lib_compat.Export<&sceNpPartyGetMemberInfo>("F1P+-wpxQow");
    lib_compat.Export<&sceNpPartyGetMembers>("T2UOKf00ZN0");
    lib_compat.Export<&sceNpPartyGetStateAsUser>("o7grRhiGHYI");
    lib_compat.Export<&sceNpPartyRegisterHandler>("kA88gbv71ao");
    lib_compat.Export<&sceNpPartyShowInvitationList>("-MFiL7hEnPE");
}

} // namespace Libraries::Np::NpParty