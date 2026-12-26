#pragma once
#include "scraper.hpp"
#include <atomic>
#include <condition_variable>
#include <climits>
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

// Stale-while-revalidate cache for upstream checks. The first request returns
// null immediately while a background check runs, and later requests serve
// the previous value while one refresh is in flight. A slow or down portal
// must never hold the request thread pool on a mutex.
struct CachedString {
  mutex m;
  string value = "null";
  time_t expires = 0;
  bool refreshing = false;
  uint64_t generation = 0;
  string get(int ttl, const function<string()> &load) {
    bool refresh = false;
    uint64_t gen;
    string current;
    {
      lock_guard lock(m);
      current = value;
      gen = generation;
      if (expires <= time(nullptr) && !refreshing) {
        refreshing = true;
        refresh = true;
      }
    }
    if (refresh) {
      thread([this, ttl, load, gen] {
        string next;
        bool ok = false;
        try {
          next = load();
          ok = true;
        } catch (...) {
        }
        lock_guard lock(m);
        if (gen != generation)
          return;
        if (ok) {
          value = move(next);
          expires = time(nullptr) + ttl;
        } else {
          expires = time(nullptr) + 60;
        }
        refreshing = false;
      }).detach();
    }
    return current;
  }
  void clear() {
    lock_guard lock(m);
    generation++;
    value = "null";
    expires = 0;
    refreshing = false;
  }
};
// Unlike the upstream-check cache above, version checks must be available
// synchronously so a new snapshot or trend generation is picked up as soon as
// it is committed. A one-second TTL removes the per-request database round
// trip while still detecting writes from other processes promptly.
struct TimedString {
  mutex m;
  string value;
  time_t expires = 0;
  string get(int ttl, const function<string()> &load) {
    lock_guard lock(m);
    auto now = time(nullptr);
    if (expires <= now) {
      value = load();
      expires = now + ttl;
    }
    return value;
  }
  void clear() {
    lock_guard lock(m);
    value.clear();
    expires = 0;
  }
};
// Stale-while-revalidate cache for derived bodies. Once a value exists, a
// refresh never blocks request threads; concurrent callers get the previous
// body while one worker rebuilds it.
struct CachedBody {
  mutex m;
  shared_ptr<const EncodedBody> value;
  time_t expires = 0;
  bool refreshing = false;
  uint64_t generation = 0;
  shared_ptr<const EncodedBody> get(int ttl, const function<string()> &load) {
    bool refresh = false;
    uint64_t gen = 0;
    shared_ptr<const EncodedBody> current;
    {
      lock_guard lock(m);
      if (!value) {
        value = make_shared<EncodedBody>(load());
        expires = time(nullptr) + ttl;
        return value;
      }
      current = value;
      if (expires <= time(nullptr) && !refreshing) {
        refreshing = true;
        refresh = true;
        gen = generation;
      }
    }
    if (refresh) {
      thread([this, ttl, load, gen] {
        try {
          auto next = make_shared<EncodedBody>(load());
          lock_guard lock(m);
          if (gen != generation)
            return;
          value = move(next);
          expires = time(nullptr) + ttl;
          refreshing = false;
        } catch (...) {
          lock_guard lock(m);
          if (gen == generation) {
            expires = time(nullptr) + 60;
            refreshing = false;
          }
        }
      }).detach();
    }
    return current;
  }
  void invalidate() {
    lock_guard lock(m);
    expires = 0;
  }
  void clear() {
    lock_guard lock(m);
    generation++;
    value.reset();
    expires = 0;
    refreshing = false;
  }
};
struct CachedJson {
  int status = 200;
  shared_ptr<const EncodedBody> body;
};
// Per-key stale-while-revalidate JSON cache. Concurrent misses for a popular
// gym/date wait on one builder instead of each hitting PostgreSQL and parsing
// the same 30 KB trends payload. Once a value exists, refresh happens in the
// background and old bodies keep serving until it lands.
struct KeyedJsonCache {
  struct Entry {
    mutex m;
    condition_variable cv;
    bool hasValue = false;
    bool building = false;
    time_t expires = 0;
    CachedJson value;
  };
  mutex lock;
  map<string, shared_ptr<Entry>> entries;
  size_t limit;
  explicit KeyedJsonCache(size_t limit) : limit(limit) {}
  CachedJson get(const string &key, int ttl,
                 const function<CachedJson()> &build) {
    shared_ptr<Entry> entry;
    {
      lock_guard guard(lock);
      auto it = entries.find(key);
      if (it == entries.end()) {
        if (entries.size() >= limit)
          entries.clear();
        entry = make_shared<Entry>();
        entries[key] = entry;
      } else {
        entry = it->second;
      }
    }
    for (;;) {
      unique_lock guard(entry->m);
      auto now = time(nullptr);
      if (entry->hasValue) {
        if (entry->expires > now || entry->building)
          return entry->value;
        CachedJson stale = entry->value;
        entry->building = true;
        guard.unlock();
        thread([entry, ttl, build] {
          try {
            CachedJson next = build();
            lock_guard lock(entry->m);
            entry->value = move(next);
            entry->expires = time(nullptr) + ttl;
            entry->hasValue = true;
            entry->building = false;
            entry->cv.notify_all();
          } catch (...) {
            lock_guard lock(entry->m);
            entry->expires = time(nullptr) + 60;
            entry->building = false;
            entry->cv.notify_all();
          }
        }).detach();
        return stale;
      }
      if (entry->building) {
        entry->cv.wait(guard, [&] {
          return entry->hasValue || !entry->building;
        });
        continue;
      }
      entry->building = true;
      guard.unlock();
      try {
        CachedJson next = build();
        lock_guard lock(entry->m);
        entry->value = move(next);
        entry->expires = time(nullptr) + ttl;
        entry->hasValue = true;
        entry->building = false;
        entry->cv.notify_all();
        return entry->value;
      } catch (...) {
        lock_guard lock(entry->m);
        entry->building = false;
        entry->cv.notify_all();
        throw;
      }
    }
  }
  void clear() {
    lock_guard guard(lock);
    entries.clear();
  }
};
CachedString counterCache;
CachedBody replayCache;
TimedString snapshotVersionCache;
TimedString trendVersionCache;
mutex snapshotLock;
string snapshotCaptured;
shared_ptr<const EncodedBody> snapshotText;
shared_ptr<const EncodedBody> latestText;
bool snapshotRefreshing = false;
uint64_t snapshotGeneration = 0;
atomic<long long> replayUntil{0};
struct TrendsAllCache {
  mutex m;
  string version;
  shared_ptr<const EncodedBody> value;
  bool refreshing = false;
  uint64_t generation = 0;
  shared_ptr<const EncodedBody> get() {
    string current = trendVersionCache.get(1, [] {
      auto latest = query(
          "SELECT COALESCE(max(updated)::text,'') FROM tracker_trends");
      return latest.rows() ? latest.text(0, 0) : string();
    });
    bool refresh = false;
    uint64_t gen = 0;
    shared_ptr<const EncodedBody> result;
    {
      lock_guard lock(m);
      if (value && current == version)
        return value;
      if (!value) {
        auto rows = query("SELECT gym_id,payload FROM tracker_trends");
        J data = J::object();
        for (int i = 0; i < rows.rows(); i++)
          data[rows.text(i, 0)] = J::parse(rows.text(i, 1));
        version = current;
        value = make_shared<EncodedBody>(okJson(data).dump());
        return value;
      }
      result = value;
      if (!refreshing) {
        refreshing = true;
        refresh = true;
        gen = generation;
      }
    }
    if (refresh) {
      thread([this, gen, current] {
        try {
          auto rows = query("SELECT gym_id,payload FROM tracker_trends");
          J data = J::object();
          for (int i = 0; i < rows.rows(); i++)
            data[rows.text(i, 0)] = J::parse(rows.text(i, 1));
          auto next = make_shared<EncodedBody>(okJson(data).dump());
          lock_guard lock(m);
          if (gen != generation)
            return;
          value = move(next);
          version = current;
          refreshing = false;
        } catch (...) {
          lock_guard lock(m);
          if (gen == generation)
            refreshing = false;
        }
      }).detach();
    }
    return result;
  }
  void invalidate() {
    lock_guard lock(m);
    generation++;
    version.clear();
    refreshing = false;
  }
} trendsAllCache;
mutex trendByIdLock;
map<string, pair<time_t, CachedJson>> trendByIdCache;
KeyedJsonCache dayCache(5000);
// Per-UTC-day trend aggregates (sum of members, sample count) keyed by slot
// index. Complete UTC days are reused by later trend runs; yesterday and the
// boundary days are always queried fresh. Set REBUILD_TRENDS=1 after historical
// corrections older than yesterday.
using TrendDayGyms =
    map<string, map<uint32_t, pair<uint64_t, uint64_t>>>;
