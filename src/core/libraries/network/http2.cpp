// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#if __has_include(<nghttp2/nghttp2.h>)
#ifdef _WIN32
#define NGHTTP2_NO_SSIZE_T 1
#endif
#include <nghttp2/nghttp2.h>
#define ORBIS_HTTP2_WITH_NGHTTP2 1
#endif

#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>
#endif

#ifdef _WIN32
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>
#include <fmt/format.h>
#include <zlib.h>
#include "common/logging/log.h"
#include "core/emulator_settings.h"
#include "core/libraries/error_codes.h"
#include "core/libraries/kernel/equeue.h"
#include "core/libraries/libs.h"
#include "core/libraries/network/http.h"
#include "core/libraries/network/http2.h"
#include "core/libraries/network/http2_error.h"
#include "core/libraries/network/http_error.h"

namespace Libraries::Http2 {

struct ParsedUrl {
    std::string scheme;
    std::string user;
    std::string pass;
    std::string host;
    u16 port{0};
    std::string server_name;
    std::string path;
};

static bool EqualsInsensitive(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](char ca, char cb) {
        return std::tolower(static_cast<unsigned char>(ca)) ==
               std::tolower(static_cast<unsigned char>(cb));
    });
}

struct ParsedUrl;

struct Http2CookieEntry {
    std::string name;
    std::string value;
    std::string domain;
    std::string path;
    u64 expires_us{0}; // 0 denotes a session cookie
    bool secure{false};
    bool http_only{false};
    u64 last_used_seq{0};
    u64 byte_size{0};
};

struct Http2CookieBox {
    s32 id{0};
    u64 pool_size{0};
    u32 max_num{3000};
    u32 max_num_per_domain{50};
    u64 max_size{4096};
    u64 current_inuse_size{0};
    u64 max_inuse_size{0};
    u32 max_inuse_num{0};
    u32 removed_num{0};
    u64 seq_counter{0};
    std::vector<Http2CookieEntry> cookies;

    static u64 NowMicros() {
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    }

    static std::string Lower(std::string_view s) {
        std::string out(s);
        std::transform(out.begin(), out.end(), out.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return out;
    }

    static bool IsIpLiteral(std::string_view host) {
        if (host.empty()) {
            return false;
        }
        std::string clean(host);
        if (clean.size() >= 2 && clean.front() == '[' && clean.back() == ']') {
            clean = clean.substr(1, clean.size() - 2);
        }
        struct in_addr v4{};
        struct in6_addr v6{};
        return inet_pton(AF_INET, clean.c_str(), &v4) == 1 ||
               inet_pton(AF_INET6, clean.c_str(), &v6) == 1;
    }

    static std::string_view Trim(std::string_view s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
            s.remove_prefix(1);
        }
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
            s.remove_suffix(1);
        }
        return s;
    }

    static bool DomainMatches(std::string_view cookie_domain, std::string_view req_host) {
        std::string cdom = Lower(cookie_domain);
        std::string rhost = Lower(req_host);
        if (cdom.empty() || rhost.empty()) {
            return false;
        }
        if (cdom.front() != '.') {
            return cdom == rhost;
        }
        std::string_view bare(cdom);
        bare.remove_prefix(1);
        if (rhost == bare) {
            return true;
        }
        if (IsIpLiteral(rhost)) {
            return false;
        }
        return rhost.size() > cdom.size() &&
               EqualsInsensitive(std::string_view(rhost).substr(rhost.size() - cdom.size()), cdom);
    }

    static std::array<u8, 16> ComputeDigest16(const u8* data, size_t len) {
        u64 h1 = 0xcbf29ce484222325ull;
        u64 h2 = 0x84222325cbf29ce4ull;
        for (size_t i = 0; i < len; ++i) {
            h1 ^= data[i];
            h1 *= 0x100000001b3ull;
            h2 ^= data[len - 1 - i];
            h2 *= 0x100000001b3ull;
        }
        std::array<u8, 16> out{};
        std::memcpy(out.data(), &h1, 8);
        std::memcpy(out.data() + 8, &h2, 8);
        return out;
    }

    s32 Insert(Http2CookieEntry entry) {
        if (entry.name.size() > max_size || entry.value.size() > max_size) {
            return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
        }
        entry.byte_size = entry.name.size() + 1 + entry.value.size() + 1 + entry.domain.size() + 1 +
                          entry.path.size() + 1 + (entry.name.empty() ? 0 : 1);
        if (entry.byte_size > pool_size || entry.byte_size > max_size + 512) {
            return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
        }

        auto remove_at = [this](size_t idx) {
            current_inuse_size -= std::min(current_inuse_size, cookies[idx].byte_size);
            removed_num++;
            cookies.erase(cookies.begin() + static_cast<ptrdiff_t>(idx));
        };

        const u64 now_us = NowMicros();
        for (size_t i = cookies.size(); i > 0; --i) {
            const auto& c = cookies[i - 1];
            if ((c.expires_us != 0 && c.expires_us < now_us) ||
                (c.domain == entry.domain && c.path == entry.path && c.name == entry.name)) {
                remove_at(i - 1);
            }
        }
        if (entry.expires_us != 0 && entry.expires_us < now_us) {
            return ORBIS_OK;
        }

        while (max_num_per_domain > 0) {
            size_t dom_count = 0;
            size_t oldest_dom_idx = 0;
            u64 oldest_seq = UINT64_MAX;
            for (size_t i = 0; i < cookies.size(); ++i) {
                if (cookies[i].domain == entry.domain) {
                    dom_count++;
                    if (cookies[i].last_used_seq < oldest_seq) {
                        oldest_seq = cookies[i].last_used_seq;
                        oldest_dom_idx = i;
                    }
                }
            }
            if (dom_count < max_num_per_domain) {
                break;
            }
            remove_at(oldest_dom_idx);
        }

        while ((max_num > 0 && cookies.size() >= max_num) ||
               current_inuse_size + entry.byte_size > pool_size) {
            if (cookies.empty()) {
                return ORBIS_HTTP2_ERROR_OUT_OF_MEMORY;
            }
            size_t oldest_idx = 0;
            for (size_t i = 1; i < cookies.size(); ++i) {
                if (cookies[i].last_used_seq < cookies[oldest_idx].last_used_seq) {
                    oldest_idx = i;
                }
            }
            remove_at(oldest_idx);
        }

        entry.last_used_seq = ++seq_counter;
        current_inuse_size += entry.byte_size;
        cookies.push_back(std::move(entry));
        max_inuse_size = std::max(max_inuse_size, current_inuse_size);
        max_inuse_num = std::max<u32>(max_inuse_num, static_cast<u32>(cookies.size()));
        return ORBIS_OK;
    }

    s32 QueryHeader(const ParsedUrl& url, std::string& out_header) {
        const u64 now_us = NowMicros();
        const bool is_https = (url.scheme == "https" || url.scheme == "wss");
        std::vector<Http2CookieEntry*> matches;
        for (auto& c : cookies) {
            if (c.expires_us != 0 && c.expires_us < now_us) {
                continue;
            }
            if (c.secure && !is_https) {
                continue;
            }
            if (!DomainMatches(c.domain, url.host)) {
                continue;
            }
            const bool path_ok =
                c.path.empty() || c.path == "/" ||
                (url.path.size() >= c.path.size() && url.path.substr(0, c.path.size()) == c.path &&
                 (url.path.size() == c.path.size() || c.path.back() == '/' ||
                  url.path[c.path.size()] == '/'));
            if (path_ok) {
                matches.push_back(&c);
            }
        }
        if (matches.empty()) {
            out_header.clear();
            return ORBIS_HTTP2_ERROR_NOT_FOUND;
        }
        std::stable_sort(matches.begin(), matches.end(),
                         [](const Http2CookieEntry* a, const Http2CookieEntry* b) {
                             if (a->path.size() != b->path.size()) {
                                 return a->path.size() > b->path.size();
                             }
                             return a->last_used_seq < b->last_used_seq;
                         });
        out_header.clear();
        for (size_t i = 0; i < matches.size(); ++i) {
            matches[i]->last_used_seq = ++seq_counter;
            if (i != 0) {
                out_header += "; ";
            }
            out_header += matches[i]->name;
            out_header += '=';
            out_header += matches[i]->value;
        }
        return ORBIS_OK;
    }

    static s32 ParseSetCookie(std::string_view cookie_str, const ParsedUrl& url,
                              Http2CookieEntry& out_entry);
    static Http2CookieBox* ResolveLocked(s32 id);
};

struct Http2TemplateInfo {
    s32 ctx_id{-1};
    s32 http_ver{ORBIS_HTTP2_VERSION_2_0};
    s32 cookie_box_id{0};
    OrbisHttp2PreSendCallback presend_cb{nullptr};
    void* presend_user_arg{nullptr};
    OrbisHttp2CookieRecvCallback cookie_recv_cb{nullptr};
    void* cookie_recv_user_arg{nullptr};
    OrbisHttp2CookieSendCallback cookie_send_cb{nullptr};
    void* cookie_send_user_arg{nullptr};
    std::string proxy_url;
    std::string proxy_host;
    u16 proxy_port{0};
    std::string proxy_user;
    std::string proxy_pass;
    u32 strip_gzip_response_headers{0};
    u32 connection_wait_timeout_us{0};
};

struct Http2WebSocketState {
#ifdef _WIN32
    using SocketHandle = SOCKET;
    static constexpr SocketHandle kInvalidSock = INVALID_SOCKET;
#else
    using SocketHandle = int;
    static constexpr SocketHandle kInvalidSock = -1;
#endif
    OrbisHttp2WebSocketTextMessageCallback text_cb{nullptr};
    OrbisHttp2WebSocketDataMessageCallback data_cb{nullptr};
    OrbisHttp2WebSocketCloseCallback close_cb{nullptr};
    OrbisHttp2WebSocketErrorCallback error_cb{nullptr};
    void* recv_buf{nullptr};
    u64 recv_buf_size{0};
    void* user_arg{nullptr};
    u32 ping_interval_us{10000000};
    u32 ping_timeout_us{60000000};
    u32 close_timeout_us{5000000};
    u32 recv_timeout_us{0};
    u32 send_timeout_us{0};
    bool connected{false};
    bool closed{false};
    std::atomic<bool> close_cb_invoked{false};
    std::atomic<u32> unacked_pings{0};
    s32 error_code{0};
    s32 status_code{0};
    std::string response_headers_blob;
    std::mutex recv_buf_mutex;
    std::mutex write_mutex;
    std::mutex ping_mutex;
    std::condition_variable ping_cv;
    std::condition_variable close_cv;
    bool local_close_sent{false};
    bool peer_close_received{false};
    std::atomic<bool> recv_loop_active{false};
    SocketHandle sock{kInvalidSock};
    void* ssl_ctx{nullptr};
    void* ssl{nullptr};
    std::thread ping_thread;

    void WakeShutdown();
    void ShutdownTransport();
    static u32 ToTimeoutMs(u32 us, u32 default_ms);
    static int WaitSocketIo(SocketHandle s, bool want_write, u32 timeout_ms);
    static void CloseSocketHandle(SocketHandle& s);
    static s32 OpenTransportSocket(s32 target_req_id, const std::string& host, u16 port,
                                   bool use_tls, bool advertise_h2_alpn,
                                   const Libraries::Http::HttpTlsConfig& tls,
                                   SocketHandle& out_sock, void*& out_ssl_ctx, void*& out_ssl,
                                   std::vector<u8>& out_peer_cert_der, bool& out_negotiated_h2);
    bool SendAll(const u8* data, size_t len);
    s32 RecvSome(u8* buf, size_t len, u32 timeout_ms);
    bool SendWsFrame(u8 opcode, const u8* payload, size_t len);
    void StartHeartbeat(s32 target_req_id);
};

struct H2StreamSubmission;
struct Http2Connection;

struct Http2RequestInfo : public std::enable_shared_from_this<Http2RequestInfo> {
    s32 ctx_id{-1};
    s32 tmpl_id{-1};
    s32 conn_id{-1};
    s32 req_id{-1};
    s32 http_ver{ORBIS_HTTP2_VERSION_2_0};
    bool is_websocket{false};
    bool is_async{false};
    bool aborted{false};
    std::atomic<bool> aborted_flag{false};
    std::string url;
    std::string domain_override;
    std::string proxy_url;
    std::string proxy_host;
    u16 proxy_port{0};
    std::string proxy_user;
    std::string proxy_pass;
    u32 strip_gzip_response_headers{0};
    u32 connection_wait_timeout_us{0};
    std::optional<u32> connect_timeout_us;
    std::optional<u32> send_timeout_us;
    std::optional<u32> recv_timeout_us;
    std::optional<u32> ssl_flags;
    OrbisHttp2PreSendCallback presend_cb{nullptr};
    void* presend_user_arg{nullptr};
    OrbisHttp2CookieRecvCallback cookie_recv_cb{nullptr};
    void* cookie_recv_user_arg{nullptr};
    OrbisHttp2CookieSendCallback cookie_send_cb{nullptr};
    void* cookie_send_user_arg{nullptr};

    std::mutex event_mutex;
    std::condition_variable event_cv;
    std::deque<OrbisHttp2AsyncEvent> event_queue;
    u32 active_async_workers{0};
    std::shared_ptr<Http2Connection> active_connection;
    std::shared_ptr<H2StreamSubmission> active_submission;

    std::mutex h2_stream_mutex;
    std::condition_variable h2_stream_cv;
    bool h2_streaming_active{false};
    bool h2_headers_ready{false};
    bool h2_stream_eof{false};
    s32 h2_stream_err{ORBIS_OK};
    s32 h2_status_code{0};
    std::string h2_headers_blob;
    bool h2_has_content_length{false};
    u64 h2_content_length{0};
    std::vector<u8> h2_read_buffer;
    size_t h2_read_cursor{0};
    std::mutex dispatch_sync_mutex;
    std::condition_variable dispatch_sync_cv;
    bool dispatch_finished{false};
    s32 dispatch_result{ORBIS_OK};

    enum class SendPhase : u32 {
        Initial,
        Streaming,
        Complete,
    };

    u64 content_length{0};
    u64 sent_length{0};
    SendPhase phase{SendPhase::Initial};
    std::vector<u8> body_buffer;
    std::vector<std::pair<std::string, std::string>> headers;

    bool response_ready{false};
    bool response_was_gzip{false};
    bool response_inflate_gzip{true};
    std::string trailers_blob;
    std::string cached_headers_blob;
    std::unique_ptr<Http2WebSocketState> ws;

    void PostAsyncEvent(u32 event_type, s32 target_req_id, s32 result, bool has_user_event,
                        const OrbisHttp2UserEvent& user_event);
    void FinalizeResponseMetadata(s32 target_req_id);
    s32 ConnectWebSocket(s32 target_req_id);
    s32 TryDispatchHttp2WithAlpn(s32 target_req_id, const std::vector<u8>& dispatch_body,
                                 const std::shared_ptr<H2StreamSubmission>& streaming_sub,
                                 bool& out_fallback_to_http1);
    s32 ExecuteDispatch(s32 target_req_id, const std::vector<u8>& dispatch_body,
                        const std::shared_ptr<H2StreamSubmission>& streaming_sub = nullptr);
    s32 SendWsPayload(std::string_view payload, bool is_text);
    s32 CloseWs(s32 target_req_id, bool has_code, u16 code, std::string reason);
};

struct Http2Context {
    Http2Context(s32 id, s32 net, s32 ssl, u64 aligned_pool, s32 max_reqs)
        : ctx_id(id), net_id(net), ssl_id(ssl), pool_size(aligned_pool), max_requests(max_reqs) {}

    void UpdatePoolStatsLocked();

    s32 ctx_id;
    s32 net_id;
    s32 ssl_id;
    u64 pool_size;
    s32 max_requests;
    u64 current_inuse_size{0};
    u64 max_inuse_size{0};

    std::mutex slot_mutex;
    std::condition_variable slot_cv;
    s32 active_requests{0};
};

static std::mutex g_http2_mutex;
static std::map<s32, Http2TemplateInfo> g_templates_info;
static std::map<s32, std::shared_ptr<Http2RequestInfo>> g_requests_info;
static std::map<s32, std::shared_ptr<Http2Context>> g_http2_contexts;
static std::map<s32, Http2CookieBox> g_cookie_boxes;
static std::map<s32, s32> g_tmpl_or_req_to_cookie_box;
static std::atomic<s32> g_next_cookie_box_id{0x20000001};
static std::atomic<s32> g_next_ws_req_id{0x60000001};
static std::mutex g_http2_conn_mutex;
static std::vector<std::shared_ptr<Http2Connection>> g_http2_connections;

struct H2HopResult {
    s32 status_code{0};
    std::vector<u8> raw_body;
    std::vector<std::pair<std::string, std::string>> resp_headers;
    std::vector<std::pair<std::string, std::string>> set_cookies;
    std::string trailers_blob;
    bool fallback_to_http1{false};
};

struct Http2ConnKey {
    s32 ctx_id{0};
    s32 tmpl_id{0};
    std::string host;
    u16 port{0};
    std::string server_name;
    std::string proxy_host;
    u16 proxy_port{0};
    std::string proxy_username;
    u32 ssl_flags{0};
    int chosen_ssl_version{0};
    bool ctx_loaded_certs{false};
    std::vector<std::vector<u8>> ca_certs_der;
    std::vector<u8> client_cert_der;
    std::vector<u8> client_key_der;
    Libraries::Http::OrbisHttpsCallback ssl_cb{nullptr};
    void* ssl_user_arg{nullptr};

    bool operator==(const Http2ConnKey&) const = default;
};

struct H2StreamSubmission {
    s32 target_req_id{0};
    std::string hop_url;
    std::string method;
    std::string authority;
    std::string path;
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<u8> req_body;
    size_t body_offset{0};
    u64 expected_body_len{0};
    bool upload_eof{true};
    bool has_body{false};
    u32 header_blocks{0};
    int32_t stream_id{-1};
    bool rst_sent{false};
    bool received_any{false};
    std::atomic<bool> aborted{false};
    bool done{false};
    s32 result_err{ORBIS_OK};
    H2HopResult result;
    std::weak_ptr<Http2RequestInfo> owner_req;
    bool allow_live_stream{false};
    bool live_published{false};
    bool auto_redirect{false};
    bool may_retry_auth{false};
    bool inflate_gzip{true};
    bool is_gzip{false};
    bool strip_gzip_headers{false};
    z_stream gzip_stream{};
    bool gzip_init{false};
    std::mutex mutex;
    std::condition_variable cv;

    ~H2StreamSubmission() {
        if (gzip_init) {
            inflateEnd(&gzip_stream);
            gzip_init = false;
        }
    }

    void AppendUploadChunk(const u8* data, size_t len, bool is_eof) {
        std::lock_guard<std::mutex> lk(mutex);
        if (data && len > 0) {
            req_body.insert(req_body.end(), data, data + len);
        }
        if (is_eof) {
            upload_eof = true;
        }
        cv.notify_all();
    }

    void MarkAborted() {
        aborted.store(true);
        std::lock_guard<std::mutex> lk(mutex);
        upload_eof = true;
        if (!done) {
            done = true;
            result_err = ORBIS_HTTP2_ERROR_ABORTED;
        }
        cv.notify_all();
    }
};

struct Http2Connection : public std::enable_shared_from_this<Http2Connection> {
#ifdef _WIN32
    using SocketHandle = SOCKET;
    static constexpr SocketHandle kInvalidSock = INVALID_SOCKET;
#else
    using SocketHandle = int;
    static constexpr SocketHandle kInvalidSock = -1;
#endif

    explicit Http2Connection(Http2ConnKey conn_key) : key(std::move(conn_key)) {}
    ~Http2Connection();

    void Wake();
    void ShutdownAndJoin();
    s32 ConnectAndNegotiate(s32 target_req_id, const Libraries::Http::HttpTlsConfig& tls,
                            OrbisHttp2PreSendCallback cb_presend, void* cb_presend_arg,
                            bool& presend_done, bool& out_fallback_to_http1);
    s32 InvokePreSend(s32 target_req_id, int libssl_ctx_id, OrbisHttp2PreSendCallback cb_presend,
                      void* cb_presend_arg, bool& presend_done) const;
    s32 SubmitAndWait(const std::shared_ptr<H2StreamSubmission>& sub, bool& out_retryable);
    void IoLoop();
    bool FlushPendingSend(std::vector<u8>& write_pending, size_t& write_offset, bool& want_write);
    bool DrainIncoming(bool& want_write_for_read);
    void FailAllStreams(s32 err);

    Http2ConnKey key;
    u32 connect_timeout_us{0};
    u32 send_timeout_us{0};
    u32 recv_timeout_us{0};
    SocketHandle sock{kInvalidSock};
#ifndef _WIN32
    int wake_fds[2]{-1, -1};
#endif
    void* ssl_ctx{nullptr};
    void* ssl{nullptr};
    void* session{nullptr};
    std::vector<u8> peer_cert_der;

    std::mutex state_mutex;
    std::deque<std::shared_ptr<H2StreamSubmission>> pending_submits;
    std::unordered_map<int32_t, std::shared_ptr<H2StreamSubmission>> active_streams;
    std::atomic<bool> accepting_streams{true};
    std::atomic<bool> shutdown_requested{false};
    std::atomic<bool> dead{false};
    std::atomic<u32> in_flight{0};
    std::atomic<u32> max_concurrent_streams{100};
    std::thread io_thread;
};

void Http2Context::UpdatePoolStatsLocked() {
    u64 used = sizeof(Http2Context);
    for (const auto& [tid, tmpl] : g_templates_info) {
        if (tmpl.ctx_id == ctx_id) {
            used += sizeof(Http2TemplateInfo) + tmpl.proxy_url.size() + tmpl.proxy_host.size();
        }
    }
    for (const auto& [rid, req] : g_requests_info) {
        if (req->ctx_id == ctx_id) {
            used += sizeof(Http2RequestInfo) + req->url.size() + req->body_buffer.size() +
                    req->trailers_blob.size() + req->cached_headers_blob.size();
            for (const auto& [k, v] : req->headers) {
                used += k.size() + v.size();
            }
            if (req->ws) {
                used += sizeof(Http2WebSocketState) + req->ws->response_headers_blob.size();
            }
        }
    }
    {
        std::lock_guard<std::mutex> clock(g_http2_conn_mutex);
        for (const auto& conn : g_http2_connections) {
            if (conn->key.ctx_id == ctx_id) {
                used +=
                    sizeof(Http2Connection) + conn->key.host.size() + conn->peer_cert_der.size();
            }
        }
    }
    current_inuse_size = used;
    max_inuse_size = std::max(max_inuse_size, current_inuse_size);
}

static s32 TranslateHttpErrorToHttp2(s32 err) {
    if (err >= 0) {
        return err;
    }
    const u32 uerr = static_cast<u32>(err);
    if ((uerr & 0xffff0000u) == 0x817b0000u) {
        return err;
    }
    switch (uerr) {
    case static_cast<u32>(ORBIS_HTTP_ERROR_BEFORE_INIT):
        return ORBIS_HTTP2_ERROR_BEFORE_INIT;
    case static_cast<u32>(ORBIS_HTTP_ERROR_ALREADY_INITED):
        return ORBIS_HTTP2_ERROR_ALREADY_INITED;
    case static_cast<u32>(ORBIS_HTTP_ERROR_BUSY):
        return ORBIS_HTTP2_ERROR_BUSY;
    case static_cast<u32>(ORBIS_HTTP_ERROR_OUT_OF_MEMORY):
        return ORBIS_HTTP2_ERROR_OUT_OF_MEMORY;
    case static_cast<u32>(ORBIS_HTTP_ERROR_NOT_FOUND):
        return ORBIS_HTTP2_ERROR_NOT_FOUND;
    case static_cast<u32>(ORBIS_HTTP_ERROR_UNKNOWN_SCHEME):
    case static_cast<u32>(ORBIS_HTTP_ERROR_INVALID_URL):
        return ORBIS_HTTP2_ERROR_UNKNOWN_SCHEME;
    case static_cast<u32>(ORBIS_HTTP_ERROR_NETWORK):
        return ORBIS_HTTP2_ERROR_NETWORK;
    case static_cast<u32>(ORBIS_HTTP_ERROR_BAD_RESPONSE):
        return ORBIS_HTTP2_ERROR_BAD_RESPONSE;
    case static_cast<u32>(ORBIS_HTTP_ERROR_BEFORE_SEND):
        return ORBIS_HTTP2_ERROR_BEFORE_SEND;
    case static_cast<u32>(ORBIS_HTTP_ERROR_AFTER_SEND):
        return ORBIS_HTTP2_ERROR_AFTER_SEND;
    case static_cast<u32>(ORBIS_HTTP_ERROR_TIMEOUT):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ETIMEDOUT):
        return ORBIS_HTTP2_ERROR_TIMEOUT;
    case static_cast<u32>(ORBIS_HTTP_ERROR_INVALID_VERSION):
        return ORBIS_HTTP2_ERROR_INVALID_VERSION;
    case static_cast<u32>(ORBIS_HTTP_ERROR_UNKNOWN_METHOD):
        return ORBIS_HTTP2_ERROR_UNKNOWN_METHOD;
    case static_cast<u32>(ORBIS_HTTP_ERROR_READ_BY_HEAD_METHOD):
        return ORBIS_HTTP2_ERROR_READ_BY_HEAD_METHOD;
    case static_cast<u32>(ORBIS_HTTP_ERROR_NOT_IN_COM):
        return ORBIS_HTTP2_ERROR_NOT_IN_COM;
    case static_cast<u32>(ORBIS_HTTP_ERROR_NO_CONTENT_LENGTH):
        return ORBIS_HTTP2_ERROR_NO_CONTENT_LENGTH;
    case static_cast<u32>(ORBIS_HTTP_ERROR_CHUNK_ENC):
        return ORBIS_HTTP2_ERROR_CHUNK_ENC;
    case static_cast<u32>(ORBIS_HTTP_ERROR_TOO_LARGE_RESPONSE_HEADER):
        return ORBIS_HTTP2_ERROR_TOO_LARGE_RESPONSE_HEADER;
    case static_cast<u32>(ORBIS_HTTP_ERROR_SSL):
    case static_cast<u32>(ORBIS_HTTPS_ERROR_CERT):
    case static_cast<u32>(ORBIS_HTTPS_ERROR_HANDSHAKE):
    case static_cast<u32>(ORBIS_HTTPS_ERROR_IO):
        return ORBIS_HTTP2_ERROR_SSL;
    case static_cast<u32>(ORBIS_HTTP_ERROR_ABORTED):
        return ORBIS_HTTP2_ERROR_ABORTED;
    case static_cast<u32>(ORBIS_HTTP_ERROR_EAGAIN):
        return ORBIS_HTTP2_ERROR_EAGAIN;
    case static_cast<u32>(ORBIS_HTTP_ERROR_PROXY):
    case static_cast<u32>(ORBIS_HTTPS_ERROR_PROXY):
        return ORBIS_HTTP2_ERROR_PROXY;
    case static_cast<u32>(ORBIS_HTTP_ERROR_BROKEN):
        return ORBIS_HTTP2_ERROR_BROKEN;
    case static_cast<u32>(ORBIS_HTTP_ERROR_INVALID_ID):
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    case static_cast<u32>(ORBIS_HTTP_ERROR_OUT_OF_SIZE):
        return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
    case static_cast<u32>(ORBIS_HTTP_ERROR_INVALID_VALUE):
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ENODNS):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ENOHOST):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ESERVERREFUSED):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ESERVERFAILURE):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ENORECORD):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_EPACKET):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ENOSUPPORT):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_EFORMAT):
    case static_cast<u32>(ORBIS_HTTP_ERROR_RESOLVER_ENOTIMPLEMENTED):
        return ORBIS_HTTP2_ERROR_NETWORK;
    default:
        return err;
    }
}

