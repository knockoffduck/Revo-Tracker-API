#pragma once
string location(const J &g) {
  auto value = normalize(g.value("address", ""));
  if (value == "pending update")
    return "";
  string key;
  bool gap = false;
  for (char c : value) {
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
      if (gap)
        key += ' ';
      key += c;
      gap = false;
    } else
      gap = !key.empty();
  }
  return key;
}
uint64_t rankGym(const J &g) {
  auto address = location(g);
  return rv_score(g.value("active", false), g.value("postcode", 0),
                  g.value("area_size", 0.0), (const uint8_t *)address.data(),
                  address.size());
}
map<string, string> directory(bool force = false) {
  string path = "logs/open_gyms.json";
  map<string, string> result;
  if (!force)
    try {
      auto saved = readFile(path, J::object());
      if (epoch(saved.at("fetchedAt")) + 86400 > time(nullptr)) {
        for (auto &name : saved.at("names"))
          result[normalize(name)] = name;
        if (result.size() >= 20)
          return result;
      }
    } catch (...) {
    }
  result.clear();
  auto html = request(env("GYM_DIRECTORY", "https://revofitness.com.au/gyms/"),
                      "GET", nullptr, "", false, true);
  const string marker = "\"post_title\":\"";
  size_t pos = 0;
  J names = J::array();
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
  }
  if (result.size() < 20)
    throw runtime_error("Gym directory incomplete");
  save(path, {{"fetchedAt", stamp(time(nullptr), "%Y-%m-%dT%H:%M:%S.000Z")},
              {"names", names}});
  return result;
}
J purge(bool apply) {
  auto open = directory(true);
  PB db;
  auto list = db.list(gyms);
  map<string, J> best;
  set<string> addresses;
  for (auto &g : list) {
    auto name = normalize(g.at("name"));
    if (!best.count(name) || rankGym(g) > rankGym(best.at(name)))
      best[name] = g;
    if (open.count(name) && !location(g).empty())
      addresses.insert(location(g));
  }
  J stale = J::array();
  for (auto &g : list) {
    auto name = normalize(g.at("name"));
    if (name == "cockburn (original)")
      continue;
    bool duplicate = best.at(name).at("id") != g.at("id");
    if (!duplicate) {
      if (open.count(name))
        continue;
      // Never treat transient network failures or an unparseable page as proof
      // of closure.
      try {
        auto info = details(name);
        if (!addresses.count(location(info)))
          continue;
      } catch (HttpError &e) {
        if (e.code != 404)
          throw;
      }
    }
    stale.push_back(
        {{"id", g.at("id")}, {"name", g.at("name")}, {"duplicate", duplicate}});
  }
  if (apply)
    for (auto &g : stale) {
      auto id = ident(g.at("id"));
      for (auto coll : {counts, cache}) {
        string filter = "gym_id='" + id + "'";
        if (coll == counts && !g.at("duplicate").get<bool>())
          filter += " || (gym_id='' && gym_name=" + g.at("name").dump() + ")";
        for (auto &r : db.list(coll, filter, "id"))
          db.call(coll + "/records/" + ident(r.at("id")), "DELETE");
      }
      db.call(gyms + "/records/" + id, "DELETE");
    }
  return {{"apply", apply}, {"gyms", stale}};
}
J ensureIndex(bool apply) {
  PB db;
  auto meta = db.call(cache);
  for (auto &sql : meta.at("indexes")) {
    string text = normalize(sql);
    text.erase(remove_if(text.begin(), text.end(),
                         [](char c) {
                           return c == ' ' || c == '"' || c == 91 || c == 93 ||
                                  c == 96;
                         }),
               text.end());
    if (text.find("uniqueindex") != string::npos &&
        text.find("(gym_id,day_of_week)") != string::npos)
      return {{"existing", true}};
  }
  set<pair<string, int>> unique;
  for (auto &row : db.list(cache, "", "gym_id,day_of_week"))
    if (!unique
             .emplace(row.at("gym_id").get<string>(),
                      row.at("day_of_week").get<int>())
             .second)
      throw runtime_error("Duplicate gym/day rows");
  meta["indexes"].push_back("CREATE UNIQUE INDEX idx_trend_gym_day ON "
                            "gym_trend_cache (gym_id, day_of_week)");
  if (apply)
    db.call(ident(meta.at("id")), "PATCH", {{"indexes", meta["indexes"]}});
  return {{"created", apply}};
}
