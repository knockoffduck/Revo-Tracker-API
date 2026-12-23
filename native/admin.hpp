#pragma once
#include "jobs.hpp"
using Req = httplib::Request;
using Res = httplib::Response;
J ok(J data) { return {{"success", true}, {"data", data}}; }
void jsonReply(Res &r, J data, int status = 200) {
  r.status = status;
  r.set_content(data.dump(), "application/json");
}
string param(const Req &q, string name, string fallback = "") {
  return q.has_param(name) ? q.get_param_value(name) : fallback;
}
bool authorized(const Req &q) {
  string token = env("ADMIN_TOKEN");
  return (!token.empty() &&
          (q.get_header_value("Authorization") == "Bearer " + token ||
           q.get_header_value("X-Admin-Token") == token ||
           param(q, "token") == token)) ||
         (env("ADMIN_ALLOW_LOOPBACK", "1") == "1" &&
          (q.remote_addr == "127.0.0.1" || q.remote_addr == "::1") &&
          !q.has_header("X-Forwarded-For") && !q.has_header("X-Real-IP"));
}
J user(J r) {
  J image = nullptr;
  if (!r.value("avatar", "").empty())
    image = required("POCKETBASE_URL") + "/api/files/" +
            r.value("collectionId", "users") + "/" + ident(r.at("id")) + "/" +
            escapeURL(r.at("avatar"));
  return {{"id", r["id"]},
          {"name", r["name"]},
          {"email", r["email"]},
          {"emailVerified", r["verified"]},
          {"image", image},
          {"isAdmin", r.value("is_admin", false)},
          {"createdAt", r["created"]},
          {"updatedAt", r["updated"]},
          {"gymPreferences", r["gym_preferences"]}};
}
void users(const Req &q, Res &r) {
  static mutex edits;
  lock_guard lock(edits);
  PB db;
  if (q.method == "GET") {
    int limit = clamp(stoi(param(q, "limit", "50")), 1, 200),
        page = max(0, stoi(param(q, "offset", "0"))) / limit + 1;
    auto sort = (param(q, "order") == "asc" ? string("+") : "-") +
                (param(q, "sort") == "name" ? "name" : "email");
    string search = param(q, "q"), filter;
    if (!search.empty()) {
      auto value = J(search).dump();
      filter = "(name~" + value + " || email~" + value + ")";
    }
    auto result = db.call("users/records?sort=" + escapeURL(sort) + "&filter=" +
                          escapeURL(filter) + "&page=" + to_string(page) +
                          "&perPage=" + to_string(limit));
    J list = J::array();
    for (auto &row : result.at("items"))
      list.push_back(user(row));
    return jsonReply(r, ok({{"users", list},
                            {"pagination",
                             {{"limit", limit},
                              {"offset", (page - 1) * limit},
                              {"total", result.at("totalItems")}}}}));
  }
  string id = ident(q.path.substr(13)), path = "users/records/" + id;
  J patch = J::object();
  if (q.method == "PATCH") {
    auto body = J::parse(q.body);
    for (auto k : {"name", "email"})
      if (body[k].is_string())
        patch[k] = body[k];
    if (body["isAdmin"].is_boolean())
      patch["is_admin"] = body["isAdmin"];
    if (patch.empty())
      return jsonReply(
          r, {{"success", false}, {"error", "No fields to update"}}, 400);
  }
  if ((q.method == "DELETE" || !patch.value("is_admin", true)) &&
      db.call(path).value("is_admin", false) &&
      db.list("users", "is_admin=true", "id").size() <= 1)
    return jsonReply(
        r, {{"success", false}, {"error", "Cannot remove the last admin"}},
        400);
  if (q.method == "DELETE") {
    db.call(path, "DELETE");
    return jsonReply(r, ok({{"id", id}, {"deleted", true}}));
  }
  jsonReply(r, ok(user(db.call(path, "PATCH", patch))));
}
J reports() {
  J list = J::array();
  if (fs::exists("reports"))
    for (auto &e : fs::directory_iterator("reports")) {
      if (!e.is_regular_file() || e.is_symlink() ||
          e.path().extension() != ".json")
        continue;
      auto data = readFile(e.path().string());
      if (!data.is_object())
        continue;
      list.push_back({{"filename", e.path().filename().string()},
                      {"generatedAt", data["generatedAt"]},
                      {"mode", data["mode"]},
                      {"summary", data["summary"]},
                      {"proposalCount", data["proposals"].size()}});
    }
  return ok(list);
}
mutex logLock;
deque<J> events;
uint64_t eventNumber = 0;
map<string, array<long long, 3>> metrics;
void logEvent(string message) {
  lock_guard lock(logLock);
  cerr << message << endl;
  events.push_back({{"sequence", ++eventNumber},
                    {"type", "log"},
                    {"message", message},
                    {"timestamp", stamp()}});
  if (events.size() > 100)
    events.pop_front();
}
void alert(string job) {
  logEvent(job + " failed");
  try {
    if (!env("TELEGRAM_BOT_TOKEN").empty() && !env("TELEGRAM_USER_ID").empty())
      request("https://api.telegram.org/bot" + required("TELEGRAM_BOT_TOKEN") +
                  "/sendMessage",
              "POST",
              {{"chat_id", required("TELEGRAM_USER_ID")},
               {"text", "Revo Tracker: " + job + " failed"}});
  } catch (...) {
    logEvent("Telegram notification failed");
  }
}
void stream(Res &r, function<J()> work) {
  r.set_header("Cache-Control", "no-store");
  r.set_chunked_content_provider(
      "text/event-stream", [work](size_t, httplib::DataSink &sink) {
        auto send = [&](J event) {
          auto line = "data: " + event.dump() + "\n\n";
          return sink.write(line.data(), line.size());
        };
        if (!send({{"type", "progress"}, {"percent", 0}}))
          return false;
        try {
          auto result = work();
          send({{"type", "result"}, {"data", result}});
        } catch (...) {
          send({{"type", "error"}, {"message", "Operation failed"}});
        }
        send({{"type", "done"}});
        sink.done();
        return true;
      });
}