static std::optional<ParsedUrl> ParseUrlParts(std::string_view url) {
    const auto scheme_sep = url.find("://");
    if (scheme_sep == std::string_view::npos || scheme_sep == 0) {
        return std::nullopt;
    }
    ParsedUrl out;
    out.scheme = Http2CookieBox::Lower(url.substr(0, scheme_sep));
    if (out.scheme == "http" || out.scheme == "ws") {
        out.port = 80;
    } else if (out.scheme == "https" || out.scheme == "wss") {
        out.port = 443;
    } else {
        return std::nullopt;
    }

    const std::string_view rest = url.substr(scheme_sep + 3);
    const auto path_pos = rest.find_first_of("/?#");
    const std::string_view authority =
        (path_pos == std::string_view::npos) ? rest : rest.substr(0, path_pos);
    out.path = (path_pos == std::string_view::npos) ? "/" : std::string(rest.substr(path_pos));
    if (!out.path.empty() && out.path.front() != '/') {
        out.path = "/";
    } else if (const auto q = out.path.find('?'); q != std::string::npos) {
        out.path.resize(q);
    } else if (const auto f = out.path.find('#'); f != std::string::npos) {
        out.path.resize(f);
    }
    if (out.path.empty()) {
        out.path = "/";
    }

    std::string_view hostport = authority;
    if (const auto at_pos = authority.rfind('@'); at_pos != std::string_view::npos) {
        const std::string_view userinfo = authority.substr(0, at_pos);
        hostport = authority.substr(at_pos + 1);
        if (const auto colon_pos = userinfo.find(':'); colon_pos != std::string_view::npos) {
            out.user = std::string(userinfo.substr(0, colon_pos));
            out.pass = std::string(userinfo.substr(colon_pos + 1));
        } else {
            out.user = std::string(userinfo);
        }
    }
    if (hostport.empty()) {
        return std::nullopt;
    }

    if (hostport.front() == '[') {
        const auto close_bracket = hostport.find(']');
        if (close_bracket == std::string_view::npos) {
            return std::nullopt;
        }
        out.host = Http2CookieBox::Lower(hostport.substr(1, close_bracket - 1));
        if (close_bracket + 1 < hostport.size() && hostport[close_bracket + 1] == ':') {
            u32 parsed_port = 0;
            for (char c : hostport.substr(close_bracket + 2)) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    return std::nullopt;
                }
                parsed_port = parsed_port * 10 + static_cast<u32>(c - '0');
                if (parsed_port > 65535) {
                    return std::nullopt;
                }
            }
            if (parsed_port == 0) {
                return std::nullopt;
            }
            out.port = static_cast<u16>(parsed_port);
        }
    } else if (const auto colon_pos = hostport.rfind(':'); colon_pos != std::string_view::npos) {
        out.host = Http2CookieBox::Lower(hostport.substr(0, colon_pos));
        u32 parsed_port = 0;
        for (char c : hostport.substr(colon_pos + 1)) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                return std::nullopt;
            }
            parsed_port = parsed_port * 10 + static_cast<u32>(c - '0');
            if (parsed_port > 65535) {
                return std::nullopt;
            }
        }
        if (parsed_port == 0) {
            return std::nullopt;
        }
        out.port = static_cast<u16>(parsed_port);
    } else {
        out.host = Http2CookieBox::Lower(hostport);
    }
    if (out.host.empty()) {
        return std::nullopt;
    }
    return out;
}

s32 Http2CookieBox::ParseSetCookie(std::string_view cookie_str, const ParsedUrl& url,
                                   Http2CookieEntry& out_entry) {
    out_entry = {};
    const auto slash = url.path.rfind('/');
    out_entry.path = (slash == std::string_view::npos || slash == 0)
                         ? "/"
                         : std::string(url.path.substr(0, slash + 1));
    out_entry.domain = url.host;

    auto parse_expires = [](std::string_view text) -> u64 {
        std::string_view s = Http2CookieBox::Trim(text);
        if (const auto comma = s.find(','); comma != std::string_view::npos) {
            s = Http2CookieBox::Trim(s.substr(comma + 1));
        }
        auto next_tok = [&s]() -> std::string_view {
            s = Http2CookieBox::Trim(s);
            const size_t sep = s.find_first_of(" \t-:");
            if (sep == std::string_view::npos) {
                auto tok = s;
                s = {};
                return tok;
            }
            auto tok = s.substr(0, sep);
            s.remove_prefix(sep + 1);
            return tok;
        };
        auto parse_uint = [](std::string_view tok, u32& out) -> bool {
            if (tok.empty()) {
                return false;
            }
            u32 v = 0;
            for (char c : tok) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    return false;
                }
                v = v * 10 + static_cast<u32>(c - '0');
            }
            out = v;
            return true;
        };
        u32 day = 0;
        u32 year = 0;
        u32 hour = 0;
        u32 minute = 0;
        u32 second = 0;
        if (!parse_uint(next_tok(), day)) {
            return 0;
        }
        const std::string_view mon_sv = next_tok();
        static constexpr std::array<std::string_view, 12> kMonths = {
            "jan", "feb", "mar", "apr", "may", "jun", "jul", "aug", "sep", "oct", "nov", "dec",
        };
        u32 month = 0;
        for (u32 i = 0; i < 12; ++i) {
            if (EqualsInsensitive(mon_sv, kMonths[i])) {
                month = i + 1;
                break;
            }
        }
        if (month == 0 || !parse_uint(next_tok(), year)) {
            return 0;
        }
        if (year < 70) {
            year += 2000;
        } else if (year < 100) {
            year += 1900;
        }
        if (!parse_uint(next_tok(), hour) || !parse_uint(next_tok(), minute) ||
            !parse_uint(next_tok(), second)) {
            return 0;
        }
        if (year < 1970 || day == 0 || day > 31 || hour > 23 || minute > 59 || second > 60) {
            return 0;
        }
        const s64 y = static_cast<s64>(year) - (month <= 2 ? 1 : 0);
        const s64 era = (y >= 0 ? y : y - 399) / 400;
        const u32 yoe = static_cast<u32>(y - era * 400);
        const u32 doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
        const u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
        const u64 days = static_cast<u64>(era * 146097 + static_cast<s64>(doe) - 719468);
        return (days * 86400ull + hour * 3600ull + minute * 60ull + second) * 1000000ull;
    };

    bool first_pair = true;
    bool has_max_age = false;
    bool explicit_domain = false;
    size_t pos = 0;

    while (pos <= cookie_str.size()) {
        const size_t next = cookie_str.find(';', pos);
        const std::string_view part = Http2CookieBox::Trim(
            next == std::string_view::npos ? cookie_str.substr(pos)
                                           : cookie_str.substr(pos, next - pos));
        pos = (next == std::string_view::npos) ? cookie_str.size() + 1 : next + 1;
        if (part.empty()) {
            continue;
        }

        const size_t eq = part.find('=');
        const std::string_view key =
            Http2CookieBox::Trim(eq == std::string_view::npos ? part : part.substr(0, eq));
        const std::string_view val = Http2CookieBox::Trim(
            eq == std::string_view::npos ? std::string_view{} : part.substr(eq + 1));

        if (first_pair && EqualsInsensitive(key, "secure") && eq == std::string_view::npos) {
            out_entry.secure = true;
            continue;
        }
        if (first_pair) {
            first_pair = false;
            if (eq == std::string_view::npos || key.empty()) {
                return ORBIS_HTTP2_ERROR_INVALID_VALUE;
            }
            out_entry.name = std::string(key);
            out_entry.value = std::string(val);
            continue;
        }

        if (EqualsInsensitive(key, "Max-Age")) {
            has_max_age = true;
            s64 seconds = 0;
            bool neg = false;
            std::string_view digits = val;
            if (!digits.empty() && digits.front() == '-') {
                neg = true;
                digits.remove_prefix(1);
            }
            for (char c : digits) {
                if (!std::isdigit(static_cast<unsigned char>(c))) {
                    break;
                }
                seconds = seconds * 10 + (c - '0');
            }
            const u64 now_us = Http2CookieBox::NowMicros();
            out_entry.expires_us =
                (neg || seconds <= 0) ? 1 : (now_us + static_cast<u64>(seconds) * 1000000ull);
        } else if (EqualsInsensitive(key, "Expires")) {
            if (!has_max_age && !val.empty()) {
                if (const u64 parsed = parse_expires(val); parsed != 0) {
                    out_entry.expires_us = parsed;
                }
            }
        } else if (EqualsInsensitive(key, "Domain")) {
            if (!val.empty()) {
                explicit_domain = true;
                out_entry.domain = Http2CookieBox::Lower(val);
            }
        } else if (EqualsInsensitive(key, "Path")) {
            if (!val.empty()) {
                out_entry.path = std::string(val);
            }
        } else if (EqualsInsensitive(key, "Secure")) {
            if (val.empty()) {
                out_entry.secure = true;
            }
        } else if (EqualsInsensitive(key, "HttpOnly")) {
            out_entry.http_only = true;
        }
    }

    if (out_entry.name.empty()) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }

    if (explicit_domain) {
        if (out_entry.domain.front() != '.' && !Http2CookieBox::IsIpLiteral(out_entry.domain)) {
            out_entry.domain.insert(out_entry.domain.begin(), '.');
        }
        if (!Http2CookieBox::DomainMatches(out_entry.domain, url.host)) {
            return ORBIS_HTTP2_ERROR_INVALID_DOMAIN;
        }
    }
    return ORBIS_OK;
}

Http2CookieBox* Http2CookieBox::ResolveLocked(s32 id) {
    if (auto it = g_cookie_boxes.find(id); it != g_cookie_boxes.end()) {
        return &it->second;
    }
    if (auto map_it = g_tmpl_or_req_to_cookie_box.find(id);
        map_it != g_tmpl_or_req_to_cookie_box.end() && map_it->second != 0) {
        if (auto box_it = g_cookie_boxes.find(map_it->second); box_it != g_cookie_boxes.end()) {
            return &box_it->second;
        }
    }
    return nullptr;
}

void Http2RequestInfo::PostAsyncEvent(u32 event_type, s32 target_req_id, s32 result,
                                      bool has_user_event, const OrbisHttp2UserEvent& user_event) {
    OrbisHttp2AsyncEvent evt{};
    evt.event_type = event_type;
    evt.req_id = target_req_id;
    evt.result = result;
    {
        std::lock_guard<std::mutex> lk(event_mutex);
        if (active_async_workers > 0) {
            active_async_workers--;
        }
        event_queue.push_back(evt);
        event_cv.notify_one();
    }
    if (has_user_event && user_event.equeue != 0) {
        const s32 trig_res = Libraries::Kernel::sceKernelTriggerUserEvent(
            user_event.equeue, user_event.id, user_event.udata);
        if (trig_res < 0) {
            LOG_WARNING(Lib_Http2, "sceKernelTriggerUserEvent failed: {:#x}", trig_res);
        }
    }
}

void Http2RequestInfo::FinalizeResponseMetadata(s32 target_req_id) {
    std::string trailers;
    std::vector<std::pair<std::string, std::string>> set_cookies;
    bool was_gzip = false;
    bool inflate_gzip = true;
    if (!Libraries::Http::GetRequestResponseData(target_req_id, trailers, set_cookies, was_gzip,
                                                 inflate_gzip)) {
        return;
    }

    OrbisHttp2CookieRecvCallback recv_cb = nullptr;
    void* recv_arg = nullptr;
    s32 cookie_box_id = 0;
    std::string req_domain_override;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        response_ready = true;
        trailers_blob = std::move(trailers);
        response_was_gzip = was_gzip;
        response_inflate_gzip = inflate_gzip;
        recv_cb = cookie_recv_cb;
        recv_arg = cookie_recv_user_arg;
        req_domain_override = domain_override;
        if (auto it = g_tmpl_or_req_to_cookie_box.find(target_req_id);
            it != g_tmpl_or_req_to_cookie_box.end()) {
            cookie_box_id = it->second;
        }
    }

    if (cookie_box_id == 0 || set_cookies.empty()) {
        return;
    }

    for (const auto& [hop_url_raw, raw_cookie] : set_cookies) {
        std::string effective_url = hop_url_raw;
        if (!req_domain_override.empty()) {
            if (const auto parsed = ParseUrlParts(effective_url)) {
                effective_url = fmt::format("{}://{}:{}{}", parsed->scheme, req_domain_override,
                                            parsed->port, parsed->path);
            }
        }
        if (recv_cb) {
            const s32 cb_res = recv_cb(target_req_id, effective_url.c_str(), raw_cookie.c_str(),
                                       raw_cookie.size(), recv_arg);
            if (cb_res != 0) {
                continue;
            }
        }
        const auto parsed_url = ParseUrlParts(effective_url);
        if (!parsed_url) {
            continue;
        }
        Http2CookieEntry entry;
        if (Http2CookieBox::ParseSetCookie(raw_cookie, *parsed_url, entry) >= 0) {
            std::lock_guard<std::mutex> lock(g_http2_mutex);
            if (auto* box = Http2CookieBox::ResolveLocked(cookie_box_id)) {
                box->Insert(std::move(entry));
            }
        }
    }
}

u32 Http2WebSocketState::ToTimeoutMs(u32 us, u32 default_ms) {
    return us == 0 ? default_ms : std::max<u32>(1u, (us + 999u) / 1000u);
}

int Http2WebSocketState::WaitSocketIo(SocketHandle s, bool want_write, u32 timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD pfd{};
    pfd.fd = s;
    pfd.events = want_write ? POLLOUT : POLLIN;
    return ::WSAPoll(&pfd, 1, static_cast<int>(timeout_ms));
#else
    struct pollfd pfd{};
    pfd.fd = s;
    pfd.events = want_write ? POLLOUT : POLLIN;
    return ::poll(&pfd, 1, static_cast<int>(timeout_ms));
#endif
}

void Http2WebSocketState::CloseSocketHandle(SocketHandle& s) {
#ifdef _WIN32
    if (s != INVALID_SOCKET) {
        ::closesocket(s);
        s = INVALID_SOCKET;
    }
#else
    if (s >= 0) {
        ::close(s);
        s = -1;
    }
#endif
}

s32 Http2WebSocketState::OpenTransportSocket(s32 target_req_id, const std::string& host, u16 port,
                                             bool use_tls, bool advertise_h2_alpn,
                                             const Libraries::Http::HttpTlsConfig& tls,
                                             SocketHandle& out_sock, void*& out_ssl_ctx,
                                             void*& out_ssl, std::vector<u8>& out_peer_cert_der,
                                             bool& out_negotiated_h2) {
    using SocketHandle = Http2WebSocketState::SocketHandle;
    constexpr SocketHandle kInvalidSock = Http2WebSocketState::kInvalidSock;
    out_sock = kInvalidSock;
    out_ssl_ctx = nullptr;
    out_ssl = nullptr;
    out_peer_cert_der.clear();
    out_negotiated_h2 = false;

    const u32 connect_timeout_ms = ToTimeoutMs(tls.connect_timeout_us, 30000u);
    const u32 send_timeout_ms = ToTimeoutMs(tls.send_timeout_us, 120000u);
    const u32 recv_timeout_ms = ToTimeoutMs(tls.recv_timeout_us, 120000u);
    const bool use_proxy = (!tls.proxy_host.empty() && tls.proxy_port > 0);
    const std::string& dst_host = use_proxy ? tls.proxy_host : host;
    const u16 dst_port = use_proxy ? tls.proxy_port : port;

    auto connect_once = [&]() -> SocketHandle {
        struct addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        struct addrinfo* res = nullptr;
        const std::string port_str = std::to_string(dst_port);
        const int retries = std::max(0, tls.resolve_retry);
        int gai = EAI_AGAIN;
        for (int attempt = 0; attempt <= retries; ++attempt) {
            gai = ::getaddrinfo(dst_host.c_str(), port_str.c_str(), &hints, &res);
            if (gai == 0) {
                break;
            }
        }
        if (gai != 0 || !res) {
            return kInvalidSock;
        }
        SocketHandle sock = kInvalidSock;
        for (struct addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
            SocketHandle s = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
            if (s == kInvalidSock) {
                continue;
            }
#ifdef _WIN32
            u_long nb = 1;
            ::ioctlsocket(s, FIONBIO, &nb);
            const int rc = ::connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
            const bool in_prog = (rc == SOCKET_ERROR && ::WSAGetLastError() == WSAEWOULDBLOCK);
#else
            const int flags = ::fcntl(s, F_GETFL, 0);
            if (flags >= 0) {
                ::fcntl(s, F_SETFL, flags | O_NONBLOCK);
            }
            const int rc = ::connect(s, rp->ai_addr, rp->ai_addrlen);
            const bool in_prog = (rc < 0 && errno == EINPROGRESS);
#endif
            if (rc == 0) {
                sock = s;
                break;
            }
            if (in_prog && WaitSocketIo(s, true, connect_timeout_ms) > 0) {
                int so_err = 0;
                socklen_t len = sizeof(so_err);
                if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &len) ==
                        0 &&
                    so_err == 0) {
                    sock = s;
                    break;
                }
            }
            CloseSocketHandle(s);
        }
        ::freeaddrinfo(res);
        return sock;
    };

    SocketHandle sock = connect_once();
    if (sock == kInvalidSock) {
        Libraries::Http::StoreExternalHttpResponse(target_req_id, 0, {}, {}, {}, "",
                                                   ORBIS_HTTP_ERROR_RESOLVER_ENOHOST, 0, 0);
        return use_proxy ? ORBIS_HTTP2_ERROR_PROXY : ORBIS_HTTP2_ERROR_NETWORK;
    }

    if (use_proxy) {
        std::string extra_proxy_auth;
        if (!tls.proxy_username.empty() || !tls.proxy_password.empty()) {
            extra_proxy_auth =
                "Proxy-Authorization: Basic " +
                Libraries::Http::Base64Encode(tls.proxy_username + ":" + tls.proxy_password) +
                "\r\n";
        }
        bool tunnel_ok = false;
        for (int auth_try = 0; auth_try < 2; ++auth_try) {
            if (sock == kInvalidSock) {
                sock = connect_once();
                if (sock == kInvalidSock) {
                    Libraries::Http::StoreExternalHttpResponse(target_req_id, 0, {}, {}, {}, "",
                                                               ORBIS_HTTP_ERROR_PROXY, 0, 0);
                    return ORBIS_HTTP2_ERROR_PROXY;
                }
            }
            const std::string authority = fmt::format("{}:{}", host, port);
            const std::string connect_req = fmt::format("CONNECT {} HTTP/1.1\r\nHost: {}\r\n{}\r\n",
                                                        authority, authority, extra_proxy_auth);
            size_t sent = 0;
            bool proxy_ok = true;
            while (sent < connect_req.size()) {
                const auto w = ::send(sock, connect_req.data() + sent,
                                      static_cast<int>(connect_req.size() - sent), 0);
                if (w > 0) {
                    sent += static_cast<size_t>(w);
                } else if (WaitSocketIo(sock, true, send_timeout_ms) <= 0) {
                    proxy_ok = false;
                    break;
                }
            }
            std::string proxy_resp;
            while (proxy_ok && proxy_resp.find("\r\n\r\n") == std::string::npos &&
                   proxy_resp.size() < 8192) {
                char tmp[512];
                if (WaitSocketIo(sock, false, recv_timeout_ms) <= 0) {
                    proxy_ok = false;
                    break;
                }
                const auto r = ::recv(sock, tmp, sizeof(tmp), 0);
                if (r <= 0) {
                    proxy_ok = false;
                    break;
                }
                proxy_resp.append(tmp, static_cast<size_t>(r));
            }
            if (proxy_ok && proxy_resp.starts_with("HTTP/1.") &&
                proxy_resp.find(" 200") != std::string::npos) {
                tunnel_ok = true;
                break;
            }
            if (proxy_ok && auth_try == 0 && proxy_resp.starts_with("HTTP/1.") &&
                proxy_resp.find(" 407") != std::string::npos) {
                std::string challenge;
                size_t pos = 0;
                while (pos < proxy_resp.size()) {
                    const size_t eol = proxy_resp.find("\r\n", pos);
                    const std::string_view line =
                        eol == std::string::npos
                            ? std::string_view(proxy_resp).substr(pos)
                            : std::string_view(proxy_resp).substr(pos, eol - pos);
                    if (const size_t colon = line.find(':'); colon != std::string_view::npos) {
                        if (EqualsInsensitive(Http2CookieBox::Trim(line.substr(0, colon)),
                                              "Proxy-Authenticate")) {
                            challenge = std::string(Http2CookieBox::Trim(line.substr(colon + 1)));
                            break;
                        }
                    }
                    if (eol == std::string::npos) {
                        break;
                    }
                    pos = eol + 2;
                }
                std::string hdr_name;
                std::string hdr_val;
                if (Libraries::Http::BuildHttpAuthHeader(target_req_id, tls, true, challenge,
                                                         "CONNECT", authority, hdr_name, hdr_val)) {
                    extra_proxy_auth = hdr_name + ": " + hdr_val + "\r\n";
                    Http2WebSocketState::CloseSocketHandle(sock);
                    continue;
                }
            }
            break;
        }
        if (!tunnel_ok) {
            CloseSocketHandle(sock);
            Libraries::Http::StoreExternalHttpResponse(target_req_id, 0, {}, {}, {}, "",
                                                       ORBIS_HTTP_ERROR_PROXY, 0, 0);
            return ORBIS_HTTP2_ERROR_PROXY;
        }
    }

    if (!use_tls) {
        out_sock = sock;
        return ORBIS_OK;
    }

#ifndef CPPHTTPLIB_OPENSSL_SUPPORT
    CloseSocketHandle(sock);
    return ORBIS_HTTP2_ERROR_SSL;
