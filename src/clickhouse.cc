/* Copyright (c) 2026 VillageSQL Contributors
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <https://www.gnu.org/licenses/>.
 */

// vsql_clickhouse: send ClickHouse SQL to a ClickHouse server over its HTTP
// interface and return the result to MySQL.
//
//   ch_query(sql)        JSON array with one object per row
//   ch_scalar(sql)       first column of the first row, as ClickHouse prints it
//   ch_exec(sql)         rows written, for DDL and DML
//   ch_server_version()  ClickHouse version as major.minor.patch
//   ch_status()          effective configuration and server reachability
//
// The connection is configured by global system variables, and per-session
// ClickHouse settings by the session variable vsql_clickhouse.session_settings.
// The password is read from the keyring, never from a variable.

#include <villagesql/preview/keyring.h>
#include <villagesql/preview/session_var.h>
#include <villagesql/preview/sys_var.h>
#include <villagesql/vsql.h>

#include <curl/curl.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

using vsql::IntResult;
using vsql::make_extension;
using vsql::make_func;
using vsql::PostrunArgs;
using vsql::PrerunArgs;
using vsql::PrerunResult;
using vsql::StringArg;
using vsql::StringResult;

namespace sv = vsql::preview_sys_var;
namespace ssv = vsql::preview_session_var;

namespace {

constexpr const char kExtName[] = "vsql_clickhouse";

// Largest result a VDF can hand back to the server.
constexpr long long kMaxResultBytes = 16777216;

constexpr long long kDefaultPort = 8123;
constexpr long long kDefaultConnectTimeoutMs = 10000;
constexpr long long kDefaultTimeoutMs = 30000;
constexpr bool kDefaultSecure = false;
constexpr bool kDefaultTlsVerify = true;

// An error message for the SQL caller; empty optional means success.
using Error = std::optional<std::string>;

// ---------------------------------------------------------------------------
// System variables. The server owns these globals and writes them on SET.
// Scalars are read directly; strings only through g_sys_vars.get().
// ---------------------------------------------------------------------------

char *g_host = nullptr;
long long g_port = kDefaultPort;
char *g_database = nullptr;
char *g_user = nullptr;
char *g_password_keyring_id = nullptr;
char *g_password_keyring_auth_id = nullptr;
bool g_secure = kDefaultSecure;
bool g_tls_verify = kDefaultTlsVerify;
char *g_tls_ca_file = nullptr;
unsigned long g_min_tls_version = 0;
long long g_connect_timeout_ms = kDefaultConnectTimeoutMs;
long long g_timeout_ms = kDefaultTimeoutMs;
long long g_max_result_bytes = kMaxResultBytes;
char *g_settings = nullptr;

const char *const kTlsVersionNames[] = {"default", "TLSv1.2", "TLSv1.3"};
const long kTlsVersionCurl[] = {CURL_SSLVERSION_DEFAULT,
                                CURL_SSLVERSION_TLSv1_2,
                                CURL_SSLVERSION_TLSv1_3};
static_assert(std::size(kTlsVersionNames) == std::size(kTlsVersionCurl),
              "TLS version names and libcurl values must line up");

auto g_sys_vars = sv::make_capability({
    sv::make_str("host", "ClickHouse server host name or IP address",
                 &g_host, "localhost"),
    sv::make_int("port", "ClickHouse HTTP port (8123 plain, 8443 TLS)",
                 &g_port, kDefaultPort, 1, 65535),
    sv::make_str("database", "Default ClickHouse database for queries",
                 &g_database, "default"),
    sv::make_str("user", "ClickHouse user name", &g_user, "default"),
    sv::make_str("password_keyring_id",
                 "Keyring data id holding the ClickHouse password; empty "
                 "sends no password",
                 &g_password_keyring_id, ""),
    sv::make_str("password_keyring_auth_id",
                 "Keyring owner of the password entry; empty for an "
                 "internal key",
                 &g_password_keyring_auth_id, ""),
    sv::make_bool("secure", "Connect over HTTPS", &g_secure, kDefaultSecure),
    sv::make_bool("tls_verify",
                  "Verify the server certificate and host name over HTTPS",
                  &g_tls_verify, kDefaultTlsVerify),
    sv::make_str("tls_ca_file",
                 "PEM file of CA certificates; empty uses the system store",
                 &g_tls_ca_file, ""),
    sv::make_enum("min_tls_version", "Lowest TLS version to accept",
                  &g_min_tls_version, kTlsVersionNames, 0),
    sv::make_int("connect_timeout_ms", "Connection timeout in milliseconds",
                 &g_connect_timeout_ms, kDefaultConnectTimeoutMs, 1, 3600000),
    sv::make_int("timeout_ms",
                 "Total time allowed for one request, in milliseconds",
                 &g_timeout_ms, kDefaultTimeoutMs, 1, 86400000),
    sv::make_int("max_result_bytes",
                 "Largest result a function returns; a larger one is an "
                 "error",
                 &g_max_result_bytes, kMaxResultBytes, 1, kMaxResultBytes),
    sv::make_str("settings",
                 "ClickHouse settings sent with every query, as "
                 "'name value, name value'",
                 &g_settings, ""),
});

auto g_session_vars = ssv::make_capability({
    ssv::make_str("session_settings",
                  "ClickHouse settings for this session, as "
                  "'name value, name value'; override vsql_clickhouse.settings")
        .default_(""),
});

vsql::preview_keyring::KeyringCapability g_keyring;

// ---------------------------------------------------------------------------
// libcurl state.
//
// Easy handles are pooled: each keeps its own cache of open connections, so a
// handle taken from the pool usually reuses a connection. The share handle
// holds only what libcurl supports sharing across threads (DNS and TLS
// sessions). Everything is created at extension load and released at unload,
// which first waits for calls in flight; a transfer still running at unload
// is aborted through the progress callback.
// ---------------------------------------------------------------------------

constexpr size_t kMaxPooledHandles = 64;

CURLSH *g_share = nullptr;
bool g_curl_initialized = false;
const char *g_init_error = "libcurl was not initialized";
std::mutex g_share_locks[CURL_LOCK_DATA_LAST];

std::mutex g_pool_mutex;  // guards g_pool, g_in_flight, g_stopping
std::condition_variable g_pool_idle;
std::vector<CURL *> g_pool;
int g_in_flight = 0;
bool g_stopping = false;
std::atomic<bool> g_abort{false};

void share_lock(CURL *, curl_lock_data data, curl_lock_access, void *) {
  g_share_locks[data].lock();
}

void share_unlock(CURL *, curl_lock_data data, void *) {
  g_share_locks[data].unlock();
}

int on_progress(void *, curl_off_t, curl_off_t, curl_off_t, curl_off_t) {
  return g_abort.load(std::memory_order_relaxed) ? 1 : 0;
}

void on_init() {
  {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    g_stopping = false;
  }
  g_abort.store(false);
  const curl_version_info_data *info = curl_version_info(CURLVERSION_NOW);
  if (info == nullptr || info->version_num < 0x075500 ||
      (info->features & CURL_VERSION_THREADSAFE) == 0) {
    g_init_error =
        "libcurl 7.85 or newer, built with thread support, is required";
    return;
  }
  if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) {
    g_init_error = "libcurl global initialization failed";
    return;
  }
  g_curl_initialized = true;
  CURLSH *share = curl_share_init();
  if (share == nullptr ||
      curl_share_setopt(share, CURLSHOPT_LOCKFUNC, share_lock) != CURLSHE_OK ||
      curl_share_setopt(share, CURLSHOPT_UNLOCKFUNC, share_unlock) !=
          CURLSHE_OK ||
      curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_DNS) !=
          CURLSHE_OK ||
      curl_share_setopt(share, CURLSHOPT_SHARE, CURL_LOCK_DATA_SSL_SESSION) !=
          CURLSHE_OK) {
    if (share != nullptr) curl_share_cleanup(share);
    g_init_error = "libcurl could not create its shared cache";
    return;
  }
  g_share = share;
}

