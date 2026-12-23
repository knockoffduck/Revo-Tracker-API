#include "admin.hpp"
#include "jobs.hpp"
#include "scraper.hpp"
#include "transport.hpp"
#include <csignal>
#include <arpa/inet.h>

struct Cached {
  mutex m;
  time_t expires = 0;
  J value;
  J get(int ttl, function<J()> load) {
    lock_guard lock(m);
    if (expires <= time(nullptr)) {
      auto fresh = load();
      value = move(fresh);
      expires = time(nullptr) + ttl;
    }
    return value;
  }
  void clear() {
    lock_guard lock(m);
    expires = 0;
  }
};
Cached snapshotCache, replayCache, counterCache, trendCache;
atomic<bool> generating = false;
J update(bool enrich) {
  auto out = scrape(enrich);
  logEvent(enrich ? "Gym metadata refreshed" : "Snapshot committed");
  snapshotCache.clear();
  return out;
}
J runTrends(int days, J ids) {
  struct Guard {
    ~Guard() { generating = false; }
  } guard;
  auto result = generate(days, ids);
  logEvent("Trend generation completed");
  trendCache.clear();
  return result;
}
J counter() {
  bool reachable = true;
  try {
    request(portal);
  } catch (HttpError &e) {
    reachable = e.code < 500;
  } catch (...) {
    reachable = false;
  }
  return {{"reachable", reachable},
          {"checkedAt", stamp(time(nullptr), "%Y-%m-%dT%H:%M:%S.000Z")}};
}
bool allowed(const Req &q) {
  static mutex m;
  static map<string, int> clients;
  static time_t window = 0;
  lock_guard lock(m);
  auto now = time(nullptr) / 60;
  if (window != now) {
    window = now;
    clients.clear();
  }
  // Traefik overwrites X-Real-IP. Direct deployments use the socket peer.
  auto client = q.remote_addr;
  if (env("TRUST_PROXY") == "1") {
    auto address = q.get_header_value("X-Real-IP");
    in6_addr parsed{};
    if (inet_pton(AF_INET, address.c_str(), &parsed) == 1 ||
        inet_pton(AF_INET6, address.c_str(), &parsed) == 1)
      client = address;
  }
  return ++clients[client] <= 60;
}
void handle(const Req &q, Res &r) {
  uint8_t buf[80];
  auto n =
      rv_route((const uint8_t *)q.method.data(), q.method.size(),
               (const uint8_t *)q.path.data(), q.path.size(), buf, sizeof buf);
  string op((char *)buf, n);
  if (op.empty())
    return jsonReply(r, {{"message", "Not found"}}, 404);
  if (q.path.find("/admin/") == 0 && !authorized(q))
    return jsonReply(r, {{"success", false}, {"error", "Unauthorized"}}, 401);
  if (op == "health")
    return r.set_content("API Home", "text/plain");
  if (op != "scrape" && op != "enrich" && !allowed(q))
    return jsonReply(r, {{"message", "Too many requests"}}, 429);
  auto start = chrono::steady_clock::now();
  try {
    if (op == "snapshot")
      r.set_header("Cache-Control", "public, max-age=0, must-revalidate");
    if (op == "replay")
      r.set_header("Cache-Control", "public, max-age=60");
    if (op == "counter")
      jsonReply(r, counterCache.get(1800, counter));
    else if (op == "snapshot")
      jsonReply(r, snapshotCache.get(60, [] { return latest(true); }), 200);
    else if (op == "latest")
      jsonReply(r, latest(false));
    else if (op == "replay")
      jsonReply(r, replayCache.get(60, replay));
    else if (op == "scrape" || op == "enrich")
      jsonReply(r, update(op == "enrich"));
    else if (op == "trends")
      jsonReply(r, trendCache.get(60, [] { return trends(""); }));
    else if (op == "gym-trends")
      jsonReply(r, trends(q.path.substr(13)));
    else if (op == "generate" || op == "generate-stream" ||
             op == "selected-stream") {
      J body = q.body.empty() ? J::object() : J::parse(q.body);
      auto lookback = param(q, "lookback", "90");
      if (!regex_match(lookback, regex("[0-9]{1,4}")))
        return jsonReply(
            r, {{"message", "Failed"}, {"error", "Invalid lookback"}}, 400);
      int days = body.value("lookback", stoi(lookback));
      J ids = body.value("gymIds", J::array());
      if (days < 1 || days > 3660 ||
          (op == "selected-stream" && (!ids.is_array() || ids.empty())))
        return jsonReply(
            r,
            {{"message", "Failed"}, {"error", "Invalid generation parameters"}},
            400);
      if (op == "generate") {
        if (generating.exchange(true))
          return jsonReply(r,
                           {{"message", "Failed"},
                            {"error", "Trend generation already running"}},
                           409);
        thread([days] {
          try {
            runTrends(days, J::array());
          } catch (...) {
            alert("Trend generation");
          }
        }).detach();
        jsonReply(
            r,
            success({{"message", "Trend generation started in background. "
                                 "Check server logs for progress."}}),
            202);
      } else
        stream(r, [days, ids] {
          if (generating.exchange(true))
            throw runtime_error("Busy");
          return runTrends(days, ids);
        });
    } else if (op == "users")
      users(q, r);
    else if (op == "admin-health")
      jsonReply(r, ok({{"authenticatedAs",
                        q.remote_addr == "127.0.0.1" ? "loopback" : "token"},
                       {"consoleHooked", false}}));
    else if (op == "history")
      jsonReply(
          r, ok(readFile(env("SNAPSHOT_LOG_PATH", "logs/updated_stats.json"))));
    else if (op == "reports")
      jsonReply(r, reports());
    else if (op == "report") {
      string name = q.path.substr(q.path.rfind('/') + 1);
      if (!regex_match(name, regex("[a-zA-Z0-9_.-]+[.]json")) ||
          fs::is_symlink("reports/" + name) ||
          !fs::is_regular_file("reports/" + name))
        return jsonReply(r, {{"success", false}}, 404);
      jsonReply(r, ok(readFile("reports/" + name)));
    } else if (op == "metrics") {
      lock_guard lock(logLock);
      J data = J::object();
      for (auto &[key, m] : metrics)
        data[key] = {
            {"calls", m[0]}, {"averageMs", m[1] / m[0]}, {"maxMs", m[2]}};
      jsonReply(r, data);
    } else if (op == "audit") {
      auto body = q.body.empty() ? J::object() : J::parse(q.body);
      stream(r, [body] { return audit(body.value("options", body)); });
    } else if (op == "logs") {
      r.set_chunked_content_provider(
          "text/event-stream",
          [last = uint64_t(0)](size_t offset, httplib::DataSink &sink) mutable {
            string text = ": keep-alive\n\n";
            {
              lock_guard lock(logLock);
              for (auto &e : events)
                if (e.at("sequence").get<uint64_t>() > last) {
                  text += "data: " + e.dump() + "\n\n";
                  last = e.at("sequence");
                }
            }
            if (offset)
              this_thread::sleep_for(5s);
            return sink.write(text.data(), text.size());
          });
    } else
      stream(r, [op] {
        return op == "latest-stream" ? latest(false)
                                     : update(op == "enrich-stream");
      });
  } catch (const exception &e) {
    logEvent(op + " failed");
    if (op == "snapshot")
      return jsonReply(r, {{"message", "Snapshot unavailable"}}, 503);
    if (op == "replay")
      return jsonReply(r, nullptr, 503);
    jsonReply(r, {{"message", "Failed"}, {"error", "Operation failed"}}, 500);
  }
  long long duration = chrono::duration_cast<chrono::milliseconds>(
                           chrono::steady_clock::now() - start)
                           .count();
  lock_guard lock(logLock);
  auto &m = metrics[op];
  m[0]++;
  m[1] += duration;
  m[2] = max(m[2], duration);
}
void schedule(string name, chrono::seconds interval, function<void()> work) {
  thread([=] {
    for (;;) {
      this_thread::sleep_for(interval);
      try {
        work();
      } catch (...) {
        alert(name);
      }
    }
  }).detach();
}
extern "C" uint8_t tracker_run(const uint8_t *data, size_t len) try {
  curl_global_init(CURL_GLOBAL_DEFAULT);
  xmlInitParser();
  auto config = J::parse(data, data + len);
  string cmd = config.at("command");
  if (cmd != "serve") {
    J args = config.at("options");
    args["apply"] = config.at("apply");
    for (auto name : {"lookback", "minScore", "retention-days"})
      if (args.contains(name))
        args[name] = stoi(args.at(name).get<string>());
    J result;
    if (cmd == "split-cockburn" || cmd == "reattribute-cockburn-history")
      result = cockburn(cmd == "split-cockburn", args.value("apply", false));
    else if (cmd == "purge")
      result = purge(args.value("apply", false));
    else if (cmd == "ensure-index")
      result = ensureIndex(args.value("apply", false));
    else if (cmd == "audit")
      result = audit(args);
    else if (cmd == "archive")
      result = archive(args.value("retention-days",
                                  stoi(env("ARCHIVE_RETENTION_DAYS", "90"))),
                       args.value("apply", false));
    else if (cmd == "generate")
      result = generate(args.value("lookback", 90));
    else if (cmd == "scrape" || cmd == "enrich")
      result = update(cmd == "enrich");
    else if (cmd == "trigger")
      result = J::parse(request(required("SCHEDULER_URL")));
    else
      throw runtime_error("Unknown command");
    cout << result.dump() << endl;
    return 0;
  }
  // PID 1 in Docker must explicitly receive termination signals.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGINT);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
  httplib::Server server;
  server.set_payload_max_length(1024 * 1024);
  server.set_pre_routing_handler([](const Req &q, Res &r) {
    string origin = q.get_header_value("Origin");
    istringstream origins(env("CORS_ORIGINS"));
    string item;
    while (getline(origins, item, ','))
      if (!origin.empty() && item == origin) {
        r.set_header("Access-Control-Allow-Origin", origin);
        r.set_header("Vary", "Origin");
        r.set_header("Access-Control-Allow-Credentials", "true");
      }
    if (q.method == "OPTIONS") {
      r.set_header("Access-Control-Allow-Headers",
                   "Content-Type, Authorization, X-Admin-Token");
      r.set_header("Access-Control-Allow-Methods",
                   "GET, POST, PATCH, DELETE, OPTIONS");
      r.status = 204;
      return httplib::Server::HandlerResponse::Handled;
    }
    return httplib::Server::HandlerResponse::Unhandled;
  });
  server.Get(".*", handle);
  server.Post(".*", handle);
  server.Patch(".*", handle);
  server.Delete(".*", handle);
  const map<string, function<void()>> jobs = {
      {"Scrape", [] { update(false); }},
      {"Enrichment", [] { update(true); }},
      {"Archive",
       [] { archive(stoi(env("ARCHIVE_RETENTION_DAYS", "90")), true); }},
      {"Replay", [] { replayCache.get(60, replay); }},
      {"Counter", [] { counterCache.get(1800, counter); }}};
  for (auto &[name, interval] : config.at("schedules").items())
    schedule(name, chrono::seconds(interval.get<int>()), jobs.at(name));
  if (!server.bind_to_port(env("HOST", "0.0.0.0"),
                           config.at("port").get<int>()))
    return 1;
  thread shutdown([&server, signals] {
    int received;
    if (sigwait(&signals, &received) == 0)
      server.stop();
  });
  bool served = server.listen_after_bind();
  pthread_kill(shutdown.native_handle(), SIGTERM);
  shutdown.join();
  return served ? 0 : 1;
} catch (const exception &e) {
  cerr << "Revo command failed: " << e.what() << endl;
  return 1;
}