#else
    SSL_CTX* raw_ctx = SSL_CTX_new(TLS_client_method());
    if (!raw_ctx) {
        CloseSocketHandle(sock);
        return ORBIS_HTTP2_ERROR_SSL;
    }
    const bool config_disabled_verify = EmulatorSettings.IsForcedHttpsDisabled();
    const bool game_disabled_verify =
        (tls.ssl_flags & Libraries::Http::ORBIS_HTTPS_FLAG_SERVER_VERIFY) == 0;
    const bool verify_server =
        !config_disabled_verify && !game_disabled_verify && !tls.ctx_loaded_certs;
    if (verify_server || tls.ssl_cb) {
        SSL_CTX_set_default_verify_paths(raw_ctx);
    }
    Libraries::Http::ConfigureLibreSslContext(raw_ctx, tls);
    if (advertise_h2_alpn) {
        static constexpr unsigned char kAlpn[] = {
            2, 'h', '2', 8, 'h', 't', 't', 'p', '/', '1', '.', '1',
        };
        SSL_CTX_set_alpn_protos(raw_ctx, kAlpn, sizeof(kAlpn));
    }
    SSL_CTX_set_verify(raw_ctx, (verify_server || tls.ssl_cb) ? SSL_VERIFY_PEER : SSL_VERIFY_NONE,
                       nullptr);

    SSL* raw_ssl = SSL_new(raw_ctx);
    if (!raw_ssl) {
        SSL_CTX_free(raw_ctx);
        CloseSocketHandle(sock);
        return ORBIS_HTTP2_ERROR_SSL;
    }
    const std::string& tls_host = tls.server_name.empty() ? host : tls.server_name;
    if ((tls.ssl_flags & Libraries::Http::ORBIS_HTTPS_FLAG_SNI) != 0 &&
        !Http2CookieBox::IsIpLiteral(tls_host)) {
        SSL_set_tlsext_host_name(raw_ssl, tls_host.c_str());
    }
    if (verify_server) {
        if (Http2CookieBox::IsIpLiteral(tls_host)) {
            X509_VERIFY_PARAM_set1_ip_asc(SSL_get0_param(raw_ssl), tls_host.c_str());
        } else {
            X509_VERIFY_PARAM_set1_host(SSL_get0_param(raw_ssl), tls_host.c_str(), tls_host.size());
        }
    }
    SSL_set_fd(raw_ssl, static_cast<int>(sock));

    int hs_rc = 0;
    while ((hs_rc = SSL_connect(raw_ssl)) != 1) {
        const int err = SSL_get_error(raw_ssl, hs_rc);
        if (err == SSL_ERROR_WANT_READ) {
            if (WaitSocketIo(sock, false, connect_timeout_ms) <= 0) {
                break;
            }
        } else if (err == SSL_ERROR_WANT_WRITE) {
            if (WaitSocketIo(sock, true, connect_timeout_ms) <= 0) {
                break;
            }
        } else {
            break;
        }
    }

    auto cleanup_tls = [&]() {
        SSL_shutdown(raw_ssl);
        SSL_free(raw_ssl);
        SSL_CTX_free(raw_ctx);
        CloseSocketHandle(sock);
    };

    if (hs_rc != 1) {
        const long x509_err = SSL_get_verify_result(raw_ssl);
        const u32 verify_mask = Libraries::Http::LibreSslVerifyErrorMask(x509_err);
        cleanup_tls();
        Libraries::Http::StoreExternalHttpResponse(target_req_id, 0, {}, {}, {}, "",
                                                   ORBIS_HTTP_ERROR_SSL,
                                                   ORBIS_HTTPS_ERROR_HANDSHAKE, verify_mask);
        return ORBIS_HTTP2_ERROR_SSL;
    }

    const long x509_err = SSL_get_verify_result(raw_ssl);
    const u32 verify_mask = verify_server ? Libraries::Http::LibreSslVerifyErrorMask(x509_err) : 0;
    if (tls.ssl_cb) {
        std::vector<void*> cert_ptrs;
        if (STACK_OF(X509)* chain = SSL_get_peer_cert_chain(raw_ssl)) {
            for (int i = 0; i < sk_X509_num(chain); ++i) {
                cert_ptrs.push_back(sk_X509_value(chain, i));
            }
        }
        const int cb_res = tls.ssl_cb(tls.libssl_ctx_id, verify_mask,
                                      cert_ptrs.empty() ? nullptr : cert_ptrs.data(),
                                      static_cast<int>(cert_ptrs.size()), tls.ssl_user_arg);
        if (cb_res < 0) {
            cleanup_tls();
            Libraries::Http::StoreExternalHttpResponse(
                target_req_id, 0, {}, {}, {}, "", ORBIS_HTTP_ERROR_SSL, ORBIS_HTTPS_ERROR_CERT,
                verify_mask != 0 ? verify_mask : ORBIS_HTTPS_ERROR_SSL_INTERNAL);
            return ORBIS_HTTP2_ERROR_SSL;
        }
    } else if (verify_server && x509_err != X509_V_OK) {
        cleanup_tls();
        Libraries::Http::StoreExternalHttpResponse(target_req_id, 0, {}, {}, {}, "",
                                                   ORBIS_HTTP_ERROR_SSL, ORBIS_HTTPS_ERROR_CERT,
                                                   verify_mask);
        return ORBIS_HTTP2_ERROR_SSL;
    }

    if (X509* peer_cert = SSL_get_peer_certificate(raw_ssl)) {
        const int der_len = i2d_X509(peer_cert, nullptr);
        if (der_len > 0) {
            out_peer_cert_der.resize(static_cast<size_t>(der_len));
            unsigned char* p = out_peer_cert_der.data();
            if (i2d_X509(peer_cert, &p) != der_len) {
                out_peer_cert_der.clear();
            }
        }
        X509_free(peer_cert);
    }

    if (advertise_h2_alpn) {
        const unsigned char* alpn = nullptr;
        unsigned int alpn_len = 0;
        SSL_get0_alpn_selected(raw_ssl, &alpn, &alpn_len);
        out_negotiated_h2 = (alpn != nullptr && alpn_len == 2 && alpn[0] == 'h' && alpn[1] == '2');
    }

    out_sock = sock;
    out_ssl_ctx = raw_ctx;
    out_ssl = raw_ssl;
    return ORBIS_OK;
#endif
}

void Http2WebSocketState::WakeShutdown() {
    ping_cv.notify_all();
    close_cv.notify_all();
    if (!recv_loop_active.load()) {
        ShutdownTransport();
        return;
    }
    if (sock != kInvalidSock) {
#ifdef _WIN32
        ::shutdown(sock, SD_BOTH);
#else
        ::shutdown(sock, SHUT_RDWR);
#endif
    }
}

void Http2WebSocketState::ShutdownTransport() {
    std::lock_guard<std::mutex> wlk(write_mutex);
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    if (ssl) {
        SSL_shutdown(static_cast<SSL*>(ssl));
        SSL_free(static_cast<SSL*>(ssl));
        ssl = nullptr;
    }
    if (ssl_ctx) {
        SSL_CTX_free(static_cast<SSL_CTX*>(ssl_ctx));
        ssl_ctx = nullptr;
    }
#endif
    CloseSocketHandle(sock);
}

bool Http2WebSocketState::SendAll(const u8* data, size_t len) {
    const u32 timeout_ms = ToTimeoutMs(send_timeout_us, 30000u);
    size_t sent = 0;
    while (sent < len) {
        if (ssl) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            auto* raw_ssl = static_cast<SSL*>(ssl);
            const int w = SSL_write(raw_ssl, data + sent, static_cast<int>(len - sent));
            if (w > 0) {
                sent += static_cast<size_t>(w);
                continue;
            }
            const int err = SSL_get_error(raw_ssl, w);
            if (err == SSL_ERROR_WANT_WRITE || err == SSL_ERROR_WANT_READ) {
                if (WaitSocketIo(sock, err == SSL_ERROR_WANT_WRITE, timeout_ms) > 0) {
                    continue;
                }
            }
            return false;
#else
            return false;
#endif
        } else {
            const auto w = ::send(sock, reinterpret_cast<const char*>(data + sent),
                                  static_cast<int>(len - sent), 0);
            if (w > 0) {
                sent += static_cast<size_t>(w);
                continue;
            }
            if (WaitSocketIo(sock, true, timeout_ms) > 0) {
                continue;
            }
            return false;
        }
    }
    return true;
}

s32 Http2WebSocketState::RecvSome(u8* buf, size_t len, u32 timeout_ms) {
    while (!closed) {
        if (ssl) {
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
            auto* raw_ssl = static_cast<SSL*>(ssl);
            const int r = SSL_read(raw_ssl, buf, static_cast<int>(len));
            if (r > 0) {
                return r;
            }
            if (r == 0) {
                return 0;
            }
            const int err = SSL_get_error(raw_ssl, r);
            if (err == SSL_ERROR_WANT_READ || err == SSL_ERROR_WANT_WRITE) {
                if (WaitSocketIo(sock, err == SSL_ERROR_WANT_WRITE, timeout_ms) > 0) {
                    continue;
                }
            }
            return -1;
#else
            return -1;
#endif
        } else {
            if (WaitSocketIo(sock, false, timeout_ms) <= 0) {
                return -1;
            }
            const auto r = ::recv(sock, reinterpret_cast<char*>(buf), static_cast<int>(len), 0);
            return static_cast<s32>(r);
        }
    }
    return 0;
}

bool Http2WebSocketState::SendWsFrame(u8 opcode, const u8* payload, size_t len) {
    std::lock_guard<std::mutex> wlk(write_mutex);
    if (sock == kInvalidSock) {
        return false;
    }
    std::vector<u8> frame;
    frame.reserve(14 + len);
    frame.push_back(static_cast<u8>(0x80u | (opcode & 0x0fu)));
    if (len < 126) {
        frame.push_back(static_cast<u8>(0x80u | len));
    } else if (len <= 0xffff) {
        frame.push_back(0x80u | 126u);
        frame.push_back(static_cast<u8>((len >> 8) & 0xffu));
        frame.push_back(static_cast<u8>(len & 0xffu));
    } else {
        frame.push_back(0x80u | 127u);
        for (int shift = 56; shift >= 0; shift -= 8) {
            frame.push_back(static_cast<u8>((len >> shift) & 0xffu));
        }
    }
    std::array<u8, 4> mask{};
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    RAND_bytes(mask.data(), static_cast<int>(mask.size()));
#else
    static std::mt19937 rng{std::random_device{}()};
    const u32 r = rng();
    std::memcpy(mask.data(), &r, 4);
#endif
    frame.insert(frame.end(), mask.begin(), mask.end());
    const size_t start = frame.size();
    frame.resize(start + len);
    for (size_t i = 0; i < len; ++i) {
        frame[start + i] = payload[i] ^ mask[i & 3];
    }
    return SendAll(frame.data(), frame.size());
}

void Http2WebSocketState::StartHeartbeat(s32 target_req_id) {
    if (ping_interval_us == 0) {
        return;
    }
    ping_thread = std::thread([this, target_req_id]() {
        const u32 max_missed =
            std::max<u32>(1u, (ping_timeout_us + ping_interval_us - 1) / ping_interval_us);
        std::unique_lock<std::mutex> lk(ping_mutex);
        while (!closed) {
            ping_cv.wait_for(lk, std::chrono::microseconds(ping_interval_us),
                             [this]() { return closed; });
            if (closed) {
                break;
            }
            if (unacked_pings.load() >= max_missed) {
                closed = true;
                lk.unlock();
                if (error_cb) {
                    error_cb(target_req_id, ORBIS_HTTP2_ERROR_TIMED_OUT, user_arg);
                }
                WakeShutdown();
                return;
            }
            lk.unlock();
            if (!SendWsFrame(0x9u, nullptr, 0)) {
                return;
            }
            unacked_pings.fetch_add(1);
            lk.lock();
        }
    });
}

s32 Http2RequestInfo::ConnectWebSocket(s32 target_req_id) {
    Libraries::Http::HttpTlsConfig tls;
    std::vector<std::pair<std::string, std::string>> tmpl_headers;
    std::string user_agent;
    Libraries::Http::GetTemplateOrRequestTlsSettings(tmpl_id, tls, tmpl_headers, user_agent);

    std::string ws_url;
    std::vector<std::pair<std::string, std::string>> hdrs = std::move(tmpl_headers);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        ws_url = url;
        hdrs.insert(hdrs.end(), headers.begin(), headers.end());
        if (!domain_override.empty()) {
            tls.server_name = domain_override;
            if (std::none_of(hdrs.begin(), hdrs.end(),
                             [](const auto& kv) { return EqualsInsensitive(kv.first, "Host"); })) {
                hdrs.emplace_back("Host", domain_override);
            }
        }
        if (!user_agent.empty() && std::none_of(hdrs.begin(), hdrs.end(), [](const auto& kv) {
                return EqualsInsensitive(kv.first, "User-Agent");
            })) {
            hdrs.emplace_back("User-Agent", user_agent);
        }
        if (connect_timeout_us) {
            tls.connect_timeout_us = *connect_timeout_us;
        }
        if (send_timeout_us) {
            tls.send_timeout_us = *send_timeout_us;
        }
        if (recv_timeout_us) {
            tls.recv_timeout_us = *recv_timeout_us;
        }
        if (ssl_flags) {
            tls.ssl_flags = *ssl_flags;
        }
        if (!proxy_host.empty() && proxy_port > 0) {
            tls.proxy_host = proxy_host;
            tls.proxy_port = proxy_port;
            tls.proxy_username = proxy_user;
            tls.proxy_password = proxy_pass;
        }
        if (aborted) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
    }

    const auto parsed = ParseUrlParts(ws_url);
    if (!parsed || (parsed->scheme != "ws" && parsed->scheme != "wss")) {
        return ORBIS_HTTP2_ERROR_UNKNOWN_SCHEME;
    }
    const bool use_tls = (parsed->scheme == "wss");

    Http2WebSocketState::SocketHandle sock = Http2WebSocketState::kInvalidSock;
    void* ssl_ctx = nullptr;
    void* ssl = nullptr;
    std::vector<u8> peer_cert_der;
    bool dummy_h2 = false;
    const s32 open_rc = Http2WebSocketState::OpenTransportSocket(
        target_req_id, parsed->host, parsed->port, use_tls, false, tls, sock, ssl_ctx, ssl,
        peer_cert_der, dummy_h2);
    if (open_rc < 0) {
        OrbisHttp2WebSocketErrorCallback err_cb = nullptr;
        void* user_arg = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_http2_mutex);
            if (ws) {
                ws->error_code = open_rc;
                err_cb = ws->error_cb;
                user_arg = ws->user_arg;
            }
        }
        if (err_cb) {
            err_cb(target_req_id, open_rc, user_arg);
        }
        return open_rc;
    }

    if (presend_cb) {
        OrbisHttp2PreSendCallbackData cb_data{};
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
        X509* peer_cert = nullptr;
        if (!peer_cert_der.empty()) {
            const unsigned char* p = peer_cert_der.data();
            peer_cert = d2i_X509(nullptr, &p, static_cast<long>(peer_cert_der.size()));
        }
        cb_data.cert = peer_cert;
        const s32 cb_res = presend_cb(target_req_id, tls.libssl_ctx_id, &cb_data, presend_user_arg);
        if (peer_cert) {
            X509_free(peer_cert);
        }
#else
        const s32 cb_res = presend_cb(target_req_id, tls.libssl_ctx_id, &cb_data, presend_user_arg);
#endif
        if (cb_res < 0) {
            ws->ssl_ctx = ssl_ctx;
            ws->ssl = ssl;
            ws->sock = sock;
            ws->ShutdownTransport();
            return cb_res;
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (!ws || aborted) {
            if (ws) {
                ws->ssl_ctx = ssl_ctx;
                ws->ssl = ssl;
                ws->sock = sock;
                ws->ShutdownTransport();
            } else {
                Http2WebSocketState::CloseSocketHandle(sock);
            }
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        ws->sock = sock;
        ws->ssl_ctx = ssl_ctx;
        ws->ssl = ssl;
        ws->send_timeout_us = tls.send_timeout_us;
        ws->recv_timeout_us = tls.recv_timeout_us;
    }

    std::array<u8, 16> nonce{};
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    RAND_bytes(nonce.data(), static_cast<int>(nonce.size()));
#else
    static std::mt19937 rng{std::random_device{}()};
    for (u8& b : nonce) {
        b = static_cast<u8>(rng() & 0xffu);
    }
#endif
    const std::string ws_key = Libraries::Http::Base64Encode(
        std::string_view(reinterpret_cast<const char*>(nonce.data()), nonce.size()));
    const bool default_port = (use_tls && parsed->port == 443) || (!use_tls && parsed->port == 80);
    std::string req_text = fmt::format("GET {} HTTP/1.1\r\n", parsed->path);
    if (std::none_of(hdrs.begin(), hdrs.end(),
                     [](const auto& kv) { return EqualsInsensitive(kv.first, "Host"); })) {
        req_text += fmt::format("Host: {}\r\n",
                                default_port ? parsed->host
                                             : fmt::format("{}:{}", parsed->host, parsed->port));
    }
    req_text += fmt::format("Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {}\r\n"
                            "Sec-WebSocket-Version: 13\r\n",
                            ws_key);
    for (const auto& [k, v] : hdrs) {
        if (!EqualsInsensitive(k, "Upgrade") && !EqualsInsensitive(k, "Connection") &&
            !EqualsInsensitive(k, "Sec-WebSocket-Key") &&
            !EqualsInsensitive(k, "Sec-WebSocket-Version")) {
            req_text += k + ": " + v + "\r\n";
        }
    }
    req_text += "\r\n";

    if (!ws->SendAll(reinterpret_cast<const u8*>(req_text.data()), req_text.size())) {
        ws->ShutdownTransport();
        return ORBIS_HTTP2_ERROR_NETWORK;
    }

    const u32 hs_timeout_ms = Http2WebSocketState::ToTimeoutMs(tls.recv_timeout_us, 60000u);
    std::string resp_buf;
    size_t hdr_end = std::string::npos;
    while (resp_buf.size() < 16384) {
        char ch_buf[1024];
        const s32 r = ws->RecvSome(reinterpret_cast<u8*>(ch_buf), sizeof(ch_buf), hs_timeout_ms);
        if (r <= 0) {
            break;
        }
        resp_buf.append(ch_buf, static_cast<size_t>(r));
        hdr_end = resp_buf.find("\r\n\r\n");
        if (hdr_end != std::string::npos) {
            break;
        }
    }
    if (hdr_end == std::string::npos || !resp_buf.starts_with("HTTP/1.1 101")) {
        ws->ShutdownTransport();
        return ORBIS_HTTP2_ERROR_BAD_RESPONSE;
    }

    std::vector<u8> initial_extra(resp_buf.begin() + static_cast<ptrdiff_t>(hdr_end + 4),
                                  resp_buf.end());
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (!ws || aborted) {
            if (ws) {
                ws->ShutdownTransport();
            }
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        ws->connected = true;
        ws->status_code = 101;
        ws->response_headers_blob = resp_buf.substr(0, hdr_end + 4);
        response_ready = true;
    }

    ws->StartHeartbeat(target_req_id);
    ws->recv_loop_active.store(true);

    auto self = shared_from_this();
    std::thread([self, target_req_id, extra = std::move(initial_extra)]() mutable {
        std::vector<u8> stream_buf = std::move(extra);
        size_t pos = 0;
        const u32 read_timeout_ms =
            Http2WebSocketState::ToTimeoutMs(self->ws->recv_timeout_us, 60000u);
        auto ensure_bytes = [&](size_t need) -> bool {
            while (stream_buf.size() - pos < need) {
                if (pos > 0) {
                    stream_buf.erase(stream_buf.begin(),
                                     stream_buf.begin() + static_cast<ptrdiff_t>(pos));
                    pos = 0;
                }
                std::array<u8, 4096> tmp{};
                const s32 r = self->ws->RecvSome(tmp.data(), tmp.size(), read_timeout_ms);
                if (r <= 0) {
                    return false;
                }
                stream_buf.insert(stream_buf.end(), tmp.begin(), tmp.begin() + r);
            }
            return true;
        };

        std::string fragmented;
        u8 frag_opcode = 0;
        while (!self->aborted_flag.load() && !self->ws->closed) {
            if (!ensure_bytes(2)) {
                break;
            }
            const u8 b0 = stream_buf[pos];
            const u8 b1 = stream_buf[pos + 1];
            pos += 2;
            const bool fin = (b0 & 0x80u) != 0;
            const u8 opcode = b0 & 0x0fu;
            const bool masked = (b1 & 0x80u) != 0;
            u64 plen = b1 & 0x7fu;
            if (plen == 126) {
                if (!ensure_bytes(2)) {
                    break;
                }
                plen = (static_cast<u64>(stream_buf[pos]) << 8) | stream_buf[pos + 1];
                pos += 2;
            } else if (plen == 127) {
                if (!ensure_bytes(8)) {
                    break;
                }
                plen = 0;
                for (int i = 0; i < 8; ++i) {
                    plen = (plen << 8) | stream_buf[pos + i];
                }
                pos += 8;
            }
            std::array<u8, 4> mask_key{};
            if (masked) {
                if (!ensure_bytes(4)) {
                    break;
                }
                std::memcpy(mask_key.data(), stream_buf.data() + pos, 4);
                pos += 4;
            }
            if (plen > 64 * 1024 * 1024 || !ensure_bytes(static_cast<size_t>(plen))) {
                break;
            }
            std::string payload(reinterpret_cast<const char*>(stream_buf.data() + pos),
                                static_cast<size_t>(plen));
            pos += static_cast<size_t>(plen);
            if (masked) {
                for (size_t i = 0; i < payload.size(); ++i) {
                    payload[i] = static_cast<char>(static_cast<u8>(payload[i]) ^ mask_key[i & 3]);
                }
            }

            if (opcode == 0x8u) {
                u16 close_code = 1000;
                std::string close_reason;
                if (payload.size() >= 2) {
                    close_code = static_cast<u16>((static_cast<u8>(payload[0]) << 8) |
                                                  static_cast<u8>(payload[1]));
                    close_reason = payload.substr(2);
                }
                OrbisHttp2WebSocketCloseCallback close_cb = nullptr;
                void* user_arg = nullptr;
                bool notify = false;
                {
                    std::lock_guard<std::mutex> lock(g_http2_mutex);
                    if (self->ws) {
                        self->ws->peer_close_received = true;
                        self->ws->closed = true;
                        self->ws->close_cv.notify_all();
                        if (!self->aborted && !self->ws->close_cb_invoked.exchange(true)) {
                            notify = true;
                            close_cb = self->ws->close_cb;
                            user_arg = self->ws->user_arg;
                        }
                    }
                }
                if (notify && close_cb) {
                    close_cb(target_req_id, &close_code,
                             close_reason.empty() ? nullptr : close_reason.c_str(), 0, user_arg);
                }
                break;
            }
            if (opcode == 0x9u) {
                self->ws->SendWsFrame(0xAu, reinterpret_cast<const u8*>(payload.data()),
                                      payload.size());
                continue;
            }
            if (opcode == 0xAu) {
                self->ws->unacked_pings.store(0);
                continue;
            }

            if (opcode == 1 || opcode == 2) {
                frag_opcode = opcode;
                fragmented = std::move(payload);
            } else if (opcode == 0) {
                fragmented.append(payload);
            } else {
                continue;
            }
            if (!fin) {
                continue;
            }

            OrbisHttp2WebSocketTextMessageCallback text_cb = nullptr;
            OrbisHttp2WebSocketDataMessageCallback data_cb = nullptr;
            OrbisHttp2WebSocketErrorCallback err_cb = nullptr;
            void* recv_buf = nullptr;
            u64 recv_buf_size = 0;
            void* user_arg = nullptr;
            {
                std::lock_guard<std::mutex> lock(g_http2_mutex);
                if (!self->ws || self->ws->closed || self->aborted) {
                    break;
                }
                text_cb = self->ws->text_cb;
                data_cb = self->ws->data_cb;
                err_cb = self->ws->error_cb;
                recv_buf = self->ws->recv_buf;
                recv_buf_size = self->ws->recv_buf_size;
                user_arg = self->ws->user_arg;
            }
            if (!recv_buf) {
                break;
            }
            if (frag_opcode == 1) {
                if (fragmented.size() + 1 > recv_buf_size) {
                    if (err_cb) {
                        err_cb(target_req_id, ORBIS_HTTP2_ERROR_TOO_LARGE_RESPONSE_DATA, user_arg);
                    }
                    continue;
                }
                {
                    std::lock_guard<std::mutex> buf_lk(self->ws->recv_buf_mutex);
                    std::memcpy(recv_buf, fragmented.data(), fragmented.size());
                    static_cast<char*>(recv_buf)[fragmented.size()] = '\0';
                }
                if (text_cb) {
                    text_cb(target_req_id, static_cast<const char*>(recv_buf), 0, user_arg);
                }
            } else {
                if (fragmented.size() > recv_buf_size) {
                    if (err_cb) {
                        err_cb(target_req_id, ORBIS_HTTP2_ERROR_TOO_LARGE_RESPONSE_DATA, user_arg);
                    }
                    continue;
                }
                {
                    std::lock_guard<std::mutex> buf_lk(self->ws->recv_buf_mutex);
                    std::memcpy(recv_buf, fragmented.data(), fragmented.size());
                }
                if (data_cb) {
                    data_cb(target_req_id, recv_buf, fragmented.size(), 0, user_arg);
                }
            }
        }

        OrbisHttp2WebSocketCloseCallback close_cb = nullptr;
        void* user_arg = nullptr;
        bool should_notify_close = false;
        {
            std::lock_guard<std::mutex> lock(g_http2_mutex);
            if (self->ws) {
                self->ws->closed = true;
                self->ws->ping_cv.notify_all();
                if (!self->aborted && !self->ws->close_cb_invoked.exchange(true)) {
                    should_notify_close = true;
                    close_cb = self->ws->close_cb;
                    user_arg = self->ws->user_arg;
                }
            }
        }
        if (should_notify_close && close_cb) {
            constexpr u16 kNormalClosure = 1000;
            close_cb(target_req_id, &kNormalClosure, nullptr, 0, user_arg);
        }
        if (self->ws) {
            if (self->ws->ping_thread.joinable()) {
                self->ws->ping_thread.join();
            }
            self->ws->ShutdownTransport();
        }
    }).detach();

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2AbortRequest(s32 req_id) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    std::shared_ptr<Http2RequestInfo> req_info;
    std::shared_ptr<Http2Context> ctx;
    std::shared_ptr<Http2Connection> h2_conn;
    std::shared_ptr<H2StreamSubmission> h2_sub;
    bool is_ws = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            req_info = it->second;
            is_ws = req_info->is_websocket;
            req_info->aborted = true;
            req_info->aborted_flag.store(true);
            h2_conn = req_info->active_connection;
            h2_sub = req_info->active_submission;
            if (auto cit = g_http2_contexts.find(req_info->ctx_id); cit != g_http2_contexts.end()) {
                ctx = cit->second;
            }
            if (req_info->ws) {
                req_info->ws->closed = true;
            }
        }
    }
    if (!req_info) {
        return Libraries::Http::sceHttpAbortRequest(req_id);
    }
    {
        std::lock_guard<std::mutex> lk(req_info->event_mutex);
        req_info->event_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> hlk(req_info->h2_stream_mutex);
        req_info->h2_stream_eof = true;
        req_info->h2_stream_err = ORBIS_HTTP2_ERROR_ABORTED;
        req_info->h2_stream_cv.notify_all();
    }
    {
        std::lock_guard<std::mutex> dlk(req_info->dispatch_sync_mutex);
        if (!req_info->dispatch_finished) {
            req_info->dispatch_result = ORBIS_HTTP2_ERROR_ABORTED;
            req_info->dispatch_finished = true;
        }
        req_info->dispatch_sync_cv.notify_all();
    }
    if (ctx) {
        ctx->slot_cv.notify_all();
    }
    if (req_info->ws) {
        req_info->ws->WakeShutdown();
    }
    if (h2_sub) {
        h2_sub->MarkAborted();
    }
    if (h2_conn) {
        h2_conn->Wake();
    }
    if (is_ws) {
        return ORBIS_OK;
    }
    const s32 result = TranslateHttpErrorToHttp2(Libraries::Http::sceHttpAbortRequest(req_id));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to abort HTTP request, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2AddCookie(s32 tmpl_or_req_id, const char* url, const char* cookie,
                                   u64 cookie_len) {
    LOG_DEBUG(Lib_Http2, "called id={}, url={}, cookie_len={}", tmpl_or_req_id, url ? url : "null",
              cookie_len);
    if (!url || !cookie) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    const auto parsed_url = ParseUrlParts(url);
    if (!parsed_url) {
        return ORBIS_HTTP2_ERROR_UNKNOWN_SCHEME;
    }
    const u64 len = cookie_len ? cookie_len : std::strlen(cookie);
    if (len == 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    Http2CookieEntry entry;
    const s32 parse_res =
        Http2CookieBox::ParseSetCookie(std::string_view(cookie, len), *parsed_url, entry);
    if (parse_res < 0) {
        return parse_res;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    Http2CookieBox* box = Http2CookieBox::ResolveLocked(tmpl_or_req_id);
    if (!box) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    return box->Insert(std::move(entry));
}

s32 PS4_SYSV_ABI sceHttp2AddRequestHeader(s32 tmpl_or_req_id, const char* name, const char* value,
                                          u32 mode) {
    LOG_DEBUG(Lib_Http2, "called id={}, name={}, mode={}", tmpl_or_req_id, name ? name : "null",
              mode);
    if (!name || !value) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    bool is_ws = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id); it != g_requests_info.end()) {
            if (mode == Libraries::Http::ORBIS_HTTP_HEADER_OVERWRITE) {
                auto& hdrs = it->second->headers;
                hdrs.erase(std::remove_if(
                               hdrs.begin(), hdrs.end(),
                               [&](const auto& kv) { return EqualsInsensitive(kv.first, name); }),
                           hdrs.end());
            }
            it->second->headers.emplace_back(name, value);
            is_ws = it->second->is_websocket;
        }
    }
    if (is_ws) {
        return ORBIS_OK;
    }
    const s32 result = TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpAddRequestHeader(tmpl_or_req_id, name, value, mode));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to add HTTP request header, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2AuthCacheFlush(s32 tmpl_or_req_id) {
    LOG_DEBUG(Lib_Http2, "called id={}", tmpl_or_req_id);
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpAuthCacheFlush(tmpl_or_req_id));
}