map<long long, TrendDayGyms> trendDayCache;
set<string> trendCacheGyms;
mutex trendGenerationLock;

void clearDataCaches() {
  snapshotVersionCache.clear();
  {
    lock_guard lock(snapshotLock);
    snapshotGeneration++;
    snapshotCaptured.clear();
    snapshotText.reset();
    latestText.reset();
    snapshotRefreshing = false;
  }
  replayCache.invalidate();
  dayCache.clear();
}

void clearTrendCaches() {
  trendVersionCache.clear();
  trendsAllCache.invalidate();
  lock_guard lock(trendByIdLock);
  trendByIdCache.clear();
}

string buildLatestJson(const string &snapshot) {
  J payload = J::parse(snapshot);
  J records = payload.value("records", J::array());
  stable_sort(records.begin(), records.end(), [](const J &a, const J &b) {
    double av = a.contains("percentage") && a["percentage"].is_number()
                    ? a["percentage"].get<double>()
                    : 0;
    double bv = b.contains("percentage") && b["percentage"].is_number()
                    ? b["percentage"].get<double>()
                    : 0;
    return av > bv;
  });
  return okJson(records).dump();
}
pair<string, string> loadSnapshotBundle(const string &captured) {
  auto latest = query(
      "SELECT payload FROM tracker_snapshot WHERE captured=$1::timestamptz",
      {captured});
  if (!latest.rows())
    throw runtime_error("Awaiting first import");
  J payload = J::parse(latest.text(0, 0));
  string timestamp = payload.value("timestamp", captured);
  J gyms = payload.value("gyms", J::array());
  auto hoursRows = query(
      "WITH local AS ("
      " SELECT gym_id, members, percentage, captured AT TIME ZONE g.timezone AS wall,"
      " $1::timestamptz AT TIME ZONE g.timezone AS clock"
      " FROM tracker_reading JOIN jsonb_to_recordset($2::jsonb) AS g(id text,timezone text)"
      " ON g.id=gym_id"
      " WHERE captured BETWEEN $1::timestamptz - interval '27 hours' AND $1::timestamptz"
      ") SELECT gym_id, extract(hour from wall)::int AS hour,"
      " round(avg(members))::int AS count, avg(percentage) AS percentage"
      " FROM local WHERE wall::date=clock::date AND wall<date_trunc('hour',clock)"
      " GROUP BY gym_id,hour",
      {timestamp, gyms.dump()});
  J hours = J::object();
  for (int i = 0; i < hoursRows.rows(); i++) {
    string id = hoursRows.text(i, 0);
    if (!hours.contains(id))
      hours[id] = J::object();
    J value = {{"count", hoursRows.num(i, 2)}};
    if (hoursRows.null(i, 3))
      value["percentage"] = nullptr;
    else
      value["percentage"] = hoursRows.dbl(i, 3);
    hours[id][hoursRows.text(i, 1)] = move(value);
  }
  payload["timestamp"] = timestamp;
  payload["hours"] = hours;
  string snapshot = payload.dump();
  return {snapshot, buildLatestJson(snapshot)};
}
// Snapshot rows are immutable per captured timestamp. Key both payloads off the
// latest captured value so the 27-hour query runs once per scrape, not every 15s,
// while still detecting writes from another process. Once a bundle exists, a
// newly captured timestamp is rebuilt in the background while requests keep
// serving the previous bundle instead of blocking on the 27-hour query.
shared_ptr<const EncodedBody> cachedSnapshot(bool latest) {
  string captured = snapshotVersionCache.get(1, [] {
    auto rows = query(
        "SELECT captured FROM tracker_snapshot ORDER BY captured DESC LIMIT 1");
    if (!rows.rows())
      throw runtime_error("Awaiting first import");
    return rows.text(0, 0);
  });
  shared_ptr<const EncodedBody> result;
  bool refresh = false;
  uint64_t generation = 0;
  {
    lock_guard lock(snapshotLock);
    if (!snapshotText) {
      auto [snapshot, latestJson] = loadSnapshotBundle(captured);
      snapshotText = make_shared<EncodedBody>(move(snapshot));
      latestText = make_shared<EncodedBody>(move(latestJson));
      snapshotCaptured = captured;
      snapshotRefreshing = false;
      return latest ? latestText : snapshotText;
    }
    if (snapshotCaptured == captured)
      return latest ? latestText : snapshotText;
    result = latest ? latestText : snapshotText;
    if (!snapshotRefreshing) {
      snapshotRefreshing = true;
      refresh = true;
      generation = snapshotGeneration;
    }
  }
  if (refresh) {
    thread([captured, generation] {
      try {
        auto [snapshot, latestJson] = loadSnapshotBundle(captured);
        lock_guard lock(snapshotLock);
        if (generation != snapshotGeneration)
          return;
        snapshotText = make_shared<EncodedBody>(move(snapshot));
        latestText = make_shared<EncodedBody>(move(latestJson));
        snapshotCaptured = captured;
        snapshotRefreshing = false;
      } catch (...) {
        lock_guard lock(snapshotLock);
        if (generation == snapshotGeneration)
          snapshotRefreshing = false;
      }
    }).detach();
  }
  return result;
}
shared_ptr<const EncodedBody> snapshotJson() { return cachedSnapshot(false); }
shared_ptr<const EncodedBody> latestJson() { return cachedSnapshot(true); }
shared_ptr<const EncodedBody> replayJson() {
  return replayCache.get(60, [] {
    time_t until = (time(nullptr) - 120) / 1800 * 1800;
    replayUntil = (long long)until * 1000;
    string cut = stamp(until, "%Y-%m-%dT%H:%M:%S.000Z");
    auto rows = query(
        "SELECT r.gym_id,"
        " to_char(date_trunc('hour', r.captured AT TIME ZONE g.timezone), "
        " 'YYYY-MM-DD\"T\"HH24') AS key,"
        " round(avg(r.members))::int AS count, avg(r.percentage) AS percentage"
        " FROM tracker_reading r JOIN tracker_gym g ON g.id=r.gym_id"
        " WHERE r.captured >= now() - interval '27 hours'"
        " AND r.captured < $1::timestamptz GROUP BY 1,2",
        {cut});
    J data = J::object();
    for (int i = 0; i < rows.rows(); i++) {
      string id = rows.text(i, 0);
      J value = J::array({rows.num(i, 2), rows.null(i, 3) ? J(nullptr) : J(rows.dbl(i, 3))});
      data[id][rows.text(i, 1)] = move(value);
    }
    return J({{"at", (long long)time(nullptr) * 1000},
              {"until", (long long)until * 1000},
              {"data", data}}).dump();
  });
}

