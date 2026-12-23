#pragma once
#include "transport.hpp"
#include "revo.h"
#include <future>
#include <optional>
#include <sys/random.h>
#include <unicode/normalizer2.h>
#include <unicode/timezone.h>
#include <unicode/unistr.h>

string normalize(string s) {
  UErrorCode ec = U_ZERO_ERROR;
  auto norm = icu::Normalizer2::getNFKDInstance(ec);
  icu::UnicodeString dest;
  norm->normalize(icu::UnicodeString::fromUTF8(s), dest, ec);
  string out;
  dest.toLower().toUTF8String(out);
  size_t written = 0;
  bool space = false;
  for (size_t i = 0; i < out.size(); ++i) {
    if (out[i] == '\'')
      continue;
    if (static_cast<unsigned char>(out[i]) == 0xe2 &&
        out.compare(i, 3, "’") == 0) {
      i += 2;
      continue;
    }
    if (isspace(static_cast<unsigned char>(out[i]))) {
      space = written != 0;
      continue;
    }
    if (space)
      out[written++] = ' ';
    space = false;
    out[written++] = out[i];
  }
  out.resize(written);
  return out;
}
string trimCollapse(string s) {
  size_t start = 0;
  while (start < s.size() && isspace(static_cast<unsigned char>(s[start])))
    start++;
  size_t end = s.size();
  while (end > start && isspace(static_cast<unsigned char>(s[end - 1])))
    end--;
  string out;
  bool space = false;
  for (size_t i = start; i < end; i++) {
    unsigned char c = s[i];
    if (isspace(c)) {
      space = !out.empty();
      continue;
    }
    if (space)
      out.push_back(' ');
    space = false;
    out.push_back(c);
  }
  return out;
}
string addressKey(const J &g) {
  auto value = normalize(g.value("address", ""));
  if (value == "pending update")
    return "";
  string key;
  bool gap = false;
  for (char c : value) {
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      if (gap)
        key.push_back(' ');
      key.push_back(c);
      gap = false;
    } else
      gap = !key.empty();
  }
  return key;
}
uint64_t rankGym(const J &g) {
  auto address = addressKey(g);
  auto rawAddress = g.value("address", string(""));
  if (rawAddress == "Pending Update")
    rawAddress = "";
  return rv_score(g.value("active", false), g.value("postcode", 0),
                  g.value("area_size", 0.0),
                  (const uint8_t *)(address.empty() ? rawAddress : address).data(),
                  address.empty() ? rawAddress.size() : address.size());
}

struct Document {
  unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc;
  explicit Document(const string &html)
      : doc(htmlReadMemory(html.data(), html.size(), nullptr, "UTF-8",
                           HTML_PARSE_NONET | HTML_PARSE_NOERROR |
                               HTML_PARSE_NOWARNING),
            xmlFreeDoc) {
    if (!doc)
      throw runtime_error("Invalid HTML");
  }
  void each(const char *xpath, function<void(xmlNode *)> fn) {
    unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)> ctx(
        xmlXPathNewContext(doc.get()), xmlXPathFreeContext);
    unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)> obj(
        xmlXPathEvalExpression(BAD_CAST xpath, ctx.get()), xmlXPathFreeObject);
    if (obj && obj->nodesetval)
      for (int i = 0; i < obj->nodesetval->nodeNr; i++)
        fn(obj->nodesetval->nodeTab[i]);
  }
};
string content(xmlNode *node, const char *name = nullptr) {
  auto raw = name ? xmlGetProp(node, BAD_CAST name) : xmlNodeGetContent(node);
  if (!raw)
    return "";
  string s((char *)raw);
  xmlFree(raw);
  return s;
}

string apiBase() { return env("REVO_API", "https://api.revofitness.com.au/api"); }
string portalUrl() {
  return env("REVO_PORTAL",
             "https://revocentral.revofitness.com.au/portal/club-counter.php");
}

