// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <random>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/endian.h"
#include "common/io_file.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "common/singleton.h"
#include "core/emulator_settings.h"
#include "core/file_format/psf.h"
#include "core/file_format/rif.h"
#include "core/file_sys/fs.h"
#include "core/libraries/libs.h"
#include "np_entitlement_access.h"
#include "np_entitlement_access_error.h"

namespace Libraries::Np::NpEntitlementAccess {

constexpr u32 MAX_SERVICE_LABEL = 7;
constexpr u32 ENTITLEMENT_LABEL_SIZE = 17;
constexpr u32 ENTITLEMENT_LABEL_OFFSET = 20;
constexpr u32 PACKAGE_TYPE_APP = 1;
constexpr u32 PACKAGE_TYPE_ADDCONT = 2;
constexpr u32 PACKAGE_TYPE_LICENSE_ONLY = 3;
constexpr u32 DOWNLOAD_STATUS_NO_EXTRA_DATA = 0;
constexpr u32 DOWNLOAD_STATUS_NO_IN_QUEUE = 1;
constexpr u32 DOWNLOAD_STATUS_INSTALLED = 4;

struct OrbisNpUnifiedEntitlementLabel {
    char data[ENTITLEMENT_LABEL_SIZE]{};
    char padding[3]{};
};
static_assert(sizeof(OrbisNpUnifiedEntitlementLabel) == 0x14);

struct OrbisNpEntitlementAccessAddcontEntitlementInfo {
    OrbisNpUnifiedEntitlementLabel entitlement_label{};
    u32 package_type{};
    u32 download_status{};
};
static_assert(sizeof(OrbisNpEntitlementAccessAddcontEntitlementInfo) == 0x1c);

struct AddcontEntitlementEntry {
    u32 service_label{};
    OrbisNpEntitlementAccessAddcontEntitlementInfo info{};
};

static std::atomic<bool> is_initialized{false};
static std::atomic<u32> next_request_id{1};
static std::vector<AddcontEntitlementEntry> addcont_entitlements;

static bool HasEntitlement(u32 service_label, std::string_view label) {
    return std::ranges::any_of(addcont_entitlements, [&](const AddcontEntitlementEntry& entry) {
        return entry.service_label == service_label &&
               std::string_view{entry.info.entitlement_label.data,
                                strnlen(entry.info.entitlement_label.data,
                                        sizeof(entry.info.entitlement_label.data))} == label;
    });
}

static void LoadAddonFolder(const std::filesystem::path& addon_path, u32 service_label) {
    std::error_code ec;
    if (!std::filesystem::exists(addon_path, ec)) {
        return;
    }

    auto* mnt = Common::Singleton<Core::FileSys::MntPoints>::Instance();
    for (const auto& entry : std::filesystem::directory_iterator(addon_path, ec)) {
        if (!entry.is_directory() && entry.path().extension() != ".zar") {
            continue;
        }

        auto fs = mnt->CreateBackend(entry.path(), true);
        auto psf_handle = fs->Open("sce_sys/param.sfo", Common::FS::FileAccessMode::Read);
        if (!psf_handle) {
            continue;
        }

        PSF dlc_params;
        if (!dlc_params.Open(psf_handle)) {
            continue;
        }

        const auto category = dlc_params.GetString("CATEGORY");
        const auto content_id = dlc_params.GetString("CONTENT_ID");
        if ((category.has_value() && strncmp(category->data(), "ac", 2) != 0) ||
            !content_id.has_value() || content_id->length() <= ENTITLEMENT_LABEL_OFFSET) {
            continue;
        }

        const auto entitlement_id = content_id->substr(ENTITLEMENT_LABEL_OFFSET);
        if (entitlement_id.length() >= ENTITLEMENT_LABEL_SIZE ||
            HasEntitlement(service_label, entitlement_id)) {
            continue;
        }

        AddcontEntitlementEntry item{};
        item.service_label = service_label;
        entitlement_id.copy(item.info.entitlement_label.data, entitlement_id.length());
        item.info.package_type = PACKAGE_TYPE_ADDCONT;
        item.info.download_status = DOWNLOAD_STATUS_INSTALLED;
        addcont_entitlements.push_back(item);
    }
}

static void LoadLicensesForService(std::string_view service_id, u32 service_label) {
    const auto& licenses_dir = Common::FS::GetUserPath(Common::FS::PathType::LicensesDir);
    const std::filesystem::path ridx_path = licenses_dir / fmt::format("{}.idx", service_id);
    const std::filesystem::path rifa_path = licenses_dir / fmt::format("{}.rif", service_id);
    if (!std::filesystem::exists(ridx_path) || !std::filesystem::exists(rifa_path)) {
        return;
    }

    RIF rif;
    if (!rif.Open(ridx_path, rifa_path)) {
        return;
    }

    for (const auto& [label, data] : rif.GetAllEntitlements()) {
        if (label.length() >= ENTITLEMENT_LABEL_SIZE || HasEntitlement(service_label, label)) {
            continue;
        }

        u32 package_type = 0;
        u32 download_status = 0;
        if (data.content_type == 0x1a00 || data.content_type == 0x001a) {
            package_type = PACKAGE_TYPE_APP;
            download_status = DOWNLOAD_STATUS_NO_IN_QUEUE;
        } else if (data.content_type == 0x1b00 || data.content_type == 0x001b) {
            package_type = PACKAGE_TYPE_ADDCONT;
            download_status = DOWNLOAD_STATUS_NO_IN_QUEUE;
        } else if (data.content_type == RIF_CONTENT_TYPE_PS4AL || data.content_type == 0x001c) {
            package_type = PACKAGE_TYPE_LICENSE_ONLY;
            download_status = DOWNLOAD_STATUS_NO_EXTRA_DATA;
        } else {
            continue;
        }

        AddcontEntitlementEntry item{};
        item.service_label = service_label;
        label.copy(item.info.entitlement_label.data, label.length());
        item.info.package_type = package_type;
        item.info.download_status = download_status;
        addcont_entitlements.push_back(item);
    }
}

static void LoadAddcontEntitlements() {
    addcont_entitlements.clear();
    auto* param_sfo = Common::Singleton<PSF>::Instance();
    if (!param_sfo) {
        return;
    }

    struct ServiceEntry {
        u32 service_label{};
        std::string service_id{};
    };
    std::vector<ServiceEntry> services;

    if (const auto cid = param_sfo->GetString("CONTENT_ID"); cid.has_value() && !cid->empty()) {
        const auto pos = cid->find_last_of('-');
        services.push_back(
            {0, std::string(pos != std::string_view::npos ? cid->substr(0, pos) : *cid)});
    }

    for (u32 i = 1; i <= MAX_SERVICE_LABEL; i++) {
        const auto key = fmt::format("SERVICE_ID_ADDCONT_ADD_{}", i);
        if (const auto sid = param_sfo->GetString(key); sid.has_value() && !sid->empty()) {
            services.push_back({i, std::string(*sid)});
        }
    }

    const auto addons_dir = EmulatorSettings.GetAddonInstallDir();
    const auto title_id = param_sfo->GetString("TITLE_ID").value_or("");
    for (const auto& srv : services) {
        std::filesystem::path addon_path;
        if (srv.service_label == 0 && !title_id.empty()) {
            addon_path = addons_dir / title_id;
        } else if (srv.service_id.length() >= 16) {
            addon_path = addons_dir / srv.service_id.substr(7, 9);
        }
        if (!addon_path.empty()) {
            LoadAddonFolder(addon_path, srv.service_label);
        }
        LoadLicensesForService(srv.service_id, srv.service_label);
    }
}

static std::vector<std::string> GetCandidateServiceIds() {
    std::vector<std::string> service_ids;
    auto* param_sfo = Common::Singleton<PSF>::Instance();
    if (!param_sfo) {
        return service_ids;
    }

    const auto& licenses_dir = Common::FS::GetUserPath(Common::FS::PathType::LicensesDir);
    if (!std::filesystem::exists(licenses_dir)) {
        return service_ids;
    }

    if (const auto cid = param_sfo->GetString("CONTENT_ID"); cid.has_value() && !cid->empty()) {
        auto pos = cid->find_last_of('-');
        if (pos != std::string_view::npos) {
            service_ids.emplace_back(cid->substr(0, pos));
        }
        service_ids.emplace_back(*cid);
    }

    if (const auto tid = param_sfo->GetString("TITLE_ID"); tid.has_value() && !tid->empty()) {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(licenses_dir, ec)) {
            const auto stem = entry.path().stem().string();
            if (stem.find(*tid) != std::string::npos && entry.path().extension() == ".idx") {
                service_ids.push_back(stem);
            }
        }
    }

