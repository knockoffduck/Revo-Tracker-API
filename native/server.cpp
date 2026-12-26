#include "admin.hpp"
#include "jobs.hpp"
#include "scraper.hpp"
#include "transport.hpp"
#include <arpa/inet.h>
#include <csignal>

atomic<bool> generating{false};

J runTrendsGuarded(int days, J selected = J::array()) {
  struct Guard {
    ~Guard() { generating = false; }
  } guard;
  return generateTrends(days, selected);
}

void warmDataCaches() {
  try {
    snapshotJson();
    latestJson();
  } catch (const exception &e) {
    cerr << "Cache warm failed: " << e.what() << endl;
  }
}

bool allowsGzip(const string &accepted) {
  istringstream list(accepted);
  string item;
  while (getline(list, item, ',')) {
    item = trimCollapse(item);
    auto semi = item.find(';');
    string name = trimCollapse(item.substr(0, semi));
    if (name != "gzip")
      continue;
    if (semi == string::npos)
      return true;
    auto q = item.find("q=", semi);
    if (q == string::npos)
      return true;
    try {
      return stod(item.substr(q + 2)) > 0;
    } catch (...) {
      return true;
    }
  }
  return false;
}

// cpp-httplib 0.14 compresses Brotli at the encoder's default quality 11,
// which takes seconds on the multi-megabyte trends payload. Prefer gzip when
// the client accepts both; gzip is 30-100x cheaper for similar wire sizes.
void preferGzip(const Req &q) {
  const auto accepted = q.get_header_value("Accept-Encoding");
  if (accepted.find("br") == string::npos || !allowsGzip(accepted))
    return;
  auto &headers = const_cast<Req &>(q).headers;
  headers.erase("Accept-Encoding");
  headers.emplace("Accept-Encoding", "gzip");
}