s32 PS4_SYSV_ABI sceHttp2CookieExport(s32 cookie_box_id, void* buf, u64 buf_len, u64* out_len) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}, buf_len={}", cookie_box_id, buf_len);
    if (!buf && buf_len > 0) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    Http2CookieBox* box = Http2CookieBox::ResolveLocked(cookie_box_id);
    if (!box) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }

    const u64 now_us = Http2CookieBox::NowMicros();
    std::vector<u8> payload;
    auto push_tlv = [&](u8 tag, const void* data, u16 len) {
        payload.push_back(tag);
        payload.push_back(static_cast<u8>(len & 0xff));
        payload.push_back(static_cast<u8>((len >> 8) & 0xff));
        const auto* bytes = static_cast<const u8*>(data);
        payload.insert(payload.end(), bytes, bytes + len);
    };

    for (const auto& c : box->cookies) {
        if (c.expires_us == 0 || c.expires_us < now_us) {
            continue;
        }
        push_tlv(1, &c.expires_us, sizeof(c.expires_us));
        push_tlv(2, c.domain.data(), static_cast<u16>(c.domain.size()));
        if (!c.name.empty()) {
            push_tlv(3, c.name.data(), static_cast<u16>(c.name.size()));
        }
        if (!c.value.empty()) {
            push_tlv(4, c.value.data(), static_cast<u16>(c.value.size()));
        }
        push_tlv(5, c.path.data(), static_cast<u16>(c.path.size()));
        push_tlv(0xff, nullptr, 0);
    }

    const u64 total_len = 0x14 + payload.size();
    if (out_len) {
        *out_len = total_len;
    }
    if (!buf) {
        return ORBIS_OK;
    }
    if (buf_len < total_len) {
        return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
    }

    auto* dst = static_cast<u8*>(buf);
    const u32 payload_len32 = static_cast<u32>(payload.size());
    const auto digest = Http2CookieBox::ComputeDigest16(payload.data(), payload.size());
    std::memcpy(dst, &payload_len32, 4);
    std::memcpy(dst + 4, digest.data(), 16);
    if (!payload.empty()) {
        std::memcpy(dst + 0x14, payload.data(), payload.size());
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CookieFlush(s32 cookie_box_id) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}", cookie_box_id);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    Http2CookieBox* box = Http2CookieBox::ResolveLocked(cookie_box_id);
    if (!box) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    box->removed_num += static_cast<u32>(box->cookies.size());
    box->cookies.clear();
    box->current_inuse_size = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CookieImport(s32 cookie_box_id, const void* buf, u64 buf_len) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}, buf_len={}", cookie_box_id, buf_len);
    if (!buf) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    if (buf_len < 0x14) {
        return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
    }

    std::lock_guard<std::mutex> lock(g_http2_mutex);
    Http2CookieBox* box = Http2CookieBox::ResolveLocked(cookie_box_id);
    if (!box) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }

    const auto* src = static_cast<const u8*>(buf);
    u32 payload_len = 0;
    std::memcpy(&payload_len, src, 4);
    if (static_cast<u64>(payload_len) + 0x14 > buf_len) {
        return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
    }

    const auto digest = Http2CookieBox::ComputeDigest16(src + 0x14, payload_len);
    if (std::memcmp(src + 4, digest.data(), 16) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }

    box->removed_num += static_cast<u32>(box->cookies.size());
    box->cookies.clear();
    box->current_inuse_size = 0;

    const u64 now_us = Http2CookieBox::NowMicros();
    size_t pos = 0x14;
    const size_t end = 0x14 + payload_len;
    Http2CookieEntry current{};
    while (pos + 3 <= end) {
        const u8 tag = src[pos];
        const u16 len = static_cast<u16>(src[pos + 1] | (src[pos + 2] << 8));
        pos += 3;
        if (pos + len > end) {
            break;
        }
        const char* data = reinterpret_cast<const char*>(src + pos);
        switch (tag) {
        case 1:
            if (len == 8) {
                std::memcpy(&current.expires_us, src + pos, 8);
            }
            break;
        case 2:
            current.domain.assign(data, len);
            break;
        case 3:
            current.name.assign(data, len);
            break;
        case 4:
            current.value.assign(data, len);
            break;
        case 5:
            current.path.assign(data, len);
            break;
        case 0xff:
            if (!current.domain.empty() && (!current.name.empty() || !current.value.empty()) &&
                (current.expires_us == 0 || current.expires_us >= now_us)) {
                box->Insert(std::move(current));
            }
            current = {};
            break;
        default:
            break;
        }
        pos += len;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2CreateCookieBox(u64 pool_size) {
    LOG_DEBUG(Lib_Http2, "called pool_size={:#x}", pool_size);
    if (pool_size < 0x10000) {
        LOG_ERROR(Lib_Http2, "Invalid pool size {:#x}, minimum required is 0x10000", pool_size);
        return ORBIS_HTTP2_ERROR_INVALID_POOL_SIZE;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    const s32 id = g_next_cookie_box_id.fetch_add(1);
    Http2CookieBox box{};
    box.id = id;
    box.pool_size = pool_size;
    g_cookie_boxes[id] = box;
    return id;
}

s32 PS4_SYSV_ABI sceHttp2CreateRequestWithURL(s32 tmpl_id, const char* method, const char* url,
                                              u64 content_length) {
    LOG_DEBUG(Lib_Http2, "called tmpl_id={}, method={}, url={}, content_length={}", tmpl_id,
              method ? method : "null", url ? url : "null", content_length);
    if (!url) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }

    Http2TemplateInfo tmpl_copy;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_templates_info.find(tmpl_id);
        if (it == g_templates_info.end()) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        tmpl_copy = it->second;
    }

    const s32 conn_id = Libraries::Http::sceHttpCreateConnectionWithURL(tmpl_id, url, true);
    if (conn_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to create HTTP connection, error = {:#x}", conn_id);
        return TranslateHttpErrorToHttp2(conn_id);
    }
    const s32 req_id =
        Libraries::Http::sceHttpCreateRequestWithURL2(conn_id, method, url, content_length);
    if (req_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to create HTTP request, error = {:#x}", req_id);
        Libraries::Http::sceHttpDeleteConnection(conn_id);
        return TranslateHttpErrorToHttp2(req_id);
    }

    if (!tmpl_copy.proxy_host.empty() && tmpl_copy.proxy_port > 0) {
        Libraries::Http::SetRequestProxyCredentials(req_id, tmpl_copy.proxy_host,
                                                    tmpl_copy.proxy_port, tmpl_copy.proxy_user,
                                                    tmpl_copy.proxy_pass);
    }

    auto info = std::make_shared<Http2RequestInfo>();
    info->ctx_id = tmpl_copy.ctx_id;
    info->tmpl_id = tmpl_id;
    info->conn_id = conn_id;
    info->req_id = req_id;
    info->http_ver = tmpl_copy.http_ver;
    info->url = url;
    info->content_length = content_length;
    info->proxy_url = tmpl_copy.proxy_url;
    info->proxy_host = tmpl_copy.proxy_host;
    info->proxy_port = tmpl_copy.proxy_port;
    info->proxy_user = tmpl_copy.proxy_user;
    info->proxy_pass = tmpl_copy.proxy_pass;
    info->strip_gzip_response_headers = tmpl_copy.strip_gzip_response_headers;
    info->connection_wait_timeout_us = tmpl_copy.connection_wait_timeout_us;
    info->presend_cb = tmpl_copy.presend_cb;
    info->presend_user_arg = tmpl_copy.presend_user_arg;
    info->cookie_recv_cb = tmpl_copy.cookie_recv_cb;
    info->cookie_recv_user_arg = tmpl_copy.cookie_recv_user_arg;
    info->cookie_send_cb = tmpl_copy.cookie_send_cb;
    info->cookie_send_user_arg = tmpl_copy.cookie_send_user_arg;

    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        g_requests_info[req_id] = std::move(info);
        if (tmpl_copy.cookie_box_id != 0) {
            g_tmpl_or_req_to_cookie_box[req_id] = tmpl_copy.cookie_box_id;
        }
        if (auto ctx_it = g_http2_contexts.find(tmpl_copy.ctx_id);
            ctx_it != g_http2_contexts.end()) {
            ctx_it->second->UpdatePoolStatsLocked();
            if (ctx_it->second->current_inuse_size > ctx_it->second->pool_size) {
                g_requests_info.erase(req_id);
                g_tmpl_or_req_to_cookie_box.erase(req_id);
                ctx_it->second->UpdatePoolStatsLocked();
                Libraries::Http::sceHttpDeleteRequest(req_id);
                Libraries::Http::sceHttpDeleteConnection(conn_id);
                return ORBIS_HTTP2_ERROR_OUT_OF_MEMORY;
            }
        }
    }
    return req_id;
}

s32 PS4_SYSV_ABI sceHttp2CreateTemplate(s32 ctx_id, const char* user_agent, s32 http_ver,
                                        s32 auto_proxy_conf) {
    LOG_DEBUG(Lib_Http2, "called ctx_id={}, user_agent={}, http_ver={}, auto_proxy={}", ctx_id,
              user_agent ? user_agent : "null", http_ver, auto_proxy_conf);
    const s32 tmpl_id =
        Libraries::Http::sceHttpCreateTemplate(ctx_id, user_agent, http_ver, auto_proxy_conf);
    if (tmpl_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to create HTTP template, error = {:#x}", tmpl_id);
        return TranslateHttpErrorToHttp2(tmpl_id);
    }

    Http2TemplateInfo info{};
    info.ctx_id = ctx_id;
    info.http_ver = http_ver;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        g_templates_info[tmpl_id] = std::move(info);
        if (auto ctx_it = g_http2_contexts.find(ctx_id); ctx_it != g_http2_contexts.end()) {
            ctx_it->second->UpdatePoolStatsLocked();
            if (ctx_it->second->current_inuse_size > ctx_it->second->pool_size) {
                g_templates_info.erase(tmpl_id);
                ctx_it->second->UpdatePoolStatsLocked();
                Libraries::Http::sceHttpDeleteTemplate(tmpl_id);
                return ORBIS_HTTP2_ERROR_OUT_OF_MEMORY;
            }
        }
    }
    return tmpl_id;
}

s32 PS4_SYSV_ABI sceHttp2DeleteCookieBox(s32 cookie_box_id) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}", cookie_box_id);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    const auto it = g_cookie_boxes.find(cookie_box_id);
    if (it == g_cookie_boxes.end()) {
        LOG_ERROR(Lib_Http2, "Cookie box {} not found", cookie_box_id);
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    g_cookie_boxes.erase(it);
    for (auto map_it = g_tmpl_or_req_to_cookie_box.begin();
         map_it != g_tmpl_or_req_to_cookie_box.end();) {
        if (map_it->second == cookie_box_id) {
            map_it = g_tmpl_or_req_to_cookie_box.erase(map_it);
        } else {
            ++map_it;
        }
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2DeleteRequest(s32 req_id) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    std::shared_ptr<Http2RequestInfo> req_info;
    std::shared_ptr<Http2Context> ctx;
    std::shared_ptr<Http2Connection> h2_conn;
    std::shared_ptr<H2StreamSubmission> h2_sub;
    s32 conn_id = -1;
    bool is_ws = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            req_info = it->second;
            conn_id = req_info->conn_id;
            is_ws = req_info->is_websocket;
            req_info->aborted = true;
            req_info->aborted_flag.store(true);
            h2_conn = std::move(req_info->active_connection);
            h2_sub = std::move(req_info->active_submission);
            const s32 owner_ctx = req_info->ctx_id;
            if (req_info->ws) {
                req_info->ws->closed = true;
            }
            g_requests_info.erase(it);
            if (auto cit = g_http2_contexts.find(owner_ctx); cit != g_http2_contexts.end()) {
                ctx = cit->second;
                cit->second->UpdatePoolStatsLocked();
            }
        }
        g_tmpl_or_req_to_cookie_box.erase(req_id);
    }
    if (req_info) {
        {
            std::lock_guard<std::mutex> lk(req_info->event_mutex);
            req_info->event_cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> hlk(req_info->h2_stream_mutex);
            req_info->h2_stream_eof = true;
            req_info->h2_stream_err = ORBIS_HTTP2_ERROR_ABORTED;
            req_info->h2_stream_cv.notify_all();
        }
        {
            std::lock_guard<std::mutex> dlk(req_info->dispatch_sync_mutex);
            if (!req_info->dispatch_finished) {
                req_info->dispatch_result = ORBIS_HTTP2_ERROR_ABORTED;
                req_info->dispatch_finished = true;
            }
            req_info->dispatch_sync_cv.notify_all();
        }
        if (req_info->ws) {
            req_info->ws->WakeShutdown();
        }
    }
    if (ctx) {
        ctx->slot_cv.notify_all();
    }
    if (h2_sub) {
        h2_sub->MarkAborted();
    }
    if (h2_conn) {
        h2_conn->Wake();
    }
    if (is_ws) {
        return ORBIS_OK;
    }

    const s32 result = TranslateHttpErrorToHttp2(Libraries::Http::sceHttpDeleteRequest(req_id));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to delete HTTP request, error = {:#x}", result);
        return result;
    }
    if (conn_id < 0) {
        return ORBIS_OK;
    }
    const s32 conn_result =
        TranslateHttpErrorToHttp2(Libraries::Http::sceHttpDeleteConnection(conn_id));
    if (conn_result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to delete HTTP connection, error = {:#x}", conn_result);
        return conn_result;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2DeleteTemplate(s32 tmpl_id) {
    LOG_DEBUG(Lib_Http2, "called tmpl_id={}", tmpl_id);
    std::vector<std::shared_ptr<Http2Connection>> to_stop;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        s32 owner_ctx = -1;
        if (auto tit = g_templates_info.find(tmpl_id); tit != g_templates_info.end()) {
            owner_ctx = tit->second.ctx_id;
            g_templates_info.erase(tit);
        }
        g_tmpl_or_req_to_cookie_box.erase(tmpl_id);
        {
            std::lock_guard<std::mutex> clock(g_http2_conn_mutex);
            for (auto it = g_http2_connections.begin(); it != g_http2_connections.end();) {
                if ((*it)->key.tmpl_id == tmpl_id) {
                    to_stop.push_back(*it);
                    it = g_http2_connections.erase(it);
                } else {
                    ++it;
                }
            }
        }
        if (auto cit = g_http2_contexts.find(owner_ctx); cit != g_http2_contexts.end()) {
            cit->second->UpdatePoolStatsLocked();
        }
    }
    for (auto& conn : to_stop) {
        conn->ShutdownAndJoin();
    }
    const s32 result = TranslateHttpErrorToHttp2(Libraries::Http::sceHttpDeleteTemplate(tmpl_id));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to delete HTTP template, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2GetAllResponseHeaders(s32 req_id, char** header, u64* header_size) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    if (!header || !header_size) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            req_info = it->second;
        }
    }
    if (req_info && req_info->is_websocket) {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (!req_info->ws || !req_info->ws->connected) {
            return ORBIS_HTTP2_ERROR_BEFORE_SEND;
        }
        *header = req_info->ws->response_headers_blob.empty()
                      ? nullptr
                      : req_info->ws->response_headers_blob.data();
        *header_size = req_info->ws->response_headers_blob.size();
        return ORBIS_OK;
    }
    if (req_info) {
        std::lock_guard<std::mutex> hlk(req_info->h2_stream_mutex);
        if (req_info->h2_headers_ready) {
            *header =
                req_info->h2_headers_blob.empty() ? nullptr : req_info->h2_headers_blob.data();
            *header_size = req_info->h2_headers_blob.size();
            return ORBIS_OK;
        }
    }

    char* raw_header = nullptr;
    u64 raw_size = 0;
    const s32 result = TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpGetAllResponseHeaders(req_id, &raw_header, &raw_size));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get HTTP response headers, error = {:#x}", result);
        return result;
    }

    if (req_info) {
        req_info->FinalizeResponseMetadata(req_id);
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (req_info->strip_gzip_response_headers != 0 && req_info->response_inflate_gzip &&
            req_info->response_was_gzip && raw_header && raw_size > 0) {
            const std::string_view headers_sv(raw_header, raw_size);
            std::string filtered;
            filtered.reserve(headers_sv.size());
            size_t pos = 0;
            while (pos < headers_sv.size()) {
                const size_t eol = headers_sv.find("\r\n", pos);
                if (eol == std::string_view::npos) {
                    filtered.append(headers_sv.substr(pos));
                    break;
                }
                const std::string_view line = headers_sv.substr(pos, eol - pos);
                pos = eol + 2;
                const size_t colon = line.find(':');
                if (colon != std::string_view::npos) {
                    const std::string_view name = Http2CookieBox::Trim(line.substr(0, colon));
                    if (EqualsInsensitive(name, "Content-Encoding") ||
                        EqualsInsensitive(name, "Content-Length")) {
                        continue;
                    }
                }
                filtered.append(line);
                filtered += "\r\n";
            }
            req_info->cached_headers_blob = std::move(filtered);
            *header = req_info->cached_headers_blob.empty() ? nullptr
                                                            : req_info->cached_headers_blob.data();
            *header_size = req_info->cached_headers_blob.size();
            return ORBIS_OK;
        }
    }

    *header = raw_header;
    *header_size = raw_size;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetAllTrailingHeaders(s32 req_id, char** header, u64* header_size) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    if (!header || !header_size) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end()) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
    }

    if (!req_info->is_websocket && !req_info->response_ready) {
        const s32 wait_res = Libraries::Http::WaitForRequestCompletion(req_id);
        if (wait_res < 0 && wait_res != ORBIS_HTTP_ERROR_BEFORE_SEND) {
            return TranslateHttpErrorToHttp2(wait_res);
        }
        req_info->FinalizeResponseMetadata(req_id);
    }

    std::lock_guard<std::mutex> lock(g_http2_mutex);
    if (!req_info->response_ready) {
        return ORBIS_HTTP2_ERROR_INVALID_STATE;
    }
    if (req_info->trailers_blob.empty()) {
        *header = nullptr;
        *header_size = 0;
        return ORBIS_HTTP2_ERROR_NOT_FOUND;
    }
    *header = req_info->trailers_blob.data();
    *header_size = req_info->trailers_blob.size();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetAuthEnabled(s32 tmpl_or_req_id, s32* enable) {
    LOG_DEBUG(Lib_Http2, "called id={}", tmpl_or_req_id);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpGetAuthEnabled(tmpl_or_req_id, enable));
}

s32 PS4_SYSV_ABI sceHttp2GetAutoRedirect(s32 tmpl_or_req_id, s32* enable) {
    LOG_DEBUG(Lib_Http2, "called id={}", tmpl_or_req_id);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpGetAutoRedirect(tmpl_or_req_id, enable));
}