    return service_ids;
}

static std::optional<u32> QueryLicenseSkuFlag() {
    auto* param_sfo = Common::Singleton<PSF>::Instance();
    if (param_sfo) {
        const auto app_type = param_sfo->GetInteger("APP_TYPE").value_or(0);
        const auto category = param_sfo->GetString("CATEGORY").value_or("");
        if (app_type == 2 || category == "gd") {
            return 0;
        }
    }

    const auto& licenses_dir = Common::FS::GetUserPath(Common::FS::PathType::LicensesDir);
    if (!std::filesystem::exists(licenses_dir)) {
        return std::nullopt;
    }

    const auto service_ids = GetCandidateServiceIds();
    for (const auto& service_id : service_ids) {
        std::filesystem::path idx_path = licenses_dir / fmt::format("{}.idx", service_id);
        std::filesystem::path rif_path = licenses_dir / fmt::format("{}.rif", service_id);

        if (std::filesystem::exists(idx_path) && std::filesystem::exists(rif_path)) {
            RIF rif;
            if (rif.Open(idx_path, rif_path)) {
                if (auto sku = rif.GetSkuFlag(); sku.has_value()) {
                    LOG_INFO(Lib_NpCommon, "Found SKU flag 0x{:x} from license container {}", *sku,
                             service_id);
                    return sku;
                }
            }
        }

        if (std::filesystem::exists(rif_path)) {
            Common::FS::IOFile f(rif_path, Common::FS::FileAccessMode::Read);
            if (f.IsOpen() && f.GetSize() >= sizeof(RIFData)) {
                RIFData r{};
                if (f.Read(r) > 0 && r.magic == RIF_MAGIC) {
                    u16 val_le = static_cast<u16>(r.sku_flag);
                    u16 val_be = std::byteswap(val_le);
                    u32 flag = (val_be != 0 && val_be < 0x100) ? val_be : val_le;
                    if (flag != 0) {
                        LOG_INFO(Lib_NpCommon, "Found SKU flag 0x{:x} from single RIF {}", flag,
                                 service_id);
                        return flag;
                    }
                }
            }
        }
    }

    return std::nullopt;
}

