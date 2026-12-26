#pragma once
#include <cctype>
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <iostream>
#include <libpq-fe.h>
#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <regex>
#include <shared_mutex>
#include <sstream>
#include <vector>
#include <zlib.h>
using namespace std;
using J = nlohmann::json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

// Precompute gzip once per cache entry; cpp-httplib otherwise recompresses
// multi-megabyte JSON bodies on every request.
string gzipCompress(const string &input) {
  z_stream stream{};
  if (deflateInit2(&stream, Z_DEFAULT_COMPRESSION, Z_DEFLATED, 15 + 16, 8,
                   Z_DEFAULT_STRATEGY) != Z_OK)
    throw runtime_error("gzip init failed");
  uLong bound = deflateBound(&stream, input.size());
  string out(bound, '\0');
  stream.next_in = reinterpret_cast<Bytef *>(const_cast<char *>(input.data()));
  stream.avail_in = input.size();
  stream.next_out = reinterpret_cast<Bytef *>(out.data());
  stream.avail_out = out.size();
  int rc = deflate(&stream, Z_FINISH);
  deflateEnd(&stream);
  if (rc != Z_STREAM_END)
    throw runtime_error("gzip compression failed");
  out.resize(stream.total_out);
  return out;
}
struct EncodedBody {
  string raw;
  string gzip;
  explicit EncodedBody(string body)
      : raw(move(body)), gzip(gzipCompress(raw)) {}
};

string env(const char *k, string fallback = "") {
  auto v = getenv(k);
  return v ? v : fallback;
}
string required(const char *k) {
  auto v = env(k);
  if (v.empty())
    throw runtime_error(string("Missing ") + k);
  return v;
}
string stamp(time_t t = time(nullptr),
             const char *format = "%Y-%m-%d %H:%M:%S.000Z") {
  tm x{};
  gmtime_r(&t, &x);
  char out[64];
  strftime(out, sizeof out, format, &x);
  return out;
}
time_t epoch(string s) {
  tm x{};
  if (s.size() < 19)
    throw runtime_error("Invalid timestamp");
  s[10] = ' ';
  if (!strptime(s.c_str(), "%Y-%m-%d %H:%M:%S", &x))
    throw runtime_error("Invalid timestamp");
  return timegm(&x);
}
string escapeURL(const string &s) {
  auto p = curl_easy_escape(nullptr, s.c_str(), s.size());
  if (!p)
    throw runtime_error("URL encoding failed");
  string out(p);
  curl_free(p);
  return out;
}
string ident(string s) {
  if (!regex_match(s, regex("[A-Za-z0-9_-]{1,64}")))
    throw runtime_error("Invalid id");
  return s;
}
size_t receive(char *p, size_t a, size_t b, void *o) {
  auto &s = *static_cast<string *>(o);
  if (s.size() + a * b > 64000000)
    return 0;
  s.append(p, a * b);
  return a * b;
}
struct HttpError : runtime_error {
  long code;
  HttpError(long c) : runtime_error("HTTP " + to_string(c)), code(c) {}
};
string request(string url, string method = "GET", const J &body = nullptr,
               string auth = "", bool app = false, bool proxy = false) {
  thread_local unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(
      curl_easy_init(), curl_easy_cleanup);
  auto h = handle.get();
  if (!h)
    throw runtime_error("curl init");
  curl_easy_reset(h);
  string text, raw = body.dump();
  curl_slist *headers = nullptr;
  auto header = [&](string v) {
    if (v.find_first_of("\r\n") != string::npos)
      throw runtime_error("Invalid header");
    headers = curl_slist_append(headers, v.c_str());
  };
  if (!auth.empty())
    header("Authorization: " + auth);
  if (!body.is_null())
    header("Content-Type: application/json");
  if (app) {
    header("x-app-id: 178113");
    header("Accept: application/json");
  }
  unique_ptr<curl_slist, decltype(&curl_slist_free_all)> guard(
      headers, curl_slist_free_all);
  curl_easy_setopt(h, CURLOPT_URL, url.c_str());
  curl_easy_setopt(h, CURLOPT_HTTPHEADER, headers);
  curl_easy_setopt(h, CURLOPT_USERAGENT,
                   app ? "RevoFitness/5.1" : "RevoTracker/1");
  curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
  curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, 5L);
  curl_easy_setopt(h, CURLOPT_TIMEOUT, 20L);
  curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, receive);
  curl_easy_setopt(h, CURLOPT_WRITEDATA, &text);
  curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
  if (proxy && !env("PROXY_USERNAME").empty()) {
    curl_easy_setopt(
        h, CURLOPT_PROXY,
        (env("DOMAIN_NAME", "p.webshare.io") + ":" + env("PROXY_PORT", "80"))
            .c_str());
    curl_easy_setopt(h, CURLOPT_PROXYUSERNAME, env("PROXY_USERNAME").c_str());
    curl_easy_setopt(h, CURLOPT_PROXYPASSWORD, env("PROXY_PASSWORD").c_str());
    if (env("PROXY_INSECURE_TLS") == "1" ||
        env("PROXY_INSECURE_TLS") == "true")
      curl_easy_setopt(h, CURLOPT_SSL_VERIFYPEER, 0L);
  }
  if (!body.is_null())
    curl_easy_setopt(h, CURLOPT_POSTFIELDS, raw.c_str());
  curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method.c_str());
  auto rc = curl_easy_perform(h);
  long status = 0;
  curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
  if (proxy && (rc || status >= 400) && !env("PROXY_USERNAME").empty())
    return request(url, method, body, auth, app, false);
  if (rc)
    throw runtime_error(curl_easy_strerror(rc));
  if (status < 200 || status >= 300)
    throw HttpError(status);
  return text;
}