string ticket() {
  if (!env("SCRAPE_TOKEN").empty())
    return env("SCRAPE_TOKEN");
  static time_t retry = 0;
  static mutex authLock;
  lock_guard lock(authLock);
  if (time(nullptr) < retry)
    throw runtime_error("Revo login paused");
  static J session;
  static string member;
  string base = apiBase() + "/v1/";
  auto post = [&](string path, J body, string token = "") {
    return J::parse(request(base + path, "POST", body, token, true));
  };
  auto handoff = [&]() -> string {
    return post("webHandoff", {{"url", portalUrl()}, {"memberid", member}},
                "Bearer " + session.at("accessToken").get<string>())
        .at("ticket");
  };
  if (!session.is_null()) {
    try {
      return handoff();
    } catch (...) {
      try {
        session =
            post("authRefresh", {{"memberid", member},
                                 {"refreshtoken", session.at("refreshToken")}});
        return handoff();
      } catch (...) {
        session = nullptr;
      }
    }
  }
  try {
    session = post("auth", {{"email", required("SCRAPE_EMAIL")},
                            {"password", required("SCRAPE_PASSWORD")}});
  } catch (HttpError &e) {
    if (e.code == 401 || e.code == 403 || e.code == 429)
      retry = time(nullptr) + 3600;
    throw;
  }
  if (session.value("status", "") != "Success" ||
      session.value("accessToken", "").empty() ||
      (!session.contains("memberId") && !session.contains("memberid"))) {
    session = nullptr;
    retry = time(nullptr) + 3600;
    throw runtime_error("Revo login rejected");
  }
  auto id = session.at(session.contains("memberId") ? "memberId" : "memberid");
  member = id.is_string() ? id.get<string>() : id.dump();
  return handoff();
}

J clubs(const string &html) {
  vector<uint8_t> parsed(html.size() * 3 + 256);
  auto n = rv_counter((const uint8_t *)html.data(), html.size(), parsed.data(),
                      parsed.size());
  J result = J::array();
  if (n)
    result = J::parse(parsed.begin(), parsed.begin() + n);
  for (auto &club : result)
    club["name"] = normalize(club.at("name").get<string>());
  if (result.empty()) {
    Document(html).each(
        "//a[@data-member-in-club and @data-club-name]", [&](xmlNode *node) {
          auto name = normalize(content(node, "data-club-name"));
          auto raw = content(node, "data-member-in-club");
          if (!name.empty() && !raw.empty() && raw.size() <= 7 &&
              raw.find_first_not_of("0123456789") == string::npos)
            result.push_back({{"name", name}, {"count", stoi(raw)}});
        });
  }
  if (result.empty())
    throw runtime_error("Empty club counter");
  return result;
}

const map<string, string> zones = {{"WA", "Perth"},     {"VIC", "Melbourne"},
                                   {"SA", "Adelaide"},  {"NSW", "Sydney"},
                                   {"QLD", "Brisbane"}, {"TAS", "Hobart"},
                                   {"NT", "Darwin"},    {"ACT", "Sydney"}};

static bool postcodeForState(int code, const string &state) {
  return rv_postcode((const uint8_t *)state.data(), state.size(), code);
}