static bool QueryLicenseEntitlementKey(std::string_view label, std::span<u8, 16> out_key) {
    const auto& licenses_dir = Common::FS::GetUserPath(Common::FS::PathType::LicensesDir);
    if (!std::filesystem::exists(licenses_dir)) {
        return false;
    }

    const auto service_ids = GetCandidateServiceIds();
    for (const auto& service_id : service_ids) {
        std::filesystem::path idx_path = licenses_dir / fmt::format("{}.idx", service_id);
        std::filesystem::path rif_path = licenses_dir / fmt::format("{}.rif", service_id);

        if (std::filesystem::exists(idx_path) && std::filesystem::exists(rif_path)) {
            RIF rif;
            if (rif.Open(idx_path, rif_path)) {
                if (rif.GetEntitlementKey(label, out_key)) {
                    LOG_INFO(Lib_NpCommon, "Found entitlement key for {} in {}", label, service_id);
                    return true;
                }
            }
        }
    }

    // Fallback: search all .idx files in licenses_dir if candidate service IDs didn't match
    std::error_code ec;
    for (const auto& entry : std::filesystem::directory_iterator(licenses_dir, ec)) {
        if (entry.path().extension() == ".idx") {
            const auto base_path = entry.path().parent_path() / entry.path().stem();
            const auto rif_path = base_path.string() + ".rif";
            if (std::filesystem::exists(rif_path)) {
                RIF rif;
                if (rif.Open(entry.path(), rif_path)) {
                    if (rif.GetEntitlementKey(label, out_key)) {
                        LOG_INFO(Lib_NpCommon, "Found entitlement key for {} in fallback {}", label,
                                 entry.path().stem().string());
                        return true;
                    }
                }
            }
        }
    }

    return false;
}