s32 PS4_SYSV_ABI sceHttp2GetCookie(s32 tmpl_or_req_id, const char* url, char* cookie,
                                   u64* cookie_len, u64 prepared) {
    LOG_DEBUG(Lib_Http2, "called id={}, url={}", tmpl_or_req_id, url ? url : "null");
    if (!url) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    if (!cookie && !cookie_len) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    if (cookie) {
        *cookie = '\0';
    }
    const auto parsed_url = ParseUrlParts(url);
    if (!parsed_url) {
        return ORBIS_HTTP2_ERROR_UNKNOWN_SCHEME;
    }

    std::lock_guard<std::mutex> lock(g_http2_mutex);
    Http2CookieBox* box = Http2CookieBox::ResolveLocked(tmpl_or_req_id);
    if (!box) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    std::string header;
    const s32 qres = box->QueryHeader(*parsed_url, header);
    if (qres < 0) {
        if (cookie_len) {
            *cookie_len = 0;
        }
        return qres;
    }
    const u64 required = header.size() + 1;
    if (cookie_len) {
        *cookie_len = required;
    }
    if (!cookie) {
        return ORBIS_OK;
    }
    if (prepared < required) {
        return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
    }
    std::memcpy(cookie, header.data(), required);
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetCookieBox(s32 tmpl_or_req_id, s32* cookie_box_id) {
    LOG_DEBUG(Lib_Http2, "called id={}, cookie_box_id={}", tmpl_or_req_id, fmt::ptr(cookie_box_id));
    if (!cookie_box_id) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    *cookie_box_id = 0;
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    if (!g_templates_info.contains(tmpl_or_req_id) && !g_requests_info.contains(tmpl_or_req_id)) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    if (auto it = g_tmpl_or_req_to_cookie_box.find(tmpl_or_req_id);
        it != g_tmpl_or_req_to_cookie_box.end() && it->second != 0) {
        *cookie_box_id = it->second;
        return ORBIS_OK;
    }
    return ORBIS_HTTP2_ERROR_NOT_FOUND;
}

s32 PS4_SYSV_ABI sceHttp2GetCookieStats(s32 cookie_box_id, OrbisHttp2CookieStats* stats) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}", cookie_box_id);
    if (!stats) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_cookie_boxes.find(cookie_box_id);
    if (it == g_cookie_boxes.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    const auto& box = it->second;
    std::memset(stats, 0, sizeof(*stats));
    stats->current_inuse_size = box.current_inuse_size;
    stats->current_inuse_num = static_cast<u32>(box.cookies.size());
    stats->max_inuse_size = box.max_inuse_size;
    stats->max_inuse_num = box.max_inuse_num;
    stats->removed_num = box.removed_num;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetMemoryPoolStats(s32 ctx_id, OrbisHttp2MemoryPoolStats* stats) {
    LOG_DEBUG(Lib_Http2, "called ctx_id={}", ctx_id);
    if (!stats) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    std::memset(stats, 0, sizeof(OrbisHttp2MemoryPoolStats));
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    const auto it = g_http2_contexts.find(ctx_id);
    if (it == g_http2_contexts.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second->UpdatePoolStatsLocked();
    stats->pool_size = it->second->pool_size;
    stats->max_in_use_size = it->second->max_inuse_size;
    stats->current_in_use_size = it->second->current_inuse_size;
    stats->reserved = 0;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2GetResponseContentLength(s32 req_id, s32* result, u64* content_length) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    if (!result || !content_length) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            req_info = it->second;
        }
    }
    if (req_info && !req_info->is_websocket) {
        std::lock_guard<std::mutex> hlk(req_info->h2_stream_mutex);
        if (req_info->h2_headers_ready) {
            if (req_info->h2_has_content_length) {
                *result = ORBIS_OK;
                *content_length = req_info->h2_content_length;
                return ORBIS_OK;
            }
            if (!req_info->h2_stream_eof) {
                *result = ORBIS_HTTP2_ERROR_NO_CONTENT_LENGTH;
                *content_length = 0;
                return ORBIS_OK;
            }
        }
    }
    const s32 res = TranslateHttpErrorToHttp2(Libraries::Http::sceHttpGetResponseContentLength(
        req_id, reinterpret_cast<int*>(result), content_length));
    if (res < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get HTTP response content length, error = {:#x}", res);
    }
    return res;
}

s32 PS4_SYSV_ABI sceHttp2GetStatusCode(s32 req_id, s32* status_code) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    if (!status_code) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            req_info = it->second;
        }
    }
    if (req_info && req_info->is_websocket) {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (!req_info->ws || !req_info->ws->connected) {
            return ORBIS_HTTP2_ERROR_BEFORE_SEND;
        }
        *status_code = req_info->ws->status_code;
        return ORBIS_OK;
    }
    if (req_info) {
        std::lock_guard<std::mutex> hlk(req_info->h2_stream_mutex);
        if (req_info->h2_headers_ready) {
            *status_code = req_info->h2_status_code;
            return ORBIS_OK;
        }
    }
    const s32 result =
        TranslateHttpErrorToHttp2(Libraries::Http::sceHttpGetStatusCode(req_id, status_code));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to get HTTP status code, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2Init(s32 net_id, s32 ssl_id, u64 pool_size, s32 max_requests) {
    LOG_DEBUG(Lib_Http2, "called net_id={}, ssl_id={}, pool_size={}, max_requests={}", net_id,
              ssl_id, pool_size, max_requests);
    if (max_requests <= 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    if (pool_size == 0) {
        return ORBIS_HTTP2_ERROR_INVALID_POOL_SIZE;
    }
    const u64 aligned_pool = (pool_size + 0x3fffull) & ~0x3fffull;
    if (static_cast<u64>(max_requests) > (aligned_pool >> 18) * 3) {
        return ORBIS_HTTP2_ERROR_INVALID_POOL_SIZE;
    }
    const s32 ctx_id = Libraries::Http::sceHttpInit(net_id, ssl_id, aligned_pool);
    if (ctx_id < 0) {
        LOG_ERROR(Lib_Http2, "Failed to init HTTP context, error = {:#x}", ctx_id);
        return TranslateHttpErrorToHttp2(ctx_id);
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto ctx = std::make_shared<Http2Context>(ctx_id, net_id, ssl_id, aligned_pool, max_requests);
    g_http2_contexts[ctx_id] = ctx;
    ctx->UpdatePoolStatsLocked();
    return ctx_id;
}

s32 PS4_SYSV_ABI sceHttp2ReadData(s32 req_id, void* data, u64 size) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, size={}", req_id, size);
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            req_info = it->second;
        }
    }
    if (req_info && !req_info->is_websocket) {
        std::unique_lock<std::mutex> hlk(req_info->h2_stream_mutex);
        if (req_info->h2_streaming_active) {
            if (!data) {
                return ORBIS_HTTP2_ERROR_INVALID_POINTER;
            }
            if (size == 0) {
                return 0;
            }
            req_info->h2_stream_cv.wait(hlk, [&]() {
                return req_info->h2_read_cursor < req_info->h2_read_buffer.size() ||
                       req_info->h2_stream_eof || req_info->aborted_flag.load();
            });
            const size_t avail = req_info->h2_read_buffer.size() - req_info->h2_read_cursor;
            if (avail > 0) {
                const size_t to_copy = std::min<size_t>(avail, size);
                std::memcpy(data, req_info->h2_read_buffer.data() + req_info->h2_read_cursor,
                            to_copy);
                req_info->h2_read_cursor += to_copy;
                if (req_info->h2_read_cursor >= 65536 ||
                    req_info->h2_read_cursor == req_info->h2_read_buffer.size()) {
                    req_info->h2_read_buffer.erase(
                        req_info->h2_read_buffer.begin(),
                        req_info->h2_read_buffer.begin() +
                            static_cast<ptrdiff_t>(req_info->h2_read_cursor));
                    req_info->h2_read_cursor = 0;
                }
                return static_cast<s32>(to_copy);
            }
            if (req_info->aborted_flag.load()) {
                return ORBIS_HTTP2_ERROR_ABORTED;
            }
            return req_info->h2_stream_err < 0 ? req_info->h2_stream_err : 0;
        }
    }
    const s32 result =
        TranslateHttpErrorToHttp2(Libraries::Http::sceHttpReadData(req_id, data, size));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to read HTTP data, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2ReadDataAsync(s32 req_id, void* data, u64 size,
                                       const OrbisHttp2UserEvent* user_event, void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, data={}, size={}, user_event={}", req_id,
              fmt::ptr(data), size, fmt::ptr(user_event));
    if (reserved != nullptr) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }

    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end()) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
        req_info->is_async = true;
    }
    {
        std::lock_guard<std::mutex> lk(req_info->event_mutex);
        req_info->active_async_workers++;
    }

    const bool has_user_event = (user_event != nullptr);
    const OrbisHttp2UserEvent copied_event = has_user_event ? *user_event : OrbisHttp2UserEvent{};

    std::thread([req_info, req_id, data, size, has_user_event, copied_event]() {
        const s32 read_bytes = sceHttp2ReadData(req_id, data, size);
        req_info->PostAsyncEvent(ORBIS_HTTP2_ASYNC_EVENT_READ_COMPLETE, req_id, read_bytes,
                                 has_user_event, copied_event);
    }).detach();

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2RedirectCacheFlush(s32 tmpl_or_req_id) {
    LOG_DEBUG(Lib_Http2, "called id={}", tmpl_or_req_id);
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpRedirectCacheFlush(tmpl_or_req_id));
}

s32 PS4_SYSV_ABI sceHttp2RemoveRequestHeader(s32 tmpl_or_req_id, const char* name) {
    LOG_DEBUG(Lib_Http2, "called id={}, name={}", tmpl_or_req_id, name ? name : "null");
    bool is_ws = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id); it != g_requests_info.end()) {
            if (name) {
                auto& hdrs = it->second->headers;
                hdrs.erase(std::remove_if(
                               hdrs.begin(), hdrs.end(),
                               [&](const auto& kv) { return EqualsInsensitive(kv.first, name); }),
                           hdrs.end());
            }
            is_ws = it->second->is_websocket;
        }
    }
    if (is_ws) {
        return name ? ORBIS_OK : ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpRemoveRequestHeader(tmpl_or_req_id, name));
}

static s32 StageRequestSend(s32 req_id, const void* data, u64 size, bool mark_async,
                            std::shared_ptr<Http2RequestInfo>& out_req_info,
                            bool& out_ready_to_dispatch, bool& out_wait_stream_dispatch,
                            std::vector<u8>& out_body) {
    out_ready_to_dispatch = false;
    out_wait_stream_dispatch = false;
    if (!data && size > 0) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }

    std::shared_ptr<H2StreamSubmission> append_sub;
    std::shared_ptr<Http2Connection> wake_conn;
    bool chunk_eof = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end()) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        out_req_info = it->second;

        if (out_req_info->aborted) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        if (out_req_info->is_websocket) {
            if (out_req_info->phase != Http2RequestInfo::SendPhase::Initial) {
                return ORBIS_HTTP2_ERROR_AFTER_SEND;
            }
            if (mark_async) {
                out_req_info->is_async = true;
            }
            out_req_info->phase = Http2RequestInfo::SendPhase::Complete;
            out_ready_to_dispatch = true;
            return ORBIS_OK;
        }

        u64 clen = out_req_info->content_length;
        if (clen == 0) {
            clen = Libraries::Http::GetRequestContentLength(req_id);
            out_req_info->content_length = clen;
        }
        if (out_req_info->phase == Http2RequestInfo::SendPhase::Complete ||
            (out_req_info->phase == Http2RequestInfo::SendPhase::Streaming && clen > 0 &&
             out_req_info->sent_length >= clen)) {
            return ORBIS_HTTP2_ERROR_AFTER_SEND;
        }
        if (clen > 0 && out_req_info->sent_length + size > clen) {
            return ORBIS_HTTP2_ERROR_OUT_OF_SIZE;
        }
        if (mark_async) {
            out_req_info->is_async = true;
        }

        if (out_req_info->phase == Http2RequestInfo::SendPhase::Initial && clen > 0 &&
            size < clen) {
            out_req_info->phase = Http2RequestInfo::SendPhase::Streaming;
            if (data && size > 0) {
                const auto* ptr = static_cast<const u8*>(data);
                out_req_info->body_buffer.assign(ptr, ptr + size);
                out_req_info->sent_length += size;
            }
            auto stream_sub = std::make_shared<H2StreamSubmission>();
            stream_sub->target_req_id = req_id;
            stream_sub->expected_body_len = clen;
            stream_sub->has_body = true;
            stream_sub->upload_eof = false;
            stream_sub->req_body = out_req_info->body_buffer;
            stream_sub->owner_req = out_req_info;
            out_req_info->active_submission = stream_sub;
            {
                std::lock_guard<std::mutex> dlk(out_req_info->dispatch_sync_mutex);
                out_req_info->dispatch_finished = false;
                out_req_info->dispatch_result = ORBIS_OK;
            }
            std::thread([req_info = out_req_info, req_id, stream_sub]() {
                const s32 res = req_info->ExecuteDispatch(req_id, stream_sub->req_body, stream_sub);
                {
                    std::lock_guard<std::mutex> dlk(req_info->dispatch_sync_mutex);
                    req_info->dispatch_result = res;
                    req_info->dispatch_finished = true;
                }
                req_info->dispatch_sync_cv.notify_all();
            }).detach();
            return ORBIS_OK;
        }

        if (out_req_info->phase == Http2RequestInfo::SendPhase::Streaming) {
            if (data && size > 0) {
                const auto* ptr = static_cast<const u8*>(data);
                out_req_info->body_buffer.insert(out_req_info->body_buffer.end(), ptr, ptr + size);
                out_req_info->sent_length += size;
            }
            chunk_eof = (out_req_info->sent_length >= clen);
            append_sub = out_req_info->active_submission;
            wake_conn = out_req_info->active_connection;
            if (chunk_eof) {
                out_req_info->phase = Http2RequestInfo::SendPhase::Complete;
                out_wait_stream_dispatch = true;
            }
        } else {
            if (data && size > 0) {
                const auto* ptr = static_cast<const u8*>(data);
                out_req_info->body_buffer.insert(out_req_info->body_buffer.end(), ptr, ptr + size);
                out_req_info->sent_length += size;
            }
            out_req_info->phase = Http2RequestInfo::SendPhase::Complete;
            out_ready_to_dispatch = true;
            out_body = out_req_info->body_buffer;
            return ORBIS_OK;
        }
    }

    if (append_sub) {
        append_sub->AppendUploadChunk(static_cast<const u8*>(data), size, chunk_eof);
    }
    if (wake_conn) {
        wake_conn->Wake();
    }
    return ORBIS_OK;
}

Http2Connection::~Http2Connection() {
    if (io_thread.joinable()) {
        ShutdownAndJoin();
    }
}

void Http2Connection::Wake() {
#ifndef _WIN32
    if (wake_fds[1] >= 0) {
        const u8 b = 1;
        while (::write(wake_fds[1], &b, 1) < 0 && errno == EINTR) {
        }
    }
#endif
}

void Http2Connection::ShutdownAndJoin() {
    shutdown_requested.store(true);
    accepting_streams.store(false);
    Wake();
    if (io_thread.joinable()) {
        if (std::this_thread::get_id() == io_thread.get_id()) {
            io_thread.detach();
        } else {
            io_thread.join();
        }
    }
}

void Http2Connection::FailAllStreams(s32 err) {
    std::vector<std::shared_ptr<H2StreamSubmission>> pending_list;
    {
        std::lock_guard<std::mutex> lk(state_mutex);
        while (!pending_submits.empty()) {
            pending_list.push_back(std::move(pending_submits.front()));
            pending_submits.pop_front();
        }
        for (auto& [sid, sub] : active_streams) {
            pending_list.push_back(std::move(sub));
        }
        active_streams.clear();
    }
    for (auto& sub : pending_list) {
        std::lock_guard<std::mutex> slk(sub->mutex);
        if (!sub->done) {
            sub->done = true;
            sub->result_err = sub->aborted.load() ? ORBIS_HTTP2_ERROR_ABORTED : err;
            sub->cv.notify_all();
        }
    }
}

s32 Http2Connection::InvokePreSend(s32 target_req_id, int libssl_ctx_id,
                                   OrbisHttp2PreSendCallback cb_presend, void* cb_presend_arg,
                                   bool& presend_done) const {
    if (presend_done || !cb_presend) {
        return ORBIS_OK;
    }
    presend_done = true;
    OrbisHttp2PreSendCallbackData cb_data{};
#ifdef CPPHTTPLIB_OPENSSL_SUPPORT
    X509* peer_cert = nullptr;
    if (!peer_cert_der.empty()) {
        const unsigned char* p = peer_cert_der.data();
        peer_cert = d2i_X509(nullptr, &p, static_cast<long>(peer_cert_der.size()));
    }
    cb_data.cert = peer_cert;
    const s32 cb_res = cb_presend(target_req_id, libssl_ctx_id, &cb_data, cb_presend_arg);
    if (peer_cert) {
        X509_free(peer_cert);
    }
    return cb_res;
#else
    return cb_presend(target_req_id, libssl_ctx_id, &cb_data, cb_presend_arg);
#endif
}

