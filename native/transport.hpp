#pragma once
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
using namespace std;
using J = nlohmann::json;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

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
PGconn *pg() {
  thread_local PGconn *conn = nullptr;
  thread_local string current;
  auto url = pgUrl();
  if (conn && current != url) {
    PQfinish(conn);
    conn = nullptr;
  }
  if (!conn) {
    conn = PQconnectdb(url.c_str());
    if (PQstatus(conn) != CONNECTION_OK) {
      string error = PQerrorMessage(conn);
      PQfinish(conn);
      conn = nullptr;
      throw runtime_error("PostgreSQL unavailable: " + error);
    }
    current = url;
  } else if (PQstatus(conn) != CONNECTION_OK) {
    PQreset(conn);
    if (PQstatus(conn) != CONNECTION_OK) {
      string error = PQerrorMessage(conn);
      PQfinish(conn);
      conn = nullptr;
      throw runtime_error("PostgreSQL unavailable: " + error);
    }
  }
  return conn;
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
void alert(string job) {
  logEvent(job + " failed", "error");
  try {
    if (!env("TELEGRAM_BOT_TOKEN").empty() && !env("TELEGRAM_USER_ID").empty())
      request("https://api.telegram.org/bot" + required("TELEGRAM_BOT_TOKEN") +
                  "/sendMessage",
              "POST",
              {{"chat_id", required("TELEGRAM_USER_ID")},
               {"text", "Revo Tracker: " + job + " failed"}});
  } catch (...) {
    logEvent("Telegram notification failed", "warn");
  }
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