// ---- PostgreSQL ------------------------------------------------------------
string pgUrl() {
  auto url = env("REVO_PG", env("DATABASE_URL"));
  if (url.empty())
    throw runtime_error("Missing REVO_PG or DATABASE_URL");
  return url;
}
struct PgConn {
  PGconn *conn = nullptr;
  string current;
  ~PgConn() {
    if (conn)
      PQfinish(conn);
  }
};
PGconn *pg() {
  thread_local PgConn state;
  auto url = pgUrl();
  if (state.conn && state.current != url) {
    PQfinish(state.conn);
    state.conn = nullptr;
  }
  if (!state.conn) {
    state.conn = PQconnectdb(url.c_str());
    if (PQstatus(state.conn) != CONNECTION_OK) {
      string error = PQerrorMessage(state.conn);
      PQfinish(state.conn);
      state.conn = nullptr;
      throw runtime_error("PostgreSQL unavailable: " + error);
    }
    state.current = url;
  } else if (PQstatus(state.conn) != CONNECTION_OK) {
    PQreset(state.conn);
    if (PQstatus(state.conn) != CONNECTION_OK) {
      string error = PQerrorMessage(state.conn);
      PQfinish(state.conn);
      state.conn = nullptr;
      throw runtime_error("PostgreSQL unavailable: " + error);
    }
  }
  return state.conn;
}
struct PgResult {
  PGresult *res;
  explicit PgResult(PGresult *r) : res(r) {
    if (!r) {
      throw runtime_error(string("PostgreSQL: ") + PQerrorMessage(pg()));
    }
    auto state = PQresultStatus(r);
    if (state != PGRES_TUPLES_OK && state != PGRES_COMMAND_OK) {
      string error = PQresultErrorMessage(r);
      PQclear(r);
      res = nullptr;
      throw runtime_error("PostgreSQL: " + error);
    }
  }
  ~PgResult() {
    if (res)
      PQclear(res);
  }
  PgResult(const PgResult &) = delete;
  PgResult &operator=(const PgResult &) = delete;
  int rows() const { return PQntuples(res); }
  int cols() const { return PQnfields(res); }
  bool null(int r, int c) const { return PQgetisnull(res, r, c); }
  string text(int r, int c) const {
    return null(r, c) ? "" : string(PQgetvalue(res, r, c), PQgetlength(res, r, c));
  }
  long long num(int r, int c) const {
    if (null(r, c))
      return 0;
    return stoll(text(r, c));
  }
  double dbl(int r, int c) const {
    if (null(r, c))
      return 0;
    return stod(text(r, c));
  }
  bool boolean(int r, int c) const { return text(r, c) == "t"; }
};
PgResult query(const string &sql, const vector<optional<string>> &params = {}) {
  vector<const char *> values;
  vector<int> lengths, formats, binaries;
  values.reserve(params.size());
  for (auto &p : params) {
    values.push_back(p.has_value() ? p->c_str() : nullptr);
    lengths.push_back(0);
    formats.push_back(0);
    binaries.push_back(0);
  }
  return PgResult(PQexecParams(pg(), sql.c_str(), params.size(), nullptr,
                               values.data(), lengths.data(), formats.data(), 0));
}
void exec(const string &sql, const vector<optional<string>> &params = {}) {
  query(sql, params);
}
string jsonText(const J &value) { return value.dump(); }
J okJson(const J &data) { return J({{"message", "Success"}, {"data", data}}); }

