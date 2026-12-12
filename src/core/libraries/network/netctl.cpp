// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef WIN32
#define _WINSOCK_DEPRECATED_NO_WARNINGS
#include <Ws2tcpip.h>
#include <iphlpapi.h>
#include <winsock2.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#endif

#include <cstring>
#include <common/singleton.h>
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/libs.h"
#include "core/libraries/net/net.h"
#include "core/libraries/net/net_util.h"
#include "core/libraries/network/net_ctl_codes.h"
#include "core/libraries/network/netctl.h"

namespace Libraries::NetCtl {

static NetCtlInternal netctl;

int PS4_SYSV_ABI sceNetBweCheckCallbackIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweClearEventIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweFinishInternetConnectionTestIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweGetInfoIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweRegisterCallbackIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweSetInternetConnectionTestResultIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweStartInternetConnectionTestBandwidthTestIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweStartInternetConnectionTestIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetBweUnregisterCallbackIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetInfoV6() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetResultV6() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetStateV6() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallbackV6() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallbackV6() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlCheckCallback() {
    netctl.CheckCallback();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlCheckCallbackForLibIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlClearEventForLibIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlClearEventIpcInt(int eventType) {
    LOG_DEBUG(Lib_NetCtl, "eventType={}", eventType);
    netctl.ClearIpcEvent(eventType);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlConnectConfIpcInt(const void* conf) {
    LOG_DEBUG(Lib_NetCtl, "called");
    if (conf == nullptr) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    u64 conf_size = 0;
    std::memcpy(&conf_size, conf, sizeof(conf_size));
    if (conf_size != 0x5b8) {
        return ORBIS_NET_CTL_ERROR_INVALID_CONF;
    }
    netctl.Connect();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlConnectIpcInt() {
    LOG_DEBUG(Lib_NetCtl, "called");
    netctl.Connect();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlConnectWithRetryIpcInt() {
    LOG_DEBUG(Lib_NetCtl, "called");
    netctl.Connect();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlDisableBandwidthManagementIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlDisconnectIpcInt() {
    LOG_DEBUG(Lib_NetCtl, "called");
    netctl.Disconnect();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlEnableBandwidthManagementIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetBandwidthInfoIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetEtherLinkMode(u32* mode) {
    if (mode == nullptr) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    *mode = EmulatorSettings.IsConnectedToNetwork() ? 1U : 0U;
    LOG_DEBUG(Lib_NetCtl, "mode={}", *mode);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetIfStat() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetInfo(int code, OrbisNetCtlInfo* info) {
    LOG_DEBUG(Lib_NetCtl, "code = {}", code);
    if (!info) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    if (!EmulatorSettings.IsConnectedToNetwork() ||
        netctl.GetState() != ORBIS_NET_CTL_STATE_IPOBTAINED) {
        return ORBIS_NET_CTL_ERROR_NOT_CONNECTED;
    }

    auto* netinfo = Common::Singleton<NetUtil::NetUtilInternal>::Instance();

    switch (code) {
    case ORBIS_NET_CTL_INFO_DEVICE:
        info->device = ORBIS_NET_CTL_DEVICE_WIRED;
        break;
    case ORBIS_NET_CTL_INFO_ETHER_ADDR: {
        netinfo->RetrieveEthernetAddr();
        memcpy(info->ether_addr.data, netinfo->GetEthernetAddr().data(), 6);
    } break;
    case ORBIS_NET_CTL_INFO_MTU:
        info->mtu = 1500; // default value
        break;
    case ORBIS_NET_CTL_INFO_LINK:
        info->link = EmulatorSettings.IsConnectedToNetwork() ? ORBIS_NET_CTL_LINK_CONNECTED
                                                             : ORBIS_NET_CTL_LINK_DISCONNECTED;
        break;
    case ORBIS_NET_CTL_INFO_IP_ADDRESS: {
        if (!netinfo->RetrieveIp()) {
            return ORBIS_NET_CTL_ERROR_NOT_CONNECTED;
        }
        strncpy(info->ip_address, netinfo->GetIp().c_str(), sizeof(info->ip_address));
        break;
    }
    case ORBIS_NET_CTL_INFO_NETMASK: {
        auto success = netinfo->RetrieveNetmask();
        if (success) {
            strncpy(info->netmask, netinfo->GetNetmask().data(), sizeof(info->netmask));
            LOG_DEBUG(Lib_NetCtl, "netmask: {}", info->netmask);
        } else {
            LOG_WARNING(Lib_NetCtl, "netmask: failed to retrieve");
        }
        break;
    }
    case ORBIS_NET_CTL_INFO_DEFAULT_ROUTE: {
        auto success = netinfo->RetrieveDefaultGateway();
        if (success) {
            strncpy(info->default_route, netinfo->GetDefaultGateway().data(),
                    sizeof(info->default_route));
            LOG_DEBUG(Lib_NetCtl, "default gateway: {}", info->default_route);
        } else {
            LOG_WARNING(Lib_NetCtl, "default gateway: failed to retrieve");
        }
        break;
    }
    case ORBIS_NET_CTL_INFO_HTTP_PROXY_CONFIG:
        info->http_proxy_config = 0; // off
        LOG_DEBUG(Lib_NetCtl, "http proxy config: {}", info->http_proxy_config);
        break;
    case ORBIS_NET_CTL_INFO_PRIMARY_DNS:
    case ORBIS_NET_CTL_INFO_SECONDARY_DNS: {
        const bool primary = code == ORBIS_NET_CTL_INFO_PRIMARY_DNS;
        auto& address = primary ? info->primary_dns : info->secondary_dns;
        std::array<u32, 2> servers{};
        Net::sceNetGetDnsInfo(servers.data(), 0);
        in_addr server{};
        server.s_addr = servers[primary ? 0 : 1];
        address[0] = '\0';
        if (server.s_addr != 0) {
            inet_ntop(AF_INET, &server, address, sizeof(address));
        }
        break;
    }
    case ORBIS_NET_CTL_INFO_HTTP_PROXY_SERVER:
        info->http_proxy_server[0] = '\0';
        LOG_DEBUG(Lib_NetCtl, "http proxy server: none");
        break;
    case ORBIS_NET_CTL_INFO_HTTP_PROXY_PORT:
        info->http_proxy_port = 0;
        LOG_DEBUG(Lib_NetCtl, "http proxy config: {}", info->http_proxy_port);
        break;
    case ORBIS_NET_CTL_INFO_IP_CONFIG:
        info->ip_config = 1; // static
        LOG_DEBUG(Lib_NetCtl, "ip config: {}", info->ip_config);
        break;
    case ORBIS_NET_CTL_INFO_DHCP_HOSTNAME:
        LOG_DEBUG(Lib_NetCtl, "dhcp hostname: none");
        break;
    default:
        LOG_ERROR(Lib_NetCtl, "{} unsupported code", code);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetInfoIpcInt(int code, OrbisNetCtlInfo* info) {
    return sceNetCtlGetInfo(code, info);
}

int PS4_SYSV_ABI sceNetCtlGetInfoV6IpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetNatInfo(OrbisNetCtlNatInfo* nat_info) {
    if (!nat_info) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    if (nat_info->size != sizeof(OrbisNetCtlNatInfo)) {
        return ORBIS_NET_CTL_ERROR_INVALID_SIZE;
    }

    auto* netinfo = Common::Singleton<NetUtil::NetUtilInternal>::Instance();
    nat_info->nat_type = netinfo->GetNatType();
    const u32 ext_ip = netinfo->GetExternalIp();
    if (ext_ip != 0) {
        nat_info->stun_status = 1;
        nat_info->mapped_addr = ext_ip;
    } else {
        nat_info->stun_status = 0;
        nat_info->mapped_addr = inet_addr("127.0.0.1");
        if (netinfo->RetrieveIp()) {
            nat_info->mapped_addr = inet_addr(netinfo->GetIp().c_str());
        }
    }

    LOG_DEBUG(Lib_NetCtl, "stun_status={} nat_type={} mapped_addr={:#x}", nat_info->stun_status,
              nat_info->nat_type, nat_info->mapped_addr);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetNatInfoIpcInt(void* nat_info) {
    if (!nat_info) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    u32 size = 0;
    std::memcpy(&size, nat_info, sizeof(size));
    if (size != 0x44) {
        return ORBIS_NET_CTL_ERROR_INVALID_SIZE;
    }
    std::memset(nat_info, 0, size);
    OrbisNetCtlNatInfo base{};
    base.size = sizeof(OrbisNetCtlNatInfo);
    const int ret = sceNetCtlGetNatInfo(&base);
    if (ret < 0) {
        return ret;
    }
    base.size = size;
    std::memcpy(nat_info, &base, sizeof(base));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetNetEvConfigInfoIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetResult(int eventType, int* errorCode) {
    if (!errorCode) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    LOG_DEBUG(Lib_NetCtl, "(STUBBED) called eventType = {} ", eventType);
    *errorCode = 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetResultIpcInt(int eventType, int* errorCode) {
    if (!errorCode) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    *errorCode = netctl.GetResult(eventType);
    LOG_DEBUG(Lib_NetCtl, "eventType={}, errorCode={:#x}", eventType, *errorCode);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetResultV6IpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetScanInfoBssidForSsidListScanIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetScanInfoBssidIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetScanInfoByBssidIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetScanInfoForSsidListScanIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetScanInfoForSsidScanIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetState(int* state) {
    if (!state) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    *state = netctl.GetState();
    LOG_DEBUG(Lib_NetCtl, "state = {}", *state);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetState2IpcInt(int* state) {
    return sceNetCtlGetState(state);
}

int PS4_SYSV_ABI sceNetCtlGetStateIpcInt(int* state) {
    return sceNetCtlGetState(state);
}

int PS4_SYSV_ABI sceNetCtlGetStateV6IpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlGetWifiType() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlInit() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlIsBandwidthManagementEnabledIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallback(OrbisNetCtlCallback func, void* arg, int* cid) {
    if (!func || !cid) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    s32 result = netctl.RegisterCallback(func, arg);
    if (result < 0) {
        return result;
    } else {
        *cid = result;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallbackForLibIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallbackIpcInt(OrbisNetCtlCallback func, void* arg, int* cid) {
    if (!func || !cid) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    const s32 result = netctl.RegisterIpcCallback(func, arg);
    if (result < 0) {
        return result;
    }
    *cid = result;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallbackV6IpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlScanIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlSetErrorNotificationEnabledIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlSetStunWithPaddingFlagIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlTerm() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallback(int cid) {
    return netctl.UnregisterCallback(cid);
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallbackForLibIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallbackIpcInt(int cid) {
    return netctl.UnregisterIpcCallback(cid);
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallbackV6IpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlUnsetStunWithPaddingFlagIpcInt() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI Func_D8DCB6973537A3DC() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlCheckCallbackForNpToolkit() {
    netctl.CheckNpToolkitCallback();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlClearEventForNpToolkit() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlRegisterCallbackForNpToolkit(OrbisNetCtlCallbackForNpToolkit func,
                                                       void* arg, int* cid) {
    if (!func || !cid) {
        return ORBIS_NET_CTL_ERROR_INVALID_ADDR;
    }
    s32 result = netctl.RegisterNpToolkitCallback(func, arg);
    if (result < 0) {
        return result;
    } else {
        *cid = result;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlUnregisterCallbackForNpToolkit(int cid) {
    return netctl.UnregisterNpToolkitCallback(cid);
}

int PS4_SYSV_ABI sceNetCtlApCheckCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApClearEvent() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApGetConnectInfo() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApGetInfo() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApGetResult() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApGetState() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApInit() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRegisterCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApStop() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApTerm() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApUnregisterCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApAppInitWpaKey() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApAppInitWpaKeyForQa() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApAppStartWithRetry() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApAppStartWithRetryPid() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRestart() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpCheckCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpClearEvent() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpGetInfo() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpGetResult() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpGetState() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpRegisterCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpStart() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpStartConf() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpStartWithRetry() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpStop() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNetCtlApRpUnregisterCallback() {
    LOG_ERROR(Lib_NetCtl, "(STUBBED) called");
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib_netbwe = module.AddLibrary("libSceNetBwe", 1, "libSceNetCtl");
    lib_netbwe.Export<&sceNetBweCheckCallbackIpcInt>("XtClSOC1xcU");
    lib_netbwe.Export<&sceNetBweClearEventIpcInt>("YALqoY4aeY0");
    lib_netbwe.Export<&sceNetBweFinishInternetConnectionTestIpcInt>("ouyROWhGUbM");
    lib_netbwe.Export<&sceNetBweGetInfoIpcInt>("G4vltQ0Vs+0");
    lib_netbwe.Export<&sceNetBweRegisterCallbackIpcInt>("GqETL5+INhU");
    lib_netbwe.Export<&sceNetBweSetInternetConnectionTestResultIpcInt>("mEUt-phGd5E");
    lib_netbwe.Export<&sceNetBweStartInternetConnectionTestBandwidthTestIpcInt>("pQLJV5SEAqk");
    lib_netbwe.Export<&sceNetBweStartInternetConnectionTestIpcInt>("c+aYh130SV0");
    lib_netbwe.Export<&sceNetBweUnregisterCallbackIpcInt>("0lViPaTB-R8");

    auto& lib_v6 = module.AddLibrary("libSceNetCtlV6", 1, "libSceNetCtl");
    lib_v6.Export<&sceNetCtlGetInfoV6>("Jy1EO5GdlcM");
    lib_v6.Export<&sceNetCtlGetResultV6>("H5yARg37U5g");
    lib_v6.Export<&sceNetCtlGetStateV6>("+lxqIKeU9UY");
    lib_v6.Export<&sceNetCtlRegisterCallbackV6>("1NE9OWdBIww");
    lib_v6.Export<&sceNetCtlUnregisterCallbackV6>("hIUVeUNxAwc");

    auto& lib = module.AddLibrary("libSceNetCtl", 1, "libSceNetCtl");
    lib.Export<&sceNetCtlCheckCallback>("iQw3iQPhvUQ");
    lib.Export<&sceNetCtlCheckCallbackForLibIpcInt>("UF6H6+kjyQs");
    lib.Export<&sceNetCtlClearEventForLibIpcInt>("vv6g8zoanL4");
    lib.Export<&sceNetCtlClearEventIpcInt>("8OJ86vFucfo");
    lib.Export<&sceNetCtlConnectConfIpcInt>("HCD46HVTyQg");
    lib.Export<&sceNetCtlConnectIpcInt>("ID+Gq3Ddzbg");
    lib.Export<&sceNetCtlConnectWithRetryIpcInt>("aPpic8K75YA");
    lib.Export<&sceNetCtlDisableBandwidthManagementIpcInt>("9y4IcsJdTCc");
    lib.Export<&sceNetCtlDisconnectIpcInt>("qOefcpoSs0k");
    lib.Export<&sceNetCtlEnableBandwidthManagementIpcInt>("x9bSmRSE+hc");
    lib.Export<&sceNetCtlGetBandwidthInfoIpcInt>("eCUIlA2t5CE");
    lib.Export<&sceNetCtlGetEtherLinkMode>("2EfjPXVPk3s");
    lib.Export<&sceNetCtlGetIfStat>("teuK4QnJTGg");
    lib.Export<&sceNetCtlGetInfo>("obuxdTiwkF8");
    lib.Export<&sceNetCtlGetInfoIpcInt>("xstcTqAhTys");
    lib.Export<&sceNetCtlGetInfoV6>("Jy1EO5GdlcM");
    lib.Export<&sceNetCtlGetInfoV6IpcInt>("arAQRFlwqaA");
    lib.Export<&sceNetCtlGetNatInfo>("JO4yuTuMoKI");
    lib.Export<&sceNetCtlGetNatInfoIpcInt>("x+cnsAxKSHo");
    lib.Export<&sceNetCtlGetNetEvConfigInfoIpcInt>("hhTsdv99azU");
    lib.Export<&sceNetCtlGetResult>("0cBgduPRR+M");
    lib.Export<&sceNetCtlGetResultIpcInt>("NEtnusbZyAs");
    lib.Export<&sceNetCtlGetResultV6>("H5yARg37U5g");
    lib.Export<&sceNetCtlGetResultV6IpcInt>("vdsTa93atXY");
    lib.Export<&sceNetCtlGetScanInfoBssidForSsidListScanIpcInt>("wP0Ab2maR1Y");
    lib.Export<&sceNetCtlGetScanInfoBssidIpcInt>("Wn-+887Lt2s");
    lib.Export<&sceNetCtlGetScanInfoByBssidIpcInt>("FEdkOG1VbQo");
    lib.Export<&sceNetCtlGetScanInfoForSsidListScanIpcInt>("irV8voIAHDw");
    lib.Export<&sceNetCtlGetScanInfoForSsidScanIpcInt>("L97eAHI0xxs");
    lib.Export<&sceNetCtlGetState>("uBPlr0lbuiI");
    lib.Export<&sceNetCtlGetState2IpcInt>("JXlI9EZVjf4");
    lib.Export<&sceNetCtlGetStateIpcInt>("gvnJPMkSoAY");
    lib.Export<&sceNetCtlGetStateV6>("+lxqIKeU9UY");
    lib.Export<&sceNetCtlGetStateV6IpcInt>("O8Fk4w5MWss");
    lib.Export<&sceNetCtlGetWifiType>("BXW9b3R1Nw4");
    lib.Export<&sceNetCtlInit>("gky0+oaNM4k");
    lib.Export<&sceNetCtlIsBandwidthManagementEnabledIpcInt>("YtAnCkTR0K4");
    lib.Export<&sceNetCtlRegisterCallback>("UJ+Z7Q+4ck0");
    lib.Export<&sceNetCtlRegisterCallbackForLibIpcInt>("WRvDk2syatE");
    lib.Export<&sceNetCtlRegisterCallbackIpcInt>("rqkh2kXvLSw");
    lib.Export<&sceNetCtlRegisterCallbackV6>("1NE9OWdBIww");
    lib.Export<&sceNetCtlRegisterCallbackV6IpcInt>("ipqlpcIqRsQ");
    lib.Export<&sceNetCtlScanIpcInt>("reIsHryCDx4");
    lib.Export<&sceNetCtlSetErrorNotificationEnabledIpcInt>("LJYiiIS4HB0");
    lib.Export<&sceNetCtlSetStunWithPaddingFlagIpcInt>("DjuqqqV08Nk");
    lib.Export<&sceNetCtlTerm>("Z4wwCFiBELQ");
    lib.Export<&sceNetCtlUnregisterCallback>("Rqm2OnZMCz0");
    lib.Export<&sceNetCtlUnregisterCallbackForLibIpcInt>("urWaUWkEGZg");
    lib.Export<&sceNetCtlUnregisterCallbackIpcInt>("by9cbB7JGJE");
    lib.Export<&sceNetCtlUnregisterCallbackV6>("hIUVeUNxAwc");
    lib.Export<&sceNetCtlUnregisterCallbackV6IpcInt>("Hjxpy28aID8");
    lib.Export<&sceNetCtlUnsetStunWithPaddingFlagIpcInt>("1HSvkN9oxO4");
    lib.Export<&Func_D8DCB6973537A3DC>("2Ny2lzU3o9w");

    auto& lib_fornptoolkit = module.AddLibrary("libSceNetCtlForNpToolkit", 1, "libSceNetCtl");
    lib_fornptoolkit.Export<&sceNetCtlCheckCallbackForNpToolkit>("u5oqtlIP+Fw");
    lib_fornptoolkit.Export<&sceNetCtlClearEventForNpToolkit>("saYB0b2ZWtI");
    lib_fornptoolkit.Export<&sceNetCtlRegisterCallbackForNpToolkit>("wIsKy+TfeLs");
    lib_fornptoolkit.Export<&sceNetCtlUnregisterCallbackForNpToolkit>("2oUqKR5odGc");

    auto& lib_ap = module.AddLibrary("libSceNetCtlAp", 1, "libSceNetCtl");
    lib_ap.Export<&sceNetCtlApCheckCallback>("19Ec7WkMFfQ");
    lib_ap.Export<&sceNetCtlApClearEvent>("meFMaDpdsVI");
    lib_ap.Export<&sceNetCtlApGetConnectInfo>("hfkLVdXmfnU");
    lib_ap.Export<&sceNetCtlApGetInfo>("LXADzTIzM9I");
    lib_ap.Export<&sceNetCtlApGetResult>("4jkLJc954+Q");
    lib_ap.Export<&sceNetCtlApGetState>("AKZOzsb9whc");
    lib_ap.Export<&sceNetCtlApInit>("FdN+edNRtiw");
    lib_ap.Export<&sceNetCtlApRegisterCallback>("pmjobSVHuY0");
    lib_ap.Export<&sceNetCtlApStop>("r-pOyN6AhsM");
    lib_ap.Export<&sceNetCtlApTerm>("cv5Y2efOTeg");
    lib_ap.Export<&sceNetCtlApUnregisterCallback>("NpTcFtaQ-0E");

    auto& lib_apipcint = module.AddLibrary("libSceNetCtlApIpcInt", 1, "libSceNetCtl");
    lib_apipcint.Export<&sceNetCtlApAppInitWpaKey>("R-4a9Yh4tG8");
    lib_apipcint.Export<&sceNetCtlApAppInitWpaKeyForQa>("5oLJoOVBbGU");
    lib_apipcint.Export<&sceNetCtlApAppStartWithRetry>("YtTwZ3pa4aQ");
    lib_apipcint.Export<&sceNetCtlApAppStartWithRetryPid>("sgWeDrEt24U");
    lib_apipcint.Export<&sceNetCtlApRestart>("amqSGH8l--s");
    lib_apipcint.Export<&sceNetCtlApRpCheckCallback>("DufQZgH5ISc");
    lib_apipcint.Export<&sceNetCtlApRpClearEvent>("qhZbOi+2qLY");
    lib_apipcint.Export<&sceNetCtlApRpGetInfo>("VQl16Q+qXeY");
    lib_apipcint.Export<&sceNetCtlApRpGetResult>("3pxwYqHzGcw");
    lib_apipcint.Export<&sceNetCtlApRpGetState>("LEn8FGztKWc");
    lib_apipcint.Export<&sceNetCtlApRpRegisterCallback>("ofGsK+xoAaM");
    lib_apipcint.Export<&sceNetCtlApRpStart>("mjFgpqNavHg");
    lib_apipcint.Export<&sceNetCtlApRpStartConf>("HMvaHoZWsn8");
    lib_apipcint.Export<&sceNetCtlApRpStartWithRetry>("9Dxg7XSlr2s");
    lib_apipcint.Export<&sceNetCtlApRpStop>("6uvAl4RlEyk");
    lib_apipcint.Export<&sceNetCtlApRpUnregisterCallback>("8eyH37Ns8tk");
}

} // namespace Libraries::NetCtl