s32 Http2Connection::ConnectAndNegotiate(s32 target_req_id,
                                         const Libraries::Http::HttpTlsConfig& tls,
                                         OrbisHttp2PreSendCallback cb_presend, void* cb_presend_arg,
                                         bool& presend_done, bool& out_fallback_to_http1) {
    out_fallback_to_http1 = false;
#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT) || !defined(ORBIS_HTTP2_WITH_NGHTTP2)
    (void)target_req_id;
    (void)tls;
    (void)cb_presend;
    (void)cb_presend_arg;
    (void)presend_done;
    out_fallback_to_http1 = true;
    return ORBIS_OK;
#else
    connect_timeout_us = tls.connect_timeout_us;
    send_timeout_us = tls.send_timeout_us;
    recv_timeout_us = tls.recv_timeout_us;

    Http2WebSocketState::SocketHandle open_sock = Http2WebSocketState::kInvalidSock;
    void* open_ctx = nullptr;
    void* open_ssl = nullptr;
    bool negotiated_h2 = false;
    const s32 open_rc = Http2WebSocketState::OpenTransportSocket(
        target_req_id, key.host, key.port, true, true, tls, open_sock, open_ctx, open_ssl,
        peer_cert_der, negotiated_h2);
    if (open_rc < 0) {
        return open_rc;
    }

    auto* raw_ctx = static_cast<SSL_CTX*>(open_ctx);
    auto* raw_ssl = static_cast<SSL*>(open_ssl);
    auto cleanup_tls = [&]() {
        SSL_shutdown(raw_ssl);
        SSL_free(raw_ssl);
        SSL_CTX_free(raw_ctx);
        Http2WebSocketState::CloseSocketHandle(open_sock);
    };

    if (!negotiated_h2) {
        const s32 cb_res = InvokePreSend(target_req_id, tls.libssl_ctx_id, cb_presend,
                                         cb_presend_arg, presend_done);
        cleanup_tls();
        if (cb_res < 0) {
            return cb_res;
        }
        out_fallback_to_http1 = true;
        return ORBIS_OK;
    }
    sock = open_sock;

    nghttp2_session_callbacks* cbs = nullptr;
    nghttp2_session_callbacks_new(&cbs);
    nghttp2_session_callbacks_set_on_begin_headers_callback(
        cbs, [](nghttp2_session* sess, const nghttp2_frame* frame, void*) -> int {
            if (frame->hd.type == NGHTTP2_HEADERS && (frame->headers.cat == NGHTTP2_HCAT_RESPONSE ||
                                                      frame->headers.cat == NGHTTP2_HCAT_HEADERS)) {
                if (auto* st = static_cast<H2StreamSubmission*>(
                        nghttp2_session_get_stream_user_data(sess, frame->hd.stream_id))) {
                    st->header_blocks++;
                    st->received_any = true;
                }
            }
            return 0;
        });
    nghttp2_session_callbacks_set_on_header_callback(
        cbs,
        [](nghttp2_session* sess, const nghttp2_frame* frame, const uint8_t* name, size_t namelen,
           const uint8_t* value, size_t valuelen, uint8_t, void*) -> int {
            if (frame->hd.type != NGHTTP2_HEADERS) {
                return 0;
            }
            auto* st = static_cast<H2StreamSubmission*>(
                nghttp2_session_get_stream_user_data(sess, frame->hd.stream_id));
            if (!st) {
                return 0;
            }
            const std::string_view nsv(reinterpret_cast<const char*>(name), namelen);
            const std::string_view vsv(reinterpret_cast<const char*>(value), valuelen);
            if (nsv == ":status") {
                s32 parsed_status = 0;
                for (char c : vsv) {
                    if (!std::isdigit(static_cast<unsigned char>(c))) {
                        break;
                    }
                    parsed_status = parsed_status * 10 + (c - '0');
                }
                st->result.status_code = parsed_status;
                return 0;
            }
            if (!nsv.empty() && nsv.front() == ':') {
                return 0;
            }
            if (st->header_blocks <= 1) {
                st->result.resp_headers.emplace_back(std::string(nsv), std::string(vsv));
                if (EqualsInsensitive(nsv, "set-cookie")) {
                    st->result.set_cookies.emplace_back(st->hop_url, std::string(vsv));
                } else if (EqualsInsensitive(nsv, "content-encoding") &&
                           EqualsInsensitive(Http2CookieBox::Trim(vsv), "gzip")) {
                    st->is_gzip = true;
                }
            } else {
                st->result.trailers_blob += nsv;
                st->result.trailers_blob += ": ";
                st->result.trailers_blob += vsv;
                st->result.trailers_blob += "\r\n";
            }
            return 0;
        });
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(
        cbs,
        [](nghttp2_session* sess, uint8_t, int32_t stream_id, const uint8_t* data, size_t len,
           void*) -> int {
            auto* st = static_cast<H2StreamSubmission*>(
                nghttp2_session_get_stream_user_data(sess, stream_id));
            if (!st) {
                return 0;
            }
            st->received_any = true;
            st->result.raw_body.insert(st->result.raw_body.end(), data, data + len);
            if (st->live_published && len > 0) {
                if (auto req = st->owner_req.lock()) {
                    std::vector<u8> chunk;
                    const u8* push_ptr = data;
                    size_t push_len = len;
                    if (st->gzip_init) {
                        st->gzip_stream.next_in =
                            const_cast<Bytef*>(reinterpret_cast<const Bytef*>(data));
                        st->gzip_stream.avail_in = static_cast<uInt>(len);
                        std::array<u8, 16384> out_buf{};
                        while (st->gzip_stream.avail_in > 0) {
                            st->gzip_stream.next_out = out_buf.data();
                            st->gzip_stream.avail_out = static_cast<uInt>(out_buf.size());
                            const int zrc = inflate(&st->gzip_stream, Z_NO_FLUSH);
                            const size_t have = out_buf.size() - st->gzip_stream.avail_out;
                            if (have > 0) {
                                chunk.insert(chunk.end(), out_buf.data(), out_buf.data() + have);
                            }
                            if (zrc == Z_STREAM_END) {
                                break;
                            }
                            if (zrc != Z_OK && zrc != Z_BUF_ERROR) {
                                chunk.clear();
                                inflateEnd(&st->gzip_stream);
                                st->gzip_init = false;
                                break;
                            }
                        }
                        if (st->gzip_init) {
                            push_ptr = chunk.data();
                            push_len = chunk.size();
                        }
                    }
                    if (push_len > 0) {
                        std::lock_guard<std::mutex> hlk(req->h2_stream_mutex);
                        req->h2_read_buffer.insert(req->h2_read_buffer.end(), push_ptr,
                                                   push_ptr + push_len);
                        req->h2_stream_cv.notify_all();
                    }
                }
            }
            return 0;
        });
    nghttp2_session_callbacks_set_on_frame_recv_callback(
        cbs, [](nghttp2_session* sess, const nghttp2_frame* frame, void* user_data) -> int {
            auto* conn = static_cast<Http2Connection*>(user_data);
            if (frame->hd.type == NGHTTP2_SETTINGS) {
                const uint32_t max_streams = nghttp2_session_get_remote_settings(
                    sess, NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
                conn->max_concurrent_streams.store(std::max<uint32_t>(1u, max_streams));
            } else if (frame->hd.type == NGHTTP2_GOAWAY) {
                conn->accepting_streams.store(false);
            } else if (frame->hd.type == NGHTTP2_HEADERS &&
                       (frame->headers.cat == NGHTTP2_HCAT_RESPONSE ||
                        frame->headers.cat == NGHTTP2_HCAT_HEADERS)) {
                auto* st = static_cast<H2StreamSubmission*>(
                    nghttp2_session_get_stream_user_data(sess, frame->hd.stream_id));
                if (st && st->header_blocks == 1 && st->allow_live_stream && !st->live_published &&
                    st->result.status_code != 0) {
                    const s32 s = st->result.status_code;
                    bool has_loc = false;
                    bool has_clen = false;
                    u64 clen = 0;
                    for (const auto& [k, v] : st->result.resp_headers) {
                        if (EqualsInsensitive(k, "location") && !v.empty()) {
                            has_loc = true;
                        } else if (EqualsInsensitive(k, "content-length") && !has_clen) {
                            u64 val = 0;
                            bool ok = !v.empty();
                            for (char ch : Http2CookieBox::Trim(v)) {
                                if (!std::isdigit(static_cast<unsigned char>(ch))) {
                                    ok = false;
                                    break;
                                }
                                val = val * 10 + static_cast<u64>(ch - '0');
                            }
                            if (ok) {
                                has_clen = true;
                                clen = val;
                            }
                        }
                    }
                    const bool is_redir =
                        st->auto_redirect &&
                        (s == 301 || s == 302 || s == 303 || s == 307 || s == 308) && has_loc;
                    const bool is_auth = st->may_retry_auth && (s == 401 || s == 407);
                    if (!is_redir && !is_auth) {
                        if (st->inflate_gzip && st->is_gzip && !st->gzip_init) {
                            st->gzip_stream = {};
                            if (inflateInit2(&st->gzip_stream, 16 + MAX_WBITS) == Z_OK) {
                                st->gzip_init = true;
                            }
                        }
                        std::string blob = fmt::format("HTTP/2.0 {}\r\n", s);
                        for (const auto& [k, v] : st->result.resp_headers) {
                            if (st->strip_gzip_headers && st->gzip_init &&
                                (EqualsInsensitive(k, "content-encoding") ||
                                 EqualsInsensitive(k, "content-length"))) {
                                continue;
                            }
                            blob += k + ": " + v + "\r\n";
                        }
                        blob += "\r\n";
                        if (auto req = st->owner_req.lock()) {
                            std::lock_guard<std::mutex> hlk(req->h2_stream_mutex);
                            req->h2_streaming_active = true;
                            req->h2_status_code = s;
                            req->h2_headers_blob = std::move(blob);
                            req->h2_has_content_length = has_clen && !st->gzip_init;
                            req->h2_content_length = clen;
                            req->h2_headers_ready = true;
                            req->h2_stream_cv.notify_all();
                        }
                        st->live_published = true;
                    }
                }
            }
            return 0;
        });
    nghttp2_session_callbacks_set_on_stream_close_callback(
        cbs,
        [](nghttp2_session* sess, int32_t stream_id, uint32_t error_code, void* user_data) -> int {
            (void)sess;
            auto* conn = static_cast<Http2Connection*>(user_data);
            std::shared_ptr<H2StreamSubmission> sub;
            {
                std::lock_guard<std::mutex> lk(conn->state_mutex);
                if (auto it = conn->active_streams.find(stream_id);
                    it != conn->active_streams.end()) {
                    sub = std::move(it->second);
                    conn->active_streams.erase(it);
                }
            }
            if (!sub) {
                return 0;
            }
            if (error_code == 0 && !sub->result.trailers_blob.empty()) {
                sub->result.trailers_blob += "\r\n";
            }
            if (sub->gzip_init) {
                inflateEnd(&sub->gzip_stream);
                sub->gzip_init = false;
            }
            const s32 err = sub->aborted.load()
                                ? ORBIS_HTTP2_ERROR_ABORTED
                                : (error_code != 0 ? ORBIS_HTTP2_ERROR_BROKEN : ORBIS_OK);
            if (sub->live_published) {
                if (auto req = sub->owner_req.lock()) {
                    std::lock_guard<std::mutex> hlk(req->h2_stream_mutex);
                    req->h2_stream_eof = true;
                    if (err < 0) {
                        req->h2_stream_err = err;
                    }
                    req->h2_stream_cv.notify_all();
                }
            }
            std::lock_guard<std::mutex> slk(sub->mutex);
            if (!sub->done) {
                sub->done = true;
                sub->result_err = err;
                sub->cv.notify_all();
            }
            return 0;
        });

    nghttp2_session* h2_sess = nullptr;
    nghttp2_session_client_new(&h2_sess, cbs, this);
    nghttp2_session_callbacks_del(cbs);
    if (!h2_sess) {
        cleanup_tls();
        return ORBIS_HTTP2_ERROR_OUT_OF_MEMORY;
    }

    const nghttp2_settings_entry iv[] = {
        {NGHTTP2_SETTINGS_ENABLE_PUSH, 0},
    };
    nghttp2_submit_settings(h2_sess, NGHTTP2_FLAG_NONE, iv, 1);

#ifndef _WIN32
    if (::pipe(wake_fds) == 0) {
        for (int fd : wake_fds) {
            const int flags = ::fcntl(fd, F_GETFL, 0);
            if (flags >= 0) {
                ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
            }
        }
    }
#endif
    ssl_ctx = raw_ctx;
    ssl = raw_ssl;
    session = h2_sess;
    io_thread = std::thread([self = shared_from_this()]() { self->IoLoop(); });
    return ORBIS_OK;
#endif
}

bool Http2Connection::FlushPendingSend(std::vector<u8>& write_pending, size_t& write_offset,
                                       bool& want_write) {
#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT) || !defined(ORBIS_HTTP2_WITH_NGHTTP2)
    (void)write_pending;
    (void)write_offset;
    (void)want_write;
    return false;
#else
    auto* raw_ssl = static_cast<SSL*>(ssl);
    auto* h2_sess = static_cast<nghttp2_session*>(session);
    want_write = false;

    auto drain_buf = [&]() -> bool {
        while (write_offset < write_pending.size()) {
            const int w = SSL_write(raw_ssl, write_pending.data() + write_offset,
                                    static_cast<int>(write_pending.size() - write_offset));
            if (w > 0) {
                write_offset += static_cast<size_t>(w);
            } else {
                const int err = SSL_get_error(raw_ssl, w);
                if (err == SSL_ERROR_WANT_WRITE) {
                    want_write = true;
                    return true;
                }
                if (err == SSL_ERROR_WANT_READ) {
                    return true;
                }
                return false;
            }
        }
        write_pending.clear();
        write_offset = 0;
        return true;
    };

    if (!drain_buf()) {
        return false;
    }
    if (want_write) {
        return true;
    }

    while (true) {
        const uint8_t* out_data = nullptr;
        const nghttp2_ssize n = nghttp2_session_mem_send2(h2_sess, &out_data);
        if (n < 0) {
            return false;
        }
        if (n == 0) {
            return true;
        }
        write_pending.assign(out_data, out_data + n);
        write_offset = 0;
        if (!drain_buf()) {
            return false;
        }
        if (want_write) {
            return true;
        }
    }
#endif
}

bool Http2Connection::DrainIncoming(bool& want_write_for_read) {
#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT) || !defined(ORBIS_HTTP2_WITH_NGHTTP2)
    (void)want_write_for_read;
    return false;
#else
    auto* raw_ssl = static_cast<SSL*>(ssl);
    auto* h2_sess = static_cast<nghttp2_session*>(session);
    want_write_for_read = false;
    std::array<uint8_t, 16384> recv_buf{};
    for (int iter = 0; iter < 32; ++iter) {
        const int r = SSL_read(raw_ssl, recv_buf.data(), static_cast<int>(recv_buf.size()));
        if (r > 0) {
            const nghttp2_ssize proc =
                nghttp2_session_mem_recv2(h2_sess, recv_buf.data(), static_cast<size_t>(r));
            if (proc < 0) {
                return false;
            }
            if (SSL_pending(raw_ssl) <= 0) {
                break;
            }
        } else if (r == 0) {
            return false;
        } else {
            const int err = SSL_get_error(raw_ssl, r);
            if (err == SSL_ERROR_WANT_READ) {
                return true;
            }
            if (err == SSL_ERROR_WANT_WRITE) {
                want_write_for_read = true;
                return true;
            }
            return false;
        }
    }
    return true;
#endif
}

void Http2Connection::IoLoop() {
#if defined(CPPHTTPLIB_OPENSSL_SUPPORT) && defined(ORBIS_HTTP2_WITH_NGHTTP2)
    auto* raw_ctx = static_cast<SSL_CTX*>(ssl_ctx);
    auto* raw_ssl = static_cast<SSL*>(ssl);
    auto* h2_sess = static_cast<nghttp2_session*>(session);

    const u32 recv_timeout_ms =
        recv_timeout_us == 0 ? 120000u : std::max<u32>(1u, (recv_timeout_us + 999u) / 1000u);
    auto last_activity = std::chrono::steady_clock::now();
    std::vector<u8> write_pending;
    size_t write_offset = 0;
    s32 terminal_err = ORBIS_HTTP2_ERROR_BROKEN;

    while (!shutdown_requested.load()) {
        std::vector<std::shared_ptr<H2StreamSubmission>> new_subs;
        std::vector<std::pair<int32_t, std::shared_ptr<H2StreamSubmission>>> abort_subs;
        {
            std::lock_guard<std::mutex> lk(state_mutex);
            while (!pending_submits.empty()) {
                new_subs.push_back(std::move(pending_submits.front()));
                pending_submits.pop_front();
            }
            for (const auto& [sid, sub] : active_streams) {
                if (sub->aborted.load() && !sub->rst_sent) {
                    sub->rst_sent = true;
                    abort_subs.emplace_back(sid, sub);
                }
            }
        }

        if (!new_subs.empty() || !abort_subs.empty()) {
            last_activity = std::chrono::steady_clock::now();
        }

        for (auto& sub : new_subs) {
            if (sub->aborted.load() || !accepting_streams.load()) {
                std::lock_guard<std::mutex> slk(sub->mutex);
                if (!sub->done) {
                    sub->done = true;
                    sub->result_err =
                        sub->aborted.load() ? ORBIS_HTTP2_ERROR_ABORTED : ORBIS_HTTP2_ERROR_BROKEN;
                    sub->cv.notify_all();
                }
                continue;
            }
            std::vector<nghttp2_nv> nva;
            nva.reserve(4 + sub->headers.size());
            auto add_nv = [&](std::string_view k, std::string_view v) {
                nva.push_back(nghttp2_nv{
                    reinterpret_cast<uint8_t*>(const_cast<char*>(k.data())),
                    reinterpret_cast<uint8_t*>(const_cast<char*>(v.data())),
                    k.size(),
                    v.size(),
                    NGHTTP2_NV_FLAG_NONE,
                });
            };
            add_nv(":method", sub->method);
            add_nv(":scheme", "https");
            add_nv(":authority", sub->authority);
            add_nv(":path", sub->path);
            for (const auto& [k, v] : sub->headers) {
                add_nv(k, v);
            }

            nghttp2_data_provider2 data_prd{};
            const nghttp2_data_provider2* data_prd_ptr = nullptr;
            bool send_body = false;
            {
                std::lock_guard<std::mutex> slk(sub->mutex);
                send_body = sub->has_body || !sub->req_body.empty();
            }
            if (send_body) {
                data_prd.source.ptr = sub.get();
                data_prd.read_callback = [](nghttp2_session*, int32_t, uint8_t* buf, size_t length,
                                            uint32_t* data_flags, nghttp2_data_source* source,
                                            void*) -> nghttp2_ssize {
                    auto* st = static_cast<H2StreamSubmission*>(source->ptr);
                    std::lock_guard<std::mutex> slk(st->mutex);
                    const size_t avail = st->req_body.size() - st->body_offset;
                    if (avail == 0) {
                        if (st->upload_eof) {
                            *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                            return 0;
                        }
                        return NGHTTP2_ERR_DEFERRED;
                    }
                    const size_t to_copy = std::min(avail, length);
                    std::memcpy(buf, st->req_body.data() + st->body_offset, to_copy);
                    st->body_offset += to_copy;
                    if (st->body_offset >= st->req_body.size() && st->upload_eof) {
                        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
                    }
                    return static_cast<nghttp2_ssize>(to_copy);
                };
                data_prd_ptr = &data_prd;
            }

            {
                std::lock_guard<std::mutex> lk(state_mutex);
                const int32_t sid = nghttp2_submit_request2(h2_sess, nullptr, nva.data(),
                                                            nva.size(), data_prd_ptr, sub.get());
                if (sid < 0) {
                    std::lock_guard<std::mutex> slk(sub->mutex);
                    if (!sub->done) {
                        sub->done = true;
                        sub->result_err = ORBIS_HTTP2_ERROR_UNKNOWN;
                        sub->cv.notify_all();
                    }
                } else {
                    sub->stream_id = sid;
                    active_streams.emplace(sid, sub);
                }
            }
        }

        for (auto& [sid, sub] : abort_subs) {
            nghttp2_submit_rst_stream(h2_sess, NGHTTP2_FLAG_NONE, sid, NGHTTP2_CANCEL);
            std::lock_guard<std::mutex> slk(sub->mutex);
            if (!sub->done) {
                sub->done = true;
                sub->result_err = ORBIS_HTTP2_ERROR_ABORTED;
                sub->cv.notify_all();
            }
        }

        {
            std::lock_guard<std::mutex> lk(state_mutex);
            for (const auto& [sid, sub] : active_streams) {
                std::lock_guard<std::mutex> slk(sub->mutex);
                if (sub->body_offset < sub->req_body.size() ||
                    ((sub->has_body || !sub->req_body.empty()) && sub->upload_eof)) {
                    nghttp2_session_resume_data(h2_sess, sid);
                }
            }
        }

        bool want_write = false;
        if (!FlushPendingSend(write_pending, write_offset, want_write)) {
            break;
        }

        bool has_active = false;
        {
            std::lock_guard<std::mutex> lk(state_mutex);
            has_active = !active_streams.empty() || !pending_submits.empty();
        }
        const auto now = std::chrono::steady_clock::now();
        const auto idle_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_activity).count();
        if (!has_active && (!accepting_streams.load() || idle_ms >= 60000)) {
            nghttp2_session_terminate_session(h2_sess, NGHTTP2_NO_ERROR);
            FlushPendingSend(write_pending, write_offset, want_write);
            break;
        }
        if (has_active && idle_ms >= static_cast<s64>(recv_timeout_ms)) {
            terminal_err = ORBIS_HTTP2_ERROR_TIMEOUT;
            break;
        }

        if (SSL_pending(raw_ssl) <= 0) {
            u32 wait_ms = has_active ? std::min<u32>(recv_timeout_ms, 5000u) : 5000u;
#ifdef _WIN32
            if (!has_active || wait_ms > 10u) {
                wait_ms = 10u;
            }
            WSAPOLLFD pfds[1]{};
            pfds[0].fd = sock;
            pfds[0].events = POLLIN | (want_write ? POLLOUT : 0);
            const int prc = ::WSAPoll(pfds, 1, static_cast<int>(wait_ms));
            if (prc < 0) {
                break;
            }
            if (prc == 0) {
                continue;
            }
#else
            struct pollfd pfds[2]{};
            pfds[0].fd = sock;
            pfds[0].events = POLLIN | (want_write ? POLLOUT : 0);
            nfds_t nfds = 1;
            if (wake_fds[0] >= 0) {
                pfds[1].fd = wake_fds[0];
                pfds[1].events = POLLIN;
                nfds = 2;
            }
            const int prc = ::poll(pfds, nfds, static_cast<int>(wait_ms));
            if (prc < 0) {
                if (errno == EINTR) {
                    continue;
                }
                break;
            }
            if (nfds == 2 && (pfds[1].revents & POLLIN) != 0) {
                char drain[64];
                while (::read(wake_fds[0], drain, sizeof(drain)) > 0) {
                }
            }
            if (prc == 0 || (pfds[0].revents & (POLLIN | POLLOUT | POLLERR | POLLHUP)) == 0) {
                continue;
            }
#endif
        }

        bool want_write_for_read = false;
        if (!DrainIncoming(want_write_for_read)) {
            break;
        }
        last_activity = std::chrono::steady_clock::now();
        if (!FlushPendingSend(write_pending, write_offset, want_write)) {
            break;
        }
        if (nghttp2_session_want_read(h2_sess) == 0 && nghttp2_session_want_write(h2_sess) == 0 &&
            write_offset >= write_pending.size()) {
            break;
        }
    }

    dead.store(true);
    accepting_streams.store(false);
    {
        std::lock_guard<std::mutex> clock(g_http2_conn_mutex);
        std::erase_if(g_http2_connections, [this](const auto& ptr) { return ptr.get() == this; });
    }
    FailAllStreams(shutdown_requested.load() ? ORBIS_HTTP2_ERROR_ABORTED : terminal_err);
    nghttp2_session_del(h2_sess);
    session = nullptr;
    SSL_shutdown(raw_ssl);
    SSL_free(raw_ssl);
    SSL_CTX_free(raw_ctx);
    ssl = nullptr;
    ssl_ctx = nullptr;
#ifdef _WIN32
    if (sock != INVALID_SOCKET) {
        ::closesocket(sock);
        sock = INVALID_SOCKET;
    }
#else
    if (sock >= 0) {
        ::close(sock);
        sock = -1;
    }
    for (int& fd : wake_fds) {
        if (fd >= 0) {
            ::close(fd);
            fd = -1;
        }
    }
#endif
#endif
}

s32 Http2Connection::SubmitAndWait(const std::shared_ptr<H2StreamSubmission>& sub,
                                   bool& out_retryable) {
    out_retryable = false;
    {
        std::lock_guard<std::mutex> lk(state_mutex);
        if (dead.load() || !accepting_streams.load()) {
            out_retryable = true;
            return ORBIS_HTTP2_ERROR_BROKEN;
        }
        pending_submits.push_back(sub);
    }
    Wake();

    std::unique_lock<std::mutex> slk(sub->mutex);
    sub->cv.wait(slk, [&]() { return sub->done || sub->aborted.load(); });
    if (sub->aborted.load() && !sub->done) {
        return ORBIS_HTTP2_ERROR_ABORTED;
    }
    if (sub->result_err < 0) {
        if (!sub->received_any && sub->result_err == ORBIS_HTTP2_ERROR_BROKEN) {
            out_retryable = true;
        }
        return sub->result_err;
    }
    return ORBIS_OK;
}

s32 Http2RequestInfo::TryDispatchHttp2WithAlpn(
    s32 target_req_id, const std::vector<u8>& dispatch_body,
    const std::shared_ptr<H2StreamSubmission>& streaming_sub, bool& out_fallback_to_http1) {
    out_fallback_to_http1 = false;

    OrbisHttp2PreSendCallback cb_presend = nullptr;
    void* cb_presend_arg = nullptr;
    s32 req_http_ver = ORBIS_HTTP2_VERSION_2_0;
    std::string req_server_name;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        cb_presend = presend_cb;
        cb_presend_arg = presend_user_arg;
        req_http_ver = http_ver;
        req_server_name = domain_override;
    }

    int ctx_id_http = 0;
    int tmpl_id_http = 0;
    int method = Libraries::Http::ORBIS_HTTP_METHOD_GET;
    std::string method_str;
    std::string scheme;
    std::string host;
    u16 port = 0;
    std::string path;
    std::string content_type;
    std::vector<std::pair<std::string, std::string>> merged_headers;
    Libraries::Http::HttpTlsConfig tls;
    if (!Libraries::Http::GetRequestDispatchConfig(target_req_id, ctx_id_http, tmpl_id_http, method,
                                                   method_str, scheme, host, port, path,
                                                   content_type, merged_headers, tls)) {
        if (cb_presend) {
            OrbisHttp2PreSendCallbackData cb_data{};
            const s32 cb_res = cb_presend(target_req_id, 0, &cb_data, cb_presend_arg);
            if (cb_res < 0) {
                return cb_res;
            }
        }
        out_fallback_to_http1 = true;
        return ORBIS_OK;
    }

#if !defined(CPPHTTPLIB_OPENSSL_SUPPORT) || !defined(ORBIS_HTTP2_WITH_NGHTTP2)
    if (cb_presend) {
        OrbisHttp2PreSendCallbackData cb_data{};
        const s32 cb_res = cb_presend(target_req_id, tls.libssl_ctx_id, &cb_data, cb_presend_arg);
        if (cb_res < 0) {
            return cb_res;
        }
    }
    out_fallback_to_http1 = true;
    return ORBIS_OK;
#else
    if (req_http_ver != ORBIS_HTTP2_VERSION_2_0 || scheme != "https" ||
        !EmulatorSettings.IsConnectedToNetwork()) {
        if (cb_presend) {
            OrbisHttp2PreSendCallbackData cb_data{};
            const s32 cb_res =
                cb_presend(target_req_id, tls.libssl_ctx_id, &cb_data, cb_presend_arg);
            if (cb_res < 0) {
                return cb_res;
            }
        }
        out_fallback_to_http1 = true;
        return ORBIS_OK;
    }

    auto method_name = [](s32 m, const std::string& custom) -> std::string {
        switch (m) {
        case Libraries::Http::ORBIS_HTTP_METHOD_GET:
            return "GET";
        case Libraries::Http::ORBIS_HTTP_METHOD_POST:
            return "POST";
        case Libraries::Http::ORBIS_HTTP_METHOD_HEAD:
            return "HEAD";
        case Libraries::Http::ORBIS_HTTP_METHOD_OPTIONS:
            return "OPTIONS";
        case Libraries::Http::ORBIS_HTTP_METHOD_PUT:
            return "PUT";
        case Libraries::Http::ORBIS_HTTP_METHOD_DELETE:
            return "DELETE";
        case Libraries::Http::ORBIS_HTTP_METHOD_TRACE:
            return "TRACE";
        case Libraries::Http::ORBIS_HTTP_METHOD_CONNECT:
            return "CONNECT";
        case Libraries::Http::ORBIS_HTTP_METHOD_CUSTOM:
            return custom.empty() ? "PATCH" : custom;
        default:
            return "GET";
        }
    };

    std::vector<u8> req_body = dispatch_body;
    bool presend_done = false;
    bool used_http_auth = false;
    int redirect_depth = 0;
    constexpr int kMaxRedirects = 5;

    for (int hop = 0; hop <= kMaxRedirects + 2; ++hop) {
        if (aborted_flag.load()) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }

        if (redirect_depth < kMaxRedirects && tls.auto_redirect &&
            tls.cache_redirected_connection) {
            std::string to_scheme;
            std::string to_host;
            u16 to_port = 0;
            std::string to_path;
            if (Libraries::Http::LookupHttp301Redirect(ctx_id_http, scheme, host, port, path,
                                                       to_scheme, to_host, to_port, to_path)) {
                scheme = std::move(to_scheme);
                host = std::move(to_host);
                port = to_port;
                path = std::move(to_path);
                redirect_depth++;
                continue;
            }
        }

        if (scheme != "https") {
            if (!presend_done && cb_presend) {
                presend_done = true;
                OrbisHttp2PreSendCallbackData cb_data{};
                const s32 cb_res =
                    cb_presend(target_req_id, tls.libssl_ctx_id, &cb_data, cb_presend_arg);
                if (cb_res < 0) {
                    return cb_res;
                }
            }
            out_fallback_to_http1 = true;
            return ORBIS_OK;
        }

        tls.server_name = req_server_name;

        Http2ConnKey conn_key;
        conn_key.ctx_id = ctx_id_http;
        conn_key.tmpl_id = tmpl_id_http;
        conn_key.host = host;
        conn_key.port = port;
        conn_key.server_name = req_server_name;
        conn_key.proxy_host = tls.proxy_host;
        conn_key.proxy_port = tls.proxy_port;
        conn_key.proxy_username = tls.proxy_username;
        conn_key.ssl_flags = tls.ssl_flags;
        conn_key.chosen_ssl_version =
            tls.min_ssl_version != 0 ? tls.min_ssl_version : tls.ssl_version;
        conn_key.ctx_loaded_certs = tls.ctx_loaded_certs;
        conn_key.ca_certs_der = tls.ca_certs_der;
        conn_key.client_cert_der = tls.client_cert_der;
        conn_key.client_key_der = tls.client_key_der;
        conn_key.ssl_cb = tls.ssl_cb;
        conn_key.ssl_user_arg = tls.ssl_user_arg;

        const bool default_port = (port == 443);
        const std::string base_url = default_port ? fmt::format("https://{}", host)
                                                  : fmt::format("https://{}:{}", host, port);
        std::string authority_val = default_port ? host : fmt::format("{}:{}", host, port);
        std::vector<std::pair<std::string, std::string>> h2_hdrs;
        bool has_accept_encoding = false;
        for (const auto& [k, v] : merged_headers) {
            std::string lower_k = Http2CookieBox::Lower(Http2CookieBox::Trim(k));
            if (lower_k.empty() || lower_k.front() == ':' || lower_k == "connection" ||
                lower_k == "keep-alive" || lower_k == "proxy-connection" ||
                lower_k == "transfer-encoding" || lower_k == "upgrade") {
                continue;
            }
            if (lower_k == "host") {
                authority_val = std::string(Http2CookieBox::Trim(v));
                continue;
            }
            if (lower_k == "accept-encoding") {
                has_accept_encoding = true;
            }
            h2_hdrs.emplace_back(std::move(lower_k), std::string(Http2CookieBox::Trim(v)));
        }
        if (tls.accept_encoding_gzip && !has_accept_encoding) {
            h2_hdrs.emplace_back("accept-encoding", "gzip");
        }

        if (hop > 0 && streaming_sub) {
            std::unique_lock<std::mutex> slk(streaming_sub->mutex);
            streaming_sub->cv.wait(
                slk, [&]() { return streaming_sub->upload_eof || aborted_flag.load(); });
            if (aborted_flag.load()) {
                return ORBIS_HTTP2_ERROR_ABORTED;
            }
            req_body = streaming_sub->req_body;
        }

        H2HopResult h2_state;
        s32 hop_rc = ORBIS_OK;
        for (int conn_attempt = 0; conn_attempt < 2; ++conn_attempt) {
            std::shared_ptr<Http2Connection> conn;
            bool reused_conn = false;
            {
                std::lock_guard<std::mutex> clock(g_http2_conn_mutex);
                for (const auto& c : g_http2_connections) {
                    if (!c->dead.load() && c->accepting_streams.load() &&
                        c->in_flight.load() < c->max_concurrent_streams.load() &&
                        c->key == conn_key) {
                        conn = c;
                        conn->in_flight.fetch_add(1);
                        reused_conn = true;
                        break;
                    }
                }
            }

            if (!conn) {
                conn = std::make_shared<Http2Connection>(conn_key);
                bool fallback_h1 = false;
                const s32 init_rc = conn->ConnectAndNegotiate(
                    target_req_id, tls, cb_presend, cb_presend_arg, presend_done, fallback_h1);
                if (init_rc < 0) {
                    return init_rc;
                }
                if (fallback_h1) {
                    out_fallback_to_http1 = true;
                    return ORBIS_OK;
                }
                conn->in_flight.store(1);
                {
                    std::lock_guard<std::mutex> clock(g_http2_conn_mutex);
                    g_http2_connections.push_back(conn);
                }
                {
                    std::lock_guard<std::mutex> lock(g_http2_mutex);
                    if (auto cit = g_http2_contexts.find(ctx_id_http);
                        cit != g_http2_contexts.end()) {
                        cit->second->UpdatePoolStatsLocked();
                    }
                }
            }

            const s32 pre_rc = conn->InvokePreSend(target_req_id, tls.libssl_ctx_id, cb_presend,
                                                   cb_presend_arg, presend_done);
            if (pre_rc < 0) {
                conn->in_flight.fetch_sub(1);
                return pre_rc;
            }

            std::shared_ptr<H2StreamSubmission> sub;
            if (hop == 0 && conn_attempt == 0 && streaming_sub) {
                sub = streaming_sub;
            } else {
                sub = std::make_shared<H2StreamSubmission>();
                if (hop == 0 && streaming_sub) {
                    std::lock_guard<std::mutex> slk(streaming_sub->mutex);
                    sub->req_body = streaming_sub->req_body;
                    sub->has_body = streaming_sub->has_body;
                    sub->upload_eof = streaming_sub->upload_eof;
                } else {
                    sub->req_body = req_body;
                    sub->has_body = !req_body.empty();
                    sub->upload_eof = true;
                }
            }
            sub->target_req_id = target_req_id;
            sub->hop_url = base_url + path;
            sub->method = method_name(method, method_str);
            sub->authority = authority_val;
            sub->path = path;
            sub->headers = h2_hdrs;
            sub->owner_req = weak_from_this();
            sub->allow_live_stream = true;
            sub->auto_redirect = tls.auto_redirect && (redirect_depth < kMaxRedirects);
            sub->may_retry_auth = !used_http_auth && tls.auth_enabled && tls.auth_info_cb;
            sub->inflate_gzip = tls.inflate_gzip;
            sub->strip_gzip_headers = (strip_gzip_response_headers != 0);
            {
                std::lock_guard<std::mutex> lock(g_http2_mutex);
                if (aborted) {
                    conn->in_flight.fetch_sub(1);
                    return ORBIS_HTTP2_ERROR_ABORTED;
                }
                active_connection = conn;
                active_submission = sub;
            }

            bool retryable = false;
            hop_rc = conn->SubmitAndWait(sub, retryable);
            {
                std::lock_guard<std::mutex> lock(g_http2_mutex);
                active_connection.reset();
                active_submission.reset();
            }
            conn->in_flight.fetch_sub(1);

            if (hop_rc == ORBIS_OK) {
                h2_state = std::move(sub->result);
                break;
            }
            if (reused_conn && retryable && conn_attempt == 0 && !aborted_flag.load()) {
                continue;
            }
            Libraries::Http::StoreExternalHttpResponse(target_req_id, 0, {}, {}, {}, "",
                                                       ORBIS_HTTP_ERROR_BROKEN, 0, 0);
            return hop_rc;
        }
        if (hop_rc < 0) {
            return hop_rc;
        }

        if (!used_http_auth && tls.auth_enabled && tls.auth_info_cb &&
            (h2_state.status_code == 401 || h2_state.status_code == 407)) {
            const bool is_proxy_auth = (h2_state.status_code == 407);
            const std::string_view chall_hdr =
                is_proxy_auth ? "proxy-authenticate" : "www-authenticate";
            std::string challenge;
            for (const auto& [k, v] : h2_state.resp_headers) {
                if (EqualsInsensitive(k, chall_hdr)) {
                    challenge = v;
                    break;
                }
            }
            std::string auth_hdr_name;
            std::string auth_hdr_val;
            if (!challenge.empty() &&
                Libraries::Http::BuildHttpAuthHeader(target_req_id, tls, is_proxy_auth, challenge,
                                                     method_name(method, method_str), path,
                                                     auth_hdr_name, auth_hdr_val)) {
                merged_headers.erase(std::remove_if(merged_headers.begin(), merged_headers.end(),
                                                    [&](const auto& kv) {
                                                        return EqualsInsensitive(kv.first,
                                                                                 auth_hdr_name);
                                                    }),
                                     merged_headers.end());
                merged_headers.emplace_back(std::move(auth_hdr_name), std::move(auth_hdr_val));
                used_http_auth = true;
                continue;
            }
        }

        bool is_redirect = false;
        if (tls.auto_redirect && redirect_depth < kMaxRedirects) {
            std::string location;
            for (const auto& [k, v] : h2_state.resp_headers) {
                if (EqualsInsensitive(k, "location")) {
                    location = v;
                    break;
                }
            }
            std::string next_scheme;
            std::string next_host;
            u16 next_port = 0;
            std::string next_path;
            s32 next_method = method;
            if (!location.empty() &&
                Libraries::Http::ResolveHttpRedirect(
                    scheme, host, port, location, h2_state.status_code, method, next_scheme,
                    next_host, next_port, next_path, next_method)) {
                if (tls.redirect_cb) {
                    const int cb_res =
                        tls.redirect_cb(target_req_id, h2_state.status_code, &next_method,
                                        location.c_str(), tls.redirect_user_arg);
                    if (cb_res < 0) {
                        return ORBIS_HTTP2_ERROR_ABORTED;
                    }
                }
                if (h2_state.status_code == 301 && tls.cache_redirected_connection) {
                    Libraries::Http::CacheHttp301Redirect(ctx_id_http, scheme, host, port, path,
                                                          next_scheme, next_host, next_port,
                                                          next_path);
                }
                if (h2_state.status_code == 303 &&
                    method != Libraries::Http::ORBIS_HTTP_METHOD_HEAD) {
                    req_body.clear();
                    merged_headers.erase(
                        std::remove_if(merged_headers.begin(), merged_headers.end(),
                                       [](const auto& kv) {
                                           return EqualsInsensitive(kv.first, "content-type") ||
                                                  EqualsInsensitive(kv.first, "content-length");
                                       }),
                        merged_headers.end());
                }
                scheme = std::move(next_scheme);
                host = std::move(next_host);
                port = next_port;
                path = std::move(next_path);
                method = next_method;
                redirect_depth++;
                used_http_auth = false;
                is_redirect = true;
            }
        }
        if (is_redirect) {
            continue;
        }

        Libraries::Http::StoreExternalHttpResponse(
            target_req_id, h2_state.status_code, h2_state.raw_body, h2_state.resp_headers,
            h2_state.set_cookies, h2_state.trailers_blob, ORBIS_OK, 0, 0);
        FinalizeResponseMetadata(target_req_id);
        return ORBIS_OK;
    }

    return ORBIS_HTTP2_ERROR_NETWORK;