shared_ptr<const EncodedBody> trendsAllJson() {
  return trendsAllCache.get();
}
CachedJson gymTrendJson(const string &id) {
  {
    lock_guard lock(trendByIdLock);
    auto it = trendByIdCache.find(id);
    if (it != trendByIdCache.end() && it->second.first > time(nullptr))
      return it->second.second;
  }
  auto rows = query("SELECT payload FROM tracker_trends WHERE gym_id=$1", {id});
  string out;
  int status = 200;
  if (!rows.rows()) {
    status = 404;
    out = J({{"message", "Failed"},
             {"error", "No trend data found for gym " + id +
                           ". Run /gyms/trends/generate first."}})
              .dump();
  } else {
    out = okJson(J::parse(rows.text(0, 0))).dump();
  }
  CachedJson result{status, make_shared<EncodedBody>(move(out))};
  {
    lock_guard lock(trendByIdLock);
    if (trendByIdCache.size() > 2000)
      trendByIdCache.clear();
    trendByIdCache[id] = {time(nullptr) + 60, result};
  }
  return result;
}
CachedJson dayJson(const string &id, const string &date) {
  string key = id + "/" + date;
  return dayCache.get(key, 60, [id, date] {
    static const regex dateRe(R"(^\d{4}-\d\d-\d\d$)");
    bool validDate = regex_match(date, dateRe) && date.compare(0, 5, "0000-") != 0;
    if (validDate) {
      tm t{};
      if (!strptime(date.c_str(), "%Y-%m-%d", &t)) validDate = false;
      time_t stampValue = timegm(&t);
      tm check{};
      gmtime_r(&stampValue, &check);
      char formatted[16];
      snprintf(formatted, sizeof formatted, "%04d-%02d-%02d",
               check.tm_year + 1900, check.tm_mon + 1, check.tm_mday);
      if (date != formatted) validDate = false;
    }
    if (!validDate) {
      auto rows = query("SELECT 1 FROM tracker_gym WHERE id=$1", {id});
      if (!rows.rows())
        return CachedJson{404, make_shared<EncodedBody>(
                                   J({{"message", "Not found"}}).dump())};
      return CachedJson{400, make_shared<EncodedBody>(
                                 J({{"error", "Invalid date"}}).dump())};
    }
    auto gym = query("SELECT timezone FROM tracker_gym WHERE id=$1", {id});
    if (!gym.rows())
      return CachedJson{404, make_shared<EncodedBody>(
                                 J({{"message", "Not found"}}).dump())};
    string zone = gym.text(0, 0);
    auto rows = query(
        "SELECT to_char(captured AT TIME ZONE $1,'YYYY-MM-DD\"T\"HH24:MI:SS\"Z\"') "
        "AS created, members AS count FROM tracker_reading"
        " WHERE gym_id=$2 AND captured >= ($3::date::timestamp AT TIME ZONE $1)"
        " AND captured < (($3::date + 1)::timestamp AT TIME ZONE $1)"
        " ORDER BY captured",
        {zone, id, date});
    auto trend = query("SELECT payload FROM tracker_trends WHERE gym_id=$1", {id});
    J list = J::array();
    for (int i = 0; i < rows.rows(); i++)
      list.push_back({{"created", rows.text(i, 0)}, {"count", rows.num(i, 1)}});
    J payload = trend.rows() && !trend.null(0, 0)
                    ? J::parse(trend.text(0, 0))
                    : J::array();
    return CachedJson{200, make_shared<EncodedBody>(
                               J({{"rows", list}, {"trends", payload}}).dump())};
  });
}
J checkCounter() {
  bool reachable = false;
  try {
    auto response = request(portalUrl(), "GET", nullptr, "", false, false);
    (void)response;
    reachable = true;
  } catch (const HttpError &e) {
    reachable = e.code < 500;
  } catch (...) {
    reachable = false;
  }
  return {{"reachable", reachable},
          {"checkedAt", stampms()}};
}
string counterJson() {
  // Counter health is advisory; never block API/web requests on the external
  // portal probe that refreshes this cache.
  return counterCache.get(1800, [] { return checkCounter().dump(); });
}

