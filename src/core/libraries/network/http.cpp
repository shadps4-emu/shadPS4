// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <fmt/format.h>
#include <nlohmann/json.hpp>
#include <zlib.h>
#include "common/elf_info.h"
#include "common/logging/log.h"
#include "common/path_util.h"
#include "core/emulator_settings.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/kernel.h"
#include "core/libraries/kernel/orbis_error.h"
#include "core/libraries/kernel/process.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/http.h"
#include "core/libraries/network/http_host_overrides.h"
#include "http_error.h"

#if __has_include(<httplib.h>)
#include <httplib.h>
#define ORBIS_HTTP_WITH_HTTPLIB 1
#endif

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>
#endif

namespace Libraries::Http {

struct LibkernelImports {
    Symbol<&Kernel::sceKernelGetCompiledSdkVersion, "WB66evu8bsU"> sceKernelGetCompiledSdkVersion;
};

static const LibkernelImports* g_libkernel{};

enum class HttpRequestState {
    Created,
    Sending,
    Sent,
    Aborted,
};

struct HttpSettings {
    u32 connect_timeout_us = 0;
    u32 send_timeout_us = 0;
    u32 recv_timeout_us = 0;
    u32 resolve_timeout_us = 0;  // DNS resolution timeout (sceHttpSetResolveTimeOut)
    s32 resolve_retry = 0;       // DNS retry count (sceHttpSetResolveRetry)
    u64 recv_block_size = 0;     // Hint to streaming receiver; 0 = default
    u64 response_header_max = 0; // Max response-header bytes accepted; 0 = default
    bool auto_redirect = true;
    bool inflate_gzip = true;                // Auto-decompress response body if gzipped
    bool accept_encoding_gzip = false;       // Send "Accept-Encoding: gzip" request header.
    bool cache_redirected_connection = true; // sceHttpCacheRedirectedConnectionEnabled.
    bool auth_enabled = true;
    u32 ssl_flags = ORBIS_HTTPS_FLAG_SDK_DEFAULT; // SSL flag mask. Bitmask of OrbisHttpsFlags.
    int min_ssl_version = 0;
    int ssl_version = 0;
    OrbisHttpsCallback ssl_cb = nullptr;
    void* ssl_user_arg = nullptr;
    OrbisHttpRedirectCallback redirect_cb = nullptr;
    void* redirect_user_arg = nullptr;
    OrbisHttpAuthInfoCallback auth_info_cb = nullptr;
    void* auth_info_user_arg = nullptr;
    bool nonblock = false; // false = blocking (default), true = nonblock (EAGAIN)
    // (0 = no proxy, 1 = manual host:port, 2 = automatic/PAC).
    std::string proxy_host;
    u16 proxy_port = 0;
    std::string proxy_username;
    std::string proxy_password;
    int proxy_http_conf = 0;
    int proxy_wlan_conf = 0;
};

struct Epoll {
    int ctx_id = 0;
    std::deque<OrbisHttpNBEvent> events;
    std::condition_variable cv;
    bool destroyed = false;
    bool abort_requested = false;
};

struct HttpTemplate {
    int ctx_id = 0; // Owning libhttp context
    std::string user_agent;
    int http_version;
    int auto_proxy_conf;
    HttpSettings settings;
    int epoll_id = 0;
    void* epoll_user_arg = nullptr;
    std::vector<std::pair<std::string, std::string>> headers;
};

struct HttpConnection {
    int tmpl_id;             // Owning template (looked up to inherit user_agent etc.)
    std::string url;         // Reconstructed "scheme://host:port" or the raw URL the
                             // game gave us via sceHttpCreateConnectionWithURL.
    std::string scheme;      // "http" or "https".
    std::string hostname;    // Host portion only. Used for the Host: request header.
    u16 port = 0;            // Numeric port. 80 / 443 if scheme-default.
    bool keep_alive = false; // Game-controlled keep-alive intent.
    bool is_secure = false;  // True if scheme == "https".
    HttpSettings settings;
    int epoll_id = 0;
    void* epoll_user_arg = nullptr;
    std::vector<std::pair<std::string, std::string>> headers;
};

// redirect target
struct ResolvedRedirect {
    std::string scheme;
    std::string host;
    u16 port;
    std::string path;
};

struct HttpResponse {
    int status_code = 0;
    u64 content_length = 0;
    int content_length_result = ORBIS_HTTP_ERROR_NO_CONTENT_LENGTH;
    std::vector<u8> body;
    u64 read_cursor = 0;
    std::string all_headers_blob; // Pre-formatted "Name: Value\r\n..." string.
    std::string all_trailers_blob;
    std::vector<std::pair<std::string, std::string>> received_set_cookies;
    bool was_gzip_encoded = false;

    void PopulateFromRaw(s32 status, std::string_view proto, std::string_view reason,
                         const std::vector<u8>& raw_body,
                         const std::vector<std::pair<std::string, std::string>>& headers,
                         std::string_view hop_url, std::string trailers, bool inflate_gzip);
};

struct HttpRequest {
    int conn_id = 0;
    int method = 0;
    std::string method_str;
    std::string url;
    u64 content_length = 0;
    HttpRequestState state = HttpRequestState::Created;
    bool deleted = false;
    s32 last_errno = 0; // populated by SendRequest, read by GetLastErrno
    int ssl_error = 0;
    u32 ssl_error_detail = 0;
    HttpSettings settings;
    HttpResponse res;
    std::condition_variable cv; // waiters in blocking getters block on this
                                // notified when state leaves Sending.
    int epoll_id = 0;
    void* epoll_user_arg = nullptr;
    std::vector<std::pair<std::string, std::string>> headers;
};

struct HttpContextInfo {
    int libssl_ctx_id = 0;
    u64 pool_size = 0;
    u64 current_inuse_size = 0;
    u64 max_inuse_size = 0;
    std::vector<std::vector<u8>> ca_certs_der;
    std::vector<u8> client_cert_der;
    std::vector<u8> client_key_der;
};

struct SendRequestPlan;

struct HttpState {
    std::mutex m_mutex;
    bool inited = false;
    int next_ctx_id = 0;
    int next_obj_id = 0;
    bool default_accept_encoding_gzip = false;
    std::unordered_set<int> active_contexts;
    std::unordered_map<int, HttpContextInfo> context_info;
    // Contexts where sceHttpsLoadCert was called. We can't actually parse the
    // PS4 cert blobs, but we use this as a signal that
    // the game expects custom CA validation. Connections under these contexts
    // bypass cpp-httplib's default verification so endpoints aren't blocked
    std::unordered_set<int> contexts_with_loaded_certs;
    std::unordered_map<int, HttpTemplate> templates;
    std::unordered_map<int, HttpConnection> connections;
    std::unordered_map<int, std::shared_ptr<HttpRequest>> requests;
    std::unordered_map<int, std::shared_ptr<Epoll>> epolls;
    // 301-redirect cache
    std::unordered_map<int, std::unordered_map<std::string, ResolvedRedirect>> redirect_cache_301;
    std::atomic<bool> shutting_down{false};

    void UpdatePoolStatsLocked(int ctx_id) {
        auto ctx_it = context_info.find(ctx_id);
        if (ctx_it == context_info.end()) {
            return;
        }
        u64 used = 0;
        for (const auto& [tid, tmpl] : templates) {
            if (tmpl.ctx_id == ctx_id) {
                used += sizeof(HttpTemplate) + tmpl.user_agent.size();
            }
        }
        for (const auto& [cid, conn] : connections) {
            auto tit = templates.find(conn.tmpl_id);
            if (tit != templates.end() && tit->second.ctx_id == ctx_id) {
                used += sizeof(HttpConnection) + conn.url.size();
            }
        }
        for (const auto& [rid, req] : requests) {
            auto cit = connections.find(req->conn_id);
            if (cit != connections.end()) {
                auto tit = templates.find(cit->second.tmpl_id);
                if (tit != templates.end() && tit->second.ctx_id == ctx_id) {
                    used += sizeof(HttpRequest) + req->url.size() + req->res.body.size() +
                            req->res.all_headers_blob.size() + req->res.all_trailers_blob.size();
                }
            }
        }
        ctx_it->second.current_inuse_size = used;
        ctx_it->second.max_inuse_size = std::max(ctx_it->second.max_inuse_size, used);
    }

    int ResolveContextIdLocked(int id) const {
        if (auto it = templates.find(id); it != templates.end()) {
            return it->second.ctx_id;
        }
        if (auto it = connections.find(id); it != connections.end()) {
            if (auto tit = templates.find(it->second.tmpl_id); tit != templates.end()) {
                return tit->second.ctx_id;
            }
        }
        if (auto it = requests.find(id); it != requests.end()) {
            if (auto cit = connections.find(it->second->conn_id); cit != connections.end()) {
                if (auto tit = templates.find(cit->second.tmpl_id); tit != templates.end()) {
                    return tit->second.ctx_id;
                }
            }
        }
        return 0;
    }

    bool Lookup301RedirectLocked(int ctx_id, const std::string& scheme, const std::string& host,
                                 u16 port, const std::string& path, ResolvedRedirect& out) const {
        auto ctx_it = redirect_cache_301.find(ctx_id);
        if (ctx_it == redirect_cache_301.end()) {
            return false;
        }
        const std::string key = scheme + "://" + host + ":" + std::to_string(port) + path;
        auto it = ctx_it->second.find(key);
        if (it == ctx_it->second.end()) {
            return false;
        }
        out = it->second;
        return true;
    }

    void Cache301RedirectLocked(int ctx_id, const std::string& from_scheme,
                                const std::string& from_host, u16 from_port,
                                const std::string& from_path, ResolvedRedirect target) {
        const std::string key =
            from_scheme + "://" + from_host + ":" + std::to_string(from_port) + from_path;
        redirect_cache_301[ctx_id][key] = std::move(target);
    }