J details(string name) {
  if (normalize(name) == "cockburn (original)")
    return J::object();
  auto slug = normalize(name);
  replace(slug.begin(), slug.end(), ' ', '-');
  Document doc(
      request(env("GYM_DIRECTORY", "https://revofitness.com.au/gyms/") +
                  escapeURL(slug) + "/",
              "GET", nullptr, "", false, true));
  J fields = J::object();
  static const regex size(
      R"((\d[\d,]*)\s*(?:square\s*met(?:er|re)s?|sq\s*\/?\s*m))",
      regex::icase);
  static const regex racks(R"((\d+)\s*Squat\s*racks)", regex::icase);
  static const regex stateRe(R"(\b(WA|NSW|VIC|SA|QLD|TAS|ACT|NT)\b)");
  static const regex postcodeRe(R"(\b(\d{4})\b)");
  static const regex streetRe(
      R"(\b(Street|St|Road|Rd|Avenue|Ave|Drive|Dr|Highway|Hwy|Boulevard|Blvd|Square|Plaza|Way|Lane|Place|Terrace|Tce|Parkway|Pde)\b)",
      regex::icase);
  static const regex announcementRe(
      R"(\b(brand new|coming soon|coming on|officially open(?:ed|ing)?|now open|opening|will let you know|until the (?:new|club)|moving across|don'?t miss out|join (?:online|now)|sign up|memberships? (?:from|starting)|we'?re (?:moving|opening|closing)|closed|closing)\b)",
      regex::icase);
  static const regex dateYearRe(
      R"(\b(?:\d{1,2}(?:st|nd|rd|th)?\s+(?:of\s+)?)?(?:January|February|March|April|May|June|July|August|September|October|November|December),?\s+(\d{4})\b)",
      regex::icase);

  int bestScore = -1;
  string bestAddress;
  int bestPostcode = 0;
  string bestState;
  doc.each("//span|//div|//p|//li|//address|//a", [&](xmlNode *node) {
    string raw = content(node);
    string s = trimCollapse(raw);
    if (s.size() > 250)
      return;
    smatch m;
    if (!fields.contains("area_size") && regex_search(s, m, size)) {
      auto digits = regex_replace(m[1].str(), regex(","), "");
      if (!digits.empty()) {
        int value = stoi(digits);
        if (value > 0)
          fields["area_size"] = value;
      }
    }
    if (!fields.contains("Squat_Racks") && regex_search(s, m, racks))
      fields["Squat_Racks"] = stoi(m[1]);
    if (s.size() < 10 || s.size() > 250 || !regex_search(s, postcodeRe) ||
        !regex_search(s, streetRe))
      return;
    if (s.find('{') != string::npos || s.find(';') != string::npos ||
        s.find("function") != string::npos)
      return;
    static const regex emailRe(R"(\S+@\S+\.\S+)");
    if (regex_search(s, emailRe))
      return;
    static const regex sqmRe(R"(\bsq\s*\/\s*m\b|\bsqm\b)", regex::icase);
    if (regex_search(s, sqmRe))
      return;
    if (regex_search(s, announcementRe))
      return;
    string state;
    if (regex_search(s, m, stateRe))
      state = m[1];
    string dateYear;
    if (regex_search(s, m, dateYearRe))
      dateYear = m[1];
    vector<string> codes;
    for (sregex_iterator it(s.begin(), s.end(), postcodeRe), end; it != end;
         ++it)
      codes.push_back((*it)[1]);
    string chosen;
    for (auto it = codes.rbegin(); it != codes.rend(); ++it) {
      if (!dateYear.empty() && *it == dateYear)
        continue;
      int code = stoi(*it);
      if (!state.empty() && !postcodeForState(code, state))
        continue;
      chosen = *it;
      break;
    }
    if (chosen.empty())
      return;
    int postcode = stoi(chosen);
    int score = 0;
    if (!state.empty())
      score += 2;
    static const regex leadingRe(R"(^\s*\d+\s+[A-Z])");
    if (regex_search(s, leadingRe))
      score += 2;
    static const regex commaWordRe(R"(,\s*[A-Z][a-z]+)");
    if (regex_search(s, commaWordRe))
      score += 1;
    if (count(s.begin(), s.end(), ',') >= 2)
      score += 1;
    string tailRe = "\\b" + chosen;
    if (!state.empty())
      tailRe += "?(?:\\s*\\b(?:WA|NSW|VIC|SA|QLD|TAS|ACT|NT)\\b)?";
    tailRe += "\\s*\\.?\\s*$";
    if (regex_search(s, regex(tailRe))) 
      score += 3;
    if (score > bestScore) {
      bestScore = score;
      bestAddress = s;
      bestPostcode = postcode;
      bestState = state;
    }
  });
  if (bestScore >= 0) {
    fields["address"] = bestAddress;
    fields["postcode"] = bestPostcode;
    if (!bestState.empty()) {
      fields["state"] = bestState;
      auto it = zones.find(bestState);
      if (it != zones.end())
        fields["timezone"] = "Australia/" + it->second;
    }
  }
  return fields;
}