void on_deinit() {
  std::vector<CURL *> pooled;
  {
    std::unique_lock<std::mutex> lock(g_pool_mutex);
    g_stopping = true;
    g_abort.store(true);
    g_pool_idle.wait(lock, [] { return g_in_flight == 0; });
    pooled.swap(g_pool);
  }
  for (CURL *h : pooled) curl_easy_cleanup(h);
  if (g_share != nullptr) {
    curl_share_cleanup(g_share);
    g_share = nullptr;
  }
  if (g_curl_initialized) {
    curl_global_cleanup();
    g_curl_initialized = false;
  }
}

// One easy handle, borrowed from the pool for the length of a request and
// reset before it goes back.
class CurlLease {
 public:
  CurlLease() {
    std::lock_guard<std::mutex> lock(g_pool_mutex);
    if (g_stopping) {
      error_ = "request cancelled: vsql_clickhouse is being unloaded";
      return;
    }
    if (g_share == nullptr) {
      error_ = g_init_error;
      return;
    }
    if (!g_pool.empty()) {
      h_ = g_pool.back();
      g_pool.pop_back();
    } else {
      h_ = curl_easy_init();
    }
    if (h_ != nullptr) {
      ++g_in_flight;
    } else {
      error_ = "libcurl could not create a request handle";
    }
  }
  ~CurlLease() {
    if (h_ == nullptr) return;
    curl_easy_reset(h_);
    bool pooled = false;
    {
      std::lock_guard<std::mutex> lock(g_pool_mutex);
      if (!g_stopping && g_pool.size() < kMaxPooledHandles) {
        g_pool.push_back(h_);
        pooled = true;
      }
      --g_in_flight;
    }
    if (!pooled) curl_easy_cleanup(h_);
    g_pool_idle.notify_all();
  }
  CurlLease(const CurlLease &) = delete;
  CurlLease &operator=(const CurlLease &) = delete;

  CURL *get() const { return h_; }
  // Why get() is null.
  const char *error() const { return error_; }