J generateTrends(int days, J selected = J::array()) {
  if (days < 1 || days > 3660)
    throw runtime_error("Lookback must be 1–3660 days");
  lock_guard generationLock(trendGenerationLock);
  bool useCache = days <= 400;
  bool rebuild = env("REBUILD_TRENDS") == "1";
  if (rebuild) {
    trendDayCache.clear();
  }
  auto now = time(nullptr);
  auto cutoffTime = now - (long long)days * 86400LL;
  auto cutoff = stamp(cutoffTime, "%Y-%m-%dT%H:%M:%S.000Z");
  auto gymResult = query("SELECT id FROM tracker_gym WHERE active=true ORDER BY name");
  vector<string> gyms;
  set<string> activeIds;
  set<string> wanted;
  for (auto &id : selected)
    if (id.is_string())
      wanted.insert(id.get<string>());
  for (int i = 0; i < gymResult.rows(); i++) {
    string id = gymResult.text(i, 0);
    activeIds.insert(id);
    if (wanted.empty() || wanted.count(id))
      gyms.push_back(id);
  }
  if (useCache && activeIds != trendCacheGyms) {
    trendDayCache.clear();
    trendCacheGyms = activeIds;
  }
  map<string, array<uint64_t, 1344>> totals;
  for (auto &id : gyms) {
    array<uint64_t, 1344> empty{};
    totals[id] = empty;
  }
  const long long DAY = 86400;
  long long startDay = ((long long)cutoffTime / DAY) * DAY;
  long long endDay = ((long long)now / DAY) * DAY;
  if (useCache) {
    for (auto it = trendDayCache.begin(); it != trendDayCache.end();) {
      if (it->first < startDay)
        it = trendDayCache.erase(it);
      else
        ++it;
    }
  }
  string sql =
      "SELECT r.gym_id,"
      " ((extract(epoch FROM r.captured)::bigint / 86400) * 86400) AS day,"
      " extract(dow FROM ts)::int AS dow,"
      " to_char(date_trunc('hour', ts) + floor(extract(minute FROM ts)/15)::int"
      " * interval '15 minutes', 'HH24:MI') AS slot,"
      " sum(r.members)::bigint AS members, count(*)::int AS sample"
      " FROM (SELECT r.gym_id, r.captured, r.captured AT TIME ZONE g.timezone AS ts,"
      "   r.members FROM tracker_reading r JOIN tracker_gym g ON g.id=r.gym_id"
      "   WHERE r.captured >= $1::timestamptz AND r.captured < $2::timestamptz"
      "     AND r.members > 0 AND g.active=true"
      " ) r GROUP BY 1,2,3,4";
  vector<pair<long long, long long>> ranges;
  long long firstEnd = startDay + DAY;
  long long recentStart = endDay - DAY;
  if (!useCache || firstEnd >= recentStart) {
    ranges.push_back({cutoffTime, (long long)now + 1});
  } else {
    ranges.push_back({cutoffTime, firstEnd});
    long long spanStart = -1;
    for (long long d = firstEnd; d < recentStart; d += DAY) {
      if (trendDayCache.find(d) == trendDayCache.end()) {
        if (spanStart < 0)
          spanStart = d;
      } else if (spanStart >= 0) {
        ranges.push_back({spanStart, d});
        spanStart = -1;
      }
    }
    if (spanStart >= 0)
      ranges.push_back({spanStart, recentStart});
    ranges.push_back({recentStart, (long long)now + 1});
  }
  if (useCache) {
    for (long long d = firstEnd; d < recentStart; d += DAY) {
      auto cached = trendDayCache.find(d);
      if (cached == trendDayCache.end())
        continue;
      for (auto &[id, slots] : cached->second) {
        auto it = totals.find(id);
        if (it == totals.end())
          continue;
        for (auto &[slot, value] : slots) {
          size_t index = (size_t)slot * 2;
          if (index + 1 < 1344) {
            it->second[index] += value.first;
            it->second[index + 1] += value.second;
          }
        }
      }
    }
  }
  map<long long, TrendDayGyms> queried;
  for (auto &[lo, hi] : ranges) {
    if (lo >= hi)
      continue;
    vector<optional<string>> params{
        stamp((time_t)lo, "%Y-%m-%dT%H:%M:%S.000Z"),
        stamp((time_t)hi, "%Y-%m-%dT%H:%M:%S.000Z")};
    auto rows = query(sql, params);
    for (int i = 0; i < rows.rows(); i++) {
      string id = rows.text(i, 0);
      long long day = rows.num(i, 1);
      int dow = rows.num(i, 2);
      string slot = rows.text(i, 3);
      uint64_t members = (uint64_t)rows.num(i, 4);
      uint64_t sample = (uint64_t)rows.num(i, 5);
      int hour = stoi(slot.substr(0, 2));
      int minute = stoi(slot.substr(3, 2));
      uint32_t slotIndex = (uint32_t)(dow * 96 + hour * 4 + minute / 15);
      if (slotIndex >= 672 || members == 0 || sample == 0)
        continue;
      auto it = totals.find(id);
      if (it != totals.end()) {
        size_t index = (size_t)slotIndex * 2;
        if (index + 1 < 1344) {
          it->second[index] += members;
          it->second[index + 1] += sample;
        }
      }
      queried[day][id][slotIndex] = {members, sample};
    }
    if (useCache) {
      for (long long d = (lo / DAY) * DAY; d < hi; d += DAY) {
        if (d >= lo && d + DAY <= hi) {
          auto dayIt = queried.find(d);
          trendDayCache[d] =
              dayIt == queried.end() ? TrendDayGyms{} : dayIt->second;
        }
      }
    }
  }
  J payloads = J::array();
  for (auto &id : gyms) {
    vector<uint8_t> buffer(200000);
    auto n = rv_week(totals[id].data(), 1344, buffer.data(), buffer.size());
    if (!n)
      throw runtime_error("Trend calculation failed");
    payloads.push_back(
        {{"gym_id", id}, {"payload", J::parse(buffer.begin(), buffer.begin() + n)}});
  }
  if (!payloads.empty()) {
    PgTx tx;
    exec("INSERT INTO tracker_trends(gym_id,payload,updated)"
         " SELECT gym_id,payload,now() FROM jsonb_to_recordset($1::jsonb)"
         " AS t(gym_id text,payload jsonb)"
         " ON CONFLICT(gym_id) DO UPDATE SET payload=excluded.payload,updated=now()",
         {payloads.dump()});
    tx.commit();
  }
  clearDataCaches();
  clearTrendCaches();
  return {{"gymsProcessed", gyms.size()}, {"errors", J::array()}};
}