void handle(const Req &q, Res &r) {
  preferGzip(q);
  uint8_t buf[80];
  auto n = rv_route((const uint8_t *)q.method.data(), q.method.size(),
                    (const uint8_t *)q.path.data(), q.path.size(), buf,
                    sizeof buf);
  string op((char *)buf, n);
  if (op.empty())
    return jsonReply(r, {{"message", "Not found"}}, 404);
  if (q.path.find("/admin/") == 0 && !authorized(q))
    return jsonReply(r, {{"success", false}, {"error", "Unauthorized"}}, 401);
  totalRequests++;
  auto started = chrono::steady_clock::now();
  struct MetricGuard {
    string op;
    chrono::steady_clock::time_point started;
    bool failed = false;
    ~MetricGuard() {
      auto ms = chrono::duration_cast<chrono::milliseconds>(
                    chrono::steady_clock::now() - started)
                    .count();
      metricRecord("http." + op, ms, failed);
    }
  } tracker{op, started};
  try {
    if (op == "health")
      return rawReply(r, "API Home", "text/plain");
    if (op == "snapshot")
      return rawReply(r, snapshotJson(), "application/json");
    if (op == "counter")
      return rawReply(r, counterJson(), "application/json");
    if (op == "replay") {
      r.set_header("Cache-Control", "public, max-age=60");
      return rawReply(r, replayJson(), "application/json");
    }
    if (op == "latest")
      return rawReply(r, latestJson(), "application/json");
    if (op == "trends")
      return rawReply(r, trendsAllJson(), "application/json");
    if (op == "gym-trends") {
      string id = q.path.substr(13);
      string out = gymTrendJson(id);
      J parsed = J::parse(out);
      if (parsed.value("message", "") == "Failed")
        return jsonReply(r, parsed, 404);
      return rawReply(r, out, "application/json");
    }
    if (op == "day") {
      string rest = q.path.substr(6);
      auto slash = rest.find('/');
      string id = rest.substr(0, slash);
      string date = rest.substr(slash + 1);
      string out = dayJson(id, date);
      if (out.empty())
        return jsonReply(r, {{"message", "Not found"}}, 404);
      J parsed = J::parse(out);
      if (parsed.contains("error"))
        return jsonReply(r, parsed, 400);
      return rawReply(r, out, "application/json");
    }
    if (op == "scrape" || op == "enrich") {
      bool enrich = op == "enrich";
      auto work = [enrich] {
        auto result = scrape(enrich);
        warmDataCaches();
        return result;
      };
      bool sse = q.get_header_value("Accept").find("text/event-stream") != string::npos;
      if (sse) {
        return sseJob(r, [work]() {
          return okJson(work());
        });
      }
      return jsonReply(r, okJson(work()));
    }
    if (op == "scrape-stream" || op == "enrich-stream") {
      bool enrich = op == "enrich-stream";
      return sseJob(r, [enrich]() {
        auto result = scrape(enrich);
        warmDataCaches();
        return okJson(result);
      });
    }
    if (op == "generate") {
      string lookback = param(q, "lookback", "90");
      if (!regex_match(lookback, regex("[0-9]{1,4}")))
        return jsonReply(r, {{"message", "Failed"}, {"error", "Lookback must be 1–3660 days"}}, 400);
      int days = stoi(lookback);
      if (days < 1 || days > 3660)
        return jsonReply(r, {{"message", "Failed"}, {"error", "Lookback must be 1–3660 days"}}, 400);
      if (generating.exchange(true))
        return jsonReply(r,
                         {{"message", "Failed"},
                          {"error", "Trend generation is already running. Check server logs for progress."}},
                         409);
      thread([days] {
        try {
          auto result = runTrendsGuarded(days);
          logEvent("Trends updated for " + to_string(result.value("gymsProcessed", 0)) + " gyms");
        } catch (const exception &e) {
          logEvent(string("Trend generation failed: ") + e.what(), "error");
        }
      }).detach();
      return jsonReply(
          r,
          okJson({{"message", "Trend generation started in background. Check server logs for progress."}}),
          202);
    }
    if (op == "generate-stream" || op == "selected-stream") {
      J body = q.body.empty() ? J::object() : J::parse(q.body);
      int days = 90;
      if (body.contains("lookback") && body["lookback"].is_number())
        days = body["lookback"].get<int>();
      string lookback = param(q, "lookback", "");
      if (!lookback.empty() && regex_match(lookback, regex("[0-9]{1,4}")))
        days = stoi(lookback);
      J ids = body.value("gymIds", J::array());
      if (days < 1 || days > 3660 ||
          (op == "selected-stream" && (!ids.is_array() || ids.empty())))
        return jsonReply(r, {{"message", "Failed"}, {"error", "Invalid generation parameters"}}, 400);
      return sseJob(r, [op, days, ids](function<void(J)> send) {
        if (generating.exchange(true))
          throw runtime_error("Trend generation already running");
        try {
          auto total = query("SELECT count(*)::int FROM tracker_gym WHERE active=true");
          send({{"type", "progress"}, {"phase", "processing"}, {"total", total.num(0, 0)},
                {"current", 0}, {"percent", 0}});
          auto result = runTrendsGuarded(days, ids);
          send({{"type", "progress"}, {"phase", "processing"}, {"total", total.num(0, 0)},
                {"current", total.num(0, 0)}, {"percent", 100}});
          return J({{"success", true},
                    {"gymsProcessed", result["gymsProcessed"]},
                    {"errors", result["errors"]}});
        } catch (...) {
          generating = false;
          throw;
        }
      });
    }
    if (op == "admin-health")
      return jsonReply(r, {{"success", true},
                           {"data", {{"authenticatedAs", isLocalRequest(q) ? "loopback" : "token"},
                                     {"consoleHooked", true}}}});
    if (op == "metrics") {
      J endpoints = J::object();
      {
        lock_guard lock(logLock);
        for (auto &[key, m] : metrics)
          endpoints[key] = {{"count", m[0]},
                            {"avgMs", m[0] ? (double)m[1] / m[0] : 0.0},
                            {"maxMs", m[2]}};
      }
      auto until = replayUntil.load();
      return jsonReply(r, {{"requests", totalRequests.load()},
                           {"errors", totalErrors.load()},
                           {"uptimeSeconds", (long long)(time(nullptr) - startedAt)},
                           {"endpoints", endpoints},
                           {"replayCache", until ? J({{"until", until}}) : J(nullptr)}});
    }
    if (op == "history") {
      J data = stateGet("updated_stats");
      if (!data.is_array())
        data = J::array();
      return jsonReply(r, {{"success", true}, {"data", data}});
    }
    if (op == "reports")
      return jsonReply(r, {{"success", true}, {"data", listAuditReports()}});
    if (op == "report") {
      string name = q.path.substr(q.path.rfind('/') + 1);
      if (!regex_match(name, regex("[\\w\\-.]+")))
        return jsonReply(r, {{"success", false}, {"error", "Invalid filename"}}, 400);
      string report = getAuditReport(name);
      if (report.empty())
        return jsonReply(r, {{"success", false}, {"error", "Not found"}}, 404);
      J prefix = J::object();
      prefix["success"] = true;
      string body = "{\"success\":true,\"data\":" + report + "}";
      return rawReply(r, body, "application/json");
    }
    if (op == "logs")
      return streamLogs(r);
    if (op == "latest-stream") {
      return sseJob(r, [](function<void(J)> send) {
        send({{"type", "progress"}, {"phase", "fetching"}, {"percent", 100}});
        J latest = J::parse(latestJson());
        return J({{"success", true}, {"message", "Latest"}, {"data", latest["data"]}});
      });
    }
    if (op == "audit") {
      J body = q.body.empty() ? J::object() : J::parse(q.body).value("options", J::object());
      return sseJob(r, [body](function<void(J)> send) {
        send({{"type", "progress"}, {"phase", "running"}, {"percent", 5}});
        J report = runAudit(body);
        send({{"type", "progress"}, {"phase", "done"}, {"percent", 100}});
        J data = J::object();
        data["success"] = true;
        data["generatedAt"] = report["generatedAt"];
        data["mode"] = report["mode"];
        data["summary"] = report["summary"];
        data["proposals"] = std::move(report["proposals"]);
        return data;
      });
    }
    return jsonReply(r, {{"message", "Not found"}}, 404);
  } catch (const exception &e) {
    tracker.failed = true;
    logEvent(op + " failed: " + e.what(), "error");
    if (op == "snapshot")
      return jsonReply(r, {{"error", "No snapshot"}}, 503);
    if (op == "replay")
      return jsonReply(r, {{"message", "Replay unavailable"}}, 503);
    return jsonReply(r, {{"message", "Failed"}, {"error", e.what()}}, 500);
  }
}