J stateGet(const string &key) {
  auto result = query("SELECT value FROM tracker_state WHERE key=$1", {key});
  if (!result.rows() || result.null(0, 0))
    return nullptr;
  return J::parse(result.text(0, 0));
}
void stateSet(const string &key, const J &value) {
  exec("INSERT INTO tracker_state(key,value,updated_at) VALUES($1,$2::jsonb,now()) "
       "ON CONFLICT(key) DO UPDATE SET value=excluded.value,updated_at=now()",
       {key, value.dump()});
}

mutex logLock;
deque<J> events;
uint64_t eventNumber = 0;
using Metric = array<long long, 3>;
map<string, Metric> metrics;
atomic<long long> totalRequests{0}, totalErrors{0};
time_t startedAt = time(nullptr);
void logEvent(string message, string level = "info", string stage = "") {
  lock_guard lock(logLock);
  cerr << message << endl;
  J entry = {{"sequence", ++eventNumber}, {"type", "log"},
             {"level", level}, {"message", message}, {"timestamp", stamp()}};
  if (!stage.empty())
    entry["stage"] = stage;
  events.push_back(entry);
  if (events.size() > 200)
    events.pop_front();
}
constexpr long long ALERT_COOLDOWN_SECONDS = 600;
struct AlertRecord {
  string title;
  long long occurrences = 0;
  time_t firstAt = 0;
  time_t lastSentAt = 0;
};
mutex alertLock;
map<string, AlertRecord> alertStates;

