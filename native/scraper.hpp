#pragma once
#include "transport.hpp"
#include <future>
#include <optional>
#include <sys/random.h>
#include <unicode/normalizer2.h>
#include <unicode/unistr.h>
string normalize(string s) {
  UErrorCode ec = U_ZERO_ERROR;
  auto norm = icu::Normalizer2::getNFKDInstance(ec);
  icu::UnicodeString dest;
  norm->normalize(icu::UnicodeString::fromUTF8(s), dest, ec);
  string out;
  dest.toLower().toUTF8String(out);
  // Compact in place after ICU decomposition and case conversion.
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
struct Document {
  unique_ptr<xmlDoc, decltype(&xmlFreeDoc)> doc;
  Document(const string &html)
      : doc(htmlReadMemory(html.data(), html.size(), nullptr, "UTF-8",
                           HTML_PARSE_NONET | HTML_PARSE_NOERROR |
                               HTML_PARSE_NOWARNING),
            xmlFreeDoc) {
    if (!doc)
      throw runtime_error("Invalid HTML");
  }
  void each(const char *query, function<void(xmlNode *)> fn) {
    unique_ptr<xmlXPathContext, decltype(&xmlXPathFreeContext)> ctx(
        xmlXPathNewContext(doc.get()), xmlXPathFreeContext);
    unique_ptr<xmlXPathObject, decltype(&xmlXPathFreeObject)> obj(
        xmlXPathEvalExpression(BAD_CAST query, ctx.get()), xmlXPathFreeObject);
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
string ticket() {
  if (!env("SCRAPE_TOKEN").empty())
    return env("SCRAPE_TOKEN");
  static time_t retry = 0;
  if (time(nullptr) < retry)
    throw runtime_error("Revo login paused");
  static J session;
  static string member;
  string base = env("REVO_API", "https://api.revofitness.com.au/api") + "/v1/";
  auto post = [&](string path, J body, string token = "") {
    return J::parse(request(base + path, "POST", body, token, true));
  };
  auto handoff = [&]() -> string {
    return post("webHandoff", {{"url", portal}, {"memberid", member}},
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
  J result = J::array();
  auto add = [&](string name, string n) {
    if (!name.empty() && !n.empty() && n.size() <= 7 &&
        n.find_first_not_of("0123456789") == string::npos)
      result.push_back({{"name", normalize(name)}, {"count", stoi(n)}});
  };
  vector<uint8_t> parsed(html.size() * 3 + 256);
  auto n = rv_counter((const uint8_t *)html.data(), html.size(), parsed.data(),
                      parsed.size());
  if (!n)
    throw runtime_error("Blood counter parser failed");
  result = J::parse(parsed.begin(), parsed.begin() + n);
  for (auto &club : result)
    club["name"] = normalize(club.at("name"));
  if (result.empty())
    Document(html).each(
        "//a[@data-member-in-club and @data-club-name]", [&](xmlNode *n) {
          add(content(n, "data-club-name"), content(n, "data-member-in-club"));
        });
  if (result.empty())
    throw runtime_error("Empty club counter");
  return result;
}
const map<string, string> zones = {{"WA", "Perth"},     {"VIC", "Melbourne"},
                                   {"SA", "Adelaide"},  {"NSW", "Sydney"},
                                   {"QLD", "Brisbane"}, {"TAS", "Hobart"},
                                   {"NT", "Darwin"},    {"ACT", "Sydney"}};
J details(string name) {
  auto slug = normalize(name);
  replace(slug.begin(), slug.end(), ' ', '-');
  Document doc(
      request(env("GYM_DIRECTORY", "https://revofitness.com.au/gyms/") +
                  escapeURL(slug) + "/",
              "GET", nullptr, "", false, true));
  J fields = J::object();
  static regex size(R"((\d[\d,]*)\s*(?:square\s*met(?:er|re)s?|sq\s*\/?\s*m))",
                    regex::icase),
      racks(R"((\d+)\s*Squat\s*racks)", regex::icase),
      address(
          R"(\b(?:Street|St|Road|Rd|Avenue|Ave|Drive|Dr|Highway|Hwy|Boulevard|Blvd|Square|Plaza|Way|Lane|Place|Terrace|Tce|Parkway|Pde)\b)",
          regex::icase),
      state(R"(\b(WA|NSW|VIC|SA|QLD|TAS|ACT|NT)\s+(\d{4})\b)");
  doc.each("//span|//div|//p|//address|//a", [&](xmlNode *n) {
    string s = content(n);
    if (s.size() > 250)
      return;
    smatch m;
    if (regex_search(s, m, size))
      fields["area_size"] = stoi(regex_replace(m[1].str(), regex(","), ""));
    if (regex_search(s, m, racks))
      fields["Squat_Racks"] = stoi(m[1]);
    if (regex_search(s, address) && regex_search(s, m, state) &&
        (!fields.contains("address") ||
         s.size() < fields["address"].get<string>().size())) {
      if (!rv_postcode((const uint8_t *)m[1].str().data(), m[1].length(),
                       stoi(m[2])))
        return;
      fields["state"] = m[1].str();
      fields["postcode"] = stoi(m[2]);
      fields["address"] = s;
      fields["timezone"] = "Australia/" + zones.at(m[1]);
    }
  });
  return fields;
}
mutex scrapeLock;
template <class T = J> void save(const string &path, const T &data) {
  if (fs::path(path).has_parent_path())
    fs::create_directories(fs::path(path).parent_path());
  ofstream f(path + ".tmp");
  f << data;
  f.close();
  if (!f)
    throw runtime_error("Write failed");
  fs::rename(path + ".tmp", path);
}
J readFile(string path, J fallback = J::array()) {
  ifstream file(path);
  return file ? J::parse(file) : fallback;
}
// scrapeLock serializes updates. Keep the previous four entries encoded so
// a new snapshot needs only one JSON serialization and one atomic rename.
void appendHistory(const string &path, const J &entry) {
  static deque<string> previous;
  static optional<fs::file_time_type> written;
  if (!written || !fs::exists(path) || fs::last_write_time(path) != *written) {
    previous.clear();
    auto saved = readFile(path);
    for (const auto &item : saved) {
      if (previous.size() == 4)
        break;
      previous.push_back(item.dump());
    }
  }
  auto latest = entry.dump();
  string text = "[" + latest;
  for (const auto &item : previous)
    text += "," + item;
  text += "]";
  save(path, text);
  written = fs::last_write_time(path);
  previous.push_front(move(latest));
  if (previous.size() > 4)
    previous.pop_back();
}
#include "directory.hpp"
J scrape(bool enrich) {
  unique_lock guard(scrapeLock, try_to_lock);
  if (!guard)
    throw runtime_error("Scrape already running");
  PB db;
  // Registry reads are independent of the portal handoff. Join before
  // using this PocketBase session for any writes.
  auto registry = async(launch::async, [&db] { return db.list(gyms); });
  auto data =
      clubs(request(portal + "?display=app&ticket=" + escapeURL(ticket()),
                    "GET", nullptr, "", false, true));
  auto locations = registry.get();
  J batch = {{"created", stamp()}, {"clubs", data}, {"gyms", J::array()}};
  map<string, string> open;
  try {
    open = directory();
  } catch (...) {
    cerr << "Gym directory unavailable" << endl;
  }
  set<string> addresses;
  J input = {{"sites", J::array()},
             {"clubs", data},
             {"listed", J::array()},
             {"missing", J::array()}};
  for (auto &g : locations) {
    auto address = location(g);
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
    db.write(gyms, {{"active", true}, {"last_updated", stamp()}},
             locations.at(i.get<size_t>()).at("id"));
  J selected = J::array();
  for (auto i : actions.at("selected"))
    selected.push_back(move(locations.at(i.get<size_t>())));
  locations = move(selected);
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
    auto address = location(info);
    if (!address.empty() && !addresses.insert(address).second)
      continue;

    string label = listed ? open[name] : name;
    if (!listed)
      for (size_t i = 0; i < label.size(); i++)
        if (i == 0 || label[i - 1] == ' ')
          label[i] = toupper((unsigned char)label[i]);
    if (!info.contains("postcode"))
      info["postcode"] = 0;
    string seed = label + info["postcode"].dump();
    info["id"] =
        to_string(rv_gym_id((const uint8_t *)seed.data(), seed.size()));
    info["name"] = label;
    info["active"] = true;
    info["last_updated"] = stamp();
    db.write(gyms, info);
    locations.push_back(info);
  }
  for (auto &g : locations) {
    string name = g.at("name");
    if (enrich && normalize(name) != "cockburn (original)") {
      J patch;
      try {
        patch = details(name);
      } catch (...) {
        continue;
      }
      if (!patch.empty()) {
        patch["last_updated"] = stamp();
        db.write(gyms, patch, g.at("id"));
      }
    }
    batch["gyms"].push_back({{"id", g.at("id")},
                             {"name", normalize(name)},
                             {"display", name},
                             {"area", g.value("area_size", 0.0)}});
  }
  if (!enrich) {
    string raw = batch.dump();
    vector<uint8_t> out(raw.size() * 8 + 4096);
    // Draw all record IDs together. Reuse the same IDs on every retry.
    vector<unsigned char> entropy(batch["gyms"].size() * 15);
    for (size_t pos = 0; pos < entropy.size();) {
      auto got = getrandom(entropy.data() + pos, entropy.size() - pos, 0);
      if (got < 0 && errno == EINTR)
        continue;
      if (got <= 0)
        throw runtime_error("Record ID generation failed");
      pos += got;
    }
    auto n =
        rv_snapshot((const uint8_t *)raw.data(), raw.size(), entropy.data(),
                    entropy.size(), out.data(), out.size());
    if (!n)
      throw runtime_error("No matched gyms or invalid snapshot");
    auto payload = J::parse(out.begin(), out.begin() + n);
    auto logged = move(payload.at("logged"));
    payload.erase("logged");
    // Retry the entire transaction with identical IDs if the acknowledgement
    // was lost.
    bool refreshed = false;
    for (int i = 0;; i++) {
      try {
        request(required("POCKETBASE_URL") + "/api/batch", "POST", payload,
                db.token);
        break;
      } catch (HttpError &e) {
        if ((e.code == 401 || e.code == 403) && !refreshed) {
          refreshed = true;
          db.login();
          continue;
        }
        if (i >= 2 || (e.code < 500 && e.code != 429))
          throw;
      } catch (const runtime_error &) {
        if (i >= 2)
          throw;
      }
      this_thread::sleep_for(100ms * (i + 1));
    }
    auto path = env("SNAPSHOT_LOG_PATH", "logs/updated_stats.json");
    size_t matched = 0;
    for (auto &g : batch["gyms"])
      if (reported.count(g.at("name")))
        matched++;
    appendHistory(path, J{{"timestamp", batch["created"]},
                          {"gymCount", matched},
                          {"missingGyms", logged.size() - matched},
                          {"totalKnownGyms", logged.size()},
                          {"data", logged}});
  }
  return success({{"message", enrich ? "Data updated successfully"
                                     : "Gym stats updated successfully"}});
}