 private:
  CURL *h_ = nullptr;
  const char *error_ = nullptr;
};

// ---------------------------------------------------------------------------
// Small string helpers.
// ---------------------------------------------------------------------------

bool is_space(char c) { return std::isspace(static_cast<unsigned char>(c)); }

bool is_name_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_';
}

std::string_view trim_right(std::string_view s) {
  while (!s.empty() && is_space(s.back())) s.remove_suffix(1);
  return s;
}

// Overwrites a secret before its memory is released.
void wipe(std::string &s) {
  volatile char *p = s.data();
  for (size_t i = 0; i < s.size(); ++i) p[i] = 0;
  s.clear();
}

std::string too_large(long long limit) {
  return "result is larger than vsql_clickhouse.max_result_bytes (" +
         std::to_string(limit) + " bytes)";
}

// ---------------------------------------------------------------------------
// Configuration snapshot, read once per call.
// ---------------------------------------------------------------------------

struct Config {
  std::string host;
  std::string database;
  std::string user;
  std::string password_keyring_id;
  std::string password_keyring_auth_id;
  std::string tls_ca_file;
  std::string settings;
  std::string session_settings;
  long long port;
  long long connect_timeout_ms;
  long long timeout_ms;
  long long max_result_bytes;
  unsigned long min_tls_version;
  bool secure;
  bool tls_verify;
};

Error read_config(Config &cfg) {
  struct StrVar {
    const char *name;
    std::string *dest;
  };
  const StrVar str_vars[] = {
      {"host", &cfg.host},
      {"database", &cfg.database},
      {"user", &cfg.user},
      {"password_keyring_id", &cfg.password_keyring_id},
      {"password_keyring_auth_id", &cfg.password_keyring_auth_id},
      {"tls_ca_file", &cfg.tls_ca_file},
      {"settings", &cfg.settings},
  };
  for (const auto &v : str_vars) {
    if (g_sys_vars.get(kExtName, v.name, *v.dest)) {
      return std::string("cannot read vsql_clickhouse.") + v.name;
    }
  }
  if (g_session_vars.get_session_str("session_settings",
                                     cfg.session_settings)) {
    return std::string("cannot read vsql_clickhouse.session_settings");
  }
  cfg.port = g_port;
  cfg.connect_timeout_ms = g_connect_timeout_ms;
  cfg.timeout_ms = g_timeout_ms;
  cfg.max_result_bytes = g_max_result_bytes;
  cfg.min_tls_version = g_min_tls_version;
  cfg.secure = g_secure;
  cfg.tls_verify = g_tls_verify;
  return std::nullopt;
}

long curl_tls_version(unsigned long index) {
  return index < std::size(kTlsVersionCurl) ? kTlsVersionCurl[index]
                                            : CURL_SSLVERSION_DEFAULT;
}

const char *tls_version_name(unsigned long index) {
  return index < std::size(kTlsVersionNames) ? kTlsVersionNames[index]
                                             : kTlsVersionNames[0];
}

// ---------------------------------------------------------------------------
// ClickHouse settings: 'name value, name value'. A value may be single-quoted
// to hold commas; a backslash escapes the next character.
// ---------------------------------------------------------------------------

using Params = std::vector<std::pair<std::string, std::string>>;

// Adds or replaces name=value, keeping the first position of a name.
void set_param(Params &params, std::string_view name, std::string value) {
  for (auto &p : params) {
    if (p.first == name) {
      p.second = std::move(value);
      return;
    }
  }
  params.emplace_back(std::string(name), std::move(value));
}

// Request parameters that build_params sets and that the result decoding
// depends on. Changing one would make results wrong without an error.
constexpr std::string_view kReservedSettings[] = {
    "database",
    "default_format",
    "enable_http_compression",
    "format_tsv_null_representation",
    "output_format_json_array_of_rows",
    "output_format_json_quote_64bit_integers",
    "output_format_json_validate_utf8",
    "output_format_tsv_crlf_end_of_line",
    "wait_end_of_query",
};

bool iequals(std::string_view a, std::string_view b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
           return std::tolower(static_cast<unsigned char>(x)) ==
                  std::tolower(static_cast<unsigned char>(y));
         });
}

bool is_reserved_setting(std::string_view name) {
  return std::any_of(std::begin(kReservedSettings), std::end(kReservedSettings),
                     [&](std::string_view r) { return iequals(r, name); });
}