#endif
}

s32 Http2RequestInfo::ExecuteDispatch(s32 target_req_id, const std::vector<u8>& dispatch_body,
                                      const std::shared_ptr<H2StreamSubmission>& streaming_sub) {
    OrbisHttp2CookieSendCallback cb_cookie_send = nullptr;
    void* cb_cookie_send_arg = nullptr;
    s32 cookie_box_id = 0;
    s32 owner_ctx_id = -1;
    u32 wait_timeout_us = 0;
    std::string req_url;
    std::string req_domain_override;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        cb_cookie_send = cookie_send_cb;
        cb_cookie_send_arg = cookie_send_user_arg;
        owner_ctx_id = ctx_id;
        wait_timeout_us = connection_wait_timeout_us;
        if (auto it = g_tmpl_or_req_to_cookie_box.find(target_req_id);
            it != g_tmpl_or_req_to_cookie_box.end()) {
            cookie_box_id = it->second;
        }
        req_url = url;
        req_domain_override = domain_override;
    }

    std::shared_ptr<Http2Context> ctx_ptr;
    if (!is_websocket && owner_ctx_id >= 0) {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_http2_contexts.find(owner_ctx_id); it != g_http2_contexts.end()) {
            ctx_ptr = it->second;
        }
    }
    struct ActiveSlotGuard {
        std::shared_ptr<Http2Context> ctx;
        bool acquired{false};
        ~ActiveSlotGuard() {
            if (acquired && ctx) {
                {
                    std::lock_guard<std::mutex> lk(ctx->slot_mutex);
                    if (ctx->active_requests > 0) {
                        ctx->active_requests--;
                    }
                }
                ctx->slot_cv.notify_one();
            }
        }
    } slot_guard{ctx_ptr, false};

    if (ctx_ptr) {
        std::unique_lock<std::mutex> slk(ctx_ptr->slot_mutex);
        auto ready = [&]() {
            return aborted_flag.load() || ctx_ptr->active_requests < ctx_ptr->max_requests;
        };
        if (wait_timeout_us > 0) {
            if (!ctx_ptr->slot_cv.wait_for(slk, std::chrono::microseconds(wait_timeout_us),
                                           ready)) {
                return ORBIS_HTTP2_ERROR_TIMED_OUT;
            }
        } else {
            ctx_ptr->slot_cv.wait(slk, ready);
        }
        if (aborted_flag.load()) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        ctx_ptr->active_requests++;
        slot_guard.acquired = true;
    }

    if (!is_websocket && Libraries::Http::GetRequestEffectiveUrl(target_req_id, req_url)) {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        url = req_url;
    }

    if (!req_domain_override.empty() && !is_websocket) {
        bool has_explicit_host = false;
        {
            std::lock_guard<std::mutex> lock(g_http2_mutex);
            has_explicit_host = std::any_of(headers.begin(), headers.end(), [](const auto& kv) {
                return EqualsInsensitive(kv.first, "Host");
            });
        }
        if (!has_explicit_host) {
            Libraries::Http::sceHttpAddRequestHeader(target_req_id, "Host",
                                                     req_domain_override.c_str(),
                                                     Libraries::Http::ORBIS_HTTP_HEADER_OVERWRITE);
        }
    }

    if (cookie_box_id != 0) {
        std::string cookie_url = req_url;
        if (!req_domain_override.empty()) {
            if (const auto parsed = ParseUrlParts(cookie_url)) {
                cookie_url = fmt::format("{}://{}:{}{}", parsed->scheme, req_domain_override,
                                         parsed->port, parsed->path);
            }
        }
        if (const auto parsed = ParseUrlParts(cookie_url)) {
            std::string cookie_header;
            s32 qres = ORBIS_HTTP2_ERROR_NOT_FOUND;
            {
                std::lock_guard<std::mutex> lock(g_http2_mutex);
                if (auto* box = Http2CookieBox::ResolveLocked(cookie_box_id)) {
                    qres = box->QueryHeader(*parsed, cookie_header);
                }
            }
            if (qres == ORBIS_OK && !cookie_header.empty()) {
                if (cb_cookie_send) {
                    const s32 cb_res = cb_cookie_send(target_req_id, cookie_url.c_str(),
                                                      cookie_header.c_str(), cb_cookie_send_arg);
                    if (cb_res < 0) {
                        return cb_res;
                    }
                }
                if (is_websocket) {
                    std::lock_guard<std::mutex> lock(g_http2_mutex);
                    headers.emplace_back("Cookie", cookie_header);
                } else {
                    Libraries::Http::sceHttpAddRequestHeader(
                        target_req_id, "Cookie", cookie_header.c_str(),
                        Libraries::Http::ORBIS_HTTP_HEADER_OVERWRITE);
                }
            }
        }
    }

    if (is_websocket) {
        if (presend_cb) {
            OrbisHttp2PreSendCallbackData cb_data{};
            const s32 cb_res = presend_cb(target_req_id, 0, &cb_data, presend_user_arg);
            if (cb_res < 0) {
                return cb_res;
            }
        }
        return ConnectWebSocket(target_req_id);
    }

    bool fallback_to_http1 = false;
    const s32 h2_res =
        TryDispatchHttp2WithAlpn(target_req_id, dispatch_body, streaming_sub, fallback_to_http1);
    if (!fallback_to_http1) {
        return h2_res;
    }

    std::vector<u8> full_body = dispatch_body;
    if (streaming_sub) {
        std::unique_lock<std::mutex> slk(streaming_sub->mutex);
        streaming_sub->cv.wait(slk,
                               [&]() { return streaming_sub->upload_eof || aborted_flag.load(); });
        if (aborted_flag.load()) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        full_body = streaming_sub->req_body;
    }

    const s32 start_res = TranslateHttpErrorToHttp2(Libraries::Http::sceHttpSendRequest(
        target_req_id, full_body.empty() ? nullptr : full_body.data(), full_body.size()));
    if (start_res < 0) {
        return start_res;
    }

    const s32 done_res =
        TranslateHttpErrorToHttp2(Libraries::Http::WaitForRequestCompletion(target_req_id));
    FinalizeResponseMetadata(target_req_id);
    return done_res;
}

s32 PS4_SYSV_ABI sceHttp2SendRequest(s32 req_id, const void* data, u64 size) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, size={}", req_id, size);
    std::shared_ptr<Http2RequestInfo> req_info;
    bool should_dispatch = false;
    bool wait_stream_dispatch = false;
    std::vector<u8> dispatch_body;

    const s32 stage_res = StageRequestSend(req_id, data, size, false, req_info, should_dispatch,
                                           wait_stream_dispatch, dispatch_body);
    if (stage_res < 0) {
        return stage_res;
    }
    if (wait_stream_dispatch) {
        std::unique_lock<std::mutex> dlk(req_info->dispatch_sync_mutex);
        req_info->dispatch_sync_cv.wait(
            dlk, [&]() { return req_info->dispatch_finished || req_info->aborted_flag.load(); });
        return req_info->aborted_flag.load() ? ORBIS_HTTP2_ERROR_ABORTED
                                             : req_info->dispatch_result;
    }
    if (!should_dispatch) {
        return ORBIS_OK;
    }

    const s32 result = req_info->ExecuteDispatch(req_id, dispatch_body);
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to send HTTP request, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2SendRequestAsync(s32 req_id, const void* data, u64 size,
                                          const OrbisHttp2UserEvent* user_event, void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, data={}, size={}, user_event={}", req_id,
              fmt::ptr(data), size, fmt::ptr(user_event));
    if (reserved != nullptr) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }

    std::shared_ptr<Http2RequestInfo> req_info;
    bool should_dispatch_http = false;
    bool wait_stream_dispatch = false;
    std::vector<u8> dispatch_body;

    const s32 stage_res = StageRequestSend(req_id, data, size, true, req_info, should_dispatch_http,
                                           wait_stream_dispatch, dispatch_body);
    if (stage_res < 0) {
        return stage_res;
    }
    {
        std::lock_guard<std::mutex> lk(req_info->event_mutex);
        req_info->active_async_workers++;
    }

    const bool has_user_event = (user_event != nullptr);
    const OrbisHttp2UserEvent copied_event = has_user_event ? *user_event : OrbisHttp2UserEvent{};

    std::thread([req_info, req_id, should_dispatch_http, wait_stream_dispatch,
                 body = std::move(dispatch_body), has_user_event, copied_event]() {
        s32 evt_result = ORBIS_OK;
        if (wait_stream_dispatch) {
            std::unique_lock<std::mutex> dlk(req_info->dispatch_sync_mutex);
            req_info->dispatch_sync_cv.wait(dlk, [&]() {
                return req_info->dispatch_finished || req_info->aborted_flag.load();
            });
            evt_result = req_info->aborted_flag.load() ? ORBIS_HTTP2_ERROR_ABORTED
                                                       : req_info->dispatch_result;
        } else if (should_dispatch_http) {
            evt_result = req_info->ExecuteDispatch(req_id, body);
            if (evt_result < 0) {
                LOG_ERROR(Lib_Http2, "sceHttp2SendRequestAsync failed, error = {:#x}", evt_result);
            }
        }
        req_info->PostAsyncEvent(ORBIS_HTTP2_ASYNC_EVENT_SEND_COMPLETE, req_id, evt_result,
                                 has_user_event, copied_event);
    }).detach();

    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetAuthEnabled(s32 tmpl_or_req_id, s32 enable) {
    LOG_DEBUG(Lib_Http2, "called id={}, enable={}", tmpl_or_req_id, enable);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetAuthEnabled(tmpl_or_req_id, enable));
}

s32 PS4_SYSV_ABI sceHttp2SetAuthInfoCallback(s32 tmpl_or_req_id, void* cb, void* user_arg) {
    LOG_DEBUG(Lib_Http2, "called id={}, cb={}, user_arg={}", tmpl_or_req_id, fmt::ptr(cb),
              fmt::ptr(user_arg));
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpSetAuthInfoCallback(
        tmpl_or_req_id, reinterpret_cast<Libraries::Http::OrbisHttpAuthInfoCallback>(cb),
        user_arg));
}

s32 PS4_SYSV_ABI sceHttp2SetAutoRedirect(s32 tmpl_or_req_id, s32 enable) {
    LOG_DEBUG(Lib_Http2, "called id={}, enable={}", tmpl_or_req_id, enable);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetAutoRedirect(tmpl_or_req_id, enable));
}

s32 PS4_SYSV_ABI sceHttp2SetConnectionWaitTimeOut(s32 tmpl_or_req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called id={}, timeout_us={}", tmpl_or_req_id, timeout_us);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    if (auto tit = g_templates_info.find(tmpl_or_req_id); tit != g_templates_info.end()) {
        tit->second.connection_wait_timeout_us = timeout_us;
        return ORBIS_OK;
    }
    if (auto rit = g_requests_info.find(tmpl_or_req_id); rit != g_requests_info.end()) {
        rit->second->connection_wait_timeout_us = timeout_us;
        return ORBIS_OK;
    }
    return ORBIS_HTTP2_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceHttp2SetConnectTimeOut(s32 tmpl_or_req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called id={}, timeout_us={}", tmpl_or_req_id, timeout_us);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id);
            it != g_requests_info.end() && it->second->is_websocket) {
            it->second->connect_timeout_us = timeout_us;
            return ORBIS_OK;
        }
    }
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetConnectTimeOut(tmpl_or_req_id, timeout_us));
}

s32 PS4_SYSV_ABI sceHttp2SetCookieBox(s32 tmpl_or_req_id, s32 cookie_box_id) {
    LOG_DEBUG(Lib_Http2, "called id={}, cookie_box_id={}", tmpl_or_req_id, cookie_box_id);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    if (!g_templates_info.contains(tmpl_or_req_id) && !g_requests_info.contains(tmpl_or_req_id)) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    if (cookie_box_id != 0 && !g_cookie_boxes.contains(cookie_box_id)) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    if (auto tit = g_templates_info.find(tmpl_or_req_id); tit != g_templates_info.end()) {
        tit->second.cookie_box_id = cookie_box_id;
    }
    if (cookie_box_id == 0) {
        g_tmpl_or_req_to_cookie_box.erase(tmpl_or_req_id);
    } else {
        g_tmpl_or_req_to_cookie_box[tmpl_or_req_id] = cookie_box_id;
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieMaxNum(s32 cookie_box_id, u32 max_num) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}, max_num={}", cookie_box_id, max_num);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_cookie_boxes.find(cookie_box_id);
    if (it == g_cookie_boxes.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second.max_num = max_num;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieMaxNumPerDomain(s32 cookie_box_id, u32 max_num) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}, max_num={}", cookie_box_id, max_num);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_cookie_boxes.find(cookie_box_id);
    if (it == g_cookie_boxes.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second.max_num_per_domain = max_num;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieMaxSize(s32 cookie_box_id, u64 max_size) {
    LOG_DEBUG(Lib_Http2, "called cookie_box_id={}, max_size={}", cookie_box_id, max_size);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_cookie_boxes.find(cookie_box_id);
    if (it == g_cookie_boxes.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second.max_size = max_size;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieRecvCallback(s32 tmpl_or_req_id, void* cb, void* user_arg) {
    LOG_DEBUG(Lib_Http2, "called id={}, cb={}, user_arg={}", tmpl_or_req_id, fmt::ptr(cb),
              fmt::ptr(user_arg));
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto fn = reinterpret_cast<OrbisHttp2CookieRecvCallback>(cb);
    if (auto tit = g_templates_info.find(tmpl_or_req_id); tit != g_templates_info.end()) {
        tit->second.cookie_recv_cb = fn;
        tit->second.cookie_recv_user_arg = user_arg;
        return ORBIS_OK;
    }
    if (auto rit = g_requests_info.find(tmpl_or_req_id); rit != g_requests_info.end()) {
        rit->second->cookie_recv_cb = fn;
        rit->second->cookie_recv_user_arg = user_arg;
        return ORBIS_OK;
    }
    return ORBIS_HTTP2_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceHttp2SetCookieSendCallback(s32 tmpl_or_req_id, void* cb, void* user_arg) {
    LOG_DEBUG(Lib_Http2, "called id={}, cb={}, user_arg={}", tmpl_or_req_id, fmt::ptr(cb),
              fmt::ptr(user_arg));
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto fn = reinterpret_cast<OrbisHttp2CookieSendCallback>(cb);
    if (auto tit = g_templates_info.find(tmpl_or_req_id); tit != g_templates_info.end()) {
        tit->second.cookie_send_cb = fn;
        tit->second.cookie_send_user_arg = user_arg;
        return ORBIS_OK;
    }
    if (auto rit = g_requests_info.find(tmpl_or_req_id); rit != g_requests_info.end()) {
        rit->second->cookie_send_cb = fn;
        rit->second->cookie_send_user_arg = user_arg;
        return ORBIS_OK;
    }
    return ORBIS_HTTP2_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceHttp2SetInflateGZIPEnabled(s32 tmpl_or_req_id, s32 enable) {
    LOG_DEBUG(Lib_Http2, "called id={}, enable={}", tmpl_or_req_id, enable);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetInflateGZIPEnabled(tmpl_or_req_id, enable));
}

s32 PS4_SYSV_ABI sceHttp2SetMinSslVersion(s32 tmpl_or_req_id, u32 version) {
    LOG_DEBUG(Lib_Http2, "called id={}, version={}", tmpl_or_req_id, version);
    if (version < 3 || version > 5) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpsSetMinSslVersion(tmpl_or_req_id, static_cast<int>(version)));
}

s32 PS4_SYSV_ABI sceHttp2SetPreSendCallback(s32 tmpl_id, OrbisHttp2PreSendCallback cb_func,
                                            void* user_arg) {
    LOG_DEBUG(Lib_Http2, "called tmpl_id={}, cb_func={}, user_arg={}", tmpl_id, fmt::ptr(cb_func),
              fmt::ptr(user_arg));
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    if (auto tit = g_templates_info.find(tmpl_id); tit != g_templates_info.end()) {
        tit->second.presend_cb = cb_func;
        tit->second.presend_user_arg = user_arg;
        return ORBIS_OK;
    }
    if (auto rit = g_requests_info.find(tmpl_id); rit != g_requests_info.end()) {
        rit->second->presend_cb = cb_func;
        rit->second->presend_user_arg = user_arg;
        return ORBIS_OK;
    }
    return ORBIS_HTTP2_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceHttp2SetRecvTimeOut(s32 tmpl_or_req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called id={}, timeout_us={}", tmpl_or_req_id, timeout_us);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id);
            it != g_requests_info.end() && it->second->is_websocket) {
            it->second->recv_timeout_us = timeout_us;
            return ORBIS_OK;
        }
    }
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetRecvTimeOut(tmpl_or_req_id, timeout_us));
}

s32 PS4_SYSV_ABI sceHttp2SetRedirectCallback(s32 tmpl_or_req_id, void* cb, void* user_arg) {
    LOG_DEBUG(Lib_Http2, "called id={}, cb={}, user_arg={}", tmpl_or_req_id, fmt::ptr(cb),
              fmt::ptr(user_arg));
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpSetRedirectCallback(
        tmpl_or_req_id, reinterpret_cast<Libraries::Http::OrbisHttpRedirectCallback>(cb),
        user_arg));
}

s32 PS4_SYSV_ABI sceHttp2SetRequestContentLength(s32 req_id, u64 content_length) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, content_length={}", req_id, content_length);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            if (it->second->phase != Http2RequestInfo::SendPhase::Initial) {
                return ORBIS_HTTP2_ERROR_AFTER_SEND;
            }
            it->second->content_length = content_length;
        }
    }
    const s32 result = TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetRequestContentLength(req_id, content_length));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to set HTTP request content length, error = {:#x}", result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2SetRequestNoContentLength(s32 req_id) {
    LOG_DEBUG(Lib_Http2, "called req_id={}", req_id);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(req_id); it != g_requests_info.end()) {
            if (it->second->phase != Http2RequestInfo::SendPhase::Initial) {
                return ORBIS_HTTP2_ERROR_AFTER_SEND;
            }
            it->second->content_length = 0;
        }
    }
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpSetRequestContentLength(req_id, 0));
}

s32 PS4_SYSV_ABI sceHttp2SetResolveRetry(s32 tmpl_or_req_id, s32 retry) {
    LOG_DEBUG(Lib_Http2, "called id={}, retry={}", tmpl_or_req_id, retry);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetResolveRetry(tmpl_or_req_id, retry));
}

s32 PS4_SYSV_ABI sceHttp2SetResolveTimeOut(s32 tmpl_or_req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called id={}, timeout_us={}", tmpl_or_req_id, timeout_us);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetResolveTimeOut(tmpl_or_req_id, timeout_us));
}

s32 PS4_SYSV_ABI sceHttp2SetSendTimeOut(s32 tmpl_or_req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called id={}, timeout_us={}", tmpl_or_req_id, timeout_us);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id);
            it != g_requests_info.end() && it->second->is_websocket) {
            it->second->send_timeout_us = timeout_us;
            return ORBIS_OK;
        }
    }
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetSendTimeOut(tmpl_or_req_id, timeout_us));
}

s32 PS4_SYSV_ABI sceHttp2SetSslCallback(s32 tmpl_or_req_id, void* cb, void* user_arg) {
    LOG_DEBUG(Lib_Http2, "called id={}, cb={}, user_arg={}", tmpl_or_req_id, fmt::ptr(cb),
              fmt::ptr(user_arg));
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpsSetSslCallback(
        tmpl_or_req_id, reinterpret_cast<Libraries::Http::OrbisHttpsCallback>(cb), user_arg));
}

s32 PS4_SYSV_ABI sceHttp2SetTimeOut(s32 tmpl_or_req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called id={}, timeout_us={}", tmpl_or_req_id, timeout_us);
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id);
            it != g_requests_info.end() && it->second->is_websocket) {
            it->second->connect_timeout_us = timeout_us;
            it->second->send_timeout_us = timeout_us;
            it->second->recv_timeout_us = timeout_us;
            return ORBIS_OK;
        }
    }
    Libraries::Http::sceHttpSetConnectTimeOut(tmpl_or_req_id, timeout_us);
    Libraries::Http::sceHttpSetSendTimeOut(tmpl_or_req_id, timeout_us);
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpSetRecvTimeOut(tmpl_or_req_id, timeout_us));
}

s32 PS4_SYSV_ABI sceHttp2SslDisableOption(s32 tmpl_or_req_id, u32 option) {
    LOG_DEBUG(Lib_Http2, "called id={}, option={:#x}", tmpl_or_req_id, option);
    if ((option & 0xffffdf40u) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id);
            it != g_requests_info.end() && it->second->is_websocket) {
            const u32 cur =
                it->second->ssl_flags.value_or(Libraries::Http::ORBIS_HTTPS_FLAG_SDK_DEFAULT);
            it->second->ssl_flags = cur & ~option;
            return ORBIS_OK;
        }
    }
    return TranslateHttpErrorToHttp2(
        Libraries::Http::sceHttpsDisableOption(tmpl_or_req_id, option));
}

s32 PS4_SYSV_ABI sceHttp2SslEnableOption(s32 tmpl_or_req_id, u32 option) {
    LOG_DEBUG(Lib_Http2, "called id={}, option={:#x}", tmpl_or_req_id, option);
    if ((option & 0xffffde40u) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto it = g_requests_info.find(tmpl_or_req_id);
            it != g_requests_info.end() && it->second->is_websocket) {
            const u32 cur =
                it->second->ssl_flags.value_or(Libraries::Http::ORBIS_HTTPS_FLAG_SDK_DEFAULT);
            it->second->ssl_flags = cur | option;
            return ORBIS_OK;
        }
    }
    return TranslateHttpErrorToHttp2(Libraries::Http::sceHttpsEnableOption(tmpl_or_req_id, option));
}

s32 PS4_SYSV_ABI sceHttp2Term(s32 ctx_id) {
    LOG_DEBUG(Lib_Http2, "called ctx_id={}", ctx_id);
    std::shared_ptr<Http2Context> ctx;
    std::vector<std::shared_ptr<Http2Connection>> to_stop;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto cit = g_http2_contexts.find(ctx_id); cit != g_http2_contexts.end()) {
            ctx = cit->second;
            g_http2_contexts.erase(cit);
        }
        for (auto& [rid, req] : g_requests_info) {
            if (req->ctx_id == ctx_id) {
                req->aborted = true;
                req->aborted_flag.store(true);
            }
        }
        {
            std::lock_guard<std::mutex> clock(g_http2_conn_mutex);
            for (auto it = g_http2_connections.begin(); it != g_http2_connections.end();) {
                if ((*it)->key.ctx_id == ctx_id) {
                    to_stop.push_back(*it);
                    it = g_http2_connections.erase(it);
                } else {
                    ++it;
                }
            }
        }
    }
    if (ctx) {
        ctx->slot_cv.notify_all();
    }
    for (auto& conn : to_stop) {
        conn->ShutdownAndJoin();
    }
    const s32 result = TranslateHttpErrorToHttp2(Libraries::Http::sceHttpTerm(ctx_id));
    if (result < 0) {
        LOG_ERROR(Lib_Http2, "Failed to terminate HTTP context {}, error = {:#x}", ctx_id, result);
    }
    return result;
}