string alertLower(string value) {
  transform(value.begin(), value.end(), value.begin(),
            [](unsigned char c) { return static_cast<char>(tolower(c)); });
  return value;
}
string alertTrim(string value) {
  size_t start = value.find_first_not_of(" \t\r\n");
  if (start == string::npos)
    return "";
  size_t end = value.find_last_not_of(" \t\r\n");
  return value.substr(start, end - start + 1);
}
string truncateAlert(const string &text, size_t max) {
  if (text.size() <= max)
    return text;
  return text.substr(0, max - 3) + "...";
}
string formatAlertDuration(time_t seconds) {
  if (seconds < 60)
    return to_string(seconds) + "s";
  long long minutes = seconds / 60;
  if (minutes < 60)
    return to_string(minutes) + "m";
  long long hours = minutes / 60;
  long long remMinutes = minutes % 60;
  if (hours < 24)
    return to_string(hours) + "h " + to_string(remMinutes) + "m";
  long long days = hours / 24;
  return to_string(days) + "d " + to_string(hours % 24) + "h";
}
bool alertMuted(const string &key) {
  istringstream list(env("ALERTS_MUTE"));
  string item;
  while (getline(list, item, ',')) {
    item = alertLower(alertTrim(item));
    if (item == "*" || item == key)
      return true;
  }
  return false;
}
bool sendTelegramMessage(const string &message) {
  string token = env("TELEGRAM_BOT_TOKEN");
  string userId = env("TELEGRAM_USER_ID");
  if (token.empty() || userId.empty()) {
    logEvent("Telegram notification skipped: credentials not configured", "warn");
    return false;
  }
  try {
    request("https://api.telegram.org/bot" + token + "/sendMessage", "POST",
            {{"chat_id", userId}, {"text", message}});
    return true;
  } catch (const exception &e) {
    logEvent("Telegram notification failed: " + string(e.what()), "warn");
    return false;
  }
}
void alert(const string &job, const string &detail = "") {
  string key = alertLower(job);
  time_t now = time(nullptr);
  bool muted = alertMuted(key);
  bool suppressed = false;
  long long occurrences = 0;
  time_t firstAt = 0;
  time_t previousLastSent = 0;
  string message;
  {
    lock_guard lock(alertLock);
    auto &state = alertStates[key];
    if (state.occurrences == 0) {
      state.title = job;
      state.firstAt = now;
    }
    state.occurrences++;
    occurrences = state.occurrences;
    firstAt = state.firstAt;
    if (!muted) {
      if (state.lastSentAt != 0 &&
          now - state.lastSentAt < ALERT_COOLDOWN_SECONDS) {
        suppressed = true;
      } else {
        previousLastSent = state.lastSentAt;
        state.lastSentAt = now;
        message = "Revo Tracker: " + job + " failed";
        if (!detail.empty())
          message += "\n" + truncateAlert(detail, 300);
        if (occurrences > 1)
          message += "\nOccurrences: " + to_string(occurrences) + " since " +
                     stamp(firstAt);
        message += "\nTime: " + stamp(now);
      }
    }
  }
  if (muted) {
    logEvent("Alert " + key + " muted by ALERTS_MUTE (" +
                 to_string(occurrences) + " occurrences)",
             "warn");
    return;
  }
  if (suppressed) {
    logEvent("Alert " + key + " suppressed (" + to_string(occurrences) +
                 " occurrences, cooldown " + to_string(ALERT_COOLDOWN_SECONDS) +
                 "s)",
             "warn");
    return;
  }
  if (!sendTelegramMessage(message)) {
    lock_guard lock(alertLock);
    auto it = alertStates.find(key);
    if (it != alertStates.end() && it->second.lastSentAt == now)
      it->second.lastSentAt = previousLastSent;
  }
}
void resolveAlert(const string &job) {
  string key = alertLower(job);
  string title;
  long long occurrences = 0;
  time_t firstAt = 0;
  bool muted = alertMuted(key);
  {
    lock_guard lock(alertLock);
    auto it = alertStates.find(key);
    if (it == alertStates.end())
      return;
    title = it->second.title;
    occurrences = it->second.occurrences;
    firstAt = it->second.firstAt;
    alertStates.erase(it);
  }
  time_t now = time(nullptr);
  string duration = formatAlertDuration(now > firstAt ? now - firstAt : 0);
  logEvent("Alert " + key + " resolved after " + duration + " (" +
               to_string(occurrences) + " failed attempts)",
           "info");
  if (muted) {
    logEvent("Alert " + key + " recovery muted by ALERTS_MUTE", "warn");
    return;
  }
  string message = "Revo Tracker: " + title + " recovered after " + duration +
                   " (" + to_string(occurrences) +
                   (occurrences == 1 ? " failed attempt)" : " failed attempts)") +
                   "\nTime: " + stamp(now);
  sendTelegramMessage(message);
}
void metricRecord(const string &key, long long ms, bool error) {
  lock_guard lock(logLock);
  auto &m = metrics[key];
  m[0]++;
  m[1] += ms;
  m[2] = max(m[2], ms);
  if (error)
    totalErrors++;
}
J readFile(const string &path, J fallback = J::array()) {
  ifstream file(path);
  return file ? J::parse(file) : fallback;
}
void save(const string &path, const J &data) {
  if (fs::path(path).has_parent_path())
    fs::create_directories(fs::path(path).parent_path());
  ofstream f(path + ".tmp");
  f << data.dump();
  f.close();
  if (!f)
    throw runtime_error("Write failed");
  fs::rename(path + ".tmp", path);
}