Error parse_settings(std::string_view text, const char *source,
                     Params &params) {
  const size_t n = text.size();
  size_t i = 0;
  auto skip_space = [&] {
    while (i < n && is_space(text[i])) ++i;
  };
  auto fail = [&](const std::string &what) -> Error {
    return std::string("vsql_clickhouse.") + source + ": " + what;
  };

  skip_space();
  while (i < n) {
    const size_t name_start = i;
    while (i < n && is_name_char(text[i])) ++i;
    if (i == name_start) {
      return fail("expected a setting name at offset " + std::to_string(i));
    }
    const std::string_view name = text.substr(name_start, i - name_start);
    if (is_reserved_setting(name)) {
      return fail("setting '" + std::string(name) +
                  "' is set by vsql_clickhouse and cannot be changed" +
                  (iequals(name, "database") ? "; use vsql_clickhouse.database"
                                             : ""));
    }
    if (i == n || !is_space(text[i])) {
      return fail("expected a value after setting '" + std::string(name) +
                  "'");
    }
    skip_space();

    std::string value;
    value.reserve(n - i);
    if (i < n && text[i] == '\'') {
      ++i;
      bool closed = false;
      while (i < n) {
        char c = text[i++];
        if (c == '\\' && i < n) {
          value += text[i++];
        } else if (c == '\'') {
          closed = true;
          break;
        } else {
          value += c;
        }
      }
      if (!closed) {
        return fail("unterminated quote in the value of '" +
                    std::string(name) + "'");
      }
      skip_space();
    } else {
      size_t kept = 0;  // length of value up to its last non-space character
      while (i < n && text[i] != ',') {
        char c = text[i++];
        bool escaped = false;
        if (c == '\\' && i < n) {
          c = text[i++];
          escaped = true;
        }
        value += c;
        if (escaped || !is_space(c)) kept = value.size();
      }
      value.resize(kept);
    }
    if (value.empty()) {
      return fail("setting '" + std::string(name) + "' has no value");
    }
    set_param(params, name, std::move(value));

    if (i < n) {
      if (text[i] != ',') {
        return fail("expected ',' after the value of '" + std::string(name) +
                    "'");
      }
      ++i;
      skip_space();
    }
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// HTTP transport.
// ---------------------------------------------------------------------------

// How the result body is wanted. ClickHouse writes one row per line in both
// formats used here, with line breaks inside values escaped.
enum class Format {
  kJsonArray,     // ch_query: a JSON array of row objects
  kTabSeparated,  // single values and statements
};

enum class Body {
  kAll,        // the whole body, up to max_result_bytes
  kFirstLine,  // only the first row; the rest is read and dropped
  kErrorOnly,  // the result is not wanted; keep enough to report an error
};

// When the result itself is not wanted, this much of the body is still kept
// so that an error response can be reported.
constexpr size_t kErrorBodyBytes = 8192;

struct BodySink {
  std::string body;
  size_t limit;
  Body mode;
  bool overflow = false;
  bool line_done = false;
};

size_t on_body(char *data, size_t size, size_t nmemb, void *userp) {
  auto *sink = static_cast<BodySink *>(userp);
  const size_t len = size * nmemb;
  std::string_view chunk(data, len);
  switch (sink->mode) {
    case Body::kErrorOnly:
      if (sink->body.size() < kErrorBodyBytes) {
        sink->body.append(chunk.substr(0, kErrorBodyBytes - sink->body.size()));
      }
      return len;
    case Body::kFirstLine:
      if (sink->line_done) return len;
      if (const size_t nl = chunk.find('\n'); nl != std::string_view::npos) {
        chunk = chunk.substr(0, nl);
        sink->line_done = true;
      }
      break;
    case Body::kAll:
      break;
  }
  if (sink->body.size() + chunk.size() > sink->limit) {
    sink->overflow = true;
    return 0;  // aborts the transfer
  }
  sink->body.append(chunk);
  return len;
}

struct Response {
  std::string body;
  std::string summary;  // X-ClickHouse-Summary
  bool any_row = false;  // Body::kFirstLine: the reply held at least one row
};

const char *format_name(Format format) {
  return format == Format::kJsonArray ? "JSONEachRow" : "TabSeparated";
}

std::string response_header(CURL *h, const char *name) {
  curl_header *header = nullptr;
  if (curl_easy_header(h, name, 0, CURLH_HEADER, -1, &header) == CURLHE_OK &&
      header != nullptr && header->value != nullptr) {
    return header->value;
  }
  return {};
}

bool valid_host(std::string_view host) {
  return !host.empty() && std::all_of(host.begin(), host.end(), [](char c) {
    return is_name_char(c) || c == '.' || c == '-' || c == ':';
  });
}

std::string bracketed_host(const Config &cfg) {
  if (cfg.host.find(':') == std::string::npos) return cfg.host;
  return "[" + cfg.host + "]";
}

std::string origin(const Config &cfg) {
  return std::string(cfg.secure ? "https://" : "http://") +
         bracketed_host(cfg) + ":" + std::to_string(cfg.port);
}

bool is_code_name(std::string_view s) {
  return !s.empty() && std::all_of(s.begin(), s.end(), [](char c) {
    return std::isupper(static_cast<unsigned char>(c)) ||
           std::isdigit(static_cast<unsigned char>(c)) || c == '_';
  });
}

// Turns a ClickHouse error body such as
//   Code: 60. DB::Exception: Unknown table ... (UNKNOWN_TABLE) (version 25.8)
// into "ClickHouse error 60 (UNKNOWN_TABLE): Unknown table ...", putting the
// code name first so it survives the server's error-message length limit.
std::string clickhouse_error(long status, std::string_view body,
                             std::string code) {
  body = trim_right(body);

  constexpr std::string_view kCodePrefix = "Code: ";
  if (code.empty() && body.substr(0, kCodePrefix.size()) == kCodePrefix) {
    const size_t end = body.find('.', kCodePrefix.size());
    if (end != std::string_view::npos) {
      code.assign(body.substr(kCodePrefix.size(), end - kCodePrefix.size()));
    }
  }

  std::string_view message = body;
  constexpr std::string_view kException = "DB::Exception: ";
  if (const size_t ex = message.find(kException);
      ex != std::string_view::npos) {
    message.remove_prefix(ex + kException.size());
  }
  if (const size_t version = message.rfind(" (version ");
      version != std::string_view::npos) {
    message = message.substr(0, version);
  }

  std::string_view name;
  if (!message.empty() && message.back() == ')') {
    const size_t open = message.rfind('(');
    if (open != std::string_view::npos) {
      const std::string_view candidate =
          message.substr(open + 1, message.size() - open - 2);
      if (is_code_name(candidate)) {
        name = candidate;
        message = trim_right(message.substr(0, open));
      }
    }
  }

  std::string out = "ClickHouse error";
  if (!code.empty()) out += " " + code;
  if (!name.empty()) out += " (" + std::string(name) + ")";
  if (code.empty() && name.empty()) {
    out += " (HTTP " + std::to_string(status) + ")";
  }
  out += ": ";
  out += message.empty() ? std::string_view("empty response") : message;
  return out;
}

Error read_password(const Config &cfg, std::string &password) {
  password.clear();
  if (cfg.password_keyring_id.empty()) return std::nullopt;
  using Status = vsql::preview_keyring::KeyringCapability::Status;
  auto result =
      g_keyring.read(cfg.password_keyring_id, cfg.password_keyring_auth_id);
  switch (result.status) {
    case Status::OK:
      password = std::move(result.value);
      return std::nullopt;
    case Status::NOT_FOUND:
      return "keyring has no entry '" + cfg.password_keyring_id +
             "' (vsql_clickhouse.password_keyring_id)";
    case Status::UNAVAILABLE:
      return std::string(
          "vsql_clickhouse.password_keyring_id is set but no keyring "
          "component is loaded");
    case Status::ERROR:
      break;
  }
  return "keyring read failed for '" + cfg.password_keyring_id + "'";
}

Error build_params(const Config &cfg, Format format, Params &params) {
  set_param(params, "database", cfg.database);
  set_param(params, "default_format", format_name(format));
  if (format == Format::kJsonArray) {
    set_param(params, "output_format_json_array_of_rows", "1");
  }
  set_param(params, "wait_end_of_query", "1");
  set_param(params, "enable_http_compression", "1");
  set_param(params, "output_format_json_quote_64bit_integers", "0");
  set_param(params, "output_format_json_validate_utf8", "1");
  if (Error e = parse_settings(cfg.settings, "settings", params)) return e;
  return parse_settings(cfg.session_settings, "session_settings", params);
}

using UrlPtr = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;
using SlistPtr = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;

Error build_url(const Config &cfg, const Params &params, UrlPtr &url) {
  url.reset(curl_url());
  if (!url) return std::string("libcurl could not create a URL");
  const std::string host = bracketed_host(cfg);
  const std::string port = std::to_string(cfg.port);
  if (curl_url_set(url.get(), CURLUPART_SCHEME, cfg.secure ? "https" : "http",
                   0) != CURLUE_OK ||
      curl_url_set(url.get(), CURLUPART_HOST, host.c_str(), 0) != CURLUE_OK ||
      curl_url_set(url.get(), CURLUPART_PORT, port.c_str(), 0) != CURLUE_OK ||
      curl_url_set(url.get(), CURLUPART_PATH, "/", 0) != CURLUE_OK) {
    return "cannot build a URL for ClickHouse at " + origin(cfg);
  }
  for (const auto &p : params) {
    const std::string pair = p.first + "=" + p.second;
    if (curl_url_set(url.get(), CURLUPART_QUERY, pair.c_str(),
                     CURLU_APPENDQUERY | CURLU_URLENCODE) != CURLUE_OK) {
      return "cannot encode ClickHouse setting '" + p.first + "'";
    }
  }
  return std::nullopt;
}

// Sends one statement and reads the reply. Succeeds only on HTTP 200 with the
// body within max_result_bytes.
Error run_statement(const Config &cfg, std::string_view sql, Format format,
                    Body body, Response &resp) {
  if (!valid_host(cfg.host)) {
    return std::string(
        "vsql_clickhouse.host must be a host name or IP address (letters, "
        "digits, '.', '-', '_', ':')");
  }
  Params params;
  if (Error e = build_params(cfg, format, params)) return e;
  UrlPtr url(nullptr, &curl_url_cleanup);
  if (Error e = build_url(cfg, params, url)) return e;

  std::string password;
  struct WipeOnExit {
    std::string &s;
    ~WipeOnExit() { wipe(s); }
  } wipe_password{password};
  if (Error e = read_password(cfg, password)) return e;

  SlistPtr headers(
      curl_slist_append(nullptr, "Content-Type: text/plain; charset=utf-8"),
      &curl_slist_free_all);
  if (!headers) return std::string("libcurl could not build the headers");
  char curl_err[CURL_ERROR_SIZE] = {0};
  BodySink sink{{}, static_cast<size_t>(cfg.max_result_bytes), body};

  // Declared after everything it points at, so it is reset first.
  CurlLease lease;
  CURL *h = lease.get();
  if (h == nullptr) return std::string(lease.error());

  curl_easy_setopt(h, CURLOPT_CURLU, url.get());
  curl_easy_setopt(h, CURLOPT_PROTOCOLS_STR, "http,https");
  curl_easy_setopt(h, CURLOPT_SHARE, g_share);
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers.get());
  curl_easy_setopt(h, CURLOPT_USERNAME, cfg.user.c_str());
  if (!password.empty()) {
    curl_easy_setopt(h, CURLOPT_PASSWORD, password.c_str());
  }
  curl_easy_setopt(h, CURLOPT_POSTFIELDS, sql.empty() ? "" : sql.data());
  curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE,
                   static_cast<curl_off_t>(sql.size()));
  curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT_MS,
                   static_cast<long>(cfg.connect_timeout_ms));
  curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, static_cast<long>(cfg.timeout_ms));
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &sink);
  curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, on_progress);
  curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
  curl_easy_setopt(h, CURLOPT_ERRORBUFFER, curl_err);
  if (cfg.secure) {
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, cfg.tls_verify ? 1L : 0L);
    curl_easy_setopt(h, CURLOPT_SSL_VERIFYHOST, cfg.tls_verify ? 2L : 0L);
    curl_easy_setopt(h, CURLOPT_SSLVERSION,
                     curl_tls_version(cfg.min_tls_version));
    if (!cfg.tls_ca_file.empty()) {
      curl_easy_setopt(h, CURLOPT_CAINFO, cfg.tls_ca_file.c_str());
    }
  }

  const CURLcode rc = curl_easy_perform(h);
  if (sink.overflow) return too_large(cfg.max_result_bytes);
  if (rc == CURLE_ABORTED_BY_CALLBACK) {
    return std::string("request cancelled: vsql_clickhouse is being unloaded");
  }
  if (rc != CURLE_OK) {
    return "request to ClickHouse at " + origin(cfg) + " failed: " +
           (curl_err[0] != '\0' ? curl_err : curl_easy_strerror(rc));
  }
  long status = 0;
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
  if (status != 200) {
    return clickhouse_error(
        status, sink.body,
        response_header(h, "X-ClickHouse-Exception-Code"));
  }
  if (body != Body::kErrorOnly) {
    // Statements that return rows name their output format. A FORMAT clause
    // in the SQL overrides default_format, and the body would then be
    // decoded as the wrong format.
    const std::string got = response_header(h, "X-ClickHouse-Format");
    if (!got.empty() && got != format_name(format)) {
      return "ClickHouse replied in format " + got + ", not " +
             format_name(format) +
             "; remove the FORMAT clause, the function sets the format itself";
    }
  }
  resp.any_row = sink.line_done || !sink.body.empty();
  resp.body = std::move(sink.body);
  resp.summary = response_header(h, "X-ClickHouse-Summary");
  return std::nullopt;
}

