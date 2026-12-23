#pragma once
// Store sparse per-UTC-day totals. Always refetch boundaries and yesterday.
using Totals = array<uint64_t, 1344>;
long rolling(PB &db, string id, string zone, Zone &tz, time_t start, time_t end,
             Totals &totals) {
  const time_t day = 86400;
  const string path =
      "logs/rollups/native-" + ident(id) + "-" + escapeURL(zone) + ".json";
  J saved = J::object(), keep = J::object();
  if (env("REBUILD_TRENDS") != "1")
    try {
      saved = readFile(path, J::object());
    } catch (const J::exception &) {
    }
  long count = 0;
  auto reuse = [&](time_t t) {
    return t >= start && t < end / day * day - day &&
           saved.contains(to_string(t));
  };
  for (auto t = start / day * day; t < end;) {
    if (reuse(t)) {
      auto key = to_string(t);
      const auto &entry = saved.at(key);
      for (auto &slot : entry.at("slots"))
        totals.at(slot.at(0).get<size_t>()) += slot.at(1).get<uint64_t>();
      count += entry.at("rows").get<long>();
      keep[key] = entry;
      t += day;
      continue;
    }
    auto first = t;
    do {
      t += day;
    } while (t < end && !reuse(t));
    map<time_t, Totals> groups;
    map<time_t, long> sizes;
    auto rows = db.list(counts,
                        "gym_id='" + id + "' && " +
                            range(max(first, start), min(t, end)),
                        "created,count", "created");
    for (auto &r : rows) {
      auto utc = epoch(r.at("created"));
      auto date = utc / day * day;
      auto &group = groups[date];
      sizes[date]++;
      count++;
      int value = r.at("count");
      if (value > 0)
        rv_add(tz.local(utc) / 60, value, group.data(), group.size());
    }
    for (auto &[date, group] : groups) {
      J sparse = J::array();
      for (size_t i = 0; i < group.size(); i++)
        if (group[i]) {
          totals[i] += group[i];
          sparse.push_back(J::array({i, group[i]}));
        }
      if (date >= start && date + day <= end)
        keep[to_string(date)] = {{"slots", sparse}, {"rows", sizes[date]}};
    }
  }
  save(path, keep);
  return count;
}