s32 PS4_SYSV_ABI sceHttp2WaitAsync(s32 req_id, OrbisHttp2AsyncEvent* event, const u32* timeout,
                                   void* reserved) {
    if (!event) {
        return ORBIS_HTTP2_ERROR_INVALID_POINTER;
    }
    if (reserved != nullptr || event->reserved != nullptr) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }

    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end()) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
    }

    std::unique_lock<std::mutex> lk(req_info->event_mutex);
    if (req_info->event_queue.empty() && req_info->active_async_workers == 0) {
        return req_info->aborted ? ORBIS_HTTP2_ERROR_ABORTED : ORBIS_HTTP2_ERROR_BEFORE_SEND;
    }

    if (req_info->event_queue.empty()) {
        if (req_info->aborted) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        if (timeout != nullptr) {
            if (*timeout == 0) {
                return ORBIS_HTTP2_ERROR_TIMED_OUT;
            }
            const bool acquired =
                req_info->event_cv.wait_for(lk, std::chrono::microseconds(*timeout), [&] {
                    return !req_info->event_queue.empty() || req_info->aborted;
                });
            if (!acquired || (req_info->event_queue.empty() && !req_info->aborted)) {
                return ORBIS_HTTP2_ERROR_TIMED_OUT;
            }
        } else {
            req_info->event_cv.wait(
                lk, [&] { return !req_info->event_queue.empty() || req_info->aborted; });
        }
        if (req_info->event_queue.empty() && req_info->aborted) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
    }

    const OrbisHttp2AsyncEvent front = req_info->event_queue.front();
    req_info->event_queue.pop_front();
    event->event_type = front.event_type;
    event->req_id = front.req_id;
    event->result = front.result;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketCreateRequest(s32 tmpl_id, const char* url,
                                                OrbisHttp2WebSocketTextMessageCallback text_cb,
                                                OrbisHttp2WebSocketDataMessageCallback data_cb,
                                                OrbisHttp2WebSocketCloseCallback close_cb,
                                                OrbisHttp2WebSocketErrorCallback error_cb,
                                                void* recv_buf, u64 recv_buf_size, void* user_arg,
                                                void* reserved) {
    LOG_DEBUG(Lib_Http2, "called tmpl_id={}, url={}, recv_buf_size={}", tmpl_id, url ? url : "null",
              recv_buf_size);
    if (!url || !text_cb || !data_cb || !close_cb || !error_cb || !recv_buf || recv_buf_size == 0 ||
        reserved != nullptr) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    const auto parsed = ParseUrlParts(url);
    if (!parsed || (parsed->scheme != "ws" && parsed->scheme != "wss")) {
        return ORBIS_HTTP2_ERROR_UNKNOWN_SCHEME;
    }

    Http2TemplateInfo tmpl_copy;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_templates_info.find(tmpl_id);
        if (it == g_templates_info.end()) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        tmpl_copy = it->second;
    }

    std::memset(recv_buf, 0, recv_buf_size);

    const s32 req_id = g_next_ws_req_id.fetch_add(1);
    auto info = std::make_shared<Http2RequestInfo>();
    info->ctx_id = tmpl_copy.ctx_id;
    info->tmpl_id = tmpl_id;
    info->req_id = req_id;
    info->is_websocket = true;
    info->url = url;
    info->proxy_url = tmpl_copy.proxy_url;
    info->proxy_host = tmpl_copy.proxy_host;
    info->proxy_port = tmpl_copy.proxy_port;
    info->proxy_user = tmpl_copy.proxy_user;
    info->proxy_pass = tmpl_copy.proxy_pass;
    info->strip_gzip_response_headers = tmpl_copy.strip_gzip_response_headers;
    info->connection_wait_timeout_us = tmpl_copy.connection_wait_timeout_us;
    info->presend_cb = tmpl_copy.presend_cb;
    info->presend_user_arg = tmpl_copy.presend_user_arg;
    info->cookie_recv_cb = tmpl_copy.cookie_recv_cb;
    info->cookie_recv_user_arg = tmpl_copy.cookie_recv_user_arg;
    info->cookie_send_cb = tmpl_copy.cookie_send_cb;
    info->cookie_send_user_arg = tmpl_copy.cookie_send_user_arg;

    info->ws = std::make_unique<Http2WebSocketState>();
    info->ws->text_cb = text_cb;
    info->ws->data_cb = data_cb;
    info->ws->close_cb = close_cb;
    info->ws->error_cb = error_cb;
    info->ws->recv_buf = recv_buf;
    info->ws->recv_buf_size = recv_buf_size;
    info->ws->user_arg = user_arg;

    std::lock_guard<std::mutex> lock(g_http2_mutex);
    g_requests_info[req_id] = std::move(info);
    if (tmpl_copy.cookie_box_id != 0) {
        g_tmpl_or_req_to_cookie_box[req_id] = tmpl_copy.cookie_box_id;
    }
    if (auto ctx_it = g_http2_contexts.find(tmpl_copy.ctx_id); ctx_it != g_http2_contexts.end()) {
        ctx_it->second->UpdatePoolStatsLocked();
        if (ctx_it->second->current_inuse_size > ctx_it->second->pool_size) {
            g_requests_info.erase(req_id);
            g_tmpl_or_req_to_cookie_box.erase(req_id);
            ctx_it->second->UpdatePoolStatsLocked();
            return ORBIS_HTTP2_ERROR_OUT_OF_MEMORY;
        }
    }
    return req_id;
}

s32 Http2RequestInfo::SendWsPayload(std::string_view payload, bool is_text) {
    Http2WebSocketState* ws_state = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (!ws) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        if (aborted || ws->closed) {
            return ORBIS_HTTP2_ERROR_ABORTED;
        }
        if (ws->error_code < 0) {
            return ws->error_code;
        }
        if (!ws->connected) {
            return ORBIS_HTTP2_ERROR_BEFORE_SEND;
        }
        ws_state = ws.get();
    }
    const bool ok = ws_state->SendWsFrame(
        is_text ? 0x1u : 0x2u, reinterpret_cast<const u8*>(payload.data()), payload.size());
    return ok ? ORBIS_OK : ORBIS_HTTP2_ERROR_BROKEN;
}

s32 Http2RequestInfo::CloseWs(s32 target_req_id, bool has_code, u16 code, std::string reason) {
    Http2WebSocketState* ws_state = nullptr;
    u32 close_timeout = 5000000;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (!ws) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        if (ws->error_code < 0) {
            return ws->error_code;
        }
        if (!ws->connected) {
            return ORBIS_HTTP2_ERROR_BEFORE_SEND;
        }
        ws_state = ws.get();
        close_timeout = ws->close_timeout_us;
        if (ws->closed) {
            return ORBIS_OK;
        }
    }
    const u16 reported_code = has_code ? code : 1000;
    std::vector<u8> close_payload;
    if (has_code || !reason.empty()) {
        close_payload.push_back(static_cast<u8>((reported_code >> 8) & 0xffu));
        close_payload.push_back(static_cast<u8>(reported_code & 0xffu));
        close_payload.insert(close_payload.end(), reason.begin(), reason.end());
    }
    ws_state->SendWsFrame(0x8u, close_payload.data(), close_payload.size());

    if (close_timeout > 0) {
        std::unique_lock<std::mutex> lk(ws_state->ping_mutex);
        ws_state->close_cv.wait_for(lk, std::chrono::microseconds(close_timeout), [&]() {
            return ws_state->peer_close_received || ws_state->closed || aborted_flag.load();
        });
    }

    OrbisHttp2WebSocketCloseCallback close_cb = nullptr;
    void* user_arg = nullptr;
    bool notify_cb = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (ws) {
            ws->closed = true;
            if (!ws->close_cb_invoked.exchange(true)) {
                notify_cb = true;
                close_cb = ws->close_cb;
                user_arg = ws->user_arg;
            }
        }
    }
    ws_state->WakeShutdown();
    if (notify_cb && close_cb) {
        close_cb(target_req_id, &reported_code, reason.empty() ? nullptr : reason.c_str(), 0,
                 user_arg);
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSendTextMessage(s32 req_id, const char* text, u32 size,
                                                  void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, size={}", req_id, size);
    if (!text || reserved != nullptr) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end() || !it->second->is_websocket) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
    }
    const size_t len = (size != 0) ? size : std::strlen(text);
    return req_info->SendWsPayload(std::string_view(text, len), true);
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSendTextMessageAsync(s32 req_id, const char* text, u32 size,
                                                       const OrbisHttp2UserEvent* user_event,
                                                       void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, size={}", req_id, size);
    if (!text || reserved != nullptr) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end() || !it->second->is_websocket) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
        req_info->is_async = true;
    }
    {
        std::lock_guard<std::mutex> lk(req_info->event_mutex);
        req_info->active_async_workers++;
    }
    const size_t len = (size != 0) ? size : std::strlen(text);
    std::string payload(text, len);
    const bool has_user_event = (user_event != nullptr);
    const OrbisHttp2UserEvent copied_event = has_user_event ? *user_event : OrbisHttp2UserEvent{};

    std::thread([req_info, req_id, payload = std::move(payload), has_user_event,
                 copied_event]() mutable {
        const s32 res = req_info->SendWsPayload(payload, true);
        req_info->PostAsyncEvent(ORBIS_HTTP2_ASYNC_EVENT_WS_MESSAGE, req_id, res, has_user_event,
                                 copied_event);
    }).detach();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSendDataMessage(s32 req_id, const void* data, u64 size, u32 flags,
                                                  void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, size={}, flags={}", req_id, size, flags);
    if (!data || reserved != nullptr || (flags & 0x70u) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end() || !it->second->is_websocket) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
    }
    return req_info->SendWsPayload(std::string_view(static_cast<const char*>(data), size), false);
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSendDataMessageAsync(s32 req_id, const void* data, u64 size,
                                                       u32 flags,
                                                       const OrbisHttp2UserEvent* user_event,
                                                       void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, size={}, flags={}", req_id, size, flags);
    if (!data || reserved != nullptr || (flags & 0x70u) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end() || !it->second->is_websocket) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
        req_info->is_async = true;
    }
    {
        std::lock_guard<std::mutex> lk(req_info->event_mutex);
        req_info->active_async_workers++;
    }
    std::string payload(static_cast<const char*>(data), size);
    const bool has_user_event = (user_event != nullptr);
    const OrbisHttp2UserEvent copied_event = has_user_event ? *user_event : OrbisHttp2UserEvent{};

    std::thread([req_info, req_id, payload = std::move(payload), has_user_event,
                 copied_event]() mutable {
        const s32 res = req_info->SendWsPayload(payload, false);
        req_info->PostAsyncEvent(ORBIS_HTTP2_ASYNC_EVENT_WS_MESSAGE, req_id, res, has_user_event,
                                 copied_event);
    }).detach();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketClose(s32 req_id, const u16* code, const char* reason, u32 flags,
                                        void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, flags={}", req_id, flags);
    if (reserved != nullptr || (!code && reason != nullptr) || (flags & 0x70u) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end() || !it->second->is_websocket) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
    }
    return req_info->CloseWs(req_id, code != nullptr, code ? *code : 0, reason ? reason : "");
}

s32 PS4_SYSV_ABI sceHttp2WebSocketCloseAsync(s32 req_id, const u16* code, const char* reason,
                                             u32 flags, const OrbisHttp2UserEvent* user_event,
                                             void* reserved) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, flags={}", req_id, flags);
    if (reserved != nullptr || (!code && reason != nullptr) || (flags & 0x70u) != 0) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::shared_ptr<Http2RequestInfo> req_info;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        auto it = g_requests_info.find(req_id);
        if (it == g_requests_info.end() || !it->second->is_websocket) {
            return ORBIS_HTTP2_ERROR_INVALID_ID;
        }
        req_info = it->second;
        req_info->is_async = true;
    }
    {
        std::lock_guard<std::mutex> lk(req_info->event_mutex);
        req_info->active_async_workers++;
    }
    const bool has_code = (code != nullptr);
    const u16 close_code = has_code ? *code : 0;
    std::string close_reason = reason ? reason : "";
    const bool has_user_event = (user_event != nullptr);
    const OrbisHttp2UserEvent copied_event = has_user_event ? *user_event : OrbisHttp2UserEvent{};

    std::thread([req_info, req_id, has_code, close_code, close_reason = std::move(close_reason),
                 has_user_event, copied_event]() mutable {
        const s32 res = req_info->CloseWs(req_id, has_code, close_code, std::move(close_reason));
        req_info->PostAsyncEvent(ORBIS_HTTP2_ASYNC_EVENT_WS_CLOSED, req_id, res, has_user_event,
                                 copied_event);
    }).detach();
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSetPingInterval(s32 req_id, u32 interval_us) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, interval_us={}", req_id, interval_us);
    if (interval_us != 0 && interval_us < 1000000) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_requests_info.find(req_id);
    if (it == g_requests_info.end() || !it->second->is_websocket || !it->second->ws) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second->ws->ping_interval_us = interval_us;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSetPingTimeout(s32 req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, timeout_us={}", req_id, timeout_us);
    if (timeout_us < 1000000) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_requests_info.find(req_id);
    if (it == g_requests_info.end() || !it->second->is_websocket || !it->second->ws) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second->ws->ping_timeout_us = timeout_us;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetRequestServerName(s32 id, const char* server_name) {
    LOG_DEBUG(Lib_Http2, "called id={}, server_name={}", id, server_name ? server_name : "null");
    if (!server_name) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    static constexpr std::array<std::string_view, 6> kRestrictedSuffixes = {
        ".playstation.net",
        ".playstation.net.",
        ".playstation.com",
        ".playstation.com.",
        ".sonyentertainmentnetwork.com",
        ".sonyentertainmentnetwork.com.",
    };
    const std::string_view domain_sv{server_name};
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_requests_info.find(id);
    if (it == g_requests_info.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    const auto parsed_url = ParseUrlParts(it->second->url);
    const std::string_view req_host = parsed_url ? std::string_view(parsed_url->host) : "";
    for (const std::string_view suffix : kRestrictedSuffixes) {
        auto ends_ci = [](std::string_view v, std::string_view sfx) {
            return v.size() > sfx.size() && EqualsInsensitive(v.substr(v.size() - sfx.size()), sfx);
        };
        if (ends_ci(req_host, suffix)) {
            return ORBIS_HTTP2_ERROR_INVALID_DOMAIN;
        }
        if (ends_ci(domain_sv, suffix) && !Http2CookieBox::IsIpLiteral(req_host)) {
            return ORBIS_HTTP2_ERROR_INVALID_DOMAIN;
        }
    }
    it->second->domain_override = domain_sv;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetStripGZIPHeadersEnabled(s32 id, u32 val) {
    LOG_DEBUG(Lib_Http2, "called id={}, val={}", id, val);
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    if (auto tit = g_templates_info.find(id); tit != g_templates_info.end()) {
        tit->second.strip_gzip_response_headers = val;
        return ORBIS_OK;
    }
    if (auto rit = g_requests_info.find(id); rit != g_requests_info.end()) {
        rit->second->strip_gzip_response_headers = val;
        return ORBIS_OK;
    }
    return ORBIS_HTTP2_ERROR_INVALID_ID;
}

s32 PS4_SYSV_ABI sceHttp2GetMaxConcurrentRequest(s32 ctx_id, s32* max_requests) {
    LOG_DEBUG(Lib_Http2, "called ctx_id={}, max_requests={}", ctx_id, fmt::ptr(max_requests));
    if (!max_requests) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_http2_contexts.find(ctx_id);
    if (it == g_http2_contexts.end()) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    *max_requests = it->second->max_requests;
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2SetProxyWithURL(s32 id, const char* proxy_url) {
    LOG_DEBUG(Lib_Http2, "called id={}, proxy_url={}", id, proxy_url ? proxy_url : "null");
    ParsedUrl parsed_proxy{};
    const bool enable_proxy = (proxy_url != nullptr);
    if (enable_proxy) {
        const auto parsed = ParseUrlParts(proxy_url);
        if (!parsed || parsed->scheme != "http") {
            return ORBIS_HTTP2_ERROR_UNKNOWN_SCHEME;
        }
        parsed_proxy = *parsed;
    }

    bool valid = false;
    {
        std::lock_guard<std::mutex> lock(g_http2_mutex);
        if (auto tit = g_templates_info.find(id); tit != g_templates_info.end()) {
            tit->second.proxy_url = enable_proxy ? proxy_url : "";
            tit->second.proxy_host = enable_proxy ? parsed_proxy.host : "";
            tit->second.proxy_port = enable_proxy ? parsed_proxy.port : 0;
            tit->second.proxy_user = enable_proxy ? parsed_proxy.user : "";
            tit->second.proxy_pass = enable_proxy ? parsed_proxy.pass : "";
            valid = true;
        } else if (auto rit = g_requests_info.find(id); rit != g_requests_info.end()) {
            rit->second->proxy_url = enable_proxy ? proxy_url : "";
            rit->second->proxy_host = enable_proxy ? parsed_proxy.host : "";
            rit->second->proxy_port = enable_proxy ? parsed_proxy.port : 0;
            rit->second->proxy_user = enable_proxy ? parsed_proxy.user : "";
            rit->second->proxy_pass = enable_proxy ? parsed_proxy.pass : "";
            valid = true;
        }
    }
    if (!valid) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }

    if (enable_proxy) {
        Libraries::Http::SetRequestProxyCredentials(id, parsed_proxy.host, parsed_proxy.port,
                                                    parsed_proxy.user, parsed_proxy.pass);
    } else {
        Libraries::Http::SetRequestProxyCredentials(id, "", 0, "", "");
    }
    return ORBIS_OK;
}

s32 PS4_SYSV_ABI sceHttp2WebSocketSetCloseTimeout(s32 req_id, u32 timeout_us) {
    LOG_DEBUG(Lib_Http2, "called req_id={}, timeout_us={}", req_id, timeout_us);
    if (timeout_us < 1000000) {
        return ORBIS_HTTP2_ERROR_INVALID_VALUE;
    }
    std::lock_guard<std::mutex> lock(g_http2_mutex);
    auto it = g_requests_info.find(req_id);
    if (it == g_requests_info.end() || !it->second->is_websocket || !it->second->ws) {
        return ORBIS_HTTP2_ERROR_INVALID_ID;
    }
    it->second->ws->close_timeout_us = timeout_us;
    return ORBIS_OK;
}

void PS4_SYSV_ABI dummy() {
    LOG_TRACE(Lib_Http2, "called");
}

void RegisterLib(HleModuleDefinition& module) {
    auto& lib = module.AddLibrary("libSceHttp2", 1, "libSceHttp2");
    lib.Export<&dummy>("AS45QoYHjc4");
    lib.Export<&sceHttp2Init>("3JCe3lCbQ8A");
    lib.Export<&sceHttp2Term>("YiBUtz-pGkc");
    lib.Export<&sceHttp2GetMemoryPoolStats>("otUQuZa-mv0");
    lib.Export<&sceHttp2CreateRequestWithURL>("mmyOCxQMVYQ");
    lib.Export<&sceHttp2GetResponseContentLength>("o0DBQpFE13o");
    lib.Export<&sceHttp2CreateTemplate>("+wCt7fCijgk");
    lib.Export<&sceHttp2CreateCookieBox>("N4UfjvWJsMw");
    lib.Export<&sceHttp2DeleteCookieBox>("O9ync3F-JVI");
    lib.Export<&sceHttp2SetCookieBox>("jrVHsKCXA0g");
    lib.Export<&sceHttp2GetCookieBox>("IX23slKvtQI");
    lib.Export<&sceHttp2DeleteTemplate>("pDom5-078DA");
    lib.Export<&sceHttp2DeleteRequest>("c8D9qIjo8EY");
    lib.Export<&sceHttp2SslEnableOption>("EWcwMpbr5F8");
    lib.Export<&sceHttp2SslDisableOption>("B37SruheQ5Y");
    lib.Export<&sceHttp2SetSslCallback>("YrWX+DhPHQY");
    lib.Export<&sceHttp2GetStatusCode>("9XYJwCf3lEA");
    lib.Export<&sceHttp2GetAllResponseHeaders>("-rdXUi2XW90");
    lib.Export<&sceHttp2GetAllTrailingHeaders>("CjxqMyx2-pU");
    lib.Export<&sceHttp2AddRequestHeader>("nrPfOE8TQu0");
    lib.Export<&sceHttp2SendRequest>("rbqZig38AT8");
    lib.Export<&sceHttp2SendRequestAsync>("A+NVAFu4eCg");
    lib.Export<&sceHttp2ReadData>("QygCNNmbGss");
    lib.Export<&sceHttp2ReadDataAsync>("bGN-6zbo7ms");
    lib.Export<&sceHttp2WaitAsync>("MOp-AUhdfi8");
    lib.Export<&sceHttp2AbortRequest>("IZ-qjhRqvjk");
    lib.Export<&sceHttp2RemoveRequestHeader>("jHdP0CS4ZlA");
    lib.Export<&sceHttp2SetRequestContentLength>("FSAFOzi0FpM");
    lib.Export<&sceHttp2SetRequestNoContentLength>("bEegosRhgM0");
    lib.Export<&sceHttp2SetRequestServerName>("zx9s1Lk+O90");
    lib.Export<&sceHttp2SetInflateGZIPEnabled>("uRosf8GQbHQ");
    lib.Export<&sceHttp2SetStripGZIPHeadersEnabled>("mMWZm0+7XHM");
    lib.Export<&sceHttp2SetCookieRecvCallback>("zdtXKn9X7no");
    lib.Export<&sceHttp2SetCookieSendCallback>("McYmUpQ3-DY");
    lib.Export<&sceHttp2GetCookie>("GQFGj0rYX+A");
    lib.Export<&sceHttp2AddCookie>("flPxnowtvWY");
    lib.Export<&sceHttp2CookieExport>("JlFGR4v50Kw");
    lib.Export<&sceHttp2CookieImport>("B5ibZI5UlzU");
    lib.Export<&sceHttp2CookieFlush>("5VlQSzXW-SQ");
    lib.Export<&sceHttp2SetCookieMaxSize>("6a0N6GPD7RM");
    lib.Export<&sceHttp2SetCookieMaxNum>("mPKVhQqh2Es");
    lib.Export<&sceHttp2SetCookieMaxNumPerDomain>("o7+WXe4WadE");
    lib.Export<&sceHttp2GetCookieStats>("eij7UzkUqK8");
    lib.Export<&sceHttp2SetAuthInfoCallback>("Wwj6HbB2mOo");
    lib.Export<&sceHttp2SetAuthEnabled>("jjFahkBPCYs");
    lib.Export<&sceHttp2GetAuthEnabled>("m-OL13q8AI8");
    lib.Export<&sceHttp2AuthCacheFlush>("WeuDjj5m4YU");
    lib.Export<&sceHttp2SetRedirectCallback>("BJgi0CH7al4");
    lib.Export<&sceHttp2SetAutoRedirect>("b9AvoIaOuHI");
    lib.Export<&sceHttp2GetAutoRedirect>("od5QCZhZSfw");
    lib.Export<&sceHttp2RedirectCacheFlush>("klwUy2Wg+q8");
    lib.Export<&sceHttp2SetTimeOut>("VYMxTcBqSE0");
    lib.Export<&sceHttp2SetResolveTimeOut>("ACjtE27aErY");
    lib.Export<&sceHttp2SetResolveRetry>("Gcjh+CisAZM");
    lib.Export<&sceHttp2SetConnectTimeOut>("-HIO4VT87v8");
    lib.Export<&sceHttp2SetSendTimeOut>("XPtW45xiLHk");
    lib.Export<&sceHttp2SetRecvTimeOut>("izvHhqgDt44");
    lib.Export<&sceHttp2SetConnectionWaitTimeOut>("n8hMLe31OPA");
    lib.Export<&sceHttp2SetPreSendCallback>("UL4Fviw+IAM");
    lib.Export<&sceHttp2SetMinSslVersion>("09tk+kIA1Ns");
    lib.Export<&sceHttp2GetMaxConcurrentRequest>("yYVB1yGq35k");
    lib.Export<&sceHttp2SetProxyWithURL>("fkKvmzFNBe8");
    lib.Export<&sceHttp2WebSocketCreateRequest>("-0wUiGX74GQ");
    lib.Export<&sceHttp2WebSocketSendTextMessage>("jSHMX1oSE+E");
    lib.Export<&sceHttp2WebSocketSendTextMessageAsync>("WYszaHaIkWs");
    lib.Export<&sceHttp2WebSocketSendDataMessage>("D1IAo-CNswA");
    lib.Export<&sceHttp2WebSocketSendDataMessageAsync>("ksn0O9Iilb0");
    lib.Export<&sceHttp2WebSocketClose>("v2hFBiyS13w");
    lib.Export<&sceHttp2WebSocketCloseAsync>("BlZ8niq3nHU");
    lib.Export<&sceHttp2WebSocketSetPingTimeout>("-MU9L6S3Fj4");
    lib.Export<&sceHttp2WebSocketSetPingInterval>("YfaXPnc8PJE");
    lib.Export<&sceHttp2WebSocketSetCloseTimeout>("4PUc7B6Zr+c");
}

} // namespace Libraries::Http2