// Rows written, from the X-ClickHouse-Summary header; 0 when it is absent or
// carries no written_rows field.
long long written_rows(std::string_view summary) {
  constexpr std::string_view kKey = "\"written_rows\":\"";
  const size_t at = summary.find(kKey);
  if (at == std::string_view::npos) return 0;
  const char *begin = summary.data() + at + kKey.size();
  long long rows = 0;
  const auto [ptr, ec] =
      std::from_chars(begin, summary.data() + summary.size(), rows);
  (void)ptr;
  return ec == std::errc() ? rows : 0;
}

// ---------------------------------------------------------------------------
// TabSeparated decoding for single values.
// ---------------------------------------------------------------------------

// The first field of the first row of a TabSeparated reply read with
// Body::kFirstLine; nullopt when there are no rows or the field is NULL. An
// empty first line is a row whose first field is the empty string.
std::optional<std::string> first_tsv_field(const Response &resp) {
  if (!resp.any_row) return std::nullopt;
  const std::string_view body = resp.body;
  std::string_view field = body.substr(0, body.find_first_of("\t\n"));
  // TabSeparated escapes a CR inside a value, so a raw one can only be the
  // line ending that output_format_tsv_crlf_end_of_line, set in the query's
  // SETTINGS clause, adds.
  if (!field.empty() && field.back() == '\r') field.remove_suffix(1);
  if (field == "\\N") return std::nullopt;
  std::string value;
  value.reserve(field.size());
  for (size_t i = 0; i < field.size(); ++i) {
    char c = field[i];
    if (c == '\\' && i + 1 < field.size()) {
      switch (field[++i]) {
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'r': c = '\r'; break;
        case 'n': c = '\n'; break;
        case 't': c = '\t'; break;
        case '0': c = '\0'; break;
        default: c = field[i]; break;
      }
    }
    value += c;
  }
  return value;
}