J allGyms() {
  auto result = query(
      "SELECT id,name,state,area_size,address,postcode,active,timezone,"
      "longitude,latitude,squat_racks,last_updated FROM tracker_gym ORDER BY name");
  J out = J::array();
  for (int i = 0; i < result.rows(); i++) {
    string last = result.text(i, 11);
    if (last.find('T') == string::npos && last.size() >= 19)
      last = last.substr(0, 10) + "T" + last.substr(11);
    out.push_back({{"id", result.text(i, 0)},
                   {"name", result.text(i, 1)},
                   {"state", result.text(i, 2)},
                   {"area_size", result.num(i, 3)},
                   {"address", result.text(i, 4)},
                   {"postcode", result.num(i, 5)},
                   {"active", result.boolean(i, 6)},
                   {"timezone", result.text(i, 7)},
                   {"longitude", result.dbl(i, 8)},
                   {"latitude", result.dbl(i, 9)},
                   {"Squat_Racks", result.num(i, 10)},
                   {"last_updated", last}});
  }
  return out;
}
J activeClubs(const J &gyms) {
  J out = J::array();
  for (auto &g : gyms) {
    if (!g.value("active", false))
      continue;
    out.push_back({{"id", g.at("id")},
                   {"name", g.at("name")},
                   {"state", g.value("state", "")},
                   {"address", g.value("address", "")},
                   {"latitude", g.value("latitude", 0.0)},
                   {"longitude", g.value("longitude", 0.0)},
                   {"timezone", g.value("timezone", "Australia/Perth")},
                   {"area_size", g.value("area_size", 0)},
                   {"postcode", g.value("postcode", 0)},
                   {"Squat_Racks", g.value("Squat_Racks", 0)}});
  }
  return out;
}
void insertGym(const J &g) {
  exec("INSERT INTO tracker_gym(id,name,state,area_size,address,postcode,active,"
       "timezone,longitude,latitude,squat_racks,last_updated) "
       "VALUES($1,$2,$3,$4,$5,$6,$7,$8,$9,$10,$11,now()) "
       "ON CONFLICT(id) DO UPDATE SET name=excluded.name,state=excluded.state,"
       "area_size=excluded.area_size,address=excluded.address,"
       "postcode=excluded.postcode,active=excluded.active,"
       "timezone=excluded.timezone,longitude=excluded.longitude,"
       "latitude=excluded.latitude,squat_racks=excluded.squat_racks,"
       "last_updated=now()",
       {g.value("id", ""), g.value("name", ""), g.value("state", "Unknown"),
        to_string(g.value("area_size", 0LL)), g.value("address", ""),
        to_string(g.value("postcode", 0LL)),
        g.value("active", true) ? "true" : "false",
        g.value("timezone", "Australia/Perth"),
        to_string(g.value("longitude", 0.0)),
        to_string(g.value("latitude", 0.0)),
        to_string(g.value("Squat_Racks", 0LL))});
}
void updateGymFields(const string &id, const J &fields) {
  vector<string> sets;
  vector<optional<string>> params;
  params.push_back(id);
  auto add = [&](string column, const J &field) {
    if (!field.is_null()) {
      sets.push_back(column + "=$" + to_string(params.size() + 1));
      params.push_back(field.is_string() ? field.get<string>() : field.dump());
    }
  };
  if (fields.contains("name"))
    add("name", fields["name"]);
  if (fields.contains("state"))
    add("state", fields["state"]);
  if (fields.contains("area_size"))
    add("area_size", fields["area_size"]);
  if (fields.contains("address"))
    add("address", fields["address"]);
  if (fields.contains("postcode"))
    add("postcode", fields["postcode"]);
  if (fields.contains("active"))
    add("active", fields["active"] ? J("true") : J("false"));
  if (fields.contains("timezone"))
    add("timezone", fields["timezone"]);
  if (fields.contains("longitude"))
    add("longitude", fields["longitude"]);
  if (fields.contains("latitude"))
    add("latitude", fields["latitude"]);
  if (fields.contains("Squat_Racks"))
    add("squat_racks", fields["Squat_Racks"]);
  if (sets.empty())
    return;
  sets.push_back("last_updated=now()");
  exec("UPDATE tracker_gym SET " + [&]() {
         string s;
         for (size_t i = 0; i < sets.size(); i++)
           s += (i ? "," : "") + sets[i];
         return s;
       }() + " WHERE id=$1",
       params);
}