    bool BuildSendPlanLocked(int reqId, SendRequestPlan& plan, int& out_tmpl_id) const;
};

static HttpState g_state;

//***********************************
// Helper functions
//***********************************

static HttpSettings* ResolveSettings(int id, const char*& level) {
    if (auto it = g_state.templates.find(id); it != g_state.templates.end()) {
        level = "template";
        return &it->second.settings;
    }
    if (auto it = g_state.connections.find(id); it != g_state.connections.end()) {
        level = "connection";
        return &it->second.settings;
    }
    if (auto it = g_state.requests.find(id); it != g_state.requests.end()) {
        level = "request";
        return &it->second->settings;
    }
    level = "";
    return nullptr;
}

static OrbisHttpEpollHandle EncodeEpollHandle(int id) {
    return reinterpret_cast<OrbisHttpEpollHandle>(static_cast<intptr_t>(id));
}

static int DecodeEpollHandle(OrbisHttpEpollHandle eh) {
    return static_cast<int>(reinterpret_cast<intptr_t>(eh));
}

// Resolve the (epoll_id*, epoll_user_arg*) pair on a template/connection/request
static bool ResolveEpollBinding(int id, int*& epoll_id_out, void**& user_arg_out,
                                const char*& level) {
    if (auto it = g_state.templates.find(id); it != g_state.templates.end()) {
        epoll_id_out = &it->second.epoll_id;
        user_arg_out = &it->second.epoll_user_arg;
        level = "template";
        return true;
    }
    if (auto it = g_state.connections.find(id); it != g_state.connections.end()) {
        epoll_id_out = &it->second.epoll_id;
        user_arg_out = &it->second.epoll_user_arg;
        level = "connection";
        return true;
    }
    if (auto it = g_state.requests.find(id); it != g_state.requests.end()) {
        epoll_id_out = &it->second->epoll_id;
        user_arg_out = &it->second->epoll_user_arg;
        level = "request";
        return true;
    }
    return false;
}

static bool HeaderNameMatches(std::string_view a, std::string_view b);
static std::string_view TrimHeaderValue(std::string_view value);
static bool IsCredentialHeader(std::string_view name);
static std::string HttpStatusLabel(int sc);

// JSON shape: flat object mapping endpoint -> replacement URL. Example:
//   {
//     "api.something.dev":                    "http://localhost:8080",
//     "discovery.something.com:5300":         "http://localhost:8080",
//     "https://api.example.com:443":          "http://localhost:8081",
//     "*":                                    "http://localhost:8080"
//   }
//
// Keys are tried in order of specificity, most-specific first:
//   1. "scheme://host:port" - matches that exact endpoint
//   2. "host:port"          - matches host+port on any scheme
//   3. "host"               - matches host on any scheme/port (most common)
//   4. "*"                  - catch-all fallback
//
// Replacement value is a URL with scheme + host + optional port. When port is
// omitted the default for the scheme is used (80 for http, 443 for https).
// When scheme is omitted the connection's original scheme is preserved.
//
// Files (user dir); the per-game file, when present, replaces the global one entirely:
//   host_overrides/<TITLE_ID>.json  per game (written by the user or a launcher)
//   host_overrides.json             global (or SHADPS4_HTTP_HOST_OVERRIDES_JSON)
struct HostOverrideTarget {
    std::string scheme; // "http", "https", or "" to mean "preserve original"
    std::string host;
    u16 port = 0; // 0 means "preserve original (or default-for-scheme if scheme changed)"
};

// Parse a JSON string into a hostname to target map
std::unordered_map<std::string, HostOverrideTarget> ParseHostOverridesJson(
    const std::string& json_text);

bool ApplyHostOverride(std::string& scheme, std::string& host, u16& port, bool& is_secure);

// Populate a response object with the shape a transport-level failure produces:
// no status line, no headers, no body. Used by the no-internet path.
static void SynthesizeTransportFailureResponse(HttpResponse& res) {
    res.status_code = 0;
    res.content_length = 0;
    res.content_length_result = ORBIS_HTTP_ERROR_NO_CONTENT_LENGTH;
    res.body.clear();
    res.read_cursor = 0;
    res.all_headers_blob.clear();
}

// Parse a single replacement value into a HostOverrideTarget. Accepts forms:
//   "host"                   preserve scheme, preserve port
//   "host:port"              preserve scheme, set port
//   "http://host"            set scheme to http, port defaults to 80
//   "https://host"           set scheme to https, port defaults to 443
//   "http://host:port"       set scheme + port explicitly
//   "https://host:port"      set scheme + port explicitly
// Bad ports fall back to port=0
static HostOverrideTarget ParseHostOverrideTarget(std::string_view value) {
    HostOverrideTarget out;

    // Pull off scheme prefix if present.
    if (const auto scheme_end = value.find("://"); scheme_end != std::string_view::npos) {
        std::string scheme(value.substr(0, scheme_end));
        std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (scheme == "http" || scheme == "https") {
            out.scheme = std::move(scheme);
        }
        // Unknown scheme,leave out.scheme empty
        value = value.substr(scheme_end + 3);
    }

    // Now value is "host" or "host:port".
    if (const auto colon = value.find(':'); colon != std::string_view::npos) {
        out.host.assign(value.substr(0, colon));
        try {
            const unsigned long p = std::stoul(std::string(value.substr(colon + 1)));
            if (p > 0 && p <= 65535) {
                out.port = static_cast<u16>(p);
            }
        } catch (...) {
            // ignore - port stays 0
        }
    } else {
        out.host.assign(value);
    }
    return out;
}

std::unordered_map<std::string, HostOverrideTarget> ParseHostOverridesJson(
    const std::string& json_text) {
    std::unordered_map<std::string, HostOverrideTarget> out;
    if (json_text.empty()) {
        return out;
    }
    nlohmann::json root;
    try {
        root = nlohmann::json::parse(json_text);
    } catch (const std::exception& e) {
        LOG_ERROR(Lib_Http, "host overrides JSON parse failed: {}", e.what());
        return out;
    }
    if (!root.is_object()) {
        LOG_ERROR(Lib_Http, "host overrides JSON root must be an object");
        return out;
    }
    for (auto it = root.begin(); it != root.end(); ++it) {
        if (!it.key().empty() && it.key().front() == '_') {
            continue;
        }
        if (!it.value().is_string()) {
            LOG_ERROR(Lib_Http, "host overrides JSON: value for '{}' is not a string; skipped",
                      it.key());
            continue;
        }
        const std::string value = it.value().get<std::string>();
        if (value.empty()) {
            LOG_ERROR(Lib_Http, "host overrides JSON: value for '{}' is empty; skipped", it.key());
            continue;
        }
        out.emplace(it.key(), ParseHostOverrideTarget(value));
    }
    return out;
}

struct HostOverrideState {
    bool loaded = false;
    std::unordered_map<std::string, HostOverrideTarget> entries;
    std::string source;
};

static HostOverrideState LoadHostOverrideState() {
    HostOverrideState s;
    s.loaded = true;
    const auto user_dir = Common::FS::GetUserPath(Common::FS::PathType::UserDir);

    // A per-game file (host_overrides/<TITLE_ID>.json) takes the place of the global one.
    std::filesystem::path path;
    const std::string title_id = GetHostOverridesTitleId();
    if (IsValidHostOverridesTitleId(title_id)) {
        const auto title_path = HostOverridesDir() / (title_id + ".json");
        std::error_code ec;
        if (std::filesystem::is_regular_file(title_path, ec)) {
            path = title_path;
        }
    }
    if (path.empty()) {
        if (const char* path_env = std::getenv("SHADPS4_HTTP_HOST_OVERRIDES_JSON");
            path_env && path_env[0]) {
            // Explicit override path - useful for dev / testing.
            path = path_env;
        } else {
            path = user_dir / "host_overrides.json";
        }
    }
    std::ifstream f(path);
    if (!f.is_open()) {
        return s;
    }
    std::stringstream buf;
    buf << f.rdbuf();
    s.entries = ParseHostOverridesJson(buf.str());
    s.source = path.filename().string();
    LOG_INFO(Lib_Http, "loaded {} host override entries from {}", s.entries.size(), path.string());
    return s;
}

static const HostOverrideState& GetHostOverrideState() {
    static const HostOverrideState s = LoadHostOverrideState();
    return s;
}

bool ApplyHostOverride(std::string& scheme, std::string& host, u16& port, bool& is_secure) {
    const auto& state = GetHostOverrideState();
    if (state.entries.empty()) {
        return false;
    }
    // Look up most-specific match first. Keys can be:
    //   "scheme://host:port"  - matches that exact endpoint
    //   "host:port"           - matches host+port on any scheme
    //   "host"                - matches host on any scheme/port
    //   "*"                   - catch-all fallback
    const std::string full_key = scheme + "://" + host + ":" + std::to_string(port);
    const std::string scheme_host_key = scheme + "://" + host;
    const std::string host_port_key = host + ":" + std::to_string(port);

    auto it = state.entries.find(full_key);
    if (it == state.entries.end()) {
        it = state.entries.find(scheme_host_key);
    }
    if (it == state.entries.end()) {
        it = state.entries.find(host_port_key);
    }
    if (it == state.entries.end()) {
        it = state.entries.find(host);
    }
    if (it == state.entries.end()) {
        std::string lower_host = host;
        std::transform(lower_host.begin(), lower_host.end(), lower_host.begin(), [](char c) {
            return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        });
        it = state.entries.find(scheme + "://" + lower_host + ":" + std::to_string(port));
        if (it == state.entries.end()) {
            it = state.entries.find(scheme + "://" + lower_host);
        }
        if (it == state.entries.end()) {
            it = state.entries.find(lower_host + ":" + std::to_string(port));
        }
        if (it == state.entries.end()) {
            it = state.entries.find(lower_host);
        }
    }
    if (it == state.entries.end()) {
        it = state.entries.find("*");
    }
    if (it == state.entries.end()) {
        return false;
    }

    const std::string orig_scheme = scheme;
    const std::string orig_host = host;
    const u16 orig_port = port;
    const HostOverrideTarget& target = it->second;

    host = target.host;

    // Scheme handling: explicit scheme in JSON wins; otherwise preserve.
    if (!target.scheme.empty()) {
        scheme = target.scheme;
        is_secure = (target.scheme == "https");
    }

    if (target.port != 0) {
        port = target.port;
    } else if (!target.scheme.empty() && target.scheme != orig_scheme) {
        if (orig_scheme == "https" && port == 443) {
            port = 80;
        } else if (orig_scheme == "http" && port == 80) {
            port = 443;
        }
    }

    LOG_INFO(Lib_Http, "host override active: {}://{}:{} -> {}://{}:{} (matched key '{}' in {})",
             orig_scheme, orig_host, orig_port, scheme, host, port, it->first, state.source);
    return true;
}

struct SendRequestPlan {
    std::string scheme;
    std::string host;
    u16 port = 0;
    std::string path; // Path + query, e.g. "/utility/time" or "/?x=1"
    s32 method = 0;
    std::string method_str; // Only used when method == ORBIS_HTTP_METHOD_CUSTOM
    std::string content_type;
    std::vector<u8> body;
    std::vector<std::pair<std::string, std::string>> headers; // Merged tmpl + conn + req
    HttpSettings settings;
    // True if the request's owning ctx had unparseable placeholder certs (e.g. "dummy" stub).
    bool ctx_has_loaded_certs = false;
    std::vector<std::vector<u8>> ca_certs_der;
    std::vector<u8> client_cert_der;
    std::vector<u8> client_key_der;
    int ctx_id = 0;
    int req_id = 0;
    int libssl_ctx_id = 0;
};

// Extract the path-and-query portion from a full URL
static std::string ExtractPathFromUrl(const std::string& url) {
    auto scheme_end = url.find("://");
    if (scheme_end == std::string::npos) {
        return "/";
    }
    auto authority_start = scheme_end + 3;
    auto path_start = url.find('/', authority_start);
    if (path_start == std::string::npos) {
        return "/";
    }
    return url.substr(path_start);
}

// Map common HTTP method codes to their name. Used for logging only.
static const char* HttpMethodName(s32 method) {
    switch (method) {
    case ORBIS_HTTP_METHOD_GET:
        return "GET";
    case ORBIS_HTTP_METHOD_POST:
        return "POST";
    case ORBIS_HTTP_METHOD_HEAD:
        return "HEAD";
    case ORBIS_HTTP_METHOD_OPTIONS:
        return "OPTIONS";
    case ORBIS_HTTP_METHOD_PUT:
        return "PUT";
    case ORBIS_HTTP_METHOD_DELETE:
        return "DELETE";
    case ORBIS_HTTP_METHOD_TRACE:
        return "TRACE";
    case ORBIS_HTTP_METHOD_CONNECT:
        return "CONNECT";
    case ORBIS_HTTP_METHOD_CUSTOM:
        return "CUSTOM";
    default:
        return "?";
    }
}

// Dump every effective setting and the merged header list when a request is
// about to be sent.
static void LogSendRequestSettings(const HttpRequest& req, int reqId, u64 body_size) {
    const HttpSettings& s = req.settings;
    LOG_INFO(Lib_Http, "--- SendRequest dump reqId={} ---", reqId);
    const char* method_name = "(unset)";
    if (!req.method_str.empty()) {
        method_name = req.method_str.c_str();
    } else {
        switch (req.method) {
        case ORBIS_HTTP_METHOD_GET:
            method_name = "GET";
            break;
        case ORBIS_HTTP_METHOD_POST:
            method_name = "POST";
            break;
        case ORBIS_HTTP_METHOD_HEAD:
            method_name = "HEAD";
            break;
        case ORBIS_HTTP_METHOD_OPTIONS:
            method_name = "OPTIONS";
            break;
        case ORBIS_HTTP_METHOD_PUT:
            method_name = "PUT";
            break;
        case ORBIS_HTTP_METHOD_DELETE:
            method_name = "DELETE";
            break;
        case ORBIS_HTTP_METHOD_TRACE:
            method_name = "TRACE";
            break;
        case ORBIS_HTTP_METHOD_CONNECT:
            method_name = "CONNECT";
            break;
        case ORBIS_HTTP_METHOD_CUSTOM:
            method_name = "CUSTOM";
            break;
        default:
            break;
        }
    }
    LOG_INFO(Lib_Http, "  method={} url={} body_size={}", method_name,
             req.url.empty() ? "(unset)" : req.url.c_str(), body_size);

    // Resolve the owning connection + template (for full URL context and
    // header inheritance dump).
    const HttpConnection* conn = nullptr;
    const HttpTemplate* tmpl = nullptr;
    if (auto it = g_state.connections.find(req.conn_id); it != g_state.connections.end()) {
        conn = &it->second;
        if (auto tit = g_state.templates.find(conn->tmpl_id); tit != g_state.templates.end()) {
            tmpl = &tit->second;
        }
    }
    if (conn) {
        LOG_INFO(Lib_Http, "  connection: {}://{}:{} keep_alive={} secure={}", conn->scheme,
                 conn->hostname, conn->port, conn->keep_alive, conn->is_secure);
    }
    if (tmpl) {
        LOG_INFO(Lib_Http, "  template: ua=\"{}\" http_ver={} auto_proxy_conf={}", tmpl->user_agent,
                 tmpl->http_version, tmpl->auto_proxy_conf);
    }

    // Timeouts and basic flags
    LOG_INFO(Lib_Http, "  timeouts: connect={}us send={}us recv={}us resolve={}us resolve_retry={}",
             s.connect_timeout_us, s.send_timeout_us, s.recv_timeout_us, s.resolve_timeout_us,
             s.resolve_retry);
    LOG_INFO(Lib_Http,
             "  flags: auto_redirect={} inflate_gzip={} accept_encoding_gzip={} nonblock={}",
             s.auto_redirect, s.inflate_gzip, s.accept_encoding_gzip, s.nonblock);
    LOG_INFO(Lib_Http, "  buffers: recv_block_size={} response_header_max={}", s.recv_block_size,
             s.response_header_max);
    LOG_INFO(Lib_Http, "  ssl_flags={:#x}", s.ssl_flags);
    if (!s.proxy_host.empty() || s.proxy_http_conf != 0 || s.proxy_wlan_conf != 0) {
        LOG_INFO(Lib_Http, "  proxy: {}:{} http_conf={} wlan_conf={}",
                 s.proxy_host.empty() ? "(empty)" : s.proxy_host.c_str(), s.proxy_port,
                 s.proxy_http_conf, s.proxy_wlan_conf);
    }
    if (req.epoll_id != 0) {
        LOG_INFO(Lib_Http, "  epoll: bound to epoll_id={} user_arg={}", req.epoll_id,
                 req.epoll_user_arg);
    }

    // Merged header view: dump tmpl + conn + req lists
    auto dump_headers = [&](const char* origin,
                            const std::vector<std::pair<std::string, std::string>>& h) {
        if (h.empty()) {
            return;
        }
        for (const auto& [name, value] : h) {
            if (IsCredentialHeader(name)) {
                continue;
            }
            LOG_INFO(Lib_Http, "  header[{}] {}: {}", origin, name, value);
        }
    };
    if (tmpl) {
        dump_headers("template", tmpl->headers);
    }
    if (conn) {
        dump_headers("connection", conn->headers);
    }
    dump_headers("request", req.headers);
    LOG_INFO(Lib_Http, "--- end dump reqId={} ---", reqId);
}

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#define ORBIS_HTTP_HAS_HTTPS 1
#else
#define ORBIS_HTTP_HAS_HTTPS 0
#endif

#ifdef ORBIS_HTTP_WITH_HTTPLIB
static s32 TranslateHttplibError(httplib::Error err) {
    using E = httplib::Error;
    switch (err) {
    case E::Success:
        return ORBIS_OK;
    // TCP couldn't be established (DNS resolved but the host refused / no
    // route / unreachable). Closest firmware code is ResolverEnohost.
    case E::Connection:
        return ORBIS_HTTP_ERROR_RESOLVER_ENOHOST;
    // Timed out at connect time or during the request.
    case E::ConnectionTimeout:
    case E::Timeout:
        return ORBIS_HTTP_ERROR_TIMEOUT;
    // TCP set up but the stream broke mid-flight, or peer closed early.
    case E::Read:
    case E::Write:
    case E::ConnectionClosed:
        return ORBIS_HTTP_ERROR_BROKEN;
    // Anything TLS-related.
    case E::SSLConnection:
    case E::SSLLoadingCerts:
    case E::SSLServerVerification:
    case E::SSLServerHostnameVerification:
        return ORBIS_HTTP_ERROR_SSL;
    // CONNECT-method proxy handshake failed.
    case E::ProxyConnection:
        return ORBIS_HTTP_ERROR_PROXY;
    // User aborted or library cancelled.
    case E::Canceled:
        return ORBIS_HTTP_ERROR_ABORTED;
    // Exceeded our redirect-loop bound
    case E::ExceedRedirectCount:
        return ORBIS_HTTP_ERROR_NETWORK;
    // Internal-bug paths that exist across all cpp-httplib versions.
    case E::Unknown:
    case E::BindIPAddress:
    case E::UnsupportedMultipartBoundaryChars:
    case E::Compression:
        return ORBIS_HTTP_ERROR_UNKNOWN;
    default:
        return ORBIS_HTTP_ERROR_UNKNOWN;
    }
}
#endif // ORBIS_HTTP_WITH_HTTPLIB

constexpr int MaxRedirects = 5;

bool IsFollowableRedirect(int status, s32 method) {
    const bool status_in_set = (status >= 300 && status <= 303) || (status == 307);
    if (!status_in_set) {
        return false;
    }
    if (method == ORBIS_HTTP_METHOD_POST && status != 303) {
        return false;
    }
    return true;
}

// 303 changes the new method to GET unless original was HEAD
// Every other followable status preserves the original method.
s32 MethodAfterRedirect(int status, s32 original_method) {
    if (status == 303 && original_method != ORBIS_HTTP_METHOD_HEAD) {
        return ORBIS_HTTP_METHOD_GET;
    }
    return original_method;
}

// Resolve a Location value relative to the current request's authority.
// Handles absolute URLs and absolute-path-relative forms
std::optional<ResolvedRedirect> ResolveRedirectLocation(const std::string& current_scheme,
                                                        const std::string& current_host,
                                                        u16 current_port,
                                                        std::string_view location) {
    if (location.empty()) {
        return std::nullopt;
    }
    if (const auto scheme_end = location.find("://"); scheme_end != std::string_view::npos) {
        ResolvedRedirect out;
        out.scheme.assign(location.substr(0, scheme_end));
        std::transform(out.scheme.begin(), out.scheme.end(), out.scheme.begin(),
                       [](unsigned char c) { return std::tolower(c); });
        if (out.scheme != "http" && out.scheme != "https") {
            return std::nullopt;
        }
        const auto authority_start = scheme_end + 3;
        if (authority_start >= location.size()) {
            return std::nullopt;
        }
        const auto path_start = location.find('/', authority_start);
        const std::string_view authority =
            (path_start == std::string_view::npos)
                ? location.substr(authority_start)
                : location.substr(authority_start, path_start - authority_start);
        if (authority.empty()) {
            return std::nullopt;
        }
        if (const auto colon = authority.find(':'); colon != std::string_view::npos) {
            out.host.assign(authority.substr(0, colon));
            try {
                const unsigned long p = std::stoul(std::string(authority.substr(colon + 1)));
                if (p == 0 || p > 65535) {
                    return std::nullopt;
                }
                out.port = static_cast<u16>(p);
            } catch (...) {
                return std::nullopt;
            }
        } else {
            out.host.assign(authority);
            out.port = (out.scheme == "https") ? 443 : 80;
        }
        out.path =
            (path_start == std::string_view::npos) ? "/" : std::string(location.substr(path_start));
        return out;
    }
    if (location[0] == '/') {
        ResolvedRedirect out;
        out.scheme = current_scheme;
        out.host = current_host;
        out.port = current_port;
        out.path.assign(location);
        return out;
    }
    return std::nullopt;
}

// Inflate a strictly GZIP-formatted body (header + deflate stream + trailer).
static std::optional<std::vector<u8>> InflateGzipBody(const std::string& compressed) {
    if (compressed.empty()) {
        return std::vector<u8>{};
    }
    z_stream strm{};
    if (inflateInit2(&strm, 15 + 16) != Z_OK) {
        return std::nullopt;
    }
    strm.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
    strm.avail_in = static_cast<uInt>(compressed.size());

    std::vector<u8> out;
    out.resize(std::max<size_t>(compressed.size() * 3, 4096));
    size_t produced = 0;
    int ret = Z_OK;
    while (true) {
        if (produced == out.size()) {
            out.resize(out.size() * 2);
        }
        strm.next_out = reinterpret_cast<Bytef*>(out.data() + produced);
        strm.avail_out = static_cast<uInt>(out.size() - produced);
        const uInt avail_out_before = strm.avail_out;
        ret = inflate(&strm, Z_NO_FLUSH);
        produced += (avail_out_before - strm.avail_out);
        if (ret == Z_STREAM_END) {
            break;
        }
        if (ret != Z_OK) {
            inflateEnd(&strm);
            return std::nullopt;
        }
        if (strm.avail_in == 0 && strm.avail_out > 0) {
            inflateEnd(&strm);
            return std::nullopt;
        }
    }
    inflateEnd(&strm);
    out.resize(produced);
    return out;
}

static s32 RunRealHttpRequest(const SendRequestPlan& plan_in, HttpResponse& out_res,
                              u32& out_event_bits, int& out_ssl_error, u32& out_ssl_error_detail) {
    out_event_bits = 0;
    out_ssl_error = 0;
    out_ssl_error_detail = 0;
#ifndef ORBIS_HTTP_WITH_HTTPLIB
    // Test or no-httplib build: behave like a transport failure.
    SynthesizeTransportFailureResponse(out_res);
    LOG_INFO(Lib_Http,
             "real I/O path requested but httplib not available; "
             "falling back to transport failure for {}://{}{}",
             plan_in.scheme, plan_in.host, plan_in.path);
    return ORBIS_HTTP_ERROR_RESOLVER_ENODNS;
#else
    // Mutable copy: PS4-faithful redirect loop rewrites scheme/host/port/path/method.
    SendRequestPlan plan = plan_in;

    auto pick_timeout_seconds = [](u32 us, u32 default_s) -> std::chrono::seconds {
        if (us == 0) {
            return std::chrono::seconds(default_s);
        }
        u64 secs = (static_cast<u64>(us) + 999999ull) / 1000000ull;
        if (secs == 0) {
            secs = 1;
        }
        return std::chrono::seconds(secs);
    };

    for (int depth = 0; depth <= MaxRedirects; ++depth) {
        // Replay a cached 301 target.
        if (depth < MaxRedirects && plan.settings.auto_redirect &&
            plan.settings.cache_redirected_connection) {
            ResolvedRedirect cached;
            bool has_cached = false;
            {
                std::lock_guard<std::mutex> lock(g_state.m_mutex);
                has_cached = g_state.Lookup301RedirectLocked(plan.ctx_id, plan.scheme, plan.host,
                                                             plan.port, plan.path, cached);
            }
            if (has_cached) {
                const bool host_changed = (cached.host != plan.host) || (cached.port != plan.port);
                LOG_INFO(Lib_Http, "redirect: depth={} cached 301 {}://{}:{}{} -> {}://{}:{}{}",
                         depth, plan.scheme, plan.host, plan.port, plan.path, cached.scheme,
                         cached.host, cached.port, cached.path);
                plan.scheme = std::move(cached.scheme);
                plan.host = std::move(cached.host);
                plan.port = cached.port;
                plan.path = std::move(cached.path);
                if (host_changed) {
                    std::string host_value = plan.host;
                    const bool default_port = (plan.scheme == "https" && plan.port == 443) ||
                                              (plan.scheme == "http" && plan.port == 80);
                    if (!default_port) {
                        host_value += ":" + std::to_string(plan.port);
                    }
                    for (auto& [k, v] : plan.headers) {
                        if (HeaderNameMatches(k, "Host")) {
                            v = host_value;
                        }
                    }
                }
                continue;
            }
        }

        if (plan.scheme == "https" && !ORBIS_HTTP_HAS_HTTPS) {
            LOG_ERROR(Lib_Http, "HTTPS request but cpp-httplib lacks OpenSSL support");
            SynthesizeTransportFailureResponse(out_res);
            return ORBIS_HTTP_ERROR_SSL;
        }

        std::string base_url = plan.scheme + "://" + plan.host;
        if ((plan.scheme == "https" && plan.port != 443) ||
            (plan.scheme == "http" && plan.port != 80)) {
            base_url += ":" + std::to_string(plan.port);
        }
        httplib::Client cli(base_url);
        cli.set_connection_timeout(pick_timeout_seconds(plan.settings.connect_timeout_us, 30));
        cli.set_read_timeout(pick_timeout_seconds(plan.settings.recv_timeout_us, 120));
        cli.set_write_timeout(pick_timeout_seconds(plan.settings.send_timeout_us, 120));
        if (!plan.settings.proxy_host.empty() && plan.settings.proxy_port > 0) {
            cli.set_proxy(plan.settings.proxy_host, plan.settings.proxy_port);
            if (!plan.settings.proxy_username.empty() || !plan.settings.proxy_password.empty()) {
                cli.set_proxy_basic_auth(plan.settings.proxy_username,
                                         plan.settings.proxy_password);
            }
        }

        // We always handle redirects manually per PS4 rules
        cli.set_follow_location(false);
        cli.set_decompress(false);

        bool game_set_accept_encoding = false;
        for (const auto& [k, v] : plan.headers) {
            if (HeaderNameMatches(k, "Accept-Encoding")) {
                game_set_accept_encoding = true;
                break;
            }
        }

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        if (plan.scheme == "https") {
            if (auto* ssl_ctx = static_cast<SSL_CTX*>(cli.tls_context())) {
                HttpTlsConfig tls_cfg;
                tls_cfg.min_ssl_version = plan.settings.min_ssl_version;
                tls_cfg.ssl_version = plan.settings.ssl_version;
                tls_cfg.ca_certs_der = plan.ca_certs_der;
                tls_cfg.client_cert_der = plan.client_cert_der;
                tls_cfg.client_key_der = plan.client_key_der;
                ConfigureLibreSslContext(ssl_ctx, tls_cfg);
            }
            const bool config_disabled_verify = EmulatorSettings.IsForcedHttpsDisabled();
            const bool game_disabled_verify =
                (plan.settings.ssl_flags & ORBIS_HTTPS_FLAG_SERVER_VERIFY) == 0;
            bool verify_server = !config_disabled_verify && !game_disabled_verify;
            if (verify_server && plan.ctx_has_loaded_certs) {
                verify_server = false;
                LOG_INFO(Lib_Http,
                         "{}://{}: ctx has unparsed cert stubs -> bypassing cert verification",
                         plan.scheme, plan.host);
            }
            cli.enable_server_certificate_verification(verify_server);
            if (plan.settings.ssl_cb) {
                cli.set_session_verifier([&plan, verify_server, &out_ssl_error,
                                          &out_ssl_error_detail](httplib::tls::session_t session) {
                    auto* ssl = static_cast<SSL*>(session);
                    const long x509_err = ssl ? SSL_get_verify_result(ssl) : X509_V_OK;
                    u32 verify_mask = verify_server ? LibreSslVerifyErrorMask(x509_err) : 0;
                    std::vector<void*> cert_ptrs;
                    if (ssl) {
                        if (STACK_OF(X509)* chain = SSL_get_peer_cert_chain(ssl)) {
                            for (int i = 0; i < sk_X509_num(chain); ++i) {
                                cert_ptrs.push_back(sk_X509_value(chain, i));
                            }
                        }
                    }
                    if (verify_mask != 0) {
                        out_ssl_error = ORBIS_HTTPS_ERROR_CERT;
                        out_ssl_error_detail = verify_mask;
                    }
                    const int cb_res = plan.settings.ssl_cb(
                        plan.libssl_ctx_id, verify_mask,
                        cert_ptrs.empty() ? nullptr : cert_ptrs.data(),
                        static_cast<int>(cert_ptrs.size()), plan.settings.ssl_user_arg);
                    if (cb_res < 0) {
                        if (out_ssl_error == 0) {
                            out_ssl_error = ORBIS_HTTPS_ERROR_CERT;
                            out_ssl_error_detail =
                                verify_mask != 0 ? verify_mask : ORBIS_HTTPS_ERROR_SSL_INTERNAL;
                        }
                        return httplib::SSLVerifierResponse::CertificateRejected;
                    }
                    return httplib::SSLVerifierResponse::CertificateAccepted;
                });
            }
            if (config_disabled_verify) {
                LOG_INFO(Lib_Http, "{}://{}: server cert verification disabled by configuration",
                         plan.scheme, plan.host);
            } else if (game_disabled_verify) {
                LOG_INFO(Lib_Http, "{}://{}: server cert verification disabled (ssl_flags={:#x})",
                         plan.scheme, plan.host, plan.settings.ssl_flags);
            }
        }
#endif

        httplib::Headers headers;
        for (const auto& [k, v] : plan.headers) {
            headers.emplace(k, std::string(TrimHeaderValue(v)));
        }
        if (plan.settings.accept_encoding_gzip && !game_set_accept_encoding) {
            headers.emplace("Accept-Encoding", "gzip");
        }

        const char* body_ptr =
            plan.body.empty() ? "" : reinterpret_cast<const char*>(plan.body.data());
        const size_t body_size = plan.body.size();

        auto dispatch_once = [&]() {
            switch (plan.method) {
            case ORBIS_HTTP_METHOD_GET:
                return cli.Get(plan.path, headers);
            case ORBIS_HTTP_METHOD_POST:
                return cli.Post(plan.path, headers, body_ptr, body_size, plan.content_type);
            case ORBIS_HTTP_METHOD_HEAD:
                return cli.Head(plan.path, headers);
            case ORBIS_HTTP_METHOD_OPTIONS:
                return cli.Options(plan.path, headers);
            case ORBIS_HTTP_METHOD_PUT:
                return cli.Put(plan.path, headers, body_ptr, body_size, plan.content_type);
            case ORBIS_HTTP_METHOD_DELETE:
                return cli.Delete(plan.path, headers, body_ptr, body_size, plan.content_type);
            case ORBIS_HTTP_METHOD_CUSTOM: {
                httplib::Request creq;
                creq.method = plan.method_str.empty() ? "GET" : plan.method_str;
                creq.path = plan.path;
                creq.headers = headers;
                if (body_size > 0) {
                    creq.body.assign(body_ptr, body_size);
                }
                return cli.send(creq);
            }
            default:
                LOG_ERROR(Lib_Http, "Unsupported method {}; using GET", plan.method);
                return cli.Get(plan.path, headers);
            }
        };

        auto result = dispatch_once();

        if (result && (result->status == 401 || result->status == 407) &&
            plan.settings.auth_enabled && plan.settings.auth_info_cb) {
            const bool is_proxy_auth = (result->status == 407);
            const char* challenge_hdr = is_proxy_auth ? "Proxy-Authenticate" : "WWW-Authenticate";
            std::string challenge;
            for (const auto& [k, v] : result->headers) {
                if (HeaderNameMatches(k, challenge_hdr)) {
                    challenge = v;
                    break;
                }
            }
            const bool is_digest =
                challenge.size() >= 6 && HeaderNameMatches(challenge.substr(0, 6), "Digest");
            std::string realm;
            if (const auto rpos = challenge.find("realm=\""); rpos != std::string::npos) {
                const auto rend = challenge.find('"', rpos + 7);
                if (rend != std::string::npos) {
                    realm = challenge.substr(rpos + 7, rend - (rpos + 7));
                }
            }
            std::array<char, 256> user_buf{};
            std::array<char, 256> pass_buf{};
            u8* entity_body = nullptr;
            u64 entity_size = 0;
            int is_save = 0;
            const int cb_res = plan.settings.auth_info_cb(
                plan.req_id, is_digest ? 1 : 0, realm.c_str(), user_buf.data(), pass_buf.data(), 0,
                &entity_body, &entity_size, &is_save, plan.settings.auth_info_user_arg);
            if (cb_res >= 0) {
                if (is_proxy_auth) {
                    if (is_digest) {
                        cli.set_proxy_digest_auth(user_buf.data(), pass_buf.data());
                    } else {
                        cli.set_proxy_basic_auth(user_buf.data(), pass_buf.data());
                    }
                } else {
                    if (is_digest) {
                        cli.set_digest_auth(user_buf.data(), pass_buf.data());
                    } else {
                        cli.set_basic_auth(user_buf.data(), pass_buf.data());
                    }
                }
                result = dispatch_once();
            }
        }

        if (!result) {
            const int err_val = static_cast<int>(result.error());
            LOG_ERROR(Lib_Http, "cpp-httplib failed for {} {}{}: error={} ({})",
                      HttpMethodName(plan.method), base_url, plan.path, err_val,
                      httplib::to_string(static_cast<httplib::Error>(err_val)));
            SynthesizeTransportFailureResponse(out_res);
            return TranslateHttplibError(result.error());
        }

        const std::string hop_url = base_url + plan.path;
        std::vector<std::pair<std::string, std::string>> resp_headers;
        resp_headers.reserve(result->headers.size());
        for (const auto& [k, v] : result->headers) {
            resp_headers.emplace_back(k, v);
        }
        std::string trailers_blob;
        if (!result->trailers.empty()) {
            for (const auto& [k, v] : result->trailers) {
                trailers_blob += k + ": " + v + "\r\n";
            }
            trailers_blob += "\r\n";
        }
        std::string reason;
        {
            const std::string label = HttpStatusLabel(result->status);
            const auto space = label.find(' ');
            reason = (space == std::string::npos) ? label : label.substr(space + 1);
        }
        const std::vector<u8> raw_bytes(result->body.begin(), result->body.end());
        out_res.PopulateFromRaw(result->status, "HTTP/1.1", reason, raw_bytes, resp_headers,
                                hop_url, std::move(trailers_blob), plan.settings.inflate_gzip);

        // -- PS4-faithful redirect decision --
        if (!plan.settings.auto_redirect) {
            break;
        }
        if (depth >= MaxRedirects) {
            LOG_INFO(Lib_Http,
                     "redirect depth limit ({}) reached; returning final response status={}",
                     MaxRedirects, out_res.status_code);
            break;
        }
        if (!IsFollowableRedirect(out_res.status_code, plan.method)) {
            break;
        }

        std::string location;
        for (const auto& [k, v] : result->headers) {
            if (HeaderNameMatches(k, "Location")) {
                location = v;
                break;
            }
        }
        if (location.empty()) {
            LOG_INFO(Lib_Http, "{} response without Location header; returning as-is",
                     out_res.status_code);
            break;
        }
        auto resolved = ResolveRedirectLocation(plan.scheme, plan.host, plan.port, location);
        if (!resolved) {
            LOG_INFO(Lib_Http,
                     "{} response Location='{}' unresolvable (relative or malformed); "
                     "returning as-is",
                     out_res.status_code, location);
            break;
        }

        const int prev_status = out_res.status_code;
        const s32 prev_method = plan.method;
        s32 next_method = MethodAfterRedirect(prev_status, prev_method);
        if (plan.settings.redirect_cb) {
            const int cb_res =
                plan.settings.redirect_cb(plan.req_id, prev_status, &next_method, location.c_str(),
                                          plan.settings.redirect_user_arg);
            if (cb_res < 0) {
                return ORBIS_HTTP_ERROR_ABORTED;
            }
        }
        const bool host_changed = (resolved->host != plan.host) || (resolved->port != plan.port);

        if (prev_status == 301 && plan.settings.cache_redirected_connection) {
            std::lock_guard<std::mutex> lock(g_state.m_mutex);
            g_state.Cache301RedirectLocked(
                plan.ctx_id, plan.scheme, plan.host, plan.port, plan.path,
                ResolvedRedirect{resolved->scheme, resolved->host, resolved->port, resolved->path});
        }

        plan.scheme = std::move(resolved->scheme);
        plan.host = std::move(resolved->host);
        plan.port = resolved->port;
        plan.path = std::move(resolved->path);
        plan.method = next_method;

        // 303 + non-HEAD downgrades the method to GET; drop the request body
        // and the headers that describe it.
        if (prev_status == 303 && prev_method != ORBIS_HTTP_METHOD_HEAD) {
            plan.body.clear();
            plan.content_type.clear();
            plan.headers.erase(
                std::remove_if(plan.headers.begin(), plan.headers.end(),
                               [](const auto& kv) {
                                   return HeaderNameMatches(kv.first, "Content-Type") ||
                                          HeaderNameMatches(kv.first, "Content-Length");
                               }),
                plan.headers.end());
        }

        // Cross-host: rewrite any game-supplied Host header
        // If the game didn't add one, cpp-httplib auto-generates the correct
        // value from the new base_url on the next iteration.
        if (host_changed) {
            std::string host_value = plan.host;
            const bool default_port = (plan.scheme == "https" && plan.port == 443) ||
                                      (plan.scheme == "http" && plan.port == 80);
            if (!default_port) {
                host_value += ":" + std::to_string(plan.port);
            }
            for (auto& [k, v] : plan.headers) {
                if (HeaderNameMatches(k, "Host")) {
                    v = host_value;
                }
            }
        }

        LOG_INFO(Lib_Http, "redirect: depth={} status={} {} -> {} {}://{}:{}{}", depth, prev_status,
                 HttpMethodName(prev_method), HttpMethodName(next_method), plan.scheme, plan.host,
                 plan.port, plan.path);
    }

    out_event_bits =
        ORBIS_HTTP_NB_EVENT_IN | ORBIS_HTTP_NB_EVENT_OUT | ORBIS_HTTP_NB_EVENT_RESOLVED;
    return 0;
#endif // ORBIS_HTTP_WITH_HTTPLIB
}

static std::string_view TrimHeaderValue(std::string_view value) {
    const auto first = value.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = value.find_last_not_of(" \t");
    return value.substr(first, last - first + 1);
}

// Case-insensitive ASCII comparison of two HTTP header names.
static bool HeaderNameMatches(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

static bool IsCredentialHeader(std::string_view name) {
    return HeaderNameMatches(name, "Authorization") ||
           HeaderNameMatches(name, "Proxy-Authorization") || HeaderNameMatches(name, "Cookie");
}

static std::string GetLibhttpSystemVersionString() {
    constexpr u32 sw_hex = Kernel::CURRENT_FIRMWARE_VERSION;
    const u32 major = ((sw_hex >> 0x18) & 0xf) + ((sw_hex >> 0x1c) * 10);
    const u32 minor = ((sw_hex >> 0x10) & 0xf) + (((sw_hex >> 0x14) & 0xf) * 10);
    return fmt::format("{}.{:02}", major, minor);
}

static std::string BuildLibhttpUserAgent(std::string_view app_user_agent) {
    const std::string libhttp_tag = fmt::format("libhttp/{}", GetLibhttpSystemVersionString());
    if (app_user_agent.empty()) {
        return fmt::format("{} (PlayStation 4)", libhttp_tag);
    }
    return fmt::format("{} {} (PlayStation 4)", app_user_agent, libhttp_tag);
}

// Resolve the headers vector for a template/connection/request id. Returns
// nullptr if id is invalid
static std::vector<std::pair<std::string, std::string>>* ResolveHeaders(int id,
                                                                        const char*& level) {
    if (auto it = g_state.templates.find(id); it != g_state.templates.end()) {
        level = "template";
        return &it->second.headers;
    }
    if (auto it = g_state.connections.find(id); it != g_state.connections.end()) {
        level = "connection";
        return &it->second.headers;
    }
    if (auto it = g_state.requests.find(id); it != g_state.requests.end()) {
        level = "request";
        return &it->second->headers;
    }
    return nullptr;
}

// Map common HTTP status codes to strings for logs.
static std::string HttpStatusLabel(int sc) {
    switch (sc) {
    case 0:
        return "0 (no status)";
    case 200:
        return "200 OK";
    case 204:
        return "204 No Content";
    case 301:
        return "301 Moved Permanently";
    case 302:
        return "302 Found";
    case 304:
        return "304 Not Modified";
    case 400:
        return "400 Bad Request";
    case 401:
        return "401 Unauthorized";
    case 403:
        return "403 Forbidden";
    case 404:
        return "404 Not Found";
    case 500:
        return "500 Internal Server Error";
    case 502:
        return "502 Bad Gateway";
    case 503:
        return "503 Service Unavailable";
    default:
        return std::to_string(sc);
    }
}

static int WaitForResponseReady(HttpRequest& req, std::unique_lock<std::mutex>& lock) {
    if (req.state == HttpRequestState::Aborted) {
        return ORBIS_HTTP_ERROR_ABORTED;
    }
    if (req.state == HttpRequestState::Created) {
        return ORBIS_HTTP_ERROR_BEFORE_SEND;
    }
    if (req.state == HttpRequestState::Sent) {
        return ORBIS_OK;
    }
    // state == Sending. Honor nonblock: return EAGAIN instead of blocking.
    if (req.settings.nonblock) {
        return ORBIS_HTTP_ERROR_EAGAIN;
    }
    req.cv.wait(lock, [&req]() {
        return req.state != HttpRequestState::Sending || g_state.shutting_down.load();
    });
    if (g_state.shutting_down.load() || req.state == HttpRequestState::Aborted) {
        return ORBIS_HTTP_ERROR_ABORTED;
    }
    return ORBIS_OK;
}

void NormalizeAndAppendPath(char* dest, char* src) {
    char* lastSlash;
    u64 length;

    lastSlash = strrchr(dest, '/');
    if (lastSlash == NULL) {
        length = strlen(dest);
        dest[length] = '/';
        dest[length + 1] = '\0';
    } else {
        lastSlash[1] = '\0';
    }
    if (*src == '/') {
        dest[0] = '\0';
    }
    length = strnlen(dest, 0x3fff);
    strncat(dest, src, 0x3fff - length);
    return;
}

// Returns ORBIS_OK on success or one of {INVALID_VALUE, UNKNOWN_SCHEME}.
static int CheckScheme(const char* scheme, bool& is_secure) {
    if (!scheme) {
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto match_ci = [](const char* s, const char* lit, size_t cap) -> bool {
        for (size_t i = 0; i < cap; ++i) {
            const char a = s[i];
            const char b = lit[i];
            if (a == '\0' && b == '\0')
                return true;
            if (a == '\0' || b == '\0')
                return false;
            const char fa = (a >= 'A' && a <= 'Z') ? char(a - 'A' + 'a') : a;
            const char fb = (b >= 'A' && b <= 'Z') ? char(b - 'A' + 'a') : b;
            if (fa != fb)
                return false;
        }
        return s[cap] == '\0' && lit[cap] == '\0';
    };
    if (match_ci(scheme, "HTTP", 0x20)) {
        is_secure = false;
        return ORBIS_OK;
    }
    if (match_ci(scheme, "HTTPS", 0x20)) {
        is_secure = true;
        return ORBIS_OK;
    }
    return ORBIS_HTTP_ERROR_UNKNOWN_SCHEME;
}

static bool ContainsCrLf(const char* s) {
    if (!s)
        return false;
    for (; *s; ++s) {
        if (*s == '\r' || *s == '\n')
            return true;
    }
    return false;
}

//***********************************
// TODO/WIP/Stubbed functions
//***********************************

int PS4_SYSV_ABI sceHttpAddCookie(int libhttpCtxId, const char* url, const char* cookie,
                                  u64 cookieLength) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, url={}, cookie={}, cookieLength={}",
              libhttpCtxId, url ? url : "(null)", cookie ? cookie : "(null)", cookieLength);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAddQuery() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAddRequestHeaderRaw() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAuthCacheExport() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAuthCacheFlush(int libhttpCtxId) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}", libhttpCtxId);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAuthCacheImport() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpCacheRedirectedConnectionEnabled(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->cache_redirected_connection = (isEnable != 0);
    LOG_INFO(Lib_Http, "cache_redirected_connection={} at {} level (id={})",
             s->cache_redirected_connection, level, id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpCookieExport(int libhttpCtxId, void* buffer, u64 bufferSize,
                                     u64* exportSize) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, buffer={}, bufferSize={}, exportSize={}",
              libhttpCtxId, fmt::ptr(buffer), bufferSize, fmt::ptr(exportSize));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpCookieFlush(int libhttpCtxId) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}", libhttpCtxId);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpCookieImport(int libhttpCtxId, const void* buffer, u64 bufferSize) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, buffer={}, bufferSize={}", libhttpCtxId,
              fmt::ptr(buffer), bufferSize);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpCreateConnection(int tmplId, const char* serverName, const char* scheme,
                                         u16 port, int isEnableKeepalive) {
    LOG_INFO(Lib_Http, "called tmplId={}, serverName={}, scheme={}, port={}, isEnableKeepalive={}",
             tmplId, serverName ? serverName : "(null)", scheme ? scheme : "(null)", port,
             isEnableKeepalive);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.templates.contains(tmplId)) {
        LOG_ERROR(Lib_Http, "Invalid tmplId={}", tmplId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }

    if (!serverName) {
        LOG_ERROR(Lib_Http, "serverName is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    bool is_secure = false;
    if (int sc = CheckScheme(scheme, is_secure); sc < 0) {
        LOG_ERROR(Lib_Http, "scheme rejected: '{}' -> {:#x}", scheme ? scheme : "(null)", sc);
        return sc;
    }

    std::string scheme_str = is_secure ? "https" : "http";
    std::string host_str = serverName;
    u16 effective_port = port;
    ApplyHostOverride(scheme_str, host_str, effective_port, is_secure);
    const int conn_id = ++g_state.next_obj_id;
    HttpConnection conn;
    conn.tmpl_id = tmplId;
    conn.scheme = scheme_str;
    conn.hostname = host_str;
    conn.port = effective_port;
    conn.keep_alive = (isEnableKeepalive != 0);
    conn.is_secure = is_secure;
    conn.url = scheme_str + "://" + host_str + ":" + std::to_string(effective_port);
    if (auto tmpl_it = g_state.templates.find(tmplId); tmpl_it != g_state.templates.end()) {
        conn.settings = tmpl_it->second.settings;
        conn.epoll_id = tmpl_it->second.epoll_id;
        conn.epoll_user_arg = tmpl_it->second.epoll_user_arg;
    }
    g_state.connections.emplace(conn_id, std::move(conn));
    LOG_INFO(Lib_Http, "created connection connId={} url={}", conn_id,
             g_state.connections[conn_id].url);
    return conn_id;
}

int PS4_SYSV_ABI sceHttpCreateConnectionWithURL(int tmplId, const char* url, bool enableKeepalive) {
    LOG_INFO(Lib_Http, "called tmplId={}, url={}, enableKeepalive={}", tmplId, url ? url : "(null)",
             enableKeepalive);
    {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        if (!g_state.inited) {
            LOG_ERROR(Lib_Http, "Not initialized");
            return ORBIS_HTTP_ERROR_BEFORE_INIT;
        }
        if (!g_state.templates.contains(tmplId)) {
            LOG_ERROR(Lib_Http, "Invalid tmplId={}", tmplId);
            return ORBIS_HTTP_ERROR_INVALID_ID;
        }
    }
    if (!url) {
        LOG_ERROR(Lib_Http, "url is null");
        return ORBIS_HTTP_ERROR_INVALID_URL;
    }

    u64 required = 0;
    int parse_ret = sceHttpUriParse(nullptr, url, nullptr, &required, 0);
    if (parse_ret < 0) {
        LOG_ERROR(Lib_Http, "URI pre-parse failed: {:#x}", parse_ret);
        return parse_ret; // already an ORBIS_HTTP_ERROR_*
    }
    std::vector<char> pool(required);
    OrbisHttpUriElement parsed{};
    parse_ret = sceHttpUriParse(&parsed, url, pool.data(), &required, required);
    if (parse_ret < 0) {
        LOG_ERROR(Lib_Http, "URI parse failed: {:#x}", parse_ret);
        return parse_ret;
    }

    std::string scheme_str = parsed.scheme ? parsed.scheme : "";
    bool is_secure = false;
    if (int sc = CheckScheme(parsed.scheme, is_secure); sc < 0) {
        LOG_ERROR(Lib_Http, "URL scheme rejected: '{}' -> {:#x}", scheme_str, sc);
        return sc;
    }
    if (!parsed.hostname || !parsed.hostname[0]) {
        LOG_ERROR(Lib_Http, "URL has no hostname");
        return ORBIS_HTTP_ERROR_INVALID_URL;
    }

    scheme_str = is_secure ? "https" : "http";
    u16 port = parsed.port;
    std::string host_str = parsed.hostname;
    ApplyHostOverride(scheme_str, host_str, port, is_secure);

    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized (raced with Term?)");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.templates.contains(tmplId)) {
        LOG_ERROR(Lib_Http, "Invalid tmplId={} (raced with DeleteTemplate?)", tmplId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }

    int conn_id = ++g_state.next_obj_id;
    HttpConnection conn;
    conn.tmpl_id = tmplId;
    conn.url = url;
    conn.scheme = scheme_str;
    conn.hostname = host_str;
    conn.port = port;
    conn.keep_alive = enableKeepalive;
    conn.is_secure = is_secure;
    if (auto tmpl_it = g_state.templates.find(tmplId); tmpl_it != g_state.templates.end()) {
        conn.settings = tmpl_it->second.settings;
        conn.epoll_id = tmpl_it->second.epoll_id;
        conn.epoll_user_arg = tmpl_it->second.epoll_user_arg;
    }
    g_state.connections.emplace(conn_id, std::move(conn));
    LOG_INFO(Lib_Http, "created connection connId={} host={} port={} scheme={}", conn_id,
             g_state.connections[conn_id].hostname, port, scheme_str);
    return conn_id;
}

int PS4_SYSV_ABI sceHttpCreateRequest(int connId, int method, const char* path, u64 contentLength) {
    LOG_INFO(Lib_Http, "called connId={}, method={}, path={}, contentLength={}", connId, method,
             path ? path : "(null)", contentLength);
    std::string url;
    {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        if (!g_state.inited) {
            LOG_ERROR(Lib_Http, "Not initialized");
            return ORBIS_HTTP_ERROR_BEFORE_INIT;
        }
        auto it = g_state.connections.find(connId);
        if (it == g_state.connections.end()) {
            LOG_ERROR(Lib_Http, "Invalid connId={}", connId);
            return ORBIS_HTTP_ERROR_INVALID_ID;
        }
        if (!path) {
            LOG_ERROR(Lib_Http, "path is null");
            return ORBIS_HTTP_ERROR_INVALID_VALUE;
        }
        if (ContainsCrLf(path)) {
            LOG_ERROR(Lib_Http, "path contains CR/LF (CRLF-injection rejected): {}", path);
            return ORBIS_HTTP_ERROR_INVALID_VALUE;
        }
        const auto& conn = it->second;
        url = conn.scheme + "://" + conn.hostname + ":" + std::to_string(conn.port);
        if (path[0] != '\0') {
            if (path[0] != '/') {
                url.push_back('/');
            }
            url.append(path);
        }
    }
    return sceHttpCreateRequestWithURL(connId, method, url.c_str(), contentLength);
}

int PS4_SYSV_ABI sceHttpCreateRequestWithURL(int connId, s32 method, const char* url,
                                             u64 contentLength) {
    LOG_INFO(Lib_Http, "called connId={}, method={}, url={}, contentLength={}", connId, method,
             url ? url : "(null)", contentLength);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    auto conn_it = g_state.connections.find(connId);
    if (conn_it == g_state.connections.end()) {
        LOG_ERROR(Lib_Http, "Invalid connId={}", connId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (!url) {
        LOG_ERROR(Lib_Http, "url is null");
        return ORBIS_HTTP_ERROR_INVALID_URL;
    }

    if (method > 8 || ((0x177u >> (static_cast<u32>(method) & 0x1f)) & 1u) == 0) {
        LOG_ERROR(Lib_Http, "method {} not accepted", method);
        return ORBIS_HTTP_ERROR_UNKNOWN_METHOD;
    }
    const int req_id = ++g_state.next_obj_id;
    auto req = std::make_shared<HttpRequest>();
    req->conn_id = connId;
    req->method = method;
    req->url = url;
    req->content_length = contentLength;
    req->settings = conn_it->second.settings;
    req->epoll_id = conn_it->second.epoll_id;
    req->epoll_user_arg = conn_it->second.epoll_user_arg;
    g_state.requests.emplace(req_id, std::move(req));
    LOG_INFO(Lib_Http, "created request reqId={}", req_id);
    return req_id;
}

int PS4_SYSV_ABI sceHttpCreateTemplate(int libhttpCtxId, const char* userAgent, int httpVer,
                                       int isAutoProxyConf) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, userAgent={}, httpVer={}, isAutoProxyConf={}",
             libhttpCtxId, userAgent ? userAgent : "(null)", httpVer, isAutoProxyConf);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    const int tmpl_id = ++g_state.next_obj_id;
    HttpTemplate tmpl;
    tmpl.ctx_id = libhttpCtxId;
    tmpl.user_agent = BuildLibhttpUserAgent(userAgent ? userAgent : "");
    tmpl.http_version = httpVer;
    tmpl.auto_proxy_conf = isAutoProxyConf;
    tmpl.settings.accept_encoding_gzip = g_state.default_accept_encoding_gzip;
    g_state.templates.emplace(tmpl_id, std::move(tmpl));
    LOG_INFO(Lib_Http, "created template tmplId={}", tmpl_id);
    return tmpl_id;
}

int PS4_SYSV_ABI sceHttpDbgEnableProfile() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgGetConnectionStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgGetRequestStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgSetPrintf() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgShowConnectionStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgShowMemoryPoolStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgShowRequestStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDbgShowStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetAuthEnabled(int id, int* isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, fmt::ptr(isEnable));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!isEnable) {
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    const HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *isEnable = s->auth_enabled ? 1 : 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetConnectionStat() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetCookie(int libhttpCtxId, const char* url, char* cookie, u64* required,
                                  u64 prepared, int isSecure) {
    LOG_ERROR(Lib_Http,
              "(STUBBED) called libhttpCtxId={}, url={}, cookie={}, required={}, prepared={}, "
              "isSecure={}",
              libhttpCtxId, url ? url : "(null)", fmt::ptr(cookie), fmt::ptr(required), prepared,
              isSecure);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetCookieEnabled(int id, int* isEnable) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, isEnable={}", id, fmt::ptr(isEnable));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetCookieStats(int libhttpCtxId, OrbisHttpCookieStats* stats) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, stats={}", libhttpCtxId,
              fmt::ptr(stats));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetEpollId() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetMemoryPoolStats(int libhttpCtxId,
                                           OrbisHttpMemoryPoolStats* currentStat) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, currentStat={}", libhttpCtxId,
             fmt::ptr(currentStat));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!currentStat) {
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.context_info.find(libhttpCtxId);
    if (it == g_state.context_info.end()) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    g_state.UpdatePoolStatsLocked(libhttpCtxId);
    std::memset(currentStat, 0, sizeof(OrbisHttpMemoryPoolStats));
    currentStat->poolSize = it->second.pool_size;
    currentStat->maxInuseSize = it->second.max_inuse_size;
    currentStat->currentInuseSize = it->second.current_inuse_size;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetRegisteredCtxIds() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpInit(int libnetMemId, int libsslCtxId, u64 poolSize) {
    LOG_INFO(Lib_Http, "called libnetMemId={}, libsslCtxId={}, poolSize={}", libnetMemId,
             libsslCtxId, poolSize);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (poolSize == 0) {
        LOG_ERROR(Lib_Http, "poolSize is zero");
        return ORBIS_KERNEL_ERROR_EINVAL;
    }
    const int ctx_id = ++g_state.next_ctx_id;
    g_state.active_contexts.insert(ctx_id);
    g_state.context_info.emplace(ctx_id, HttpContextInfo{libsslCtxId, poolSize, 0, 0});
    g_state.inited = true; // true while at least one context is alive
    g_state.shutting_down.store(false);
    LOG_INFO(Lib_Http, "initialized -> ctxId={} (active contexts: {})", ctx_id,
             g_state.active_contexts.size());
    return ctx_id;
}

int PS4_SYSV_ABI sceHttpRedirectCacheFlush(int libhttpCtxId) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}", libhttpCtxId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    size_t cached_count = 0;
    if (auto it = g_state.redirect_cache_301.find(libhttpCtxId);
        it != g_state.redirect_cache_301.end()) {
        cached_count = it->second.size();
    }
    g_state.redirect_cache_301.erase(libhttpCtxId);
    LOG_INFO(Lib_Http, "flushed {} cached 301 redirect(s) for ctxId={}", cached_count,
             libhttpCtxId);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpRequestGetAllHeaders() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSendRequest(int reqId, const void* postData, u64 size) {
    LOG_INFO(Lib_Http, "called reqId={}, postData={}, size={}", reqId, fmt::ptr(postData), size);
    std::shared_ptr<HttpRequest> req_ptr;
    SendRequestPlan plan;
    {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        if (!g_state.inited) {
            LOG_ERROR(Lib_Http, "Not initialized");
            return ORBIS_HTTP_ERROR_BEFORE_INIT;
        }
        auto it = g_state.requests.find(reqId);
        if (it == g_state.requests.end()) {
            LOG_ERROR(Lib_Http, "Invalid reqId={}", reqId);
            return ORBIS_HTTP_ERROR_INVALID_ID;
        }
        auto& req = *it->second;
        if (req.state == HttpRequestState::Sending || req.state == HttpRequestState::Sent) {
            LOG_ERROR(Lib_Http, "Request already sent (reqId={})", reqId);
            return ORBIS_HTTP_ERROR_AFTER_SEND;
        }
        if (req.state == HttpRequestState::Aborted) {
            LOG_ERROR(Lib_Http, "Request was aborted (reqId={})", reqId);
            return ORBIS_HTTP_ERROR_ABORTED;
        }
        // Created to Sending. Worker thread will move to Sent.
        req.state = HttpRequestState::Sending;
        req_ptr = it->second;
        LogSendRequestSettings(req, reqId, size);

        int unused_tmpl_id = 0;
        g_state.BuildSendPlanLocked(reqId, plan, unused_tmpl_id);
        if (postData && size > 0) {
            plan.body.assign(static_cast<const u8*>(postData),
                             static_cast<const u8*>(postData) + size);
        }
    }

    const bool online = EmulatorSettings.IsConnectedToNetwork();
    LOG_INFO(Lib_Http, "reqId={} dispatched to async worker [{} {} {}://{}:{}{}]", reqId,
             online ? "ONLINE" : "OFFLINE", HttpMethodName(plan.method), plan.scheme, plan.host,
             plan.port, plan.path);

    std::thread([req_ptr, reqId, plan = std::move(plan), online]() {
        HttpResponse local_res;
        s32 worker_errno = 0;
        u32 success_event_bits = 0; // 0 = no event (offline path uses failure bits)
        int ssl_err = 0;
        u32 ssl_err_detail = 0;

        if (!online) {
            SynthesizeTransportFailureResponse(local_res);
            worker_errno = ORBIS_HTTP_ERROR_RESOLVER_ENODNS;
        } else {
            worker_errno =
                RunRealHttpRequest(plan, local_res, success_event_bits, ssl_err, ssl_err_detail);
        }

        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        if (g_state.shutting_down.load() || req_ptr->deleted ||
            req_ptr->state == HttpRequestState::Aborted) {
            const char* reason = g_state.shutting_down.load() ? "shutdown"
                                 : req_ptr->deleted           ? "deleted"
                                                              : "aborted";
            LOG_INFO(Lib_Http,
                     "reqId={} worker finished but request was {} before completion; "
                     "dropping result (would have been status={}, errno={:#x})",
                     reqId, reason, local_res.status_code, static_cast<u32>(worker_errno));
            req_ptr->cv.notify_all();
            return;
        }
        req_ptr->res = std::move(local_res);
        req_ptr->state = HttpRequestState::Sent;
        req_ptr->last_errno = worker_errno;
        req_ptr->ssl_error = ssl_err;
        req_ptr->ssl_error_detail = ssl_err_detail;
        g_state.UpdatePoolStatsLocked(plan.ctx_id);
        if (worker_errno == 0) {
            LOG_INFO(Lib_Http, "(SUCCESS) reqId={} status={} body={} bytes", reqId,
                     req_ptr->res.status_code, req_ptr->res.body.size());
        } else {
            LOG_INFO(Lib_Http, "(TRANSPORT FAIL) reqId={} -> {} (body {} bytes, errno={:#x})",
                     reqId, req_ptr->res.status_code, req_ptr->res.body.size(),
                     static_cast<u32>(worker_errno));
        }
        req_ptr->cv.notify_all();

        // Push an epoll event so sceHttpWaitRequest callers see completion.
        if (req_ptr->epoll_id != 0) {
            auto epoll_it = g_state.epolls.find(req_ptr->epoll_id);
            if (epoll_it != g_state.epolls.end() && !epoll_it->second->destroyed) {
                u32 event_bits;
                if (worker_errno == 0) {
                    event_bits = success_event_bits;
                } else {
                    event_bits = ORBIS_HTTP_NB_EVENT_RESOLVER_ERR | ORBIS_HTTP_NB_EVENT_HUP;
                }
                OrbisHttpNBEvent ev{};
                ev.events = event_bits;
                ev.eventDetail = event_bits;
                ev.id = reqId;
                ev.userArg = req_ptr->epoll_user_arg;
                epoll_it->second->events.push_back(ev);
                epoll_it->second->cv.notify_all();
                LOG_DEBUG(Lib_Http, "pushed epoll event for reqId={} on epoll={} bits={:#x}", reqId,
                          req_ptr->epoll_id, event_bits);
            }
        }
    }).detach();

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetAuthEnabled(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->auth_enabled = (isEnable != 0);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetAuthInfoCallback(int id, OrbisHttpAuthInfoCallback cbfunc,
                                            void* userArg) {
    LOG_INFO(Lib_Http, "called id={}, cbfunc={}, userArg={}", id,
             fmt::ptr(reinterpret_cast<void*>(cbfunc)), fmt::ptr(userArg));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->auth_info_cb = cbfunc;
    s->auth_info_user_arg = userArg;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetChunkedTransferEnabled(int id, int isEnable) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, isEnable={}", id, isEnable);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieEnabled(int id, int isEnable) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, isEnable={}", id, isEnable);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieMaxNum(int libhttpCtxId, u32 num) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, num={}", libhttpCtxId, num);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieMaxNumPerDomain(int libhttpCtxId, u32 num) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, num={}", libhttpCtxId, num);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieMaxSize(int libhttpCtxId, u32 size) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, size={}", libhttpCtxId, size);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieRecvCallback(int id, OrbisHttpCookieRecvCallback cbfunc,
                                              void* userArg) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, cbfunc={}, userArg={}", id,
              fmt::ptr(reinterpret_cast<void*>(cbfunc)), fmt::ptr(userArg));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieSendCallback(int id, OrbisHttpCookieSendCallback cbfunc,
                                              void* userArg) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, cbfunc={}, userArg={}", id,
              fmt::ptr(reinterpret_cast<void*>(cbfunc)), fmt::ptr(userArg));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetCookieTotalMaxSize(int libhttpCtxId, u32 size) {
    LOG_ERROR(Lib_Http, "(STUBBED) called libhttpCtxId={}, size={}", libhttpCtxId, size);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetDelayBuildRequestEnabled(int id, int isEnable) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, isEnable={}", id, isEnable);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetEpollId() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetHttp09Enabled(int id, int isEnable) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, isEnable={}", id, isEnable);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetPolicyOption() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetPriorityOption() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetRedirectCallback(int id, OrbisHttpRedirectCallback cbfunc,
                                            void* userArg) {
    LOG_INFO(Lib_Http, "called id={}, cbfunc={}, userArg={}", id,
             fmt::ptr(reinterpret_cast<void*>(cbfunc)), fmt::ptr(userArg));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->redirect_cb = cbfunc;
    s->redirect_user_arg = userArg;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetRequestStatusCallback(int id, OrbisHttpRequestStatusCallback cbfunc,
                                                 void* userArg) {
    LOG_ERROR(Lib_Http, "(STUBBED) called id={}, cbfunc={}, userArg={}", id,
              fmt::ptr(reinterpret_cast<void*>(cbfunc)), fmt::ptr(userArg));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetSocketCreationCallback() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsFreeCaList(int libhttpCtxId, OrbisHttpsCaList* caList) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, caList={}", libhttpCtxId, fmt::ptr(caList));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (!caList) {
        LOG_ERROR(Lib_Http, "caList is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    caList->certsNum = 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsGetCaList(int httpCtxId, OrbisHttpsCaList* list) {
    LOG_INFO(Lib_Http, "called httpCtxId={}, list={}", httpCtxId, fmt::ptr(list));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(httpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid httpCtxId={}", httpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (!list) {
        LOG_ERROR(Lib_Http, "list output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    list->certsNum = 0;
    LOG_ERROR(Lib_Http, "returning empty CA list (libSceSsl integration not implemented)");
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsGetSslError(int id, int* errNum, u32* detail) {
    LOG_INFO(Lib_Http, "called id={}, errNum={}, detail={}", id, fmt::ptr(errNum),
             fmt::ptr(detail));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!errNum) {
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.requests.find(id);
    if (it == g_state.requests.end()) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *errNum = it->second->ssl_error;
    if (detail) {
        *detail = it->second->ssl_error_detail;
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsLoadCert(int libhttpCtxId, int caCertNum, const void** caList,
                                  const void* cert, const void* privKey) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, caCertNum={}, caList={}, cert={}, privKey={}",
             libhttpCtxId, caCertNum, fmt::ptr(caList), fmt::ptr(cert), fmt::ptr(privKey));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto& ctx_info = g_state.context_info[libhttpCtxId];
    std::vector<std::vector<u8>> parsed_cas;
    std::vector<u8> parsed_client_cert;
    std::vector<u8> parsed_client_key;
    bool saw_unparsed = false;

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    struct SslDataBlob {
        const void* ptr;
        u64 size;
    };
    auto parse_x509_blob = [&](const void* data_ptr, std::vector<std::vector<u8>>& out_ders) {
        if (!data_ptr) {
            return;
        }
        const auto* blob = static_cast<const SslDataBlob*>(data_ptr);
        if (!blob->ptr || blob->size == 0 || blob->size > 4 * 1024 * 1024) {
            return;
        }
        const int sz = static_cast<int>(blob->size);
        bool parsed_any = false;
        if (BIO* bio = BIO_new_mem_buf(blob->ptr, sz)) {
            while (X509* x509 = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr)) {
                const int der_len = i2d_X509(x509, nullptr);
                if (der_len > 0) {
                    std::vector<u8> der(static_cast<size_t>(der_len));
                    unsigned char* p = der.data();
                    if (i2d_X509(x509, &p) == der_len) {
                        out_ders.push_back(std::move(der));
                        parsed_any = true;
                    }
                }
                X509_free(x509);
            }
            ERR_clear_error();
            BIO_free(bio);
        }
        if (!parsed_any) {
            const auto* p = static_cast<const unsigned char*>(blob->ptr);
            if (X509* x509 = d2i_X509(nullptr, &p, sz)) {
                const int der_len = i2d_X509(x509, nullptr);
                if (der_len > 0) {
                    std::vector<u8> der(static_cast<size_t>(der_len));
                    unsigned char* out_p = der.data();
                    if (i2d_X509(x509, &out_p) == der_len) {
                        out_ders.push_back(std::move(der));
                        parsed_any = true;
                    }
                }
                X509_free(x509);
            }
            ERR_clear_error();
        }
        if (!parsed_any) {
            saw_unparsed = true;
        }
    };

    if (caCertNum > 0 && caList) {
        for (int i = 0; i < caCertNum; ++i) {
            parse_x509_blob(caList[i], parsed_cas);
        }
    }
    if (cert) {
        std::vector<std::vector<u8>> certs;
        parse_x509_blob(cert, certs);
        if (!certs.empty()) {
            parsed_client_cert = std::move(certs.front());
        }
    }
    if (privKey) {
        const auto* blob = static_cast<const SslDataBlob*>(privKey);
        if (blob->ptr && blob->size > 0 && blob->size <= 4 * 1024 * 1024) {
            const int sz = static_cast<int>(blob->size);
            EVP_PKEY* pkey = nullptr;
            if (BIO* bio = BIO_new_mem_buf(blob->ptr, sz)) {
                pkey = PEM_read_bio_PrivateKey(bio, nullptr, nullptr, nullptr);
                if (!pkey) {
                    ERR_clear_error();
                    (void)BIO_reset(bio);
                    pkey = d2i_PrivateKey_bio(bio, nullptr);
                }
                ERR_clear_error();
                BIO_free(bio);
            }
            if (pkey) {
                if (BIO* out_bio = BIO_new(BIO_s_mem())) {
                    if (i2d_PKCS8PrivateKey_bio(out_bio, pkey, nullptr, nullptr, 0, nullptr,
                                                nullptr) == 1) {
                        BUF_MEM* bptr = nullptr;
                        BIO_get_mem_ptr(out_bio, &bptr);
                        if (bptr && bptr->length > 0) {
                            const auto* bytes = reinterpret_cast<const u8*>(bptr->data);
                            parsed_client_key.assign(bytes, bytes + bptr->length);
                        }
                    }
                    BIO_free(out_bio);
                }
                EVP_PKEY_free(pkey);
            } else {
                saw_unparsed = true;
            }
        }
    }
#else
    if ((caCertNum > 0 && caList) || cert || privKey) {
        saw_unparsed = true;
    }
#endif

    for (auto& der : parsed_cas) {
        ctx_info.ca_certs_der.push_back(std::move(der));
    }
    if (!parsed_client_cert.empty()) {
        ctx_info.client_cert_der = std::move(parsed_client_cert);
    }
    if (!parsed_client_key.empty()) {
        ctx_info.client_key_der = std::move(parsed_client_key);
    }
    if (saw_unparsed && ctx_info.ca_certs_der.empty()) {
        g_state.contexts_with_loaded_certs.insert(libhttpCtxId);
    } else {
        g_state.contexts_with_loaded_certs.erase(libhttpCtxId);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsSetMinSslVersion(int id, int version) {
    LOG_INFO(Lib_Http, "called id={}, version={}", id, version);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (version < 1 || version > 5) {
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->min_ssl_version = version;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsSetSslCallback(int id, OrbisHttpsCallback cbfunc, void* userArg) {
    LOG_INFO(Lib_Http, "called id={}, cbfunc={}, userArg={}", id,
             fmt::ptr(reinterpret_cast<void*>(cbfunc)), fmt::ptr(userArg));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->ssl_cb = cbfunc;
    s->ssl_user_arg = userArg;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsSetSslVersion(int id, int version) {
    LOG_INFO(Lib_Http, "called id={}, version={}", id, version);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (version < 1 || version > 5) {
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->ssl_version = version;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsUnloadCert(int libhttpCtxId) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}", libhttpCtxId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (auto it = g_state.context_info.find(libhttpCtxId); it != g_state.context_info.end()) {
        it->second.ca_certs_der.clear();
        it->second.client_cert_der.clear();
        it->second.client_key_der.clear();
    }
    g_state.contexts_with_loaded_certs.erase(libhttpCtxId);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpWaitRequest(OrbisHttpEpollHandle eh, OrbisHttpNBEvent* nbev, int maxevents,
                                    int timeout) {
    LOG_DEBUG(Lib_Http, "called eh={}, nbev={}, maxevents={}, timeout={}", fmt::ptr(eh),
              fmt::ptr(nbev), maxevents, timeout);
    std::unique_lock<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (maxevents <= 0 || !eh || !nbev) {
        LOG_ERROR(Lib_Http, "InvalidValue (maxevents={}, eh={}, nbev={})", maxevents, fmt::ptr(eh),
                  fmt::ptr(nbev));
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    int epoll_id = DecodeEpollHandle(eh);
    auto it = g_state.epolls.find(epoll_id);
    if (it == g_state.epolls.end()) {
        LOG_ERROR(Lib_Http, "Invalid epoll handle (id={})", epoll_id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto epoll_ptr = it->second;

    // if the epoll's abort flag is
    // already set, return Aborted immediately without draining or waiting.
    if (epoll_ptr->abort_requested) {
        LOG_INFO(Lib_Http, "epoll id={} already aborted, returning ABORTED", epoll_id);
        return ORBIS_HTTP_ERROR_ABORTED;
    }

    auto drain_into_output = [&]() -> int {
        int count = 0;
        while (count < maxevents && !epoll_ptr->events.empty()) {
            nbev[count] = epoll_ptr->events.front();
            epoll_ptr->events.pop_front();
            ++count;
        }
        return count;
    };

    // Events already queued: drain and return immediately.
    int already = drain_into_output();
    if (already > 0) {
        LOG_INFO(Lib_Http, "epoll id={} returned {} events (no wait)", epoll_id, already);
        return already;
    }

    // No events queued. Behavior depends on timeout.
    if (timeout == 0) {
        // Poll mode: don't wait, just return 0.
        return 0;
    }
    if (epoll_ptr->destroyed || g_state.shutting_down.load()) {
        // Don't wait if we already know we'd be woken right away.
        return 0;
    }

    auto predicate = [&]() {
        return !epoll_ptr->events.empty() || epoll_ptr->destroyed || epoll_ptr->abort_requested ||
               g_state.shutting_down.load();
    };
    if (timeout < 0) {
        epoll_ptr->cv.wait(lock, predicate);
    } else {
        epoll_ptr->cv.wait_for(lock, std::chrono::microseconds(timeout), predicate);
    }

    // If AbortWaitRequest fired during the wait, return ABORTED
    if (epoll_ptr->abort_requested) {
        LOG_INFO(Lib_Http, "epoll id={} woken by abort, returning ABORTED", epoll_id);
        return ORBIS_HTTP_ERROR_ABORTED;
    }
    int count = drain_into_output();
    if (epoll_ptr->destroyed) {
        LOG_INFO(Lib_Http, "epoll id={} woken because destroyed; returning {} events", epoll_id,
                 count);
    } else {
        LOG_INFO(Lib_Http, "epoll id={} returned {} events after wait", epoll_id, count);
    }
    return count;
}

int PS4_SYSV_ABI sceHttpUriCopy() {
    LOG_ERROR(Lib_Http, "(STUBBED) called");
    return ORBIS_OK;
}

//***********************************
// Init/Terminate functions
//***********************************
int PS4_SYSV_ABI sceHttpTerm(int libhttpCtxId) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}", libhttpCtxId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (g_state.active_contexts.erase(libhttpCtxId) == 0) {
        LOG_ERROR(Lib_Http, "Invalid or already-terminated ctxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    g_state.context_info.erase(libhttpCtxId);
    g_state.contexts_with_loaded_certs.erase(libhttpCtxId);
    g_state.redirect_cache_301.erase(libhttpCtxId);
    if (g_state.active_contexts.empty()) {
        // Last context torn down - wipe all dependent objects.
        LOG_INFO(Lib_Http, "last context terminated, clearing state");
        g_state.shutting_down.store(true);
        size_t in_flight = 0;
        for (auto& [id, req_ptr] : g_state.requests) {
            if (req_ptr->state == HttpRequestState::Sending) {
                ++in_flight;
            }
        }
        if (in_flight > 0) {
            LOG_INFO(Lib_Http, "Term: {} request(s) still in flight,results will be abandoned",
                     in_flight);
        }
        for (auto& [id, req_ptr] : g_state.requests) {
            req_ptr->deleted = true;
            req_ptr->state = HttpRequestState::Aborted;
            req_ptr->cv.notify_all(); // wake blocked waiters before wiping the map
        }
        for (auto& [id, epoll_ptr] : g_state.epolls) {
            epoll_ptr->destroyed = true;
            epoll_ptr->cv.notify_all(); // wake any sceHttpWaitRequest blocker
        }
        g_state.requests.clear();
        g_state.connections.clear();
        g_state.templates.clear();
        g_state.epolls.clear();
        g_state.contexts_with_loaded_certs.clear();
        g_state.context_info.clear();
        g_state.redirect_cache_301.clear();
        g_state.inited = false;
    } else {
        LOG_INFO(Lib_Http, "ctxId={} terminated, {} contexts still active", libhttpCtxId,
                 g_state.active_contexts.size());
    }
    return ORBIS_OK;
}

//***********************************
// Misc functions
//***********************************
int PS4_SYSV_ABI sceHttpSetRecvBlockSize(int id, u32 blockSize) {
    LOG_INFO(Lib_Http, "called id={}, blockSize={}", id, blockSize);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->recv_block_size = blockSize;
    LOG_INFO(Lib_Http, "set {} id={} recv_block_size={}", level, id, blockSize);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetProxy(int id, int httpProxyConf, int wlanProxyConf, const char* host,
                                 u16 port) {
    LOG_INFO(Lib_Http, "called id={}, httpProxyConf={}, wlanProxyConf={}, host={}, port={}", id,
             httpProxyConf, wlanProxyConf, host ? host : "(null)", port);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!host) {
        LOG_ERROR(Lib_Http, "host is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->proxy_http_conf = httpProxyConf;
    s->proxy_wlan_conf = wlanProxyConf;
    s->proxy_host = host;
    s->proxy_port = port;
    s->proxy_username.clear();
    s->proxy_password.clear();
    LOG_INFO(Lib_Http, "set {} id={} proxy={}:{} (httpConf={}, wlanConf={})", level, id, host, port,
             httpProxyConf, wlanProxyConf);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetAcceptEncodingGZIPEnabled(int id, int* isEnable) {
    LOG_INFO(Lib_Http, "called id={}", id);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!isEnable) {
        LOG_ERROR(Lib_Http, "isEnable output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *isEnable = s->accept_encoding_gzip ? 1 : 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetDefaultAcceptEncodingGZIPEnabled(int libhttpCtxId, int isEnable) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, isEnable={}", libhttpCtxId, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    g_state.default_accept_encoding_gzip = (isEnable != 0);
    LOG_INFO(Lib_Http, "set library default accept_encoding_gzip={}",
             g_state.default_accept_encoding_gzip);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetAcceptEncodingGZIPEnabled(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->accept_encoding_gzip = (isEnable != 0);
    LOG_INFO(Lib_Http, "set {} id={} accept_encoding_gzip={}", level, id, s->accept_encoding_gzip);
    return ORBIS_OK;
}

//***********************************
// Non-blocking processing functions
//***********************************
int PS4_SYSV_ABI sceHttpCreateEpoll(int libhttpCtxId, OrbisHttpEpollHandle* eh) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, eh={}", libhttpCtxId, fmt::ptr(eh));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (!eh) {
        LOG_ERROR(Lib_Http, "eh output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    int epoll_id = ++g_state.next_obj_id;
    auto epoll = std::make_shared<Epoll>();
    epoll->ctx_id = libhttpCtxId;
    g_state.epolls.emplace(epoll_id, std::move(epoll));
    *eh = EncodeEpollHandle(epoll_id);
    LOG_INFO(Lib_Http, "created epoll id={} (handle={})", epoll_id, fmt::ptr(*eh));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpDestroyEpoll(int libhttpCtxId, OrbisHttpEpollHandle eh) {
    LOG_INFO(Lib_Http, "called libhttpCtxId={}, eh={}", libhttpCtxId, fmt::ptr(eh));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!g_state.active_contexts.contains(libhttpCtxId)) {
        LOG_ERROR(Lib_Http, "Invalid libhttpCtxId={}", libhttpCtxId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (!eh) {
        LOG_ERROR(Lib_Http, "eh is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    int epoll_id = DecodeEpollHandle(eh);
    auto it = g_state.epolls.find(epoll_id);
    if (it == g_state.epolls.end()) {
        LOG_ERROR(Lib_Http, "Invalid epoll handle (id={})", epoll_id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (it->second->ctx_id != libhttpCtxId) {
        LOG_ERROR(Lib_Http, "ctxId mismatch: epoll ctx_id={} but caller passed {}",
                  it->second->ctx_id, libhttpCtxId);
    }
    auto epoll_ptr = it->second;
    epoll_ptr->destroyed = true;
    epoll_ptr->cv.notify_all();
    g_state.epolls.erase(it);
    LOG_INFO(Lib_Http, "destroyed epoll id={}", epoll_id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetEpoll(int id, OrbisHttpEpollHandle* eh, void** userArg) {
    LOG_INFO(Lib_Http, "called id={}, eh={}, userArg={}", id, fmt::ptr(eh), fmt::ptr(userArg));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!eh) {
        LOG_ERROR(Lib_Http, "eh output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    int* src_epoll_id = nullptr;
    void** src_user_arg = nullptr;
    const char* level = "";
    if (!ResolveEpollBinding(id, src_epoll_id, src_user_arg, level)) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *eh = EncodeEpollHandle(*src_epoll_id);
    if (userArg) {
        *userArg = *src_user_arg;
    }
    LOG_INFO(Lib_Http, "got epoll id={} userArg={} from {} id={}", *src_epoll_id,
             fmt::ptr(*src_user_arg), level, id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetEpoll(int id, OrbisHttpEpollHandle eh, void* userArg) {
    LOG_INFO(Lib_Http, "called id={}, eh={}, userArg={}", id, fmt::ptr(eh), fmt::ptr(userArg));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    int epoll_id = DecodeEpollHandle(eh);
    if (!g_state.epolls.contains(epoll_id)) {
        LOG_ERROR(Lib_Http, "Invalid epoll handle (id={})", epoll_id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    int* target_epoll_id = nullptr;
    void** target_user_arg = nullptr;
    const char* level = "";
    if (!ResolveEpollBinding(id, target_epoll_id, target_user_arg, level)) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *target_epoll_id = epoll_id;
    *target_user_arg = userArg;
    LOG_INFO(Lib_Http, "set epoll={} userArg={} at {} level (id={})", epoll_id, fmt::ptr(userArg),
             level, id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpUnsetEpoll(int id) {
    LOG_INFO(Lib_Http, "called id={}", id);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    auto it = g_state.requests.find(id);
    if (it == g_state.requests.end()) {
        LOG_ERROR(Lib_Http, "Invalid reqId={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    it->second->epoll_id = 0;
    it->second->epoll_user_arg = nullptr;
    LOG_INFO(Lib_Http, "cleared epoll binding from reqId={}", id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAbortWaitRequest(OrbisHttpEpollHandle eh) {
    LOG_INFO(Lib_Http, "called eh={}", fmt::ptr(eh));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!eh) {
        LOG_ERROR(Lib_Http, "eh is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    int epoll_id = DecodeEpollHandle(eh);
    auto it = g_state.epolls.find(epoll_id);
    if (it == g_state.epolls.end()) {
        LOG_ERROR(Lib_Http, "Invalid epoll handle (id={})", epoll_id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    it->second->abort_requested = true;
    it->second->cv.notify_all();
    LOG_INFO(Lib_Http, "epoll id={} abort requested", epoll_id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetNonblock(int id, int* isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, fmt::ptr(isEnable));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!isEnable) {
        LOG_ERROR(Lib_Http, "isEnable output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *isEnable = s->nonblock ? 1 : 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetNonblock(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->nonblock = (isEnable != 0);
    LOG_INFO(Lib_Http, "set {} id={} nonblock={}", level, id, s->nonblock);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpTryGetNonblock(int id, int* isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, fmt::ptr(isEnable));
    return sceHttpGetNonblock(id, isEnable);
}

int PS4_SYSV_ABI sceHttpTrySetNonblock(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    return sceHttpSetNonblock(id, isEnable);
}

//***********************************
// Http Communication functions
//***********************************
int PS4_SYSV_ABI sceHttpReadData(s32 reqId, void* data, u64 size) {
    LOG_INFO(Lib_Http, "called reqId={}, data={}, size={}", reqId, fmt::ptr(data), size);
    std::unique_lock<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!data) {
        LOG_ERROR(Lib_Http, "data output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_DEBUG(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto& req = *it->second;
    int wr = WaitForResponseReady(req, lock);
    if (wr != ORBIS_OK) {
        if (wr == ORBIS_HTTP_ERROR_EAGAIN) {
            LOG_DEBUG(Lib_Http, "reqId={}: EAGAIN (response not yet ready)", reqId);
        } else {
            LOG_ERROR(Lib_Http, "Wait failed for reqId={}: {:#x}", reqId, static_cast<u32>(wr));
        }
        return wr;
    }
    u64 remaining = req.res.body.size() - req.res.read_cursor;
    u64 to_copy = std::min(size, remaining);
    if (to_copy > 0) {
        std::memcpy(data, req.res.body.data() + req.res.read_cursor, to_copy);
        req.res.read_cursor += to_copy;
    }
    LOG_INFO(Lib_Http, "reqId={} copied {} bytes (cursor {}/{}) ", reqId, to_copy,
             req.res.read_cursor, req.res.body.size());
    return static_cast<int>(to_copy);
}

int PS4_SYSV_ABI sceHttpAbortRequest(int reqId) {
    LOG_INFO(Lib_Http, "called reqId={}", reqId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_ERROR(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto& req = *it->second;

    if (req.state == HttpRequestState::Created || req.state == HttpRequestState::Sending) {
        req.state = HttpRequestState::Aborted;
        req.cv.notify_all();
        LOG_INFO(Lib_Http, "reqId={} marked Aborted", reqId);
    } else {
        LOG_INFO(Lib_Http, "reqId={} already Sent/Aborted, no-op", reqId);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpAbortRequestForce(int reqId) {
    LOG_INFO(Lib_Http, "called reqId={}", reqId);
    return sceHttpAbortRequest(reqId);
}

//***********************************
// Https Option setting functions
//***********************************
int PS4_SYSV_ABI sceHttpsDisableOption(int id, u32 sslFlags) {
    LOG_INFO(Lib_Http, "called id={}, sslFlags={:#x}", id, sslFlags);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if ((sslFlags & ~ORBIS_HTTPS_FLAG_PUBLIC_VALID) != 0) {
        LOG_ERROR(Lib_Http, "sslFlags={:#x} contains unknown bits {:#x}", sslFlags,
                  sslFlags & ~ORBIS_HTTPS_FLAG_PUBLIC_VALID);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->ssl_flags &= ~sslFlags;
    LOG_INFO(Lib_Http, "ssl_flags now {:#x} at {} level (id={})", s->ssl_flags, level, id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsDisableOptionPrivate(int id, u32 sslFlags) {
    LOG_INFO(Lib_Http, "called id={}, sslFlags={:#x}", id, sslFlags);
    // Same as sceHttpsDisableOption but accepts a wider bit-mask
    // ORBIS_HTTPS_FLAG_PRIVATE_VALID
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if ((sslFlags & ~ORBIS_HTTPS_FLAG_PRIVATE_VALID) != 0) {
        LOG_ERROR(Lib_Http, "sslFlags={:#x} contains unknown bits {:#x}", sslFlags,
                  sslFlags & ~ORBIS_HTTPS_FLAG_PRIVATE_VALID);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->ssl_flags &= ~sslFlags;
    LOG_INFO(Lib_Http, "ssl_flags now {:#x} at {} level (id={})", s->ssl_flags, level, id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsEnableOption(int id, u32 sslFlags) {
    LOG_INFO(Lib_Http, "called id={}, sslFlags={:#x}", id, sslFlags);
    if (EmulatorSettings.IsForcedHttpsDisabled()) {
        LOG_INFO(Lib_Http, "HTTPS is forced disabled, disabling options for id={}", id);
        return sceHttpsDisableOption(id, sslFlags);
    }
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if ((sslFlags & ~ORBIS_HTTPS_FLAG_PUBLIC_VALID) != 0) {
        LOG_ERROR(Lib_Http, "sslFlags={:#x} contains unknown bits {:#x}", sslFlags,
                  sslFlags & ~ORBIS_HTTPS_FLAG_PUBLIC_VALID);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->ssl_flags |= sslFlags;
    LOG_INFO(Lib_Http, "ssl_flags now {:#x} at {} level (id={})", s->ssl_flags, level, id);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpsEnableOptionPrivate(int id, u32 sslFlags) {
    LOG_INFO(Lib_Http, "called id={}, sslFlags={:#x}", id, sslFlags);
    if (EmulatorSettings.IsForcedHttpsDisabled()) {
        return sceHttpsDisableOptionPrivate(id, sslFlags);
    }
    // Same as sceHttpsEnableOption but accepts the wider Private
    // bit-mask (ORBIS_HTTPS_FLAG_PRIVATE_VALID).
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if ((sslFlags & ~ORBIS_HTTPS_FLAG_PRIVATE_VALID) != 0) {
        LOG_ERROR(Lib_Http, "sslFlags={:#x} contains unknown bits {:#x}", sslFlags,
                  sslFlags & ~ORBIS_HTTPS_FLAG_PRIVATE_VALID);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->ssl_flags |= sslFlags;
    LOG_INFO(Lib_Http, "ssl_flags now {:#x} at {} level (id={})", s->ssl_flags, level, id);
    return ORBIS_OK;
}

//***********************************
// Response Information functions
//***********************************
int PS4_SYSV_ABI sceHttpSetResolveTimeOut(int id, u32 usec) {
    LOG_INFO(Lib_Http, "called id={}, usec={}", id, usec);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    s32 sdk_ver = Common::ElfInfo::FW_100;
    if (g_libkernel) {
        g_libkernel->sceKernelGetCompiledSdkVersion(&sdk_ver);
    } else {
        Kernel::sceKernelGetCompiledSdkVersion(&sdk_ver);
    }
    if (sdk_ver >= Common::ElfInfo::FW_170 && usec <= 999999u) {
        LOG_ERROR(Lib_Http, "Invalid usec={} (sdk_ver={:#x})", usec, sdk_ver);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->resolve_timeout_us = usec;
    LOG_INFO(Lib_Http, "set {} id={} resolve_timeout_us={}", level, id, usec);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetResponseHeaderMaxSize(int id, u64 headerSize) {
    LOG_INFO(Lib_Http, "called id={}, headerSize={}", id, headerSize);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->response_header_max = headerSize;
    LOG_INFO(Lib_Http, "set {} id={} response_header_max={}", level, id, headerSize);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetAllResponseHeaders(int reqId, char** header, u64* headerSize) {
    LOG_INFO(Lib_Http, "called reqId={}, header={}, headerSize={}", reqId, fmt::ptr(header),
             fmt::ptr(headerSize));
    std::unique_lock<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!header || !headerSize) {
        LOG_ERROR(Lib_Http, "header or headerSize output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_DEBUG(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto& req = *it->second;
    int wr = WaitForResponseReady(req, lock);
    if (wr != ORBIS_OK) {
        if (wr == ORBIS_HTTP_ERROR_EAGAIN) {
            LOG_DEBUG(Lib_Http, "reqId={}: EAGAIN (response not yet ready)", reqId);
        } else {
            LOG_ERROR(Lib_Http, "Wait failed for reqId={}: {:#x}", reqId, static_cast<u32>(wr));
        }
        return wr;
    }
    if (req.res.all_headers_blob.empty()) {
        *header = nullptr;
        *headerSize = 0;
        LOG_INFO(Lib_Http, "reqId={} returning empty headers blob", reqId);
    } else {
        *header = const_cast<char*>(req.res.all_headers_blob.c_str());
        *headerSize = req.res.all_headers_blob.size();
        LOG_INFO(Lib_Http, "reqId={} returning {} bytes of headers", reqId, *headerSize);
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetResponseContentLength(int reqId, int* result, u64* contentLength) {
    LOG_INFO(Lib_Http, "called reqId={}, result={}, contentLength={}", reqId, fmt::ptr(result),
             fmt::ptr(contentLength));
    std::unique_lock<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!result || !contentLength) {
        LOG_ERROR(Lib_Http, "result or contentLength output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_DEBUG(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto& req = *it->second;
    int wr = WaitForResponseReady(req, lock);
    if (wr == ORBIS_HTTP_ERROR_EAGAIN) {
        LOG_DEBUG(Lib_Http, "reqId={}: response not yet ready, returning BEFORE_SEND", reqId);
        return ORBIS_HTTP_ERROR_BEFORE_SEND;
    }
    if (wr != ORBIS_OK) {
        LOG_ERROR(Lib_Http, "Wait failed for reqId={}: {:#x}", reqId, static_cast<u32>(wr));
        return wr;
    }
    *result = req.res.content_length_result;
    *contentLength = req.res.content_length;
    LOG_INFO(Lib_Http, "reqId={} result={:#x} contentLength={}", reqId, static_cast<u32>(*result),
             *contentLength);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpGetStatusCode(int reqId, int* statusCode) {
    LOG_DEBUG(Lib_Http, "called reqId={}", reqId);
    std::unique_lock<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!statusCode) {
        LOG_ERROR(Lib_Http, "statusCode output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_DEBUG(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto& req = *it->second;
    int wr = WaitForResponseReady(req, lock);
    if (wr == ORBIS_HTTP_ERROR_EAGAIN) {
        LOG_DEBUG(Lib_Http, "reqId={}: response not yet ready, returning EAGAIN", reqId);
        return ORBIS_HTTP_ERROR_EAGAIN;
    }
    if (wr != ORBIS_OK) {
        LOG_ERROR(Lib_Http, "Wait failed for reqId={}: {:#x}", reqId, static_cast<u32>(wr));
        return wr;
    }
    // Transport failure: no status line was ever received from a server.
    if (req.res.status_code == 0 && req.last_errno != 0) {
        LOG_INFO(Lib_Http, "reqId={} transport failure, errno={:#x}, returning BEFORE_SEND", reqId,
                 static_cast<u32>(req.last_errno));
        return ORBIS_HTTP_ERROR_BEFORE_SEND;
    }
    *statusCode = req.res.status_code;
    LOG_INFO(Lib_Http, "reqId={} status={}", reqId, HttpStatusLabel(req.res.status_code));
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetInflateGZIPEnabled(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (static_cast<u32>(isEnable) >= 2) {
        LOG_ERROR(Lib_Http, "isEnable={} is not 0 or 1", isEnable);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->inflate_gzip = (isEnable != 0);
    LOG_INFO(Lib_Http, "inflate_gzip={} at {} level (id={})", s->inflate_gzip, level, id);
    return ORBIS_OK;
}

//***********************************
// Http Header setting functions
//***********************************
int PS4_SYSV_ABI sceHttpAddRequestHeader(int id, const char* name, const char* value, s32 mode) {
    const bool is_credential_header = name && IsCredentialHeader(name);
    if (!is_credential_header) {
        LOG_INFO(Lib_Http, "called id={}, name={}, value={}, mode={}", id, name ? name : "(null)",
                 value ? value : "(null)", mode);
    }
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (mode != ORBIS_HTTP_HEADER_OVERWRITE && mode != ORBIS_HTTP_HEADER_ADD) {
        LOG_ERROR(Lib_Http, "Invalid mode={} (must be OVERWRITE=0 or ADD=1)", mode);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    if (!name || !value) {
        LOG_ERROR(Lib_Http, "name or value is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    auto* headers = ResolveHeaders(id, level);
    if (!headers) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (mode == ORBIS_HTTP_HEADER_OVERWRITE) {
        headers->erase(
            std::remove_if(headers->begin(), headers->end(),
                           [&](const auto& kv) { return HeaderNameMatches(kv.first, name); }),
            headers->end());
    }
    headers->emplace_back(name, value);
    if (!is_credential_header) {
        LOG_INFO(Lib_Http, "added header at {} id={}: {}: {} (mode={}, total now {})", level, id,
                 name, value, mode, headers->size());
    }
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpRemoveRequestHeader(int id, const char* name) {
    LOG_INFO(Lib_Http, "called id={}, name={}", id, name ? name : "(null)");
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!name) {
        LOG_ERROR(Lib_Http, "name is null");
        return ORBIS_HTTP_ERROR_NOT_FOUND;
    }
    const char* level = "";
    auto* headers = ResolveHeaders(id, level);
    if (!headers) {
        LOG_ERROR(Lib_Http, "Invalid id={} (not a template, connection, or request)", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    // Remove ALL entries with this name (case-insensitive)
    auto new_end = std::remove_if(headers->begin(), headers->end(), [&](const auto& kv) {
        return HeaderNameMatches(kv.first, name);
    });
    if (new_end == headers->end()) {
        LOG_INFO(Lib_Http, "no header '{}' found at {} id={}", name, level, id);
        return ORBIS_HTTP_ERROR_NOT_FOUND;
    }
    size_t removed = std::distance(new_end, headers->end());
    headers->erase(new_end, headers->end());
    LOG_INFO(Lib_Http, "removed {} occurrence(s) of '{}' from {} id={} (total now {})", removed,
             name, level, id, headers->size());
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetRequestContentLength(int id, u64 contentLength) {
    LOG_INFO(Lib_Http, "called id={}, contentLength={}", id, contentLength);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    auto it = g_state.requests.find(id);
    if (it == g_state.requests.end()) {
        LOG_ERROR(Lib_Http, "Invalid reqId={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    if (it->second->state != HttpRequestState::Created) {
        LOG_ERROR(Lib_Http, "reqId={} already sent or in-flight; cannot set content length", id);
        return ORBIS_HTTP_ERROR_BUSY;
    }
    it->second->content_length = contentLength;
    return ORBIS_OK;
}

u64 GetRequestContentLength(int reqId) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (auto it = g_state.requests.find(reqId); it != g_state.requests.end()) {
        return it->second->content_length;
    }
    return 0;
}

void SetRequestProxyCredentials(int id, std::string host, u16 port, std::string username,
                                std::string password) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return;
    }
    const char* level = "";
    if (HttpSettings* s = ResolveSettings(id, level)) {
        s->proxy_host = std::move(host);
        s->proxy_port = port;
        s->proxy_username = std::move(username);
        s->proxy_password = std::move(password);
    }
}

bool GetRequestEffectiveUrl(int reqId, std::string& out_url) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        return false;
    }
    out_url = it->second->url;
    return true;
}

s32 WaitForRequestCompletion(int reqId) {
    std::unique_lock<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto req_ptr = it->second;
    if (req_ptr->state == HttpRequestState::Created) {
        return ORBIS_HTTP_ERROR_BEFORE_SEND;
    }
    if (req_ptr->state == HttpRequestState::Sending) {
        req_ptr->cv.wait(lock, [&req_ptr]() {
            return req_ptr->state != HttpRequestState::Sending || g_state.shutting_down.load();
        });
    }
    if (g_state.shutting_down.load() || req_ptr->deleted ||
        req_ptr->state == HttpRequestState::Aborted) {
        return ORBIS_HTTP_ERROR_ABORTED;
    }
    return req_ptr->last_errno;
}

bool GetRequestResponseData(int reqId, std::string& out_trailers_blob,
                            std::vector<std::pair<std::string, std::string>>& out_set_cookies,
                            bool& out_was_gzip, bool& out_inflate_gzip) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end() || it->second->state != HttpRequestState::Sent) {
        return false;
    }
    const auto& req = *it->second;
    out_trailers_blob = req.res.all_trailers_blob;
    out_set_cookies = req.res.received_set_cookies;
    out_was_gzip = req.res.was_gzip_encoded;
    out_inflate_gzip = req.settings.inflate_gzip;
    return true;
}

void GetTemplateOrRequestTlsSettings(int id, HttpTlsConfig& out_tls,
                                     std::vector<std::pair<std::string, std::string>>& out_headers,
                                     std::string& out_user_agent) {
    out_tls = {};
    out_headers.clear();
    out_user_agent.clear();
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (auto it = g_state.templates.find(id); it != g_state.templates.end()) {
        const auto& t = it->second;
        out_tls.ssl_flags = t.settings.ssl_flags;
        out_tls.min_ssl_version = t.settings.min_ssl_version;
        out_tls.ssl_version = t.settings.ssl_version;
        out_tls.ssl_cb = t.settings.ssl_cb;
        out_tls.ssl_user_arg = t.settings.ssl_user_arg;
        out_tls.ctx_loaded_certs = g_state.contexts_with_loaded_certs.contains(t.ctx_id);
        if (auto ctx_it = g_state.context_info.find(t.ctx_id);
            ctx_it != g_state.context_info.end()) {
            out_tls.libssl_ctx_id = ctx_it->second.libssl_ctx_id;
            out_tls.ca_certs_der = ctx_it->second.ca_certs_der;
            out_tls.client_cert_der = ctx_it->second.client_cert_der;
            out_tls.client_key_der = ctx_it->second.client_key_der;
        }
        out_tls.connect_timeout_us = t.settings.connect_timeout_us;
        out_tls.send_timeout_us = t.settings.send_timeout_us;
        out_tls.recv_timeout_us = t.settings.recv_timeout_us;
        out_headers = t.headers;
        out_user_agent = t.user_agent;
    }
}

void ConfigureLibreSslContext(void* raw_ssl_ctx, const HttpTlsConfig& tls) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    auto* ssl_ctx = static_cast<SSL_CTX*>(raw_ssl_ctx);
    if (!ssl_ctx) {
        return;
    }
    const int chosen_ver = tls.min_ssl_version != 0 ? tls.min_ssl_version : tls.ssl_version;
    if (const int proto = ToLibreSslProtoVersion(chosen_ver); proto > 0) {
        SSL_CTX_set_min_proto_version(ssl_ctx, proto);
    }
    if (!tls.ca_certs_der.empty()) {
        X509_STORE* store = SSL_CTX_get_cert_store(ssl_ctx);
        if (!store) {
            store = X509_STORE_new();
            if (store) {
                X509_STORE_set_default_paths(store);
                SSL_CTX_set_cert_store(ssl_ctx, store);
            }
        }
        if (store) {
            for (const auto& der : tls.ca_certs_der) {
                const unsigned char* p = der.data();
                if (X509* x509 = d2i_X509(nullptr, &p, static_cast<long>(der.size()))) {
                    X509_STORE_add_cert(store, x509);
                    X509_free(x509);
                }
                ERR_clear_error();
            }
        }
    }
    if (!tls.client_cert_der.empty() && !tls.client_key_der.empty()) {
        const unsigned char* cp = tls.client_cert_der.data();
        if (X509* x509 = d2i_X509(nullptr, &cp, static_cast<long>(tls.client_cert_der.size()))) {
            SSL_CTX_use_certificate(ssl_ctx, x509);
            X509_free(x509);
        }
        const unsigned char* kp = tls.client_key_der.data();
        if (PKCS8_PRIV_KEY_INFO* p8 = d2i_PKCS8_PRIV_KEY_INFO(
                nullptr, &kp, static_cast<long>(tls.client_key_der.size()))) {
            if (EVP_PKEY* pkey = EVP_PKCS82PKEY(p8)) {
                SSL_CTX_use_PrivateKey(ssl_ctx, pkey);
                EVP_PKEY_free(pkey);
            }
            PKCS8_PRIV_KEY_INFO_free(p8);
        }
        ERR_clear_error();
    }
#else
    (void)raw_ssl_ctx;
    (void)tls;
#endif
}

void HttpResponse::PopulateFromRaw(s32 status, std::string_view proto, std::string_view reason,
                                   const std::vector<u8>& raw_body,
                                   const std::vector<std::pair<std::string, std::string>>& headers,
                                   std::string_view hop_url, std::string trailers,
                                   bool inflate_gzip) {
    status_code = status;
    content_length_result = 0;
    read_cursor = 0;

    std::string content_encoding;
    for (const auto& [k, v] : headers) {
        if (!hop_url.empty() && HeaderNameMatches(k, "Set-Cookie")) {
            received_set_cookies.emplace_back(std::string(hop_url),
                                              std::string(TrimHeaderValue(v)));
        }
        if (HeaderNameMatches(k, "Content-Encoding") && content_encoding.empty()) {
            content_encoding = v;
        }
    }
    was_gzip_encoded = HeaderNameMatches(content_encoding, "gzip");
    bool inflated = false;
    if (inflate_gzip && was_gzip_encoded) {
        std::string compressed(raw_body.begin(), raw_body.end());
        if (auto inflated_body = InflateGzipBody(compressed)) {
            body = std::move(*inflated_body);
            inflated = true;
        }
    }
    if (!inflated) {
        body = raw_body;
    }
    content_length = body.size();
    all_headers_blob = fmt::format("{} {} {}\r\n", proto, status, reason);
    for (const auto& [k, v] : headers) {
        all_headers_blob += k + ": " + v + "\r\n";
    }
    all_headers_blob += "\r\n";
    all_trailers_blob = std::move(trailers);
}

bool HttpState::BuildSendPlanLocked(int reqId, SendRequestPlan& plan, int& out_tmpl_id) const {
    auto req_it = requests.find(reqId);
    if (req_it == requests.end()) {
        return false;
    }
    const auto& req = *req_it->second;
    plan.method = req.method;
    plan.method_str = req.method_str;
    plan.req_id = reqId;
    if (plan.method == ORBIS_HTTP_METHOD_CUSTOM && plan.method_str.empty()) {
        plan.method_str = "PATCH";
    }
    plan.path = ExtractPathFromUrl(req.url);
    plan.settings = req.settings;
    out_tmpl_id = 0;
    std::string tmpl_user_agent;
    if (auto conn_it = connections.find(req.conn_id); conn_it != connections.end()) {
        plan.scheme = conn_it->second.scheme;
        plan.host = conn_it->second.hostname;
        plan.port = static_cast<u16>(conn_it->second.port);
        out_tmpl_id = conn_it->second.tmpl_id;
        if (auto tmpl_it = templates.find(conn_it->second.tmpl_id); tmpl_it != templates.end()) {
            plan.headers = tmpl_it->second.headers;
            tmpl_user_agent = tmpl_it->second.user_agent;
            plan.ctx_has_loaded_certs = contexts_with_loaded_certs.contains(tmpl_it->second.ctx_id);
            plan.ctx_id = tmpl_it->second.ctx_id;
            if (auto ctx_it = context_info.find(plan.ctx_id); ctx_it != context_info.end()) {
                plan.libssl_ctx_id = ctx_it->second.libssl_ctx_id;
                plan.ca_certs_der = ctx_it->second.ca_certs_der;
                plan.client_cert_der = ctx_it->second.client_cert_der;
                plan.client_key_der = ctx_it->second.client_key_der;
            }
        }
        for (const auto& h : conn_it->second.headers) {
            plan.headers.push_back(h);
        }
    }
    for (const auto& h : req.headers) {
        plan.headers.push_back(h);
    }
    if (std::none_of(plan.headers.begin(), plan.headers.end(),
                     [](const auto& h) { return HeaderNameMatches(h.first, "User-Agent"); })) {
        plan.headers.emplace_back(
            "User-Agent", !tmpl_user_agent.empty() ? tmpl_user_agent : BuildLibhttpUserAgent(""));
    }
    plan.content_type.clear();
    for (const auto& [k, v] : plan.headers) {
        if (HeaderNameMatches(k, "Content-Type")) {
            plan.content_type = v;
            break;
        }
    }
    return true;
}

bool GetRequestDispatchConfig(int reqId, int& out_ctx_id, int& out_tmpl_id, int& out_method,
                              std::string& out_method_str, std::string& out_scheme,
                              std::string& out_host, u16& out_port, std::string& out_path,
                              std::string& out_content_type,
                              std::vector<std::pair<std::string, std::string>>& out_headers,
                              HttpTlsConfig& out_tls) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    SendRequestPlan plan;
    if (!g_state.BuildSendPlanLocked(reqId, plan, out_tmpl_id)) {
        return false;
    }
    out_ctx_id = plan.ctx_id;
    out_method = plan.method;
    out_method_str = std::move(plan.method_str);
    out_scheme = std::move(plan.scheme);
    out_host = std::move(plan.host);
    out_port = plan.port;
    out_path = std::move(plan.path);
    out_content_type = std::move(plan.content_type);
    out_headers = std::move(plan.headers);
    const auto& s = plan.settings;
    out_tls.ssl_flags = s.ssl_flags;
    out_tls.libssl_ctx_id = plan.libssl_ctx_id;
    out_tls.ctx_loaded_certs = plan.ctx_has_loaded_certs;
    out_tls.ca_certs_der = std::move(plan.ca_certs_der);
    out_tls.client_cert_der = std::move(plan.client_cert_der);
    out_tls.client_key_der = std::move(plan.client_key_der);
    out_tls.min_ssl_version = s.min_ssl_version;
    out_tls.ssl_version = s.ssl_version;
    out_tls.ssl_cb = s.ssl_cb;
    out_tls.ssl_user_arg = s.ssl_user_arg;
    out_tls.redirect_cb = s.redirect_cb;
    out_tls.redirect_user_arg = s.redirect_user_arg;
    out_tls.auth_info_cb = s.auth_info_cb;
    out_tls.auth_info_user_arg = s.auth_info_user_arg;
    out_tls.auth_enabled = s.auth_enabled;
    out_tls.auto_redirect = s.auto_redirect;
    out_tls.inflate_gzip = s.inflate_gzip;
    out_tls.accept_encoding_gzip = s.accept_encoding_gzip;
    out_tls.cache_redirected_connection = s.cache_redirected_connection;
    out_tls.connect_timeout_us = s.connect_timeout_us;
    out_tls.send_timeout_us = s.send_timeout_us;
    out_tls.recv_timeout_us = s.recv_timeout_us;
    out_tls.resolve_timeout_us = s.resolve_timeout_us;
    out_tls.resolve_retry = s.resolve_retry;
    out_tls.proxy_host = s.proxy_host;
    out_tls.proxy_port = s.proxy_port;
    out_tls.proxy_username = s.proxy_username;
    out_tls.proxy_password = s.proxy_password;
    return true;
}

bool StoreExternalHttpResponse(int reqId, s32 status_code, const std::vector<u8>& raw_body,
                               const std::vector<std::pair<std::string, std::string>>& resp_headers,
                               const std::vector<std::pair<std::string, std::string>>& set_cookies,
                               const std::string& trailers_blob, s32 result_errno, s32 ssl_err,
                               u32 ssl_err_detail) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    auto req_it = g_state.requests.find(reqId);
    if (req_it == g_state.requests.end()) {
        return false;
    }
    auto& req = *req_it->second;
    if (g_state.shutting_down.load() || req.deleted || req.state == HttpRequestState::Aborted) {
        req.cv.notify_all();
        return false;
    }

    HttpResponse out_res;
    if (result_errno < 0 && status_code == 0) {
        SynthesizeTransportFailureResponse(out_res);
    } else {
        const std::string label = HttpStatusLabel(status_code);
        const auto space = label.find(' ');
        const std::string reason = (space == std::string::npos) ? label : label.substr(space + 1);
        out_res.PopulateFromRaw(status_code, "HTTP/2.0", reason, raw_body, resp_headers, {},
                                trailers_blob, req.settings.inflate_gzip);
        out_res.received_set_cookies = set_cookies;
    }

    req.res = std::move(out_res);
    req.state = HttpRequestState::Sent;
    req.last_errno = result_errno;
    req.ssl_error = ssl_err;
    req.ssl_error_detail = ssl_err_detail;
    g_state.UpdatePoolStatsLocked(g_state.ResolveContextIdLocked(reqId));
    req.cv.notify_all();
    return true;
}

void CacheHttp301Redirect(int ctxId, const std::string& from_scheme, const std::string& from_host,
                          u16 from_port, const std::string& from_path, const std::string& to_scheme,
                          const std::string& to_host, u16 to_port, const std::string& to_path) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    g_state.Cache301RedirectLocked(ctxId, from_scheme, from_host, from_port, from_path,
                                   ResolvedRedirect{to_scheme, to_host, to_port, to_path});
}

bool LookupHttp301Redirect(int ctxId, const std::string& from_scheme, const std::string& from_host,
                           u16 from_port, const std::string& from_path, std::string& to_scheme,
                           std::string& to_host, u16& to_port, std::string& to_path) {
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    ResolvedRedirect cached;
    if (!g_state.Lookup301RedirectLocked(ctxId, from_scheme, from_host, from_port, from_path,
                                         cached)) {
        return false;
    }
    to_scheme = std::move(cached.scheme);
    to_host = std::move(cached.host);
    to_port = cached.port;
    to_path = std::move(cached.path);
    return true;
}

bool ResolveHttpRedirect(std::string_view current_scheme, std::string_view current_host,
                         u16 current_port, std::string_view location, s32 status_code,
                         s32 current_method, std::string& out_scheme, std::string& out_host,
                         u16& out_port, std::string& out_path, s32& out_next_method) {
    if (!IsFollowableRedirect(status_code, current_method)) {
        return false;
    }
    auto resolved = ResolveRedirectLocation(std::string(current_scheme), std::string(current_host),
                                            current_port, location);
    if (!resolved) {
        return false;
    }
    out_scheme = std::move(resolved->scheme);
    out_host = std::move(resolved->host);
    out_port = resolved->port;
    out_path = std::move(resolved->path);
    out_next_method = MethodAfterRedirect(status_code, current_method);
    return true;
}

int ToLibreSslProtoVersion(int ps4_version) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    switch (ps4_version) {
    case 1:
#ifdef SSL3_VERSION
        return SSL3_VERSION;
#else
        return TLS1_VERSION;
#endif
    case 2:
        return TLS1_VERSION;
    case 3:
        return TLS1_1_VERSION;
    case 4:
        return TLS1_2_VERSION;
    case 5:
        return TLS1_3_VERSION;
    default:
        return 0;
    }
#else
    (void)ps4_version;
    return 0;
#endif
}

u32 LibreSslVerifyErrorMask(long x509_err) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    switch (x509_err) {
    case X509_V_OK:
        return 0;
    case X509_V_ERR_CERT_HAS_EXPIRED:
    case X509_V_ERR_CRL_HAS_EXPIRED:
        return ORBIS_HTTPS_ERROR_SSL_NOT_AFTER_CHECK;
    case X509_V_ERR_CERT_NOT_YET_VALID:
    case X509_V_ERR_CRL_NOT_YET_VALID:
        return ORBIS_HTTPS_ERROR_SSL_NOT_BEFORE_CHECK;
    case X509_V_ERR_HOSTNAME_MISMATCH:
    case X509_V_ERR_IP_ADDRESS_MISMATCH:
    case X509_V_ERR_EMAIL_MISMATCH:
    case X509_V_ERR_SUBJECT_ISSUER_MISMATCH:
        return ORBIS_HTTPS_ERROR_SSL_CN_CHECK;
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT:
    case X509_V_ERR_UNABLE_TO_GET_ISSUER_CERT_LOCALLY:
    case X509_V_ERR_UNABLE_TO_VERIFY_LEAF_SIGNATURE:
    case X509_V_ERR_DEPTH_ZERO_SELF_SIGNED_CERT:
    case X509_V_ERR_SELF_SIGNED_CERT_IN_CHAIN:
        return ORBIS_HTTPS_ERROR_SSL_UNKNOWN_CA;
    default:
        return ORBIS_HTTPS_ERROR_SSL_INVALID_CERT;
    }
#else
    (void)x509_err;
    return 0;
#endif
}

std::string Base64Encode(std::string_view input) {
    static constexpr char kB64[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    for (size_t i = 0; i < input.size(); i += 3) {
        const u32 n = (static_cast<u8>(input[i]) << 16) |
                      ((i + 1 < input.size() ? static_cast<u8>(input[i + 1]) : 0) << 8) |
                      (i + 2 < input.size() ? static_cast<u8>(input[i + 2]) : 0);
        out.push_back(kB64[(n >> 18) & 0x3f]);
        out.push_back(kB64[(n >> 12) & 0x3f]);
        out.push_back(i + 1 < input.size() ? kB64[(n >> 6) & 0x3f] : '=');
        out.push_back(i + 2 < input.size() ? kB64[n & 0x3f] : '=');
    }
    return out;
}

bool BuildHttpAuthHeader(int reqId, const HttpTlsConfig& tls, bool is_proxy_auth,
                         std::string_view challenge, std::string_view method, std::string_view path,
                         std::string& out_header_name, std::string& out_header_value) {
    if (!tls.auth_enabled || !tls.auth_info_cb || challenge.empty()) {
        return false;
    }

    auto extract_param = [&](std::string_view key) -> std::string {
        std::string lower_ch(challenge);
        std::string lower_key(key);
        for (char& c : lower_ch) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        for (char& c : lower_key) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        size_t pos = 0;
        while ((pos = lower_ch.find(lower_key, pos)) != std::string::npos) {
            const bool word_start =
                (pos == 0 || !std::isalnum(static_cast<unsigned char>(lower_ch[pos - 1])));
            const size_t eq_pos = pos + lower_key.size();
            if (word_start && eq_pos < challenge.size() && challenge[eq_pos] == '=') {
                size_t val_start = eq_pos + 1;
                if (val_start < challenge.size() && challenge[val_start] == '"') {
                    val_start++;
                    const size_t end = challenge.find('"', val_start);
                    if (end != std::string_view::npos) {
                        return std::string(challenge.substr(val_start, end - val_start));
                    }
                } else {
                    size_t end = val_start;
                    while (end < challenge.size() && challenge[end] != ',' &&
                           !std::isspace(static_cast<unsigned char>(challenge[end]))) {
                        end++;
                    }
                    return std::string(challenge.substr(val_start, end - val_start));
                }
            }
            pos++;
        }
        return {};
    };

    const bool is_digest =
        challenge.size() >= 6 && HeaderNameMatches(challenge.substr(0, 6), "Digest");
    const std::string realm = extract_param("realm");
    std::array<char, 256> user_buf{};
    std::array<char, 256> pass_buf{};
    u8* entity_body = nullptr;
    u64 entity_size = 0;
    int is_save = 0;
    const int cb_res =
        tls.auth_info_cb(reqId, is_digest ? 1 : 0, realm.c_str(), user_buf.data(), pass_buf.data(),
                         0, &entity_body, &entity_size, &is_save, tls.auth_info_user_arg);
    if (cb_res < 0) {
        return false;
    }

    const std::string user(user_buf.data());
    const std::string pass(pass_buf.data());
    out_header_name = is_proxy_auth ? "Proxy-Authorization" : "Authorization";
    if (!is_digest) {
        out_header_value = "Basic " + Base64Encode(user + ":" + pass);
        return true;
    }

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    const std::string nonce = extract_param("nonce");
    const std::string opaque = extract_param("opaque");
    const std::string qop = extract_param("qop");
    const std::string algorithm = extract_param("algorithm");
    const bool use_sha256 =
        HeaderNameMatches(algorithm, "SHA-256") || HeaderNameMatches(algorithm, "SHA-256-sess");
    const EVP_MD* md = use_sha256 ? EVP_sha256() : EVP_md5();
    auto hash_hex = [&](std::string_view data) -> std::string {
        std::array<u8, EVP_MAX_MD_SIZE> digest{};
        unsigned int dlen = 0;
        EVP_Digest(data.data(), data.size(), digest.data(), &dlen, md, nullptr);
        std::string hex;
        hex.reserve(dlen * 2);
        for (unsigned int i = 0; i < dlen; ++i) {
            hex += fmt::format("{:02x}", digest[i]);
        }
        return hex;
    };

    const std::string cnonce = "0a4f113b";
    const std::string nc = "00000001";
    std::string ha1 = hash_hex(user + ":" + realm + ":" + pass);
    if (HeaderNameMatches(algorithm, "MD5-sess") || HeaderNameMatches(algorithm, "SHA-256-sess")) {
        ha1 = hash_hex(ha1 + ":" + nonce + ":" + cnonce);
    }
    const std::string ha2 = hash_hex(std::string(method) + ":" + std::string(path));
    const bool has_auth_qop = qop.find("auth") != std::string::npos;
    const std::string resp =
        has_auth_qop ? hash_hex(ha1 + ":" + nonce + ":" + nc + ":" + cnonce + ":auth:" + ha2)
                     : hash_hex(ha1 + ":" + nonce + ":" + ha2);

    out_header_value = fmt::format(
        "Digest username=\"{}\", realm=\"{}\", nonce=\"{}\", uri=\"{}\", response=\"{}\"", user,
        realm, nonce, path, resp);
    if (!algorithm.empty()) {
        out_header_value += fmt::format(", algorithm={}", algorithm);
    }
    if (has_auth_qop) {
        out_header_value += fmt::format(", qop=auth, nc={}, cnonce=\"{}\"", nc, cnonce);
    }
    if (!opaque.empty()) {
        out_header_value += fmt::format(", opaque=\"{}\"", opaque);
    }
    return true;
#else
    return false;
#endif
}

//***********************************
// Redirection setting functions
//***********************************
int PS4_SYSV_ABI sceHttpGetAutoRedirect(int id, int* isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, fmt::ptr(isEnable));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!isEnable) {
        LOG_ERROR(Lib_Http, "Invalid Value");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *isEnable = s->auto_redirect ? 1 : 0;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetAutoRedirect(int id, int isEnable) {
    LOG_INFO(Lib_Http, "called id={}, isEnable={}", id, isEnable);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->auto_redirect = (isEnable != 0);
    LOG_INFO(Lib_Http, "auto_redirect={} at {} level (id={})", s->auto_redirect, level, id);
    return ORBIS_OK;
}

//***********************************
// Timeout setting functions
//***********************************
int PS4_SYSV_ABI sceHttpSetResolveRetry(int id, int retry) {
    LOG_INFO(Lib_Http, "called id={}, retry={}", id, retry);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (retry < 0) {
        LOG_ERROR(Lib_Http, "Invalid retry={} (must be >= 0)", retry);
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid id={}", id);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->resolve_retry = retry;
    LOG_INFO(Lib_Http, "set {} id={} resolve_retry={}", level, id, retry);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetConnectTimeOut(int id, u32 usec) {
    LOG_INFO(Lib_Http, "called id={}, usec={}", id, usec);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->connect_timeout_us = usec;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetSendTimeOut(int id, u32 usec) {
    LOG_INFO(Lib_Http, "called id={}, usec={}", id, usec);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->send_timeout_us = usec;
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpSetRecvTimeOut(int id, u32 usec) {
    LOG_INFO(Lib_Http, "called id={}, usec={}", id, usec);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    const char* level = "";
    HttpSettings* s = ResolveSettings(id, level);
    if (!s) {
        LOG_ERROR(Lib_Http, "Invalid Id");
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    s->recv_timeout_us = usec;
    return ORBIS_OK;
}

//***********************************
// Connection functions
//***********************************
int PS4_SYSV_ABI sceHttpDeleteConnection(int connId) {
    LOG_INFO(Lib_Http, "called connId={}", connId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (g_state.connections.erase(connId) == 0) {
        LOG_ERROR(Lib_Http, "Invalid connId={}", connId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    return ORBIS_OK;
}

//***********************************
// Template functions
//***********************************
int PS4_SYSV_ABI sceHttpDeleteTemplate(int tmplId) {
    LOG_INFO(Lib_Http, "called tmplId={}", tmplId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (g_state.templates.erase(tmplId) == 0) {
        LOG_ERROR(Lib_Http, "Invalid tmplId={}", tmplId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    return ORBIS_OK;
}

//***********************************
// Request functions
//***********************************
int PS4_SYSV_ABI sceHttpDeleteRequest(int reqId) {
    LOG_INFO(Lib_Http, "called reqId={}", reqId);
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_ERROR(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    auto req_ptr = it->second;
    if (req_ptr->state == HttpRequestState::Created) {
        LOG_INFO(Lib_Http,
                 "reqId={} abandoned before sceHttpSendRequest (state=Created); "
                 "{} headers, content_length={} were prepared but never transmitted",
                 reqId, req_ptr->headers.size(), req_ptr->content_length);
    }
    req_ptr->deleted = true;
    req_ptr->state = HttpRequestState::Aborted;
    req_ptr->cv.notify_all();
    g_state.requests.erase(it);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpCreateRequest2(int connId, const char* method, const char* path,
                                       u64 contentLength) {
    LOG_INFO(Lib_Http, "called connId={}, method={}, path={}, contentLength={}", connId,
             method ? method : "(null)", path ? path : "(null)", contentLength);
    auto map_method = [](const char* m) -> int {
        if (!m)
            return -1;
        std::string s = m;
        if (s == "GET")
            return ORBIS_HTTP_METHOD_GET;
        if (s == "POST")
            return ORBIS_HTTP_METHOD_POST;
        if (s == "HEAD")
            return ORBIS_HTTP_METHOD_HEAD;
        if (s == "PUT")
            return ORBIS_HTTP_METHOD_PUT;
        if (s == "DELETE")
            return ORBIS_HTTP_METHOD_DELETE;
        if (s == "TRACE")
            return ORBIS_HTTP_METHOD_TRACE;
        return -1;
    };
    // Resolve the connection's URL under the lock, then drop the lock before
    // delegating to sceHttpCreateRequestWithURL
    std::string url;
    int int_method;
    {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        if (!g_state.inited) {
            LOG_ERROR(Lib_Http, "Not initialized");
            return ORBIS_HTTP_ERROR_BEFORE_INIT;
        }
        auto it = g_state.connections.find(connId);
        if (it == g_state.connections.end()) {
            LOG_ERROR(Lib_Http, "Invalid connId={}", connId);
            return ORBIS_HTTP_ERROR_INVALID_ID;
        }
        if (!path) {
            LOG_ERROR(Lib_Http, "path is null");
            return ORBIS_HTTP_ERROR_INVALID_VALUE;
        }
        if (ContainsCrLf(path)) {
            LOG_ERROR(Lib_Http, "path contains CR/LF (CRLF-injection rejected): {}", path);
            return ORBIS_HTTP_ERROR_INVALID_VALUE;
        }
        int_method = map_method(method);
        if (int_method < 0) {
            if (!method) {
                LOG_ERROR(Lib_Http, "method is null");
                return ORBIS_HTTP_ERROR_INVALID_VALUE;
            }
            LOG_INFO(Lib_Http, "method '{}' not in standard table; routing via CUSTOM slot",
                     method);
            int_method = ORBIS_HTTP_METHOD_CUSTOM;
        }
        const auto& conn = it->second;
        url = conn.scheme + "://" + conn.hostname + ":" + std::to_string(conn.port);
        if (path[0] != '\0') {
            if (path[0] != '/') {
                url.push_back('/');
            }
            url.append(path);
        }
    }
    int reqId = sceHttpCreateRequestWithURL(connId, int_method, url.c_str(), contentLength);
    if (reqId > 0 && method) {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        auto it = g_state.requests.find(reqId);
        if (it != g_state.requests.end()) {
            it->second->method_str = method;
        }
    }
    return reqId;
}

int PS4_SYSV_ABI sceHttpCreateRequestWithURL2(int connId, const char* method, const char* url,
                                              u64 contentLength) {
    LOG_INFO(Lib_Http, "called connId={}, method={}, url={}, contentLength={}", connId,
             method ? method : "(null)", url ? url : "(null)", contentLength);
    int int_method;
    {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        if (!g_state.inited) {
            LOG_ERROR(Lib_Http, "Not initialized");
            return ORBIS_HTTP_ERROR_BEFORE_INIT;
        }
        if (!g_state.connections.contains(connId)) {
            LOG_ERROR(Lib_Http, "Invalid connId={}", connId);
            return ORBIS_HTTP_ERROR_INVALID_ID;
        }
        if (!method) {
            LOG_ERROR(Lib_Http, "method is null");
            return ORBIS_HTTP_ERROR_INVALID_VALUE;
        }
        std::string s = method;
        if (s == "GET")
            int_method = ORBIS_HTTP_METHOD_GET;
        else if (s == "POST")
            int_method = ORBIS_HTTP_METHOD_POST;
        else if (s == "HEAD")
            int_method = ORBIS_HTTP_METHOD_HEAD;
        else if (s == "PUT")
            int_method = ORBIS_HTTP_METHOD_PUT;
        else if (s == "DELETE")
            int_method = ORBIS_HTTP_METHOD_DELETE;
        else if (s == "TRACE")
            int_method = ORBIS_HTTP_METHOD_TRACE;
        else {
            LOG_INFO(Lib_Http, "method '{}' not in standard table; routing via CUSTOM slot",
                     method);
            int_method = ORBIS_HTTP_METHOD_CUSTOM;
        }
    }
    int reqId = sceHttpCreateRequestWithURL(connId, int_method, url, contentLength);
    if (reqId > 0) {
        std::lock_guard<std::mutex> lock(g_state.m_mutex);
        auto it = g_state.requests.find(reqId);
        if (it != g_state.requests.end()) {
            it->second->method_str = method;
        }
    }
    return reqId;
}

//***********************************
// Error Obtainment functions
//***********************************
int PS4_SYSV_ABI sceHttpGetLastErrno(int reqId, int* errNum) {
    LOG_INFO(Lib_Http, "called reqId={}, errNum={}", reqId, fmt::ptr(errNum));
    std::lock_guard<std::mutex> lock(g_state.m_mutex);
    if (!g_state.inited) {
        LOG_ERROR(Lib_Http, "Not initialized");
        return ORBIS_HTTP_ERROR_BEFORE_INIT;
    }
    if (!errNum) {
        LOG_ERROR(Lib_Http, "errNum output pointer is null");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }
    auto it = g_state.requests.find(reqId);
    if (it == g_state.requests.end()) {
        LOG_DEBUG(Lib_Http, "Invalid reqId={}", reqId);
        return ORBIS_HTTP_ERROR_INVALID_ID;
    }
    *errNum = it->second->last_errno;
    return ORBIS_OK;
}

//***********************************
// HTTP Header Parsing functions
//***********************************
int PS4_SYSV_ABI sceHttpParseStatusLine(const char* statusLine, u64 lineLen, int32_t* httpMajorVer,
                                        int32_t* httpMinorVer, int32_t* responseCode,
                                        const char** reasonPhrase, u64* phraseLen) {
    LOG_INFO(Lib_Http,
             "called statusLine={}, lineLen={}, httpMajorVer={}, httpMinorVer={}, responseCode={}, "
             "reasonPhrase={}, phraseLen={}",
             fmt::ptr(statusLine), lineLen, fmt::ptr(httpMajorVer), fmt::ptr(httpMinorVer),
             fmt::ptr(responseCode), fmt::ptr(reasonPhrase), fmt::ptr(phraseLen));

    if (!statusLine) {
        LOG_ERROR(Lib_Http, "Invalid Response");
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }
    if (!httpMajorVer || !httpMinorVer || !responseCode || !reasonPhrase || !phraseLen) {
        LOG_ERROR(Lib_Http, "Invalid value");
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_VALUE;
    }

    *httpMajorVer = 0;
    *httpMinorVer = 0;

    if (lineLen < 8) {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }
    if (memcmp(statusLine, "HTTP/", 5) != 0) {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }

    auto isAsciiDigit = [](char c) -> bool {
        const unsigned char uc = static_cast<unsigned char>(c);
        return uc < 0x80 && std::isdigit(uc);
    };

    // First byte of major version
    if (!isAsciiDigit(statusLine[5])) {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }

    // Major version digit loop
    u64 index = 7;
    {
        unsigned char ch = static_cast<unsigned char>(statusLine[5]);
        while (ch < 0x80 && std::isdigit(ch)) {
            *httpMajorVer = *httpMajorVer * 10 + (statusLine[index - 2] - '0');
            const char next = statusLine[index - 1];
            index++;
            if (static_cast<unsigned char>(next) >= 0x80) {
                return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
            }
            ch = static_cast<unsigned char>(next);
        }
    }

    // After major loop, the previously-loaded byte must be '.'.
    if (statusLine[index - 2] != '.') {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }

    // First byte of minor version
    if (!isAsciiDigit(statusLine[index - 1])) {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }

    // Minor version digit loop
    {
        unsigned char ch = static_cast<unsigned char>(statusLine[index - 1]);
        while (ch < 0x80 && std::isdigit(ch)) {
            *httpMinorVer = *httpMinorVer * 10 + (statusLine[index - 1] - '0');
            const char next = statusLine[index];
            index++;
            if (static_cast<unsigned char>(next) >= 0x80) {
                return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
            }
            ch = static_cast<unsigned char>(next);
        }
    }

    // After minor loop, statusLine[index - 1] must be ' '.
    if (statusLine[index - 1] != ' ') {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }

    // Need >=3 bytes for the response code
    const u64 remaining = lineLen - index;
    if (remaining < 3) {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }

    // Validate and parse the 3-digit response code
    for (int i = 0; i < 3; ++i) {
        if (!isAsciiDigit(statusLine[index + i])) {
            return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
        }
    }
    *responseCode = (statusLine[index] - '0') * 100 + (statusLine[index + 1] - '0') * 10 +
                    (statusLine[index + 2] - '0');

    const char* phraseStart = statusLine + index + 3;
    const u64 maxScan = remaining - 3;
    for (u64 scanLen = 0; scanLen <= maxScan; ++scanLen) {
        if (phraseStart[scanLen] != '\n') {
            continue;
        }
        *reasonPhrase = phraseStart;
        if (scanLen == 0) {
            *phraseLen = 0;
        } else {
            *phraseLen = scanLen - (phraseStart[scanLen - 1] == '\r' ? 1 : 0);
        }
        const u64 bytesConsumed = (phraseStart - statusLine) + scanLen + 1;
        LOG_INFO(Lib_Http, "parsed HTTP/{}.{} {}, phraseLen={}, bytes consumed={}", *httpMajorVer,
                 *httpMinorVer, *responseCode, *phraseLen, bytesConsumed);
        return static_cast<int>(bytesConsumed);
    }

    LOG_ERROR(Lib_Http, "no '\\n' found in status line");
    return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
}

int PS4_SYSV_ABI sceHttpParseResponseHeader(const char* header, u64 headerLen, const char* fieldStr,
                                            const char** fieldValue, u64* valueLen) {
    LOG_TRACE(Lib_Http, "called header={}, headerLen={}, fieldStr={}, fieldValue={}, valueLen={}",
              fmt::ptr(header), headerLen, fieldStr ? fieldStr : "(null)", fmt::ptr(fieldValue),
              fmt::ptr(valueLen));

    if (!header) {
        LOG_ERROR(Lib_Http, "Invalid response");
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_RESPONSE;
    }
    if (!fieldStr || !fieldValue || !valueLen) {
        LOG_ERROR(Lib_Http, "Invalid value");
        return ORBIS_HTTP_ERROR_PARSE_HTTP_INVALID_VALUE;
    }

    const u64 fieldStrLen = strnlen(fieldStr, 0xfff);

    auto isAsciiSpace = [](unsigned char c) -> bool { return c < 0x80 && std::isspace(c) != 0; };
    auto caseInsensitiveEq = [](const char* a, const char* b, u64 n) -> bool {
        for (u64 i = 0; i < n; ++i) {
            if (std::tolower(static_cast<unsigned char>(a[i])) !=
                std::tolower(static_cast<unsigned char>(b[i])))
                return false;
        }
        return true;
    };

    bool atLineStart = true;
    u64 valueOffset = 0;
    bool found = false;

    if (headerLen != 0) {
        u64 cur = 0;
        u64 next = 1;
        while (true) {
            if (atLineStart) {
                const unsigned char first = static_cast<unsigned char>(header[cur]);
                if (!isAsciiSpace(first)) {
                    if (fieldStrLen < headerLen - cur &&
                        caseInsensitiveEq(fieldStr, header + cur, fieldStrLen) &&
                        header[cur + fieldStrLen] == ':') {
                        // Found.
                        valueOffset = cur + fieldStrLen + 1;
                        found = true;
                        break;
                    }
                }
            }
            atLineStart = (header[cur] == '\n');
            cur = next;
            next += 1;
            if (cur >= headerLen)
                break;
        }
    }
    if (!found) {
        return ORBIS_HTTP_ERROR_PARSE_HTTP_NOT_FOUND;
    }

    while (valueOffset < headerLen) {
        const unsigned char c = static_cast<unsigned char>(header[valueOffset]);
        if (!isAsciiSpace(c))
            break;
        if (c == '\n') {
            // Past EOL with only whitespace seen. Firmware advances one more
            // and exits the loop so the value scan starts past the '\n'.
            valueOffset++;
            break;
        }
        valueOffset++;
    }

    u64 valueStart = valueOffset;
    u64 scan = valueOffset;
    u64 lineEnd = valueOffset;   // points one past the '\n' of the final line
    u64 lengthEnd = valueOffset; // where the trimmed value ends (strips trailing \r)

    if (valueOffset < headerLen) {
        bool sawCR = false;
        while (scan < headerLen) {
            // Walk to next '\n'.
            while (scan < headerLen && header[scan] != '\n') {
                scan++;
            }
            if (scan >= headerLen) {
                // No '\n' before end of buffer: value runs to headerLen.
                lengthEnd = headerLen;
                lineEnd = headerLen;
                break;
            }
            // scan points at '\n'. Note trailing '\r'.
            sawCR = (scan > valueStart && header[scan - 1] == '\r');
            const u64 afterLF = scan + 1;
            // Check for line folding: next byte is SP or HT.
            if (afterLF < headerLen && (header[afterLF] == ' ' || header[afterLF] == '\t')) {
                // Continuation - keep scanning.
                scan = afterLF;
                continue;
            }
            // End of value.
            lineEnd = afterLF;
            lengthEnd = sawCR ? (scan - 1) : scan;
            break;
        }
    } else {
        lineEnd = headerLen;
        lengthEnd = headerLen;
    }

    const u64 finalLen = (lengthEnd > valueStart) ? (lengthEnd - valueStart) : 0;
    if (finalLen == 0) {
        *fieldValue = nullptr;
        *valueLen = 0;
        return 0;
    }

    *fieldValue = header + valueStart;
    *valueLen = finalLen;
    return static_cast<int>(lineEnd);
}

//***********************************
// URI functions
//***********************************
int PS4_SYSV_ABI sceHttpUriBuild(char* out, u64* require, u64 prepare,
                                 const OrbisHttpUriElement* srcElement, u32 option) {
    LOG_INFO(Lib_Http, "called out={}, require={}, prepare={}, srcElement={}, option={:#x}",
             fmt::ptr(out), fmt::ptr(require), prepare, fmt::ptr(srcElement), option);

    if (srcElement == nullptr) {
        LOG_ERROR(Lib_Http, "Invalid url");
        return ORBIS_HTTP_ERROR_INVALID_URL;
    }
    if (out == nullptr && require == nullptr) {
        LOG_ERROR(Lib_Http, "Invalid value");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }

    auto field = [](const char* p) -> std::string_view {
        return p ? std::string_view(p) : std::string_view{};
    };

    const std::string_view scheme = field(srcElement->scheme);
    const std::string_view username = field(srcElement->username);
    const std::string_view password = field(srcElement->password);
    const std::string_view hostname = field(srcElement->hostname);
    const std::string_view path = field(srcElement->path);
    const std::string_view query = field(srcElement->query);
    const std::string_view fragment = field(srcElement->fragment);

    auto schemeDefaultPort = [&]() -> uint16_t {
        if (scheme.size() > 0x20)
            return 0;
        auto prefixCaseEq = [&](const char* target) {
            const size_t tlen = std::strlen(target);
            if (scheme.size() < tlen)
                return false;
            for (size_t i = 0; i < tlen; ++i) {
                if (std::tolower(static_cast<unsigned char>(scheme[i])) !=
                    std::tolower(static_cast<unsigned char>(target[i])))
                    return false;
            }
            return true;
        };
        if (prefixCaseEq("HTTPS"))
            return 443;
        if (prefixCaseEq("HTTP"))
            return 80;
        if (prefixCaseEq("TTP"))
            return 80;
        return 0;
    };

    const bool isMailto = (scheme.size() == 6) && std::memcmp(scheme.data(), "mailto", 6) == 0;

    std::string built;
    built.reserve(256);

    // Scheme: write "<scheme>:"
    if ((option & ORBIS_HTTP_URI_BUILD_WITH_SCHEME) && !scheme.empty()) {
        built.append(scheme);
        built.push_back(':');
    }
    if (!srcElement->opaque) {
        built.append("//");
    }

    // Userinfo (username[:password]@)
    const bool hasUser = (option & ORBIS_HTTP_URI_BUILD_WITH_USERNAME) && !username.empty();
    const bool hasPass = (option & ORBIS_HTTP_URI_BUILD_WITH_PASSWORD) && !password.empty();
    if (hasUser) {
        built.append(username);
    }
    if (hasPass) {
        built.push_back(':');
        built.append(password);
    }
    if (hasUser || hasPass) {
        built.push_back('@');
    }

    // Host
    if ((option & ORBIS_HTTP_URI_BUILD_WITH_HOSTNAME) && !hostname.empty()) {
        built.append(hostname);
    }

    // Port: only if (a) we have one, (b) it isn't the scheme's default, and (c) scheme isn't
    // mailto.
    if ((option & ORBIS_HTTP_URI_BUILD_WITH_PORT) && srcElement->port != 0) {
        const uint16_t def = schemeDefaultPort();
        const bool skip = (def != 0 || isMailto) && (def == srcElement->port);
        if (!skip) {
            built.push_back(':');
            built.append(std::to_string(srcElement->port));
        }
    }

    // Path / Query / Fragment
    if ((option & ORBIS_HTTP_URI_BUILD_WITH_PATH) && !path.empty()) {
        built.append(path);
    }
    if ((option & ORBIS_HTTP_URI_BUILD_WITH_QUERY) && !query.empty()) {
        built.append(query);
    }
    if ((option & ORBIS_HTTP_URI_BUILD_WITH_FRAGMENT) && !fragment.empty()) {
        built.append(fragment);
    }

    // include null terminator in the required size.
    const size_t need = built.size() + 1;
    if (require) {
        *require = need;
    }

    if (out == nullptr) {
        // Size query mode (no buffer provided).
        return ORBIS_OK;
    }

    if (prepare < need) {
        return ORBIS_HTTP_ERROR_OUT_OF_MEMORY; // buffer too small
    }

    std::memcpy(out, built.c_str(), need);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpUriEscape(char* out, u64* require, u64 prepare, const char* in) {
    LOG_TRACE(Lib_Http, "called out={}, require={}, prepare={}, in={}", fmt::ptr(out),
              fmt::ptr(require), prepare, in ? in : "(null)");

    if (!in) {
        LOG_ERROR(Lib_Http, "Invalid input string");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }

    auto IsUnreserved = [](unsigned char c) -> bool {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '-' || c == '_' || c == '.' || c == '~';
    };

    u64 needed = 0;
    const char* src = in;
    while (*src) {
        unsigned char c = static_cast<unsigned char>(*src);
        if (IsUnreserved(c)) {
            needed++;
        } else {
            needed += 3; // %XX format
        }
        src++;
    }
    needed++; // null terminator

    if (require) {
        *require = needed;
    }

    if (!out) {
        LOG_INFO(Lib_Http, "out is null, only computing required size: {}", needed);
        return ORBIS_OK;
    }

    if (prepare < needed) {
        LOG_ERROR(Lib_Http, "Buffer too small: need {} but only {} available", needed, prepare);
        return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
    }

    static const char hex_chars[] = "0123456789ABCDEF";
    src = in;
    char* dst = out;
    while (*src) {
        unsigned char c = static_cast<unsigned char>(*src);
        if (IsUnreserved(c)) {
            *dst++ = *src;
        } else {
            *dst++ = '%';
            *dst++ = hex_chars[(c >> 4) & 0x0F];
            *dst++ = hex_chars[c & 0x0F];
        }
        src++;
    }
    *dst = '\0';

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpUriMerge(char* mergedUrl, char* url, char* relativeUri, u64* require,
                                 u64 prepare, u32 option) {
    LOG_TRACE(Lib_Http,
              "called mergedUrl={}, url={}, relativeUri={}, require={}, prepare={}, option={:#x}",
              fmt::ptr(mergedUrl), url ? url : "(null)", relativeUri ? relativeUri : "(null)",
              fmt::ptr(require), prepare, option);

    u64 requiredLength;
    int returnValue;
    u64 baseUrlLength;
    u64 relativeUriLength;
    u64 totalLength;
    u64 combinedLength;
    int parseResult;
    u64 localSizeRelativeUri;
    u64 localSizeBaseUrl;
    OrbisHttpUriElement parsedUriElement;

    if (option != 0 || url == NULL || relativeUri == NULL) {
        LOG_ERROR(Lib_Http, "Invalid value: option={:#x}, url={}, relativeUri={}", option,
                  fmt::ptr(url), fmt::ptr(relativeUri));
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }

    returnValue = sceHttpUriParse(NULL, url, NULL, &localSizeBaseUrl, 0);
    if (returnValue < 0) {
        LOG_ERROR(Lib_Http, "sceHttpUriParse(url) returned {:#x}", returnValue);
        return returnValue;
    }

    returnValue = sceHttpUriParse(NULL, relativeUri, NULL, &localSizeRelativeUri, 0);
    if (returnValue < 0) {
        LOG_ERROR(Lib_Http, "sceHttpUriParse(relativeUri) returned {:#x}", returnValue);
        return returnValue;
    }

    baseUrlLength = strnlen(url, 0x3fff);
    relativeUriLength = strnlen(relativeUri, 0x3fff);
    requiredLength = localSizeBaseUrl + 2 + (relativeUriLength + baseUrlLength) * 2;

    if (require) {
        *require = requiredLength;
    }

    if (mergedUrl == NULL) {
        LOG_INFO(Lib_Http, "mergedUrl is null, only returning required size: {}", requiredLength);
        return ORBIS_OK;
    }

    if (prepare < requiredLength) {
        LOG_ERROR(Lib_Http, "Out of memory: need {} but only {} available", requiredLength,
                  prepare);
        return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
    }

    totalLength = strnlen(url, 0x3fff);
    baseUrlLength = strnlen(relativeUri, 0x3fff);
    combinedLength = totalLength + 1 + baseUrlLength;
    relativeUriLength = prepare - combinedLength;

    returnValue =
        sceHttpUriParse(&parsedUriElement, relativeUri, mergedUrl + totalLength + baseUrlLength + 1,
                        &localSizeRelativeUri, relativeUriLength);
    if (returnValue < 0) {
        LOG_ERROR(Lib_Http, "second sceHttpUriParse(relativeUri) returned {:#x}", returnValue);
        return returnValue;
    }

    if (!parsedUriElement.opaque) {
        strncpy(mergedUrl, relativeUri, requiredLength);
        if (require) {
            *require = strnlen(relativeUri, 0x3fff) + 1;
        }
        return ORBIS_OK;
    }

    returnValue =
        sceHttpUriParse(&parsedUriElement, url, mergedUrl + totalLength + baseUrlLength + 1,
                        &localSizeBaseUrl, relativeUriLength);
    if (returnValue < 0) {
        LOG_ERROR(Lib_Http, "second sceHttpUriParse(url) returned {:#x}", returnValue);
        return returnValue;
    }

    combinedLength += localSizeBaseUrl;
    strncpy(mergedUrl + combinedLength, parsedUriElement.path, prepare - combinedLength);
    NormalizeAndAppendPath(mergedUrl + combinedLength, relativeUri);

    parsedUriElement.path = mergedUrl + combinedLength;

    returnValue = sceHttpUriBuild(mergedUrl, 0, ~(baseUrlLength + totalLength) + prepare,
                                  &parsedUriElement, 0x3f);
    if (returnValue >= 0) {
        return ORBIS_OK;
    } else {
        LOG_ERROR(Lib_Http, "sceHttpUriBuild returned {:#x}", returnValue);
        return returnValue;
    }
}

int PS4_SYSV_ABI sceHttpUriParse(OrbisHttpUriElement* out, const char* srcUri, void* pool,
                                 u64* require, u64 prepare) {
    LOG_TRACE(Lib_Http, "called out={}, srcUri={}, pool={}, require={}, prepare={}", fmt::ptr(out),
              srcUri ? srcUri : "(null)", fmt::ptr(pool), fmt::ptr(require), prepare);
    if (!srcUri) {
        LOG_ERROR(Lib_Http, "invalid url: srcUri is null");
        return ORBIS_HTTP_ERROR_INVALID_URL;
    }
    const bool writeOutput = (out != nullptr) && (pool != nullptr);
    if (!writeOutput && !require) {
        LOG_ERROR(Lib_Http, "Invalid value");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }

    if (writeOutput) {
        memset(out, 0, sizeof(OrbisHttpUriElement));
    }

    char* poolBytes = (char*)pool;

    bool hasScheme = false;
    u64 schemeLen = 0;
    {
        u64 i = 0;
        while (i < 0x20 && srcUri[i]) {
            if (srcUri[i] == ':')
                break;
            const unsigned char c = static_cast<unsigned char>(srcUri[i]);
            if (!isalnum(c) && c != '+' && c != '-' && c != '.')
                break;
            i++;
        }
        if (i > 0 && srcUri[i] == ':' && isalpha(static_cast<unsigned char>(srcUri[0]))) {
            hasScheme = true;
            schemeLen = i;
        }
    }

    u64 poolUsed;    // bytes used in pool
    u64 inputOffset; // current position in input string

    if (hasScheme) {
        if (writeOutput) {
            if (prepare < schemeLen + 1) {
                LOG_ERROR(Lib_Http, "Out of memory");
                return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
            }
            memcpy(poolBytes, srcUri, schemeLen);
            poolBytes[schemeLen] = '\0';
            out->scheme = poolBytes;
        }
        poolUsed = schemeLen + 1;
        inputOffset = schemeLen + 1;
    } else {
        if (writeOutput) {
            if (prepare < 2) {
                LOG_ERROR(Lib_Http, "Out of memory");
                return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
            }
            poolBytes[0] = '\0';
            out->scheme = poolBytes;
        }
        poolUsed = 1;
        inputOffset = 0;
    }

    int slashCount = 0;
    {
        const char* p = srcUri + inputOffset;
        while (*p == '/') {
            slashCount++;
            p++;
        }
    }
    if (slashCount >= 2) {
        inputOffset += 2;
        // opaque stays at 0 from memset
    } else {
        if (writeOutput) {
            out->opaque = true;
        }
    }

    const char* authStart = srcUri + inputOffset;
    u64 scanPos = 0;  // current byte offset within the authority area
    u64 colonPos = 0; // offset of the first ':' (only valid when seenColon)
    bool seenColon = false;
    bool seenAt = false;
    u64 atPos = 0;

    auto isUserinfoPunct = [](unsigned char c) -> bool {
        switch (c) {
        case 0x21:
        case 0x24:
        case 0x25:
        case 0x26:
        case 0x27:
        case 0x28:
        case 0x29:
        case 0x2a:
        case 0x2b:
        case 0x2c:
        case 0x2d:
        case 0x2e:
        case 0x3a:
        case 0x3b:
        case 0x3d:
        case 0x5f:
        case 0x7e:
            return true;
        default:
            return false;
        }
    };

    while (true) {
        const unsigned char c = static_cast<unsigned char>(authStart[scanPos]);
        if (c == 0)
            break;
        if (c == '@') {
            seenAt = true;
            atPos = scanPos;
            break;
        }
        if (!seenColon && c == ':') {
            seenColon = true;
            colonPos = scanPos;
        } else {
            if ((signed char)c < 0)
                break;
            if (!isalnum(c) && !isUserinfoPunct(c))
                break;
        }
        scanPos++;
    }

    // Write user/password to pool.
    char* userDest = poolBytes + poolUsed;
    u64 inputAdvance = 0;

    if (seenAt) {
        u64 passOffset;
        u64 passLen;
        u64 userLen;
        if (seenColon) {
            userLen = colonPos;
            passOffset = colonPos + 1;
            passLen = atPos - passOffset;
        } else {
            userLen = atPos;
            passOffset = atPos + 1;
            passLen = 0;
        }

        if (writeOutput) {
            const u64 needed = passOffset + passLen + 1;
            if (prepare - poolUsed < needed) {
                return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
            }
            memcpy(userDest, authStart, userLen);
            userDest[userLen] = '\0';
            memcpy(userDest + passOffset, authStart + passOffset, passLen);
            userDest[passOffset + passLen] = '\0';
            out->username = userDest;
            out->password = userDest + passOffset;
        }
        poolUsed += passOffset + passLen + 1;
        inputAdvance = atPos + 1;
    } else {
        if (writeOutput) {
            if (prepare - poolUsed < 2) {
                return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
            }
            userDest[0] = '\0';
            userDest[1] = '\0';
            out->username = userDest;
            out->password = userDest + 1;
        }
        poolUsed += 2;
    }

    inputOffset += inputAdvance;

    char* hostDest = poolBytes + poolUsed;
    const char* hostStart = srcUri + inputOffset;
    const char firstHostChar = hostStart[0];
    u64 hostScanLen = 0;   // bytes scanned in input (including brackets)
    u64 storedHostLen = 0; // bytes stored to pool

    if (firstHostChar == '.') {
        hostScanLen = 0;
        storedHostLen = 0;
    } else if (firstHostChar == '[') {
        hostScanLen = 1;
        while (true) {
            if (hostScanLen == 0xff) {
                return ORBIS_HTTP_ERROR_INVALID_URL;
            }
            const unsigned char c = static_cast<unsigned char>(hostStart[hostScanLen]);
            if (c == 0)
                break;
            if ((signed char)c < 0)
                break;
            if (c == ']')
                break;
            // IPv6 mode allows ':' in addition to host chars
            if (!isalnum(c) && c != '-' && c != '.' && c != '_' && c != ':')
                break;
            hostScanLen++;
        }
        if (hostStart[hostScanLen] != ']') {
            return ORBIS_HTTP_ERROR_INVALID_URL;
        }
        storedHostLen = hostScanLen - 1;
        hostScanLen++; // consume ']' for input advance
    } else {
        // Normal host scan: alphanumeric + '-' '.' '_'
        while (true) {
            if (hostScanLen == 0xff) {
                return ORBIS_HTTP_ERROR_INVALID_URL;
            }
            const unsigned char c = static_cast<unsigned char>(hostStart[hostScanLen]);
            if (c == 0)
                break;
            if ((signed char)c < 0)
                break;
            if (!isalnum(c) && c != '-' && c != '.' && c != '_')
                break;
            hostScanLen++;
        }
        storedHostLen = hostScanLen;
    }

    if (writeOutput) {
        if (prepare - poolUsed < storedHostLen + 1) {
            return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
        }
        const char* hostCopySrc = (firstHostChar == '[') ? hostStart + 1 : hostStart;
        memcpy(hostDest, hostCopySrc, storedHostLen);
        hostDest[storedHostLen] = '\0';
        out->hostname = hostDest;
    }
    poolUsed += storedHostLen + 1;
    inputOffset += hostScanLen;

    bool hasExplicitPort = false;
    uint16_t portValue = 0;

    if (srcUri[inputOffset] == ':') {
        inputOffset++;
        const char* digits = srcUri + inputOffset;
        u64 digitsLen = 0;
        u32 port32 = 0;
        while (digitsLen < 5 && isdigit(static_cast<unsigned char>(digits[digitsLen]))) {
            port32 = port32 * 10 + (digits[digitsLen] - '0');
            digitsLen++;
        }
        if (port32 > 0x10000) {
            LOG_ERROR(Lib_Http, "Invalid URL");
            return ORBIS_HTTP_ERROR_INVALID_URL;
        }
        const char afterPort = digits[digitsLen];
        if (afterPort != '\0' && afterPort != '/') {
            return ORBIS_HTTP_ERROR_INVALID_URL;
        }
        if (digitsLen > 0) {
            hasExplicitPort = true;
            portValue = static_cast<uint16_t>(port32);
        }
        inputOffset += digitsLen;
    }

    if (writeOutput) {
        if (hasExplicitPort) {
            out->port = portValue;
        } else if (out->scheme) {
            const size_t schSize = std::strlen(out->scheme);
            if (schSize <= 0x20) {
                auto prefixCaseEq = [&](const char* target) {
                    const size_t tlen = std::strlen(target);
                    if (schSize < tlen)
                        return false;
                    for (size_t i = 0; i < tlen; ++i) {
                        if (std::tolower(static_cast<unsigned char>(out->scheme[i])) !=
                            std::tolower(static_cast<unsigned char>(target[i])))
                            return false;
                    }
                    return true;
                };
                if (prefixCaseEq("HTTPS"))
                    out->port = 443;
                else if (prefixCaseEq("HTTP"))
                    out->port = 80;
                else if (prefixCaseEq("TTP"))
                    out->port = 80;
            }
        }
    }

    char* pathDest = poolBytes + poolUsed;
    const char* pathStart = srcUri + inputOffset;
    u64 pathLen = 0;
    while (pathStart[pathLen] && pathStart[pathLen] != '?' && pathStart[pathLen] != '#') {
        if (pathLen >= 0x3fff) {
            return ORBIS_HTTP_ERROR_INVALID_URL;
        }
        pathLen++;
    }

    if (writeOutput) {
        if (prepare - poolUsed < pathLen + 1) {
            LOG_ERROR(Lib_Http, "Out of memory");
            return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
        }
        memcpy(pathDest, pathStart, pathLen);
        pathDest[pathLen] = '\0';
        std::vector<char> tmp(pathLen + 1);
        memcpy(tmp.data(), pathStart, pathLen);
        tmp[pathLen] = '\0';
        sceHttpUriSweepPath(pathDest, tmp.data(), pathLen + 1);
        out->path = pathDest;
    }
    poolUsed += pathLen + 1;
    inputOffset += pathLen;

    char* queryDest = poolBytes + poolUsed;
    u64 queryLen = 0;
    if (srcUri[inputOffset] == '?') {
        queryLen = 1; // include leading '?'
        while (srcUri[inputOffset + queryLen] && srcUri[inputOffset + queryLen] != '#') {
            if (queryLen >= 0x3fff) {
                return ORBIS_HTTP_ERROR_INVALID_URL;
            }
            queryLen++;
        }
    }

    if (writeOutput) {
        if (prepare - poolUsed < queryLen + 1) {
            return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
        }
        memcpy(queryDest, srcUri + inputOffset, queryLen);
        queryDest[queryLen] = '\0';
        out->query = queryDest;
    }
    poolUsed += queryLen + 1;
    inputOffset += queryLen;

    char* fragDest = poolBytes + poolUsed;
    u64 fragLen = 0;
    if (srcUri[inputOffset] == '#') {
        u64 i = 1; // include leading '#'
        while (srcUri[inputOffset + i]) {
            if (i >= 0x3fff) {
                return ORBIS_HTTP_ERROR_INVALID_URL;
            }
            i++;
        }
        fragLen = i;
    }

    if (writeOutput) {
        if (prepare - poolUsed < fragLen + 1) {
            return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
        }
        memcpy(fragDest, srcUri + inputOffset, fragLen);
        fragDest[fragLen] = '\0';
        out->fragment = fragDest;
    }
    poolUsed += fragLen + 1;

    if (require) {
        *require = poolUsed;
    }

    LOG_TRACE(Lib_Http, "parsed successfully, poolUsed={}", poolUsed);
    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpUriSweepPath(char* dst, const char* src, u64 srcSize) {
    LOG_TRACE(Lib_Http, "called dst={}, src={}, srcSize={}", fmt::ptr(dst), src ? src : "(null)",
              srcSize);

    if (srcSize == 0) {
        return ORBIS_OK;
    }
    if (!dst || !src) {
        LOG_ERROR(Lib_Http, "Invalid parameters: dst={}, src={}", fmt::ptr(dst), fmt::ptr(src));
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }

    // Non-absolute
    if (src[0] != '/') {
        const u64 copyLen = srcSize - 1;
        memcpy(dst, src, copyLen);
        dst[copyLen] = '\0';
        return ORBIS_OK;
    }

    // Absolute path: dst[0]='/', dst[1]='\0'
    dst[0] = '/';
    dst[1] = '\0';
    if (srcSize - 1U <= 1) {
        return ORBIS_OK;
    }

    u64 srcPos = 1;
    char* segmentEnd = dst;
    while (srcPos < srcSize - 1U) {
        if (src[srcPos] == '.') {
            if (src[srcPos + 1] == '/') {
                // "./" - skip
                srcPos += 2;
                continue;
            }
            if (src[srcPos + 1] == '.' && src[srcPos + 2] == '/') {
                char* newSegmentEnd = dst;
                if (segmentEnd != dst) {
                    *segmentEnd = '\0';
                    char* prevSlash = std::strrchr(dst, '/');
                    if (prevSlash == nullptr) {
                        newSegmentEnd = nullptr;
                    } else {
                        prevSlash[1] = '\0';
                        newSegmentEnd = prevSlash;
                    }
                }
                srcPos += 3;
                segmentEnd = newSegmentEnd;
                continue;
            }
        }

        const char* segmentStart = src + srcPos;
        const char* nextSlash = std::strchr(segmentStart, '/');
        const u64 remaining = srcSize - srcPos - 1U;
        u64 copyLen;
        if (nextSlash == nullptr) {
            copyLen = remaining;
        } else {
            const u64 segLen = static_cast<u64>(nextSlash + 1 - segmentStart);
            copyLen = (segLen <= remaining) ? segLen : remaining;
        }
        memcpy(segmentEnd + 1, segmentStart, copyLen);
        segmentEnd[copyLen + 1] = '\0';
        segmentEnd += copyLen;
        srcPos += copyLen;
    }

    return ORBIS_OK;
}

int PS4_SYSV_ABI sceHttpUriUnescape(char* out, u64* require, u64 prepare, const char* in) {
    LOG_TRACE(Lib_Http, "called out={}, require={}, prepare={}, in={}", fmt::ptr(out),
              fmt::ptr(require), prepare, in ? in : "(null)");

    if (!in) {
        LOG_ERROR(Lib_Http, "Invalid input string");
        return ORBIS_HTTP_ERROR_INVALID_VALUE;
    }

    // Locale-independent hex digit check
    auto IsHex = [](char c) -> bool {
        return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    };

    // Convert hex char to int value
    auto HexToInt = [](char c) -> int {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        return 0;
    };

    // Check for valid percent-encoded sequence (%XX)
    auto IsValidPercentSequence = [&](const char* s) -> bool {
        return s[0] == '%' && s[1] != '\0' && s[2] != '\0' && IsHex(s[1]) && IsHex(s[2]);
    };

    u64 needed = 0;
    const char* src = in;
    while (*src) {
        if (IsValidPercentSequence(src)) {
            src += 3;
        } else {
            src++;
        }
        needed++;
    }
    needed++; // null terminator

    if (require) {
        *require = needed;
    }

    if (!out) {
        LOG_INFO(Lib_Http, "out is null, only computing required size: {}", needed);
        return ORBIS_OK;
    }

    if (prepare < needed) {
        LOG_ERROR(Lib_Http, "Buffer too small: need {} but only {} available", needed, prepare);
        return ORBIS_HTTP_ERROR_OUT_OF_MEMORY;
    }

    src = in;
    char* dst = out;
    while (*src) {
        if (IsValidPercentSequence(src)) {
            *dst++ = static_cast<char>((HexToInt(src[1]) << 4) | HexToInt(src[2]));
            src += 3;
        } else {
            *dst++ = *src++;
        }
    }
    *dst = '\0';

    return ORBIS_OK;
}

void RegisterLib(HleModuleDefinition& module) {
    g_libkernel = &module.AddImports<LibkernelImports>("libkernel", "libkernel", 1);

    auto& lib = module.AddLibrary("libSceHttp", 1, "libSceHttp");
    lib.Export<&sceHttpAbortRequest>("hvG6GfBMXg8");
    lib.Export<&sceHttpAbortRequestForce>("JKl06ZIAl6A");
    lib.Export<&sceHttpAbortWaitRequest>("sWQiqKvYTVA");
    lib.Export<&sceHttpAddCookie>("mNan6QSnpeY");
    lib.Export<&sceHttpAddQuery>("JM58a21mtrQ");
    lib.Export<&sceHttpAddRequestHeader>("EY28T2bkN7k");
    lib.Export<&sceHttpAddRequestHeaderRaw>("lGAjftanhFs");
    lib.Export<&sceHttpAuthCacheExport>("Y1DCjN-s2BA");
    lib.Export<&sceHttpAuthCacheFlush>("zzB0StvRab4");
    lib.Export<&sceHttpAuthCacheImport>("wF0KcxK20BE");
    lib.Export<&sceHttpCacheRedirectedConnectionEnabled>("A7n9nNg7NBg");
    lib.Export<&sceHttpCookieExport>("nOkViL17ZOo");
    lib.Export<&sceHttpCookieFlush>("seCvUt91WHY");
    lib.Export<&sceHttpCookieImport>("pFnXDxo3aog");
    lib.Export<&sceHttpCreateConnection>("Kiwv9r4IZCc");
    lib.Export<&sceHttpCreateConnectionWithURL>("qgxDBjorUxs");
    lib.Export<&sceHttpCreateEpoll>("6381dWF+xsQ");
    lib.Export<&sceHttpCreateRequest>("tsGVru3hCe8");
    lib.Export<&sceHttpCreateRequest2>("rGNm+FjIXKk");
    lib.Export<&sceHttpCreateRequestWithURL>("Aeu5wVKkF9w");
    lib.Export<&sceHttpCreateRequestWithURL2>("Cnp77podkCU");
    lib.Export<&sceHttpCreateTemplate>("0gYjPTR-6cY");
    lib.Export<&sceHttpDbgEnableProfile>("Lffcxao-QMM");
    lib.Export<&sceHttpDbgGetConnectionStat>("6gyx-I0Oob4");
    lib.Export<&sceHttpDbgGetRequestStat>("fzzBpJjm9Kw");
    lib.Export<&sceHttpDbgSetPrintf>("VmqSnjZ5mE4");
    lib.Export<&sceHttpDbgShowConnectionStat>("KJtUHtp6y0U");
    lib.Export<&sceHttpDbgShowMemoryPoolStat>("oEuPssSYskA");
    lib.Export<&sceHttpDbgShowRequestStat>("L2gM3qptqHs");
    lib.Export<&sceHttpDbgShowStat>("pxBsD-X9eH0");
    lib.Export<&sceHttpDeleteConnection>("P6A3ytpsiYc");
    lib.Export<&sceHttpDeleteRequest>("qe7oZ+v4PWA");
    lib.Export<&sceHttpDeleteTemplate>("4I8vEpuEhZ8");
    lib.Export<&sceHttpDestroyEpoll>("wYhXVfS2Et4");
    lib.Export<&sceHttpGetAcceptEncodingGZIPEnabled>("1rpZqxdMRwQ");
    lib.Export<&sceHttpGetAllResponseHeaders>("aCYPMSUIaP8");
    lib.Export<&sceHttpGetAuthEnabled>("9m8EcOGzcIQ");
    lib.Export<&sceHttpGetAutoRedirect>("mmLexUbtnfY");
    lib.Export<&sceHttpGetConnectionStat>("L-DwVoHXLtU");
    lib.Export<&sceHttpGetCookie>("+G+UsJpeXPc");
    lib.Export<&sceHttpGetCookieEnabled>("iSZjWw1TGiA");
    lib.Export<&sceHttpGetCookieStats>("xkymWiGdMiI");
    lib.Export<&sceHttpGetEpoll>("7j9VcwnrZo4");
    lib.Export<&sceHttpGetEpollId>("IQOP6McWJcY");
    lib.Export<&sceHttpGetLastErrno>("0onIrKx9NIE");
    lib.Export<&sceHttpGetMemoryPoolStats>("16sMmVuOvgU");
    lib.Export<&sceHttpGetNonblock>("Wq4RNB3snSQ");
    lib.Export<&sceHttpGetRegisteredCtxIds>("hkcfqAl+82w");
    lib.Export<&sceHttpGetResponseContentLength>("yuO2H2Uvnos");
    lib.Export<&sceHttpGetStatusCode>("0a2TBNfE3BU");
    lib.Export<&sceHttpInit>("A9cVMUtEp4Y");
    lib.Export<&sceHttpParseResponseHeader>("hPTXo3bICzI");
    lib.Export<&sceHttpParseStatusLine>("Qq8SfuJJJqE");
    lib.Export<&sceHttpReadData>("P5pdoykPYTk");
    lib.Export<&sceHttpRedirectCacheFlush>("u05NnI+P+KY");
    lib.Export<&sceHttpRemoveRequestHeader>("zNGh-zoQTD0");
    lib.Export<&sceHttpRequestGetAllHeaders>("4fgkfVeVsGU");
    lib.Export<&sceHttpsDisableOption>("mSQCxzWTwVI");
    lib.Export<&sceHttpsDisableOptionPrivate>("zJYi5br6ZiQ");
    lib.Export<&sceHttpsEnableOption>("f42K37mm5RM");
    lib.Export<&sceHttpsEnableOptionPrivate>("I4+4hKttt1w");
    lib.Export<&sceHttpSendRequest>("1e2BNwI-XzE");
    lib.Export<&sceHttpSetAcceptEncodingGZIPEnabled>("HRX1iyDoKR8");
    lib.Export<&sceHttpSetAuthEnabled>("qFg2SuyTJJY");

    lib.Export<&sceHttpSetAuthInfoCallback>("jf4TB2nUO40");
    lib.Export<&sceHttpSetAutoRedirect>("T-mGo9f3Pu4");
    lib.Export<&sceHttpSetChunkedTransferEnabled>("PDxS48xGQLs");
    lib.Export<&sceHttpSetConnectTimeOut>("0S9tTH0uqTU");
    lib.Export<&sceHttpSetCookieEnabled>("XNUoD2B9a6A");
    lib.Export<&sceHttpSetCookieMaxNum>("pM--+kIeW-8");
    lib.Export<&sceHttpSetCookieMaxNumPerDomain>("Kp6juCJUJGQ");
    lib.Export<&sceHttpSetCookieMaxSize>("7Y4364GBras");
    lib.Export<&sceHttpSetCookieRecvCallback>("Kh6bS2HQKbo");
    lib.Export<&sceHttpSetCookieSendCallback>("GnVDzYfy-KI");
    lib.Export<&sceHttpSetCookieTotalMaxSize>("pHc3bxUzivU");
    lib.Export<&sceHttpSetDefaultAcceptEncodingGZIPEnabled>("8kzIXsRy1bY");
    lib.Export<&sceHttpSetDelayBuildRequestEnabled>("22buO-UufJY");
    lib.Export<&sceHttpSetEpoll>("-xm7kZQNpHI");
    lib.Export<&sceHttpSetEpollId>("LG1YW1Uhkgo");
    lib.Export<&sceHttpSetHttp09Enabled>("pk0AuomQM1o");
    lib.Export<&sceHttpSetInflateGZIPEnabled>("i9mhafzkEi8");
    lib.Export<&sceHttpSetNonblock>("s2-NPIvz+iA");
    lib.Export<&sceHttpSetPolicyOption>("gZ9TpeFQ7Gk");
    lib.Export<&sceHttpSetPriorityOption>("2NeZnMEP3-0");
    lib.Export<&sceHttpSetProxy>("i+quCZCL+D8");
    lib.Export<&sceHttpSetRecvBlockSize>("mMcB2XIDoV4");
    lib.Export<&sceHttpSetRecvTimeOut>("yigr4V0-HTM");
    lib.Export<&sceHttpSetRedirectCallback>("h9wmFZX4i-4");
    lib.Export<&sceHttpSetRequestContentLength>("PTiFIUxCpJc");
    lib.Export<&sceHttpSetRequestStatusCallback>("vO4B-42ef-k");
    lib.Export<&sceHttpSetResolveRetry>("K1d1LqZRQHQ");
    lib.Export<&sceHttpSetResolveTimeOut>("Tc-hAYDKtQc");
    lib.Export<&sceHttpSetResponseHeaderMaxSize>("a4VsZ4oqn68");
    lib.Export<&sceHttpSetSendTimeOut>("xegFfZKBVlw");
    lib.Export<&sceHttpSetSocketCreationCallback>("POJ0azHZX3w");
    lib.Export<&sceHttpsFreeCaList>("7WcNoAI9Zcw");
    lib.Export<&sceHttpsGetCaList>("gcUjwU3fa0M");
    lib.Export<&sceHttpsGetSslError>("JBN6N-EY+3M");
    lib.Export<&sceHttpsLoadCert>("DK+GoXCNT04");
    lib.Export<&sceHttpsSetMinSslVersion>("jUjp+yqMNdQ");
    lib.Export<&sceHttpsSetSslCallback>("htyBOoWeS58");
    lib.Export<&sceHttpsSetSslVersion>("U5ExQGyyx9s");
    lib.Export<&sceHttpsUnloadCert>("zXqcE0fizz0");
    lib.Export<&sceHttpTerm>("Ik-KpLTlf7Q");
    lib.Export<&sceHttpTryGetNonblock>("V-noPEjSB8c");
    lib.Export<&sceHttpTrySetNonblock>("fmOs6MzCRqk");
    lib.Export<&sceHttpUnsetEpoll>("59tL1AQBb8U");
    lib.Export<&sceHttpUriBuild>("5LZA+KPISVA");
    lib.Export<&sceHttpUriCopy>("CR-l-yI-o7o");
    lib.Export<&sceHttpUriEscape>("YuOW3dDAKYc");
    lib.Export<&sceHttpUriMerge>("3lgQ5Qk42ok");
    lib.Export<&sceHttpUriParse>("IWalAn-guFs");
    lib.Export<&sceHttpUriSweepPath>("mUU363n4yc0");
    lib.Export<&sceHttpUriUnescape>("thTS+57zoLM");
    lib.Export<&sceHttpWaitRequest>("qISjDHrxONc");
};

} // namespace Libraries::Http