// The server version as major.minor.patch.
Error server_version(const Config &cfg, std::string &version) {
  Response resp;
  if (Error e = run_statement(cfg, "SELECT version()", Format::kTabSeparated,
                              Body::kFirstLine, resp)) {
    return e;
  }
  std::optional<std::string> value = first_tsv_field(resp);
  if (!value) return std::string("ClickHouse returned no version");
  version = std::move(*value);
  size_t dots = 0;
  for (size_t i = 0; i < version.size(); ++i) {
    if (version[i] == '.' && ++dots == 3) {
      version.resize(i);
      break;
    }
  }
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// JSON output for ch_status().
// ---------------------------------------------------------------------------

void append_json_string(std::string &out, std::string_view s) {
  out += '"';
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x",
                        static_cast<unsigned char>(c));
          out += buf;
        } else {
          out += c;
        }
    }
  }
  out += '"';
}

class JsonObject {
 public:
  void add(std::string_view key, std::string_view value) {
    begin(key);
    append_json_string(out_, value);
  }
  // Without this, a string literal would pick the bool overload.
  void add(std::string_view key, const char *value) {
    add(key, std::string_view(value));
  }
  void add(std::string_view key, long long value) {
    begin(key);
    out_ += std::to_string(value);
  }
  void add(std::string_view key, bool value) {
    begin(key);
    out_ += value ? "true" : "false";
  }
  std::string finish() {
    out_ += '}';
    return std::move(out_);
  }

