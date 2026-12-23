"""Offline black-box tests. All credentials, origins and collections are local."""
import json
import os
import socket
import subprocess
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import urlopen, Request

binary = Path(__file__).resolve().with_name("server")
gyms = [dict(id="a", name="O’Connor", area_size=1000, active=True,
             timezone="Australia/Adelaide"),
        dict(id="b", name="Missing", active=True, timezone="Australia/Perth")]
counts = [dict(id="r", gym_id="a", count=31, percentage=31,
               created="2025-10-04 16:30:00.000Z")]
week = []
writes = []
batches = []
missing_count = 0
detail_requests = []


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def respond(self, value):
        self.send_response(200)
        self.end_headers()
        self.wfile.write((value if isinstance(value, str) else json.dumps(value)).encode())

    def do_GET(self):
        path = urlsplit(self.path).path
        if path == "/portal":
            clubs = {"1": dict(name="OConnor", in_club="42"),
                     "2": dict(name="Closed", in_club=missing_count),
                     "3": dict(name="Temporary", in_club=0)}
            return self.respond("<script>var clubCounterLists = " + json.dumps(clubs) + ";</script>")
        if path in ("/gyms/closed/", "/gyms/temporary/"):
            detail_requests.append(path)
            return self.send_error(404 if path.endswith("closed/") else 503)
        if path == "/gyms/":
            return self.respond("".join(json.dumps(dict(post_title=name, post_excerpt="",
                post_status="publish", post_type="gyms"), separators=(",", ":"))
                for name in ["OConnor", "Missing"] + [f"Gym {i}" for i in range(20)]))
        if path == "/api/collections/gym_trend_cache":
            return self.respond(dict(id="cache", indexes=[]))
        if path.startswith("/gyms/"):
            return self.respond("<div>12 squat racks and 1,100 square metres</div>")
        rows = {"Revo_Gyms": gyms, "Revo_Gym_Count": counts,
                "gym_trend_cache": week, "users": []}[path.split("/")[-2]]
        if "gym_id%3D%27b" in self.path:
            rows = []
        self.respond(dict(items=rows, totalPages=1, totalItems=len(rows)))

    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path.endswith("/auth-with-password"):
            return self.respond(dict(token="local"))
        if self.path.endswith("/auth"):
            return self.respond(dict(memberId=1, accessToken="abc", status="Success"))
        if self.path.endswith("/webHandoff"):
            assert self.headers["Authorization"] == "Bearer abc"
            return self.respond(dict(ticket="local"))
        assert self.headers["Authorization"] == "local"
        if self.path == "/api/batch":
            assert len(data["requests"]) == 2
            batches.append(data)
            if len(batches) == 1:
                self.send_error(503)
                return
            writes.extend(item["body"] for item in data["requests"])
            return self.respond([])
        writes.append(data)
        if "trend_data" in data:
            week.append(dict(data, id=str(len(week))))
        self.respond(data)

    do_PATCH = do_POST


def get(path, status=200, body=None):
    req = Request(base + path, data=body)
    try:
        r = urlopen(req, timeout=10)
    except HTTPError as e:
        r = e
    raw = r.read()
    assert r.status == status, (path, r.status, raw)
    if path == "/" or "stream" in path:
        return raw
    return json.loads(raw)


mock = HTTPServer(("127.0.0.1", 0), Fixture)
threading.Thread(target=mock.serve_forever, daemon=True).start()
origin = f"http://127.0.0.1:{mock.server_port}"
with socket.socket() as s:
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
base = f"http://127.0.0.1:{port}"
env = dict(LD_LIBRARY_PATH=os.getenv("LD_LIBRARY_PATH", ""), HOST="127.0.0.1",
           PORT=str(port), SCHEDULER_ENABLED="0", ADMIN_ALLOW_LOOPBACK="0",
           ADMIN_TOKEN="test", POCKETBASE_URL=origin, REVO_API=origin,
           REVO_PORTAL=origin + "/portal", GYM_DIRECTORY=origin + "/gyms/",
           POCKETBASE_ADMIN_EMAIL="test", POCKETBASE_ADMIN_PASSWORD="test",
           SCRAPE_EMAIL="test", SCRAPE_PASSWORD="test")
