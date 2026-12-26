#pragma once
#include "jobs.hpp"

using Req = httplib::Request;
using Res = httplib::Response;

void jsonReply(Res &r, const J &data, int status = 200) {
  r.status = status;
  r.set_header("Vary", "Accept-Encoding");
  r.set_content(data.dump(), "application/json");
}
void rawReply(Res &r, const string &body, const string &type, int status = 200) {
  r.status = status;
  r.set_header("Vary", "Accept-Encoding");
  r.set_content(body, type.c_str());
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
void encodedReply(Res &r, const Req &q, const EncodedBody &body,
                  const string &type, int status = 200) {
  r.status = status;
  r.set_header("Vary", "Accept-Encoding");
  if (allowsGzip(q.get_header_value("Accept-Encoding"))) {
    // The body is already gzip; stop cpp-httplib from compressing it again.
    auto &headers = const_cast<Req &>(q).headers;
    headers.erase("Accept-Encoding");
    r.set_header("Content-Encoding", "gzip");
    r.set_content(body.gzip, type.c_str());
  } else {
    r.set_content(body.raw, type.c_str());
  }
}
string param(const Req &q, string name, string fallback = "") {
  return q.has_param(name) ? q.get_param_value(name) : fallback;
}
bool isLocalRequest(const Req &q) {
  auto host = q.get_header_value("Host");
  auto colon = host.rfind(':');
  if (colon != string::npos && host.find(':') == colon)
    host = host.substr(0, colon);
  vector<string> values{host};
  auto forwarded = q.get_header_value("X-Forwarded-For");
  if (!forwarded.empty()) {
    auto comma = forwarded.find(',');
    auto first = comma == string::npos ? forwarded : forwarded.substr(0, comma);
    values.push_back(trimCollapse(first));
  }
  auto realIp = q.get_header_value("X-Real-IP");
  if (!realIp.empty())
    values.push_back(trimCollapse(realIp));
  for (auto &value : values)
    if (value == "127.0.0.1" || value == "::1" || value == "localhost" ||
        value == "::ffff:127.0.0.1")
      return true;
  return false;
}
bool authorized(const Req &q) {
  if (env("ADMIN_ALLOW_LOOPBACK", "1") != "0" && isLocalRequest(q))
    return true;
  string token = env("ADMIN_TOKEN");
  if (token.empty())
    return false;
  return q.get_header_value("Authorization") == "Bearer " + token ||
         q.get_header_value("X-Admin-Token") == token ||
         param(q, "token") == token;
}

// Send a finite SSE job with progress, result and done events. The work runs
// once when the chunked provider is first invoked.
void sseJob(Res &r, function<J(function<void(J)>)> work) {
  r.set_header("Cache-Control", "no-store");
  auto started = make_shared<bool>(false);
  r.set_chunked_content_provider(
      "text/event-stream",
      [work, started](size_t offset, httplib::DataSink &sink) {
        if (*started)
          return false;
        *started = true;
        auto send = [&](const J &event) {
          auto line = "data: " + event.dump() + "\n\n";
          return sink.write(line.data(), line.size());
        };
        send({{"type", "progress"}, {"percent", 0}});
        try {
          auto result = work([&](J event) { send(event); });
          J event = J::object();
          event["type"] = "result";
          event["data"] = std::move(result);
          send(event);
        } catch (const exception &e) {
          send({{"type", "error"}, {"message", e.what()}});
        }
        send({{"type", "done"}});
        sink.done();
        return true;
      });
}
void sseJob(Res &r, function<J()> work) {
  sseJob(r, [fn = move(work)](function<void(J)>) { return fn(); });
}

void streamLogs(Res &r) {
  r.set_header("Cache-Control", "no-store");
  r.set_chunked_content_provider(
      "text/event-stream",
      [last = uint64_t(0)](size_t offset, httplib::DataSink &sink) mutable {
        string text;
        {
          lock_guard lock(logLock);
          if (offset == 0)
            text += "retry: 1000\n\n";
          for (auto &e : events) {
            uint64_t seq = e.value("sequence", (uint64_t)0);
            if (seq > last) {
              text += "data: " + e.dump() + "\n\n";
              last = seq;
            }
          }
        }
        if (text.empty()) {
          text = ": keep-alive\n\n";
          this_thread::sleep_for(5s);
        }
        return sink.write(text.data(), text.size());
      });
}