 private:
  void begin(std::string_view key) {
    if (out_.size() > 1) out_ += ", ";
    append_json_string(out_, key);
    out_ += ": ";
  }
  std::string out_ = "{";
};

// ---------------------------------------------------------------------------
// Result plumbing. When a result is larger than the output buffer, the server
// grows the buffer and calls the function again for the same row. The result
// is kept between the two calls so that ClickHouse runs the query only once.
// ---------------------------------------------------------------------------

struct PendingResult {
  bool active = false;
  std::string key;
  std::string value;
};

void pending_prerun(PrerunArgs, PrerunResult result) try {
  result.set_user_data(new PendingResult());
} catch (...) {
  result.error("vsql_clickhouse: out of memory");
}

void pending_postrun(PostrunArgs args) {
  args.delete_state<PendingResult>();
}

// Produces a string result through compute, which sets value (nullopt for
// SQL NULL) or returns an error. A kept result is used only for the retry it
// was kept for: same key, and a buffer now large enough to hold it.
template <typename Compute>
void serve(PendingResult &st, std::string_view key, StringResult &out,
           Compute compute) {
  if (st.active) {
    st.active = false;
    if (st.key == key && out.buffer().size() >= st.value.size()) {
      out.set(st.value);
      std::string().swap(st.value);
      return;
    }
    std::string().swap(st.value);
  }
  std::optional<std::string> value;
  if (Error e = compute(value)) {
    out.error(*e);
    return;
  }
  if (!value) {
    out.set_null();
    return;
  }
  if (value->size() <= out.buffer().size()) {
    out.set(*value);
    return;
  }
  st.key.assign(key);
  st.value = std::move(*value);
  st.active = true;
  out.set(st.value);  // reports the full length; the server calls again
}

template <typename Result>
void report(Result &out, const char *fn, const char *what) {
  out.error(std::string(fn) + ": " + what);
}

// ---------------------------------------------------------------------------
// SQL functions.
// ---------------------------------------------------------------------------

// ch_query(sql): every row as a JSON object, in one JSON array.
void ch_query_impl(PendingResult &st, StringArg sql, StringResult out) try {
  if (sql.is_null()) {
    out.set_null();
    return;
  }
  serve(st, sql.value(), out, [&](std::optional<std::string> &value) -> Error {
    Config cfg;
    Response resp;
    if (Error e = read_config(cfg)) return e;
    if (Error e = run_statement(cfg, sql.value(), Format::kJsonArray,
                                Body::kAll, resp)) {
      return e;
    }
    // ClickHouse puts each row on its own line; values never hold a raw
    // line break, so dropping them all leaves compact JSON.
    resp.body.erase(std::remove(resp.body.begin(), resp.body.end(), '\n'),
                    resp.body.end());
    // A SETTINGS clause in the SQL overrides the URL parameters, so
    // output_format_json_array_of_rows = 0 there yields bare row objects.
    // A statement with no result set has an empty body.
    if (!resp.body.empty() &&
        (resp.body.front() != '[' || resp.body.back() != ']')) {
      return "ClickHouse did not reply with a JSON array; a SETTINGS clause "
             "in the query must not change the output format";
    }
    value = std::move(resp.body);
    return std::nullopt;
  });
} catch (const std::exception &e) {
  report(out, "ch_query", e.what());
} catch (...) {
  report(out, "ch_query", "unexpected error");
}