static bool QueryLicenseEntitlementExists(std::string_view label) {
    u8 dummy_key[16];
    return QueryLicenseEntitlementKey(label, dummy_key);
}

void PS4_SYSV_ABI dummy() {}

int PS4_SYSV_ABI sceNpEntitlementAccessInitialize(const void* param, const void* reserved) {
    LOG_INFO(Lib_NpCommon, "called");
    if (is_initialized.exchange(true)) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_BUSY;
    }
    LoadAddcontEntitlements();
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessGetSkuFlag(u32* flag) {
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!flag) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }

    auto sku = QueryLicenseSkuFlag();
    if (!sku.has_value()) {
        LOG_WARNING(Lib_NpCommon, "No valid license or disc found for SKU flag");
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_FOUND;
    }
    *flag = *sku;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessGetAddcontEntitlementInfoList(
    u32 service_label, OrbisNpEntitlementAccessAddcontEntitlementInfo* list, u32 list_num,
    u32* hit_num) {
    LOG_INFO(Lib_NpCommon, "called (service_label={}, list={}, list_num={})", service_label,
             fmt::ptr(list), list_num);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!hit_num || service_label > MAX_SERVICE_LABEL) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }

    const auto matching_count = static_cast<u32>(
        std::ranges::count_if(addcont_entitlements, [service_label](const auto& entry) {
            return entry.service_label == service_label;
        }));

    if (!list) {
        *hit_num = matching_count;
        return ORBIS_OK;
    }

    const u32 to_copy = std::min(matching_count, list_num);
    u32 written = 0;
    for (const auto& entry : addcont_entitlements) {
        if (written >= to_copy) {
            break;
        }
        if (entry.service_label == service_label) {
            list[written++] = entry.info;
        }
    }
    *hit_num = matching_count;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessGetAddcontEntitlementInfo(int user_id,
                                                                 const char* entitlement_label,
                                                                 void* out_info) {
    LOG_INFO(Lib_NpCommon, "called (user={}, label={})", user_id,
             entitlement_label ? entitlement_label : "null");
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!entitlement_label || !out_info) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }

    if (!QueryLicenseEntitlementExists(entitlement_label)) {
        LOG_WARNING(Lib_NpCommon, "Addcont entitlement {} not found", entitlement_label);
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_FOUND;
    }

    std::memset(out_info, 0, 0x1c);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessGetEntitlementKey(int user_id, const char* entitlement_label,
                                                         void* out_key) {
    LOG_INFO(Lib_NpCommon, "called (user={}, label={})", user_id,
             entitlement_label ? entitlement_label : "null");
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!entitlement_label || !out_key) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }

    std::span<u8, 16> key_span(reinterpret_cast<u8*>(out_key), 16);
    if (QueryLicenseEntitlementKey(entitlement_label, key_span)) {
        return ORBIS_OK;
    }

    LOG_WARNING(Lib_NpCommon, "Entitlement {} not found in licenses", entitlement_label);
    return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_FOUND;
}