void schedule(string name, chrono::seconds interval, function<void()> work,
              chrono::seconds initial = 0s) {
  thread([=] {
    this_thread::sleep_for(initial.count() > 0 ? initial : interval);
    for (;;) {
      try {
        work();
        resolveAlert(name);
      } catch (const exception &e) {
        logEvent(name + " failed: " + e.what(), "error");
        alert(name, e.what());
      }
      this_thread::sleep_for(interval);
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
    if (cmd == "purge" || cmd == "ensure-index") {
      result = J({{"message", "Not applicable to PostgreSQL"}});
    } else if (cmd == "audit")
      result = runAudit(args);
    else if (cmd == "archive")
      result = archiveReadings(args.value("retention-days",
                                          stoi(env("ARCHIVE_RETENTION_DAYS", "90"))),
                               args.value("apply", false));
    else if (cmd == "generate")
      result = runTrendsGuarded(args.value("lookback", 90));
    else if (cmd == "scrape" || cmd == "enrich")
      result = okJson(scrape(cmd == "enrich"));
    else if (cmd == "trigger")
      result = J::parse(request(required("SCHEDULER_URL")));
    else
      throw runtime_error("Unknown command");
    cout << result.dump() << endl;
    return 0;
  }
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGINT);
  pthread_sigmask(SIG_BLOCK, &signals, nullptr);
  httplib::Server server;
  // Worker threads stay bound to idle keep-alive sockets; 32 threads stalled
  // extra clients for the full 5 s keep-alive timeout. 64 stays below the
  // default PostgreSQL max_connections once the web pool is counted.
  server.new_task_queue = [] { return new httplib::ThreadPool(64); };
  server.set_tcp_nodelay(true);
  server.set_keep_alive_max_count(100000);
  server.set_keep_alive_timeout(1);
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
      {"Scrape", [] { scrape(false); warmDataCaches(); logEvent("Snapshot committed"); }},
      {"Enrichment", [] { scrape(true); warmDataCaches(); logEvent("Gym metadata refreshed"); }},
      {"Archive",
       [] {
         auto r = archiveReadings(stoi(env("ARCHIVE_RETENTION_DAYS", "90")), true);
         logEvent("Archive removed " + to_string(r.value("deleted", 0LL)) + " readings");
       }},
      {"Trends", [] { runTrendsGuarded(90); warmDataCaches(); logEvent("Trends updated"); }},
      {"Replay", [] { replayJson(); }},
      {"Counter", [] { counterJson(); }}};
  auto schedules = config.value("schedules", J::object());
  for (auto &[name, interval] : schedules.items()) {
    auto it = jobs.find(name);
    if (it == jobs.end())
      continue;
    if (name == "Scrape")
      schedule(name, chrono::seconds(interval.get<int>()), it->second, 5s);
    else
      schedule(name, chrono::seconds(interval.get<int>()), it->second);
  }
  if (env("SCHEDULER_ENABLED", "1") != "0") {
    thread([] {
      try {
        counterJson();
      } catch (...) {
      }
    }).detach();
    thread([] {
      try {
        warmDataCaches();
        replayJson();
      } catch (...) {
      }
    }).detach();
  }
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