// ch_scalar(sql): first column of the first row, as ClickHouse prints it.
void ch_scalar_impl(PendingResult &st, StringArg sql, StringResult out) try {
  if (sql.is_null()) {
    out.set_null();
    return;
  }
  serve(st, sql.value(), out, [&](std::optional<std::string> &value) -> Error {
    Config cfg;
    Response resp;
    if (Error e = read_config(cfg)) return e;
    if (Error e = run_statement(cfg, sql.value(), Format::kTabSeparated,
                                Body::kFirstLine, resp)) {
      return e;
    }
    value = first_tsv_field(resp);
    return std::nullopt;
  });
} catch (const std::exception &e) {
  report(out, "ch_scalar", e.what());
} catch (...) {
  report(out, "ch_scalar", "unexpected error");
}

// ch_exec(sql): runs a statement for its effect; returns rows written.
void ch_exec_impl(StringArg sql, IntResult out) try {
  if (sql.is_null()) {
    out.set_null();
    return;
  }
  Config cfg;
  Response resp;
  Error e = read_config(cfg);
  if (!e) {
    e = run_statement(cfg, sql.value(), Format::kTabSeparated,
                      Body::kErrorOnly, resp);
  }
  if (e) {
    out.error(*e);
    return;
  }
  out.set(written_rows(resp.summary));
} catch (const std::exception &e) {
  report(out, "ch_exec", e.what());
} catch (...) {
  report(out, "ch_exec", "unexpected error");
}

// ch_server_version(): major.minor.patch of the ClickHouse server.
void ch_server_version_impl(StringResult out) try {
  Config cfg;
  std::string version;
  Error e = read_config(cfg);
  if (!e) e = server_version(cfg, version);
  if (e) {
    out.error(*e);
    return;
  }
  out.set(version);
} catch (const std::exception &e) {
  report(out, "ch_server_version", e.what());
} catch (...) {
  report(out, "ch_server_version", "unexpected error");
}

// ch_status(): configuration and whether the server answers. Never fails
// because the server is unreachable; that is reported in server_error.
void ch_status_impl(PendingResult &st, StringResult out) try {
  serve(st, {}, out, [&](std::optional<std::string> &value) -> Error {
    Config cfg;
    if (Error e = read_config(cfg)) return e;
    std::string version;
    const Error server_err = server_version(cfg, version);

    JsonObject json;
    json.add("host", cfg.host);
    json.add("port", cfg.port);
    json.add("database", cfg.database);
    json.add("user", cfg.user);
    json.add("password", cfg.password_keyring_id.empty() ? "not configured"
                                                         : "from keyring");
    json.add("password_keyring_id", cfg.password_keyring_id);
    json.add("password_keyring_auth_id", cfg.password_keyring_auth_id);
    json.add("secure", cfg.secure);
    json.add("tls_verify", cfg.tls_verify);
    json.add("tls_ca_file", cfg.tls_ca_file);
    json.add("min_tls_version", tls_version_name(cfg.min_tls_version));
    json.add("connect_timeout_ms", cfg.connect_timeout_ms);
    json.add("timeout_ms", cfg.timeout_ms);
    json.add("max_result_bytes", cfg.max_result_bytes);
    json.add("settings", cfg.settings);
    json.add("session_settings", cfg.session_settings);
    json.add("curl_version", curl_version());
    json.add("server_version", server_err ? std::string() : version);
    json.add("server_error", server_err.value_or(std::string()));
    value = json.finish();
    return std::nullopt;
  });
} catch (const std::exception &e) {
  report(out, "ch_status", e.what());
} catch (...) {
  report(out, "ch_status", "unexpected error");
}

}  // namespace

VEF_GENERATE_ENTRY_POINTS(
    make_extension()
        .with(g_sys_vars)
        .with(g_session_vars)
        .with(g_keyring)
        .on_init<&on_init>()
        .on_deinit<&on_deinit>()
        .func(make_func<&ch_query_impl>("ch_query")
                  .returns(STRING)
                  .param(STRING)
                  .buffer_size(65536)
                  .max_result_length(kMaxResultBytes)
                  .prerun<&pending_prerun>()
                  .postrun<&pending_postrun>()
                  .build())
        .func(make_func<&ch_scalar_impl>("ch_scalar")
                  .returns(STRING)
                  .param(STRING)
                  .buffer_size(1024)
                  .max_result_length(kMaxResultBytes)
                  .prerun<&pending_prerun>()
                  .postrun<&pending_postrun>()
                  .build())
        .func(make_func<&ch_exec_impl>("ch_exec")
                  .returns(INT)
                  .param(STRING)
                  .build())
        .func(make_func<&ch_server_version_impl>("ch_server_version")
                  .returns(STRING)
                  .no_params()
                  .buffer_size(64)
                  .max_result_length(64)
                  .build())
        .func(make_func<&ch_status_impl>("ch_status")
                  .returns(STRING)
                  .no_params()
                  .buffer_size(4096)
                  .max_result_length(65536)
                  .prerun<&pending_prerun>()
                  .postrun<&pending_postrun>()
                  .build()))