map<string, string> directoryMap(bool force = false) {
  string key = "open_gyms";
  auto saved = stateGet(key);
  auto age = [&]() -> long long {
    if (!saved.is_object() || !saved.contains("fetchedAt"))
      return LLONG_MAX;
    try {
      auto ms = J(saved.at("fetchedAt")).get<string>();
      if (ms.size() > 10)
        ms = ms.substr(0, 10) + "T" + ms.substr(11);
      return time(nullptr) - epoch(ms);
    } catch (...) {
      return LLONG_MAX;
    }
  };
  map<string, string> result;
  auto load = [&](const J &data) {
    result.clear();
    if (!data.is_object() || !data.contains("names") ||
        !data.at("names").is_array())
      return;
    for (auto &name : data.at("names")) {
      string raw = name.get<string>();
      result[normalize(raw)] = raw;
    }
  };
  if (!force && saved.is_object() && age() < 86400) {
    load(saved);
    if (result.size() >= 20)
      return result;
  }
  try {
    auto html = request(env("GYM_DIRECTORY", "https://revofitness.com.au/gyms/"),
                        "GET", nullptr, "", false, true);
    result.clear();
    J names = J::array();
    const string marker = "\"post_title\":\"";
    size_t pos = 0;
    while ((pos = html.find(marker, pos)) != string::npos) {
      pos += marker.size();
      auto stop = html.find('"', pos);
      if (stop == string::npos)
        break;
      auto end = html.find('}', stop);
      string tail = html.substr(stop, min<size_t>(end - stop, 4096));
      if (tail.find("\"post_status\":\"publish\"") == string::npos ||
          tail.find("\"post_type\":\"gyms\"") == string::npos)
        continue;
      auto name = html.substr(pos, stop - pos);
      if (name.empty())
        continue;
      names.push_back(name);
      result[normalize(name)] = name;
      pos = stop;
    }
    if (result.size() < 20)
      throw runtime_error("Gym directory incomplete");
    stateSet(key, {{"fetchedAt", stamp(time(nullptr), "%Y-%m-%dT%H:%M:%S.000Z")},
                   {"names", names}});
    return result;
  } catch (...) {
    if (saved.is_object()) {
      load(saved);
      if (!result.empty())
        return result;
    }
    throw;
  }
}

mutex scrapeLock;
string stampms() {
  auto now = chrono::system_clock::now();
  auto ms = chrono::duration_cast<chrono::milliseconds>(now.time_since_epoch()).count();
  time_t seconds = ms / 1000;
  int millis = (int)(ms % 1000);
  tm x{};
  gmtime_r(&seconds, &x);
  char base[32], out[48];
  strftime(base, sizeof base, "%Y-%m-%d %H:%M:%S", &x);
  snprintf(out, sizeof out, "%s.%03dZ", base, millis);
  return out;
}

struct PgTx {
  bool active = false;
  PgTx() {
    exec("BEGIN");
    active = true;
  }
  void commit() {
    exec("COMMIT");
    active = false;
  }
  ~PgTx() {
    if (active)
      try {
        exec("ROLLBACK");
      } catch (...) {
      }
  }
};

void appendHistory(const J &entry) {
  J current = stateGet("updated_stats");
  if (!current.is_array())
    current = J::array();
  J next = J::array();
  next.push_back(entry);
  for (int i = 0; i < (int)current.size() && i < 4; i++)
    next.push_back(current[i]);
  stateSet("updated_stats", next);
}

extern void clearDataCaches();