int PS4_SYSV_ABI sceNpEntitlementAccessGenerateTransactionId(char* out_transaction_id) {
    LOG_INFO(Lib_NpCommon, "called");
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!out_transaction_id) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }

    static std::mt19937_64 rng(std::random_device{}());
    static std::uniform_int_distribution<u64> dist;
    u64 part1 = dist(rng);
    u64 part2 = dist(rng);

    // Standard UUID v4 format
    std::string uuid =
        fmt::format("{:08x}-{:04x}-4{:03x}-{:04x}-{:012x}", static_cast<u32>(part1 >> 32),
                    static_cast<u16>((part1 >> 16) & 0xffff), static_cast<u16>(part1 & 0x0fff),
                    static_cast<u16>((part2 >> 48) & 0x3fff) | 0x8000, part2 & 0xffffffffffffULL);
    std::memcpy(out_transaction_id, uuid.c_str(), uuid.size() + 1);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestConsumeEntitlement(int user_id, u32 type,
                                                                 const char* entitlement_label,
                                                                 const char* transaction_id,
                                                                 u32 use_count, u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, label={}, tx={}, use_count={})", user_id,
             type, entitlement_label ? entitlement_label : "null",
             transaction_id ? transaction_id : "null", use_count);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id || !entitlement_label || !transaction_id) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestConsumeUnifiedEntitlement(
    int user_id, u32 type, const char* entitlement_label, const char* transaction_id, u32 use_count,
    u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, label={}, tx={}, use_count={})", user_id,
             type, entitlement_label ? entitlement_label : "null",
             transaction_id ? transaction_id : "null", use_count);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id || !entitlement_label || !transaction_id) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestConsumeServiceEntitlement(int user_id, u32 type,
                                                                        const char* service_label,
                                                                        const char* transaction_id,
                                                                        u32 use_count,
                                                                        u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, service={}, tx={}, use_count={})", user_id,
             type, service_label ? service_label : "null", transaction_id ? transaction_id : "null",
             use_count);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id || !service_label || !transaction_id) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessPollConsumeEntitlement(u32 request_id, int* out_status,
                                                              u32* out_remaining_count) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={})", request_id);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (out_status) {
        *out_status = 0;
    }
    if (out_remaining_count) {
        *out_remaining_count = 0;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestConsumableEntitlementInfo(
    int user_id, u32 type, const char* entitlement_label, u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, label={})", user_id, type,
             entitlement_label ? entitlement_label : "null");
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id || !entitlement_label) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessPollConsumableEntitlementInfo(u32 request_id,
                                                                     int* out_status,
                                                                     void* out_info) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={})", request_id);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (out_status) {
        *out_status = 0;
    }
    if (out_info) {
        std::memset(out_info, 0, 0x40);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestUnifiedEntitlementInfo(int user_id, u32 type,
                                                                     const char* entitlement_label,
                                                                     u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, label={})", user_id, type,
             entitlement_label ? entitlement_label : "null");
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id || !entitlement_label) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessPollUnifiedEntitlementInfo(u32 request_id, int* out_status,
                                                                  void* out_info) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={})", request_id);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (out_status) {
        *out_status = 0;
    }
    if (out_info) {
        std::memset(out_info, 0, 0x40);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestUnifiedEntitlementInfoList(
    int user_id, u32 type, const char** labels, u32 num_labels, const void* opt, u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, num_labels={})", user_id, type, num_labels);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessPollUnifiedEntitlementInfoList(
    u32 request_id, int* out_status, void* out_list, u32 limit, u32* out_count,
    u32* out_total_count, const void* opt) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={}, limit={})", request_id, limit);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (out_status) {
        *out_status = 0;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (out_total_count) {
        *out_total_count = 0;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestServiceEntitlementInfo(int user_id, u32 type,
                                                                     const char* service_label,
                                                                     u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, service={})", user_id, type,
             service_label ? service_label : "null");
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id || !service_label) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessPollServiceEntitlementInfo(u32 request_id, int* out_status,
                                                                  void* out_info) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={})", request_id);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (out_status) {
        *out_status = 0;
    }
    if (out_info) {
        std::memset(out_info, 0, 0x40);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessRequestServiceEntitlementInfoList(
    int user_id, u32 type, const char** labels, u32 num_labels, const void* opt, u32* request_id) {
    LOG_INFO(Lib_NpCommon, "called (user={}, type={}, num_labels={})", user_id, type, num_labels);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (!request_id) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_PARAMETER;
    }
    *request_id = next_request_id++;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessPollServiceEntitlementInfoList(
    u32 request_id, int* out_status, void* out_list, u32 limit, u32* out_count,
    u32* out_total_count, const void* opt) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={}, limit={})", request_id, limit);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    if (out_status) {
        *out_status = 0;
    }
    if (out_count) {
        *out_count = 0;
    }
    if (out_total_count) {
        *out_total_count = 0;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessDeleteRequest(u32 request_id) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={})", request_id);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceNpEntitlementAccessAbortRequest(u32 request_id) {
    LOG_TRACE(Lib_NpCommon, "called (request_id={})", request_id);
    if (!is_initialized) {
        return ORBIS_NP_ENTITLEMENT_ACCESS_ERROR_NOT_INITIALIZED;
    }
    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceNpEntitlementAccess", 1, "libSceNpEntitlementAccess");
    lib.Export<&dummy>("AS45QoYHjc4");
    lib.Export<&sceNpEntitlementAccessInitialize>("jO8DM8oyego");
    lib.Export<&sceNpEntitlementAccessGetSkuFlag>("lPDO62PpJIA");
    lib.Export<&sceNpEntitlementAccessGetAddcontEntitlementInfoList>("TFyU+KFBv54");
    lib.Export<&sceNpEntitlementAccessGetAddcontEntitlementInfo>("xddD23+8TfQ");
    lib.Export<&sceNpEntitlementAccessGetEntitlementKey>("5LiMEPuW0DQ");
    lib.Export<&sceNpEntitlementAccessGenerateTransactionId>("IQtb-TaIjSM");
    lib.Export<&sceNpEntitlementAccessRequestConsumeEntitlement>("1c2E1ghXt90");
    lib.Export<&sceNpEntitlementAccessRequestConsumeUnifiedEntitlement>("eOxGbG3sPb0");
    lib.Export<&sceNpEntitlementAccessRequestConsumeServiceEntitlement>("Aqae0TjLvQU");
    lib.Export<&sceNpEntitlementAccessPollConsumeEntitlement>("69u+XqsoNd0");
    lib.Export<&sceNpEntitlementAccessRequestConsumableEntitlementInfo>("RU6hHrrzpfc");
    lib.Export<&sceNpEntitlementAccessPollConsumableEntitlementInfo>("41q4BQrLOyM");
    lib.Export<&sceNpEntitlementAccessRequestUnifiedEntitlementInfo>("jautSRs4OdQ");
    lib.Export<&sceNpEntitlementAccessPollUnifiedEntitlementInfo>("M4XlLFnzQaQ");
    lib.Export<&sceNpEntitlementAccessRequestUnifiedEntitlementInfoList>("uCZf2L27th8");
    lib.Export<&sceNpEntitlementAccessPollUnifiedEntitlementInfoList>("nAEqawEZG5s");
    lib.Export<&sceNpEntitlementAccessRequestServiceEntitlementInfo>("M8icY9OwkKs");
    lib.Export<&sceNpEntitlementAccessPollServiceEntitlementInfo>("ShGBFuoSSsQ");
    lib.Export<&sceNpEntitlementAccessRequestServiceEntitlementInfoList>("brbRxzr7qyI");
    lib.Export<&sceNpEntitlementAccessPollServiceEntitlementInfoList>("aFv8qms6XTM");
    lib.Export<&sceNpEntitlementAccessDeleteRequest>("Z0eQj8m7XA8");
    lib.Export<&sceNpEntitlementAccessAbortRequest>("HFcQl9TMcFQ");
}

} // namespace Libraries::Np::NpEntitlementAccess
