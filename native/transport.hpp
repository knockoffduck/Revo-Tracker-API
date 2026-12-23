#pragma once
#include "revo.h"
#include <curl/curl.h>
#include <filesystem>
#include <fstream>
#include <httplib.h>
#include <iostream>
#include <libxml/HTMLparser.h>
#include <libxml/xpath.h>
#include <mariadb/mysql.h>
#include <nlohmann/json.hpp>
#include <regex>
#include <shared_mutex>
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
const string gyms = "Revo_Gyms", counts = "Revo_Gym_Count",
             cache = "gym_trend_cache";
const string portal =
    env("REVO_PORTAL",
        "https://revocentral.revofitness.com.au/portal/club-counter.php");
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
  // Keep connections per worker, resetting headers, credentials and callbacks.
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
struct PB {
  string base = required("POCKETBASE_URL") + "/api/collections/", token;
  bool privileged;
  explicit PB(bool admin = true) : privileged(admin) {}
  void login() {
    static mutex auth;
    static string cached;
    static time_t expires = 0;
    lock_guard lock(auth);
    if (token != cached && time(nullptr) < expires) {
      token = cached;
      return;
    }

    token =
        J::parse(request(base + "_superusers/auth-with-password", "POST",
                         {{"identity", required("POCKETBASE_ADMIN_EMAIL")},
                          {"password", required("POCKETBASE_ADMIN_PASSWORD")}}))
            .at("token");
    if (token.empty())
      throw runtime_error("Missing token");
    cached = token;
    expires = time(nullptr) + 3600;
  }
  J call(string path, string method = "GET", const J &body = nullptr) {
    if (privileged && token.empty())
      login();
    string raw;
    try {
      raw = request(base + path, method, body, token);
    } catch (HttpError &e) {
      if (!privileged || (e.code != 401 && e.code != 403))
        throw;
      login();
      raw = request(base + path, method, body, token);
    }
    return raw.empty() ? J(nullptr) : J::parse(raw);
  }
  J list(string collection, string filter = "", string fields = "",
         string sort = "", int limit = 0) {
    J rows = J::array();
    int size = limit ? limit : 500;
    string path = collection + "/records?perPage=" + to_string(size) +
                  "&filter=" + escapeURL(filter) +
                  "&fields=" + escapeURL(fields) + "&sort=" + escapeURL(sort);
    for (int i = 1;; i++) {
      auto page = call(path + "&page=" + to_string(i));
      auto &items = page.at("items");
      if (!items.is_array())
        throw runtime_error("Invalid page");
      rows.insert(rows.end(), items.begin(), items.end());
      if (limit || i >= page.at("totalPages").get<int>())
        break;
    }
    return rows;
  }
  void write(string collection, J obj, string id = "") {
    call(collection + "/records" + (id.empty() ? "" : "/" + ident(id)),
         id.empty() ? "POST" : "PATCH", obj);
  }
};
J success(J data) { return {{"message", "Success"}, {"data", data}}; }
J latest(bool snapshot) {
  PB db(!snapshot);
  auto head = db.list(counts, "", "created", "-created", 1);
  if (head.empty())
    throw runtime_error("No snapshot");
  string ts = head.at(0).at("created");
  epoch(ts);
  auto rows = db.list(
      counts, "created=" + J(ts).dump(),
      snapshot ? "id,gym_id,gym_name,name,count,ratio,percentage,created" : "",
      "-percentage");
  if (!snapshot)
    return success(rows);
  auto locations = db.list(gyms, "active=true",
                           "id,name,timezone,address,postcode,state,area_size,"
                           "latitude,longitude,Squat_Racks");
  if (rows.empty() || locations.empty())
    throw runtime_error("Empty snapshot");
  return {{"expiresAt", (time(nullptr) + 60) * 1000},
          {"timestamp", ts},
          {"records", rows},
          {"gyms", locations}};
}
J trends(string id) {
  PB db;
  J data = J::object();
  for (auto &r : db.list(cache, id.empty() ? "" : "gym_id='" + ident(id) + "'",
                         "gym_id,day_of_week,trend_data")) {
    data[r.at("gym_id").get<string>()].push_back(
        {{"dayOfWeek", r.at("day_of_week")}, {"slots", r.at("trend_data")}});
  }
  if (!id.empty() && !data.contains(id))
    throw runtime_error("Missing trends");
  return success(id.empty() ? data : data.at(id));
}