J archiveReadings(int days, bool apply) {
  if (days < 1 || days > 3660)
    throw runtime_error("Invalid retention");
  string cutoff = stamp(time(nullptr) - days * 86400L,
                        "%Y-%m-%dT%H:%M:%S.000Z");
  if (!apply) {
    auto r = query("SELECT count(*)::int FROM tracker_reading WHERE captured < $1::timestamptz",
                   {cutoff});
    return {{"eligible", r.num(0, 0)}};
  }
  auto r = query("DELETE FROM tracker_reading WHERE captured < $1::timestamptz",
                 {cutoff});
  return {{"deleted", atoll(PQcmdTuples(r.res))}};
}

// ---- Stat audit ------------------------------------------------------------
struct AuditCalendar {
  Zone tz;
  explicit AuditCalendar(string name) : tz(name) {}
  struct Part {
    int dow;
    string slot;
    string localDate;
    string localTimestamp;
  };
  Part at(const string &iso) const {
    time_t utc = epoch(iso);
    time_t local = const_cast<Zone &>(tz).local(utc);
    tm x{};
    gmtime_r(&local, &x);
    int rounded = (x.tm_min / 30) * 30;
    char date[16], slot[8], ts[24];
    snprintf(date, sizeof date, "%04d-%02d-%02d", x.tm_year + 1900,
             x.tm_mon + 1, x.tm_mday);
    snprintf(slot, sizeof slot, "%02d:%02d", x.tm_hour, rounded);
    snprintf(ts, sizeof ts, "%04d-%02d-%02d %02d:%02d", x.tm_year + 1900,
             x.tm_mon + 1, x.tm_mday, x.tm_hour, x.tm_min);
    return {x.tm_wday, slot, date, ts};
  }
};
struct AuditRow {
  string id, gymId, gymName, created;
  int count;
  double ratio, percentage;
};
pair<double, double> auditRatios(double size, int count) {
  if (size <= 0 || count <= 0)
    return {0.0, 0.0};
  double ratio = size / count;
  double pct = min((count / (size / 10.0)) * 100.0, 100.0);
  return {ratio, pct};
}
J runAudit(const J &input) {
  bool apply = input.value("apply", false);
  string gymFilter = input.value("gym", string(""));
  string from = input.value("from", string(""));
  string to = input.value("to", string(""));
  int minScore = input.contains("minScore") && input["minScore"].is_number()
                     ? input["minScore"].get<int>()
                     : 30;
  string confidence = input.value("confidence", string("high"));
  if (confidence != "high" && confidence != "medium" && confidence != "all")
    throw runtime_error("Unsupported confidence value: " + confidence);
  string norm = normalize(gymFilter);
  auto gymRows = query("SELECT id,name,timezone,area_size FROM tracker_gym ORDER BY name");
  struct Gym { string id, name, timezone; double area; };
  vector<Gym> gyms;
  for (int i = 0; i < gymRows.rows(); i++) {
    string id = gymRows.text(i, 0), name = gymRows.text(i, 1);
    if (!gymFilter.empty() && normalize(id) != norm &&
        normalize(name).find(norm) == string::npos)
      continue;
    gyms.push_back({id, name, gymRows.text(i, 2), gymRows.dbl(i, 3)});
  }
  if (gyms.empty())
    throw runtime_error("No gyms matched the provided filters");
  J gymIds = J::array();
  map<string, Gym> byId;
  for (auto &g : gyms) {
    gymIds.push_back(g.id);
    byId[g.id] = g;
  }
  vector<optional<string>> dateParams{
      gymIds.dump(),
      from.empty() ? optional<string>() : optional<string>(from),
      to.empty() ? optional<string>() : optional<string>(to)};

  // Per-gym inspected row and day counts (matches the old in-memory loop).
  map<string, pair<int, int>> counts;
  auto totals = query(
      "SELECT r.gym_id, count(*)::int,"
      " count(DISTINCT (r.captured AT TIME ZONE g.timezone)::date)::int"
      " FROM tracker_reading r JOIN tracker_gym g ON g.id=r.gym_id"
      " WHERE r.gym_id = ANY(ARRAY(SELECT jsonb_array_elements_text($1::jsonb)))"
      " AND ($2::date IS NULL OR (r.captured AT TIME ZONE g.timezone)::date >= $2::date)"
      " AND ($3::date IS NULL OR (r.captured AT TIME ZONE g.timezone)::date <= $3::date)"
      " GROUP BY 1",
      dateParams);
  for (int i = 0; i < totals.rows(); i++)
    counts[totals.text(i, 0)] = {(int)totals.num(i, 1), (int)totals.num(i, 2)};

  // Only zero-occupancy rows can produce repairs. Window functions supply
  // neighbouring counts and the contiguous zero-run length in PostgreSQL.
  auto zeroRows = query(
      "WITH filtered AS ("
      " SELECT r.gym_id, g.name AS gym_name, r.captured, r.members, r.percentage,"
      " lag(r.members) OVER (PARTITION BY r.gym_id ORDER BY r.captured) AS prev_count,"
      " lead(r.members) OVER (PARTITION BY r.gym_id ORDER BY r.captured) AS next_count,"
      " sum(CASE WHEN r.members<>0 THEN 1 ELSE 0 END)"
      "   OVER (PARTITION BY r.gym_id ORDER BY r.captured) AS grp"
      " FROM tracker_reading r JOIN tracker_gym g ON g.id=r.gym_id"
      " WHERE r.gym_id = ANY(ARRAY(SELECT jsonb_array_elements_text($1::jsonb)))"
      " AND ($2::date IS NULL OR (r.captured AT TIME ZONE g.timezone)::date >= $2::date)"
      " AND ($3::date IS NULL OR (r.captured AT TIME ZONE g.timezone)::date <= $3::date)"
      ") SELECT gym_id,"
      " to_char(captured AT TIME ZONE 'UTC','YYYY-MM-DD\"T\"HH24:MI:SS.MS\"Z\"') AS created,"
      " percentage, prev_count, next_count,"
      " count(*) OVER (PARTITION BY gym_id, grp) AS zero_run"
      " FROM filtered WHERE members=0 ORDER BY gym_name, captured",
      dateParams);

  map<string, map<int, map<string, pair<double, int>>>> trendLookup;
  auto trendsResult = query(
      "SELECT gym_id,payload FROM tracker_trends WHERE gym_id = ANY("
      "ARRAY(SELECT jsonb_array_elements_text($1::jsonb)))",
      {gymIds.dump()});
  for (int i = 0; i < trendsResult.rows(); i++) {
    string gymId = trendsResult.text(i, 0);
    J payload = J::parse(trendsResult.text(i, 1));
    if (!payload.is_array())
      continue;
    for (auto &day : payload) {
      int dow = day.value("dayOfWeek", 0);
      if (!day.contains("slots") || !day["slots"].is_array())
        continue;
      for (auto &slot : day["slots"]) {
        int sample = slot.value("sampleCount", 0);
        if (sample <= 0)
          continue;
        string time = slot.value("time", "");
        int hour = stoi(time.substr(0, 2));
        int minute = (stoi(time.substr(3, 2)) / 30) * 30;
        char key[8];
        snprintf(key, sizeof key, "%02d:%02d", hour, minute);
        double avg = slot.value("average", 0.0);
        auto &entry = trendLookup[gymId][dow][key];
        entry.first += avg * sample;
        entry.second += sample;
      }
    }
  }
  map<string, AuditCalendar> calendars;
  for (auto &g : gyms)
    calendars.try_emplace(g.id, g.timezone);

  J proposals = J::array();
  int daysScanned = 0, rowsInspected = 0, suspiciousZerosFound = 0, rowsSkipped = 0;
  for (auto &gym : gyms) {
    auto found = counts.find(gym.id);
    if (found != counts.end()) {
      rowsInspected += found->second.first;
      daysScanned += found->second.second;
    }
  }
  for (int i = 0; i < zeroRows.rows(); i++) {
    string gymId = zeroRows.text(i, 0);
    auto gymIt = byId.find(gymId);
    if (gymIt == byId.end())
      continue;
    auto &gym = gymIt->second;
    string created = zeroRows.text(i, 1);
    auto local = calendars.at(gymId).at(created);
    auto entry = trendLookup[gymId][local.dow][local.slot];
    double trendAvg = entry.second > 0 ? round(entry.first / entry.second) : 0;
    int trendSamples = entry.second;
    bool hasPrev = !zeroRows.null(i, 3), hasNext = !zeroRows.null(i, 4);
    double prev = hasPrev ? zeroRows.num(i, 3) : -1;
    double next = hasNext ? zeroRows.num(i, 4) : -1;
    int run = zeroRows.num(i, 5);
    if (trendAvg < 20 || trendSamples < 4) {
      rowsSkipped++;
      continue;
    }
    bool prevStrong = prev >= 10, nextStrong = next >= 10;
    string conf;
    if (prevStrong && nextStrong)
      conf = "high";
    else if (run > 1) {
      if (trendSamples >= 12 && trendAvg >= 25)
        conf = "high";
      else if (trendSamples >= 4)
        conf = "medium";
    }
    if (conf.empty() && (prevStrong || nextStrong))
      conf = "medium";
    if (conf.empty() && trendSamples >= 4)
      conf = "low";
    if (conf.empty()) {
      rowsSkipped++;
      continue;
    }
    double anomaly = trendAvg + max(prev, 0.0) * 0.5 + max(next, 0.0) * 0.5;
    if (anomaly < minScore) {
      rowsSkipped++;
      continue;
    }
    suspiciousZerosFound++;
    int repaired = 0;
    string method;
    if (prev > 0 && next > 0) {
      repaired = (int)llround((prev + next) / 2.0);
      method = "interpolation";
    } else if (trendAvg > 0) {
      repaired = (int)llround(trendAvg);
      method = "trend";
    } else {
      rowsSkipped++;
      continue;
    }
    bool passes = confidence == "all" ||
                  (confidence == "medium" && (conf == "high" || conf == "medium")) ||
                  (confidence == "high" && conf == "high");
    if (!passes)
      continue;
    auto [repairedRatio, repairedPct] = auditRatios(gym.area, repaired);
    double originalPct = zeroRows.null(i, 2) ? 0.0 : zeroRows.dbl(i, 2);
    string prevText = hasPrev ? to_string((int)prev) : "missing";
    string nextText = hasNext ? to_string((int)next) : "missing";
    char reason[512];
    snprintf(reason, sizeof reason,
             "Zero occupancy conflicts with expected trend %.0f; previous=%s; "
             "next=%s; score=%.1f; run=%d",
             trendAvg, prevText.c_str(), nextText.c_str(), anomaly, run);
    proposals.push_back(
        {{"rowId", gymId + "|" + created},
         {"gymId", gymId},
         {"gymName", gym.name},
         {"utcTimestamp", created},
         {"localTimestamp", local.localTimestamp},
         {"localDate", local.localDate},
         {"originalCount", 0},
         {"repairedCount", repaired},
         {"originalRatio", 0.0},
         {"repairedRatio", repairedRatio},
         {"originalPercentage", originalPct},
         {"repairedPercentage", repairedPct},
         {"repairMethod", method},
         {"trendAverage", trendAvg},
         {"trendSampleCount", trendSamples},
         {"previousCount", hasPrev ? J((int)prev) : J(nullptr)},
         {"nextCount", hasNext ? J((int)next) : J(nullptr)},
         {"confidence", conf},
         {"anomalyScore", anomaly},
         {"zeroRunLength", run},
         {"reason", reason}});
  }
  if (apply && !proposals.empty()) {
    PgTx tx;
    for (auto &p : proposals)
      exec("UPDATE tracker_reading SET members=$1, percentage=$2 "
           "WHERE gym_id=$3 AND captured=$4::timestamptz",
           {to_string(p["repairedCount"].get<int>()),
            to_string(p["repairedPercentage"].get<double>()),
            p["gymId"].get<string>(), p["utcTimestamp"].get<string>()});
    tx.commit();
  }
  string generatedAt = stamp(time(nullptr), "%Y-%m-%dT%H:%M:%S.000Z");
  string safeStamp = generatedAt;
  for (auto &c : safeStamp)
    if (c == ':' || c == '.')
      c = '-';
  string filename = "stat-audit-" + safeStamp + ".json";
  string mode = apply ? "apply" : "dry-run";
  J report = J::object();
  report["filename"] = filename;
  report["generatedAt"] = generatedAt;
  report["mode"] = mode;
  report["filters"] = {{"gym", gymFilter.empty() ? J(nullptr) : J(gymFilter)},
                       {"from", from.empty() ? J(nullptr) : J(from)},
                       {"to", to.empty() ? J(nullptr) : J(to)},
                       {"minScore", minScore},
                       {"confidence", confidence}};
  report["summary"] = {{"gymsScanned", (int)gyms.size()},
                       {"daysScanned", daysScanned},
                       {"rowsInspected", rowsInspected},
                       {"suspiciousZerosFound", suspiciousZerosFound},
                       {"fixesProposed", proposals.size()},
                       {"fixesApplied", apply ? proposals.size() : 0},
                       {"rowsSkipped", rowsSkipped}};
  report["proposals"] = std::move(proposals);
  // Keep the previous reports without deserialising their (possibly large)
  // proposal arrays into this process.
  exec(
      "INSERT INTO tracker_state(key,value,updated_at)"
      " VALUES('audit_reports',jsonb_build_array($1::jsonb),now())"
      " ON CONFLICT(key) DO UPDATE SET value = ("
      "   SELECT COALESCE(jsonb_agg(elem ORDER BY ord),'[]'::jsonb)"
      "   FROM (SELECT elem,ord FROM jsonb_array_elements("
      "     jsonb_build_array($1::jsonb) || COALESCE(tracker_state.value,'[]'::jsonb)"
      "   ) WITH ORDINALITY AS x(elem,ord) ORDER BY ord LIMIT 50) s"
      " ), updated_at=now()",
      {report.dump()});
  return report;
}
J listAuditReports() {
  auto rows = query(
      "SELECT COALESCE(jsonb_agg(jsonb_build_object("
      " 'filename',elem->>'filename',"
      " 'generatedAt',elem->>'generatedAt',"
      " 'mode',elem->>'mode',"
      " 'summary',elem->'summary',"
      " 'proposalCount',COALESCE(jsonb_array_length(elem->'proposals'),0)"
      ")),'[]'::jsonb)::text"
      " FROM jsonb_array_elements(COALESCE("
      "   (SELECT value FROM tracker_state WHERE key='audit_reports'),'[]'::jsonb"
      " )) elem");
  if (!rows.rows() || rows.null(0, 0))
    return J::array();
  return J::parse(rows.text(0, 0));
}
string getAuditReport(const string &filename) {
  auto rows = query(
      "SELECT elem::text FROM jsonb_array_elements(COALESCE("
      " (SELECT value FROM tracker_state WHERE key='audit_reports'),'[]'::jsonb"
      ")) elem WHERE elem->>'filename'=$1 LIMIT 1",
      {filename});
  if (!rows.rows() || rows.null(0, 0))
    return "";
  return rows.text(0, 0);
}