with tempfile.TemporaryDirectory() as cwd:
    p = subprocess.Popen([binary], cwd=cwd, env=env)
    try:
        for _ in range(100):
            try:
                assert get("/") == b"API Home"
                break
            except OSError:
                time.sleep(.05)
        assert get("/gyms/snapshot")["gyms"] == gyms
        assert get("/gyms/stats/latest")["data"] == counts
        assert get("/gyms/counter-status")["reachable"]
        assert get("/gyms/replay")["data"]["a"]["2025-10-05T03"] == [31, 31]
        get("/admin/users", 401)
        assert get("/admin/users?token=test")["success"]
        get("/gyms/stats/update")
        assert len(batches) == 2 and batches[0] == batches[1]
        writes.sort(key=lambda row: row["gym_id"])
        assert [r["count"] for r in writes] == [42, 0], writes
        assert writes[0]["percentage"] == 42
        history = get("/admin/logs/scrape?token=test")["data"]
        assert history[0]["missingGyms"] == 1
        get("/gyms/stats/update")
        assert detail_requests.count("/gyms/closed/") == 1
        assert detail_requests.count("/gyms/temporary/") == 2
        missing_count = 1
        get("/gyms/stats/update")
        assert detail_requests.count("/gyms/closed/") == 2
        for _ in range(3):
            get("/gyms/stats/update")
        history = get("/admin/logs/scrape?token=test")["data"]
        assert len(history) == 5
        assert all(len(item["data"]) == 2 for item in history)
        get("/gyms/update")
        assert writes[-1]["Squat_Racks"] == 12
        get("/gyms/trends/generate?lookback=0", 400)
        get("/gyms/trends/generate", 202)
        for _ in range(100):
            if len(week) == 7:
                break
            time.sleep(.05)
        assert len(week) == 7, week
        assert week[0]["trend_data"][12] == dict(time="03:00", average=31, sampleCount=1)
        assert len(get("/gyms/trends/a")["data"]) == 7
        assert len(get("/gyms/trends")["data"]["a"]) == 7
        assert b'"done"' in get("/admin/gyms/stats/latest-stream?token=test")
        for cmd in ["archive", "audit", "purge", "ensure-index"]:
            subprocess.run([binary, cmd], env=env, cwd=cwd, check=True, timeout=10)
        # Seed a completed UTC day. A second generation must skip that day.
        counts[0]["created"] = time.strftime("%Y-%m-%d 01:00:00.000Z", time.gmtime(time.time()-5*86400))
        subprocess.run([binary, "generate"], env=env, cwd=cwd, check=True, timeout=10)
        assert any(json.loads(f.read_text()) for f in Path(cwd,"logs/rollups").glob("*.json"))
        counts.clear()
        before = len(writes)
        subprocess.run([binary, "generate"], env=env, cwd=cwd, check=True, timeout=10)
        assert len(writes) == before + 7
        assert sum(slot["sampleCount"] for day in writes[-7:] for slot in day["trend_data"]) == 1
        gyms[:] = [dict(id="new", name="Cockburn"), dict(id="old", name="Cockburn (Original)")]
        counts.append(dict(id="r", gym_id="new", created="2026-11-01 15:49:59.000Z"))
        split = json.loads(subprocess.check_output([binary, "split-cockburn"], env=env, cwd=cwd))
        assert split["sites"][1]["Squat_Racks"] == 7
        move = json.loads(subprocess.check_output([binary, "reattribute-cockburn-history"], env=env, cwd=cwd))
        assert move == {"apply": False, "rows": 1}
        print("Native API integration checks passed")
    finally:
        p.terminate()
        p.wait()
mock.shutdown()