J scrape(bool enrich) {
  unique_lock guard(scrapeLock, try_to_lock);
  if (!guard)
    throw runtime_error("A scrape is already in progress");
  auto registry = async(launch::async, [] { return allGyms(); });
  auto data = clubs(request(portalUrl() + "?display=app&ticket=" +
                                escapeURL(ticket()),
                            "GET", nullptr, "", false, true));
  auto locations = registry.get();
  map<string, string> open;
  try {
    open = directoryMap();
  } catch (...) {
    cerr << "Gym directory unavailable" << endl;
  }
  set<string> addresses;
  J input = {{"sites", J::array()},
             {"clubs", data},
             {"listed", J::array()},
             {"missing", J::array()}};
  for (auto &g : locations) {
    auto address = addressKey(g);
    if (!address.empty())
      addresses.insert(address);
    input["sites"].push_back({{"name", normalize(g.at("name"))},
                              {"score", rankGym(g)},
                              {"active", g.value("active", false)}});
  }
  for (auto &[name, label] : open)
    input["listed"].push_back(name);
  static map<string, time_t> missing;
  auto now = time(nullptr);
  for (auto it = missing.begin(); it != missing.end();) {
    if (it->second <= now)
      it = missing.erase(it);
    else {
      input["missing"].push_back(it->first);
      ++it;
    }
  }
  auto encoded = input.dump();
  vector<uint8_t> buffer(encoded.size() * 4 + 512);
  auto length = rv_plan((const uint8_t *)encoded.data(), encoded.size(),
                        buffer.data(), buffer.size());
  if (!length)
    throw runtime_error("Blood registry planning failed");
  auto actions = J::parse(buffer.begin(), buffer.begin() + length);
  auto reported = actions.at("reported").get<set<string>>();
  for (auto i : actions.at("reactivate"))
    updateGymFields(locations.at(i.get<size_t>()).at("id").get<string>(),
                    {{"active", true}});
  // Re-fetch all gyms after reactivation so active flags are current.
  locations = allGyms();
  J selectedNow = J::array();
  for (auto i : actions.at("selected"))
    selectedNow.push_back(locations.at(i.get<size_t>()));
  locations = move(selectedNow);
  for (auto &lookup : actions.at("lookups")) {
    string name = lookup.at("name");
    bool inactive = lookup.at("cacheable");
    bool listed = lookup.at("listed");
    missing.erase(name);
    J info = J::object();
    try {
      info = details(name);
    } catch (const HttpError &e) {
      if (inactive && e.code == 404)
        missing[name] = now + 86400;
      if (!listed)
        continue;
    } catch (...) {
      if (!listed)
        continue;
    }
    if (!listed && !info.contains("address") && info.value("area_size", 0) <= 0)
      continue;
    auto address = addressKey(info);
    if (!address.empty() && !addresses.insert(address).second)
      continue;
    string label = listed ? open[name] : name;
    if (!listed)
      for (size_t i = 0; i < label.size(); i++)
        if (i == 0 || label[i - 1] == ' ')
          label[i] = toupper((unsigned char)label[i]);
    int postcode = info.value("postcode", 0);
    string seed = label + to_string(postcode);
    J gym = info;
    gym["id"] = to_string(rv_gym_id((const uint8_t *)seed.data(), seed.size()));
    gym["name"] = label;
    gym["active"] = true;
    if (!gym.contains("postcode"))
      gym["postcode"] = 0;
    if (!gym.contains("state"))
      gym["state"] = "Unknown";
    if (!gym.contains("address"))
      gym["address"] = "Pending Update";
    if (!gym.contains("area_size"))
      gym["area_size"] = 0;
    if (!gym.contains("Squat_Racks"))
      gym["Squat_Racks"] = 0;
    if (!gym.contains("timezone")) {
      string st = gym.value("state", "Unknown");
      static const map<string, string> tz = {
          {"WA", "Australia/Perth"}, {"VIC", "Australia/Melbourne"},
          {"SA", "Australia/Adelaide"}, {"NSW", "Australia/Sydney"},
          {"QLD", "Australia/Brisbane"}, {"TAS", "Australia/Hobart"},
          {"NT", "Australia/Darwin"}, {"ACT", "Australia/Sydney"}};
      gym["timezone"] = tz.count(st) ? tz.at(st) : "Australia/Perth";
    }
    if (!gym.contains("longitude"))
      gym["longitude"] = 0.0;
    if (!gym.contains("latitude"))
      gym["latitude"] = 0.0;
    insertGym(gym);
    locations.push_back(move(gym));
  }
  if (enrich) {
    atomic<int> updated{0};
    atomic<size_t> next{0};
    auto worker = [&]() {
      for (;;) {
        auto i = next.fetch_add(1);
        if (i >= locations.size())
          break;
        auto &g = locations[i];
        string name = g.at("name");
        if (normalize(name) == "cockburn (original)")
          continue;
        J patch;
        try {
          patch = details(name);
        } catch (...) {
          continue;
        }
        if (!patch.empty()) {
          try {
            updateGymFields(g.at("id").get<string>(), patch);
            updated++;
          } catch (const exception &e) {
            cerr << "Enrich " << name << " failed: " << e.what() << endl;
          }
        }
      }
    };
    auto count = min<size_t>(8, max<size_t>(1, locations.size()));
    vector<thread> threads;
    for (size_t t = 0; t < count; t++)
      threads.emplace_back(worker);
    for (auto &t : threads)
      t.join();
    clearDataCaches();
    return {{"message", "Data updated successfully"}, {"gyms", updated.load()}};
  }
  J batch = {{"created", stampms()}, {"clubs", data}, {"gyms", J::array()}};
  for (auto &g : locations) {
    batch["gyms"].push_back({{"id", g.at("id")},
                             {"name", normalize(g.at("name"))},
                             {"display", g.at("name")},
                             {"area", g.value("area_size", 0.0)}});
  }
  string raw = batch.dump();
  vector<uint8_t> out(raw.size() * 10 + 4096);
  vector<unsigned char> entropy(batch["gyms"].size() * 15);
  for (size_t pos = 0; pos < entropy.size();) {
    auto got = getrandom(entropy.data() + pos, entropy.size() - pos, 0);
    if (got < 0 && errno == EINTR)
      continue;
    if (got <= 0)
      throw runtime_error("Record ID generation failed");
    pos += got;
  }
  auto n = rv_snapshot((const uint8_t *)raw.data(), raw.size(), entropy.data(),
                       entropy.size(), out.data(), out.size());
  if (!n)
    throw runtime_error("No matched gyms or invalid snapshot");
  auto payload = J::parse(out.begin(), out.begin() + n);
  auto records = payload.at("records");
  auto logged = payload.at("logged");
  J active = activeClubs(allGyms());
  J snapshot = {{"timestamp", batch.at("created")},
                {"gyms", active},
                {"records", records}};
  PgTx tx;
  auto stale = query(
      "SELECT $1::timestamptz < captured FROM tracker_snapshot "
      "ORDER BY captured DESC LIMIT 1",
      {batch.at("created").get<string>()});
  if (stale.rows() && stale.boolean(0, 0))
    throw runtime_error("Snapshot predates current data");
  exec("SELECT pg_advisory_xact_lock(854121)");
  exec("INSERT INTO tracker_reading (gym_id,captured,members,percentage) "
       "SELECT gym_id,created,count,percentage FROM "
       "jsonb_to_recordset($1::jsonb) AS r(gym_id text,created timestamptz,"
       "count int,percentage float8) "
       "ON CONFLICT (gym_id,captured) DO UPDATE SET "
       "members=excluded.members,percentage=excluded.percentage",
       {records.dump()});
  exec("INSERT INTO tracker_snapshot(captured,payload) VALUES($1::timestamptz,$2::jsonb) "
       "ON CONFLICT(captured) DO UPDATE SET payload=excluded.payload",
       {batch.at("created").get<string>(), snapshot.dump()});
  exec("DELETE FROM tracker_snapshot WHERE captured < $1::timestamptz - interval '1 day'",
       {batch.at("created").get<string>()});
  tx.commit();

  // Build scrape log entry in the shape the admin UI expects.
  map<string, J> byName;
  for (auto &g : batch.at("gyms")) {
    string id = g.at("id");
    for (auto &full : active)
      if (full.at("id") == id) {
        byName[g.at("name").get<string>()] = full;
        break;
      }
  }
  J fullData = J::array();
  int matched = 0;
  for (auto &row : logged) {
    string name = row.at("name");
    string norm = normalize(name);
    if (reported.count(norm))
      matched++;
    auto meta = byName.count(norm) ? byName.at(norm) : J::object();
    J item = {{"name", name},
              {"address", meta.value("address", "Pending Update")},
              {"postcode", meta.value("postcode", 0)},
              {"size", meta.value("area_size", 0)},
              {"state", meta.value("state", "Unknown")},
              {"member_count", row.value("member_count", 0)},
              {"member_ratio", row.value("member_ratio", 0.0)},
              {"percentage", row.value("percentage", 0.0)}};
    if (meta.contains("Squat_Racks"))
      item["squat_racks"] = meta.at("Squat_Racks");
    fullData.push_back(item);
  }
  int totalKnown = batch.at("gyms").size();
  appendHistory({{"timestamp", batch.at("created")},
                 {"gymCount", matched},
                 {"missingGyms", totalKnown - matched},
                 {"totalKnownGyms", totalKnown},
                 {"data", fullData}});
  clearDataCaches();
  return {{"message", "Gym stats updated successfully"},
          {"timestamp", batch.at("created")},
          {"records", records.size()}};
}
