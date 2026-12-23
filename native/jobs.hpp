#pragma once
#include "scraper.hpp"
#include <unicode/timezone.h>
struct Zone {
  unique_ptr<icu::TimeZone> tz;
  explicit Zone(string name)
      : tz(icu::TimeZone::createTimeZone(icu::UnicodeString::fromUTF8(
            name.empty() ? "Australia/Perth" : name))) {
    if (*tz == icu::TimeZone::getUnknown())
      throw runtime_error("Invalid timezone");
  }
  time_t local(time_t utc) {
    int32_t raw = 0, dst = 0;
    UErrorCode e = U_ZERO_ERROR;
    tz->getOffset(utc * 1000.0, false, raw, dst, e);
    if (U_FAILURE(e))
      throw runtime_error("Offset unavailable");
    return utc + (raw + dst) / 1000;
  }
};
string range(time_t start, time_t end) {
  return "created>='" + stamp(start) + "' && created<'" + stamp(end) + "'";
}
J replay() {
  PB db;
  time_t end = (time(nullptr) - 120) / 1800 * 1800;
  map<string, Zone> clocks;
  for (auto &g : db.list(gyms, "active=true", "id,timezone"))
    clocks.try_emplace(g.at("id").get<string>(), g.value("timezone", ""));
  J hours = J::array();
  for (auto &r : db.list(counts, range(end - 27 * 3600, end),
                         "gym_id,created,count,percentage")) {
    auto id = r.at("gym_id").get<string>();
    if (!clocks.count(id) || r["count"].is_null())
      continue;
    hours.push_back({{"id", ident(id)},
                     {"hour", stamp(clocks.at(id).local(epoch(r.at("created"))),
                                    "%Y-%m-%dT%H")},
                     {"count", r["count"]},
                     {"percentage", r["percentage"]}});
  }
  string input = hours.dump();
  vector<uint8_t> out(input.size() * 2 + 100);
  auto n = rv_replay((const uint8_t *)input.data(), input.size(), out.data(),
                     out.size());
  if (!n)
    throw runtime_error("Replay failed");
  J data = J::object();
  for (auto &h : J::parse(out.begin(), out.begin() + n))
    data[h.at("id").get<string>()][h.at("hour").get<string>()] =
        J::array({h["count"], h.value("percentage", J(nullptr))});
  return {{"until", end * 1000}, {"data", data}};
}
struct Mirror {
  unique_ptr<MYSQL, decltype(&mysql_close)> db{nullptr, mysql_close};
  Mirror() {
    auto url = env("TREND_MYSQL_URL");
    if (url.empty())
      return;
    unique_ptr<CURLU, decltype(&curl_url_cleanup)> u(curl_url(),
                                                     curl_url_cleanup);
    if (curl_url_set(u.get(), CURLUPART_URL, url.c_str(),
                     CURLU_NON_SUPPORT_SCHEME))
      throw runtime_error("Invalid database URL");
    auto get = [&](CURLUPart part) {
      char *v = nullptr;
      if (curl_url_get(u.get(), part, &v, CURLU_URLDECODE))
        return string();
      string s(v);
      curl_free(v);
      return s;
    };
    string port = get(CURLUPART_PORT);
    db.reset(mysql_init(nullptr));
    if (!db || get(CURLUPART_SCHEME) != "mysql" ||
        !mysql_real_connect(db.get(), get(CURLUPART_HOST).c_str(),
                            get(CURLUPART_USER).c_str(),
                            get(CURLUPART_PASSWORD).c_str(),
                            get(CURLUPART_PATH).substr(1).c_str(),
                            port.empty() ? 3306 : stoi(port), nullptr, 0))
      throw runtime_error("MySQL unavailable");
  }
  void write(string id, int day, const J &slots) {
    if (!db)
      return;
    // Both id and slots are restricted to the internal generated week format.
    string sql = "INSERT INTO gym_trend_cache (gym_id,day_of_week,trend_data) "
                 "VALUES ('" +
                 ident(id) + "'," + to_string(day) + ",'" + slots.dump() +
                 "') ON DUPLICATE KEY UPDATE "
                 "trend_data=VALUES(trend_data),updated_at=CURRENT_TIMESTAMP";
    if (mysql_query(db.get(), sql.c_str()))
      throw runtime_error("MySQL write failed");
  }
};
#include "rolling.hpp"
J generate(int days, J selected = J::array()) {
  if (days < 1 || days > 3660)
    throw runtime_error("Invalid lookback");
  PB db;
  Mirror mirror;
  int processed = 0;
  time_t end = time(nullptr);
  for (auto &g : db.list(gyms, "active=true")) {
    string id = ident(g.at("id"));
    if (!selected.empty() &&
        find(selected.begin(), selected.end(), id) == selected.end())
      continue;
    Zone tz(g.value("timezone", ""));
    array<uint64_t, 1344> totals{};
    auto filter = "gym_id='" + id + "'";
    if (!rolling(db, id, g.value("timezone", ""), tz, end - days * 86400L, end,
                 totals))
      continue;
    vector<uint8_t> buf(128000);
    auto n = rv_week(totals.data(), totals.size(), buf.data(), buf.size());
    if (!n)
      throw runtime_error("Trend calculation failed");
    auto week = J::parse(buf.begin(), buf.begin() + n);
    map<int, string> existing;
    for (auto &r : db.list(cache, filter, "id,day_of_week"))
      existing[r.at("day_of_week").get<int>()] = r.at("id");
    for (int i = 0; i < 7; i++) {
      db.write(cache,
               {{"gym_id", id},
                {"day_of_week", i},
                {"trend_data", week.at(i)},
                {"updated_at", stamp()}},
               existing[i]);
      mirror.write(id, i, week.at(i));
    }
    processed++;
  }
  return {{"gymsProcessed", processed}};
}
J archive(int days, bool apply) {
  if (days < 1 || days > 3660)
    throw runtime_error("Invalid retention");
  PB db;
  int total = 0;
  string filter = "created<'" + stamp(time(nullptr) - days * 86400L) + "'";
  if (!apply)
    return {{"eligible", db.list(counts, filter, "id").size()}};
  for (;;) {
    auto rows = db.list(counts, filter, "id", "created", 200);
    if (rows.empty())
      break;
    for (auto &r : rows) {
      db.call(counts + "/records/" + ident(r.at("id")), "DELETE");
      total++;
    }
  }
  return {{"deleted", total}};
}
J audit(J options) {
  bool apply = options.value("apply", false);
  PB db;
  J proposals = J::array();
  string target = options.value("gym", "");
  auto threshold = map<string, int>{{"high", 3}, {"medium", 2}, {"all", 1}}.at(
      options.value("confidence", "high"));
  for (auto &g : db.list(gyms, "active=true")) {
    if (!target.empty() && target != g.at("name"))
      continue;
    string filter = "gym_id='" + ident(g.at("id")) + "'";
    Zone tz(g.value("timezone", ""));
    map<int, pair<int, int>> lookup;
    for (auto &day : db.list(cache, filter)) {
      for (auto &s : day.at("trend_data")) {
        string key = s.at("time");
        auto &v = lookup[day.at("day_of_week").get<int>() * 48 +
                         stoi(key.substr(0, 2)) * 2 + stoi(key.substr(3)) / 30];
        int samples = s.at("sampleCount");
        v.first += samples * s.at("average").get<int>();
        v.second += samples;
      }
    }
    auto rows = db.list(counts, filter, "id,created,count", "created");
    for (size_t i = 0; i < rows.size(); i++) {
      auto &r = rows[i];
      if (r.at("count") != 0)
        continue;
      auto local = tz.local(epoch(r.at("created")));
      auto date = stamp(local, "%Y-%m-%d");
      if (date < options.value("from", "") ||
          date > options.value("to", "9999-12-31"))
        continue;
      auto [sum, n] = lookup[(local / 1800 + 192) % 336];
      if (!n)
        continue;
      int prev = i ? rows[i - 1].at("count").get<int>() : -1,
          next = i + 1 < rows.size() ? rows[i + 1].at("count").get<int>() : -1;
      int count = rv_repair((sum + n / 2) / n, n, max(0, prev), max(0, next),
                            prev == 0 || next == 0, threshold,
                            options.value("minScore", 30));
      if (!count)
        continue;
      double size = g.value("area_size", 0.0);
      J patch = {
          {"count", count},
          {"ratio", size / count},
          {"percentage", size > 0 ? min(100., count * 1000. / size) : 0.}};
      proposals.push_back({{"gym", g["name"]},
                           {"id", r["id"]},
                           {"created", r["created"]},
                           {"patch", patch}});
      if (apply)
        db.write(counts, patch, r.at("id"));
    }
  }
  J report = {{"generatedAt", stamp()},
              {"mode", apply ? "apply" : "dry-run"},
              {"proposals", proposals},
              {"summary", {{"proposals", proposals.size()}}}};
  save("reports/stat-audit-" + to_string(time(nullptr)) + ".json", report);
  return report;
}

J cockburn(bool split, bool apply) {
  PB db;
  array<J, 2> sites;
  array<string, 2> ids;
  auto records = db.list(gyms);
  for (int i = 0; i < 2; ++i) {
    uint8_t buffer[1024];
    auto n = rv_location(i != 0, buffer, sizeof buffer);
    sites[i] = J::parse(buffer, buffer + n);
    for (auto &g : records) {
      if (normalize(g.at("name")) != normalize(sites[i].at("name")))
        continue;
      if (!ids[i].empty())
        throw runtime_error("Ambiguous Cockburn record");
      ids[i] = ident(g.at("id"));
      if (i == 0)
        for (auto key : {"latitude", "longitude"})
          if (g.contains(key))
            sites[0][key] = g[key];
    }
  }
  if (ids[0].empty())
    throw runtime_error("Missing Cockburn");
  for (auto key : {"latitude", "longitude"})
    if (sites[0].contains(key))
      sites[1][key] = sites[0][key];
  if (split) {
    if (ids[1].empty()) {
      string seed = "Cockburn (Original)6164";
      string id =
          to_string(rv_gym_id((const uint8_t *)seed.data(), seed.size()));
      for (auto &g : records)
        if (g.at("id") == id)
          throw runtime_error("Gym ID collision");
      sites[1]["id"] = id;
    }
    for (int i : {1, 0}) {
      sites[i]["last_updated"] = stamp();
      if (apply)
        db.write(gyms, sites[i], ids[i]);
    }
    return {{"apply", apply}, {"sites", sites}};
  }
  if (ids[1].empty())
    throw runtime_error("Missing Cockburn (Original)");
  size_t changed = 0;
  for (auto &r :
       db.list(counts, "gym_id='" + ids[0] + "' || gym_id='" + ids[1] + "'",
               "id,gym_id,created")) {
    string date = r.at("created");
    epoch(date);
    date[10] = ' ';
    int dest = rv_original((const uint8_t *)date.data(), date.size()) ? 1 : 0;
    if (r.at("gym_id") == ids[dest])
      continue;
    if (apply)
      try {
        db.write(counts,
                 {{"gym_id", ids[dest]},
                  {"gym_id_rel", ids[dest]},
                  {"gym_name", sites[dest].at("name")}},
                 r.at("id"));
      } catch (HttpError &e) {
        if (e.code == 404)
          continue;
        throw;
      }
    changed++;
  }
  return {{"apply", apply}, {"rows", changed}};
}
