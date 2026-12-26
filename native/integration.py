"""Offline PostgreSQL integration tests for the native service."""
import json, os, shutil, socket, subprocess, tempfile, threading, time
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
from urllib.error import HTTPError
from urllib.parse import urlsplit
from urllib.request import Request, urlopen

binary = Path(__file__).resolve().with_name("server")
conn = os.environ.get("REVO_PG")
if not conn:
    raise SystemExit("Set REVO_PG to a disposable PostgreSQL database")
psql = os.environ.get("PSQL") or shutil.which("psql") or str(Path.home() / ".local/revo-native/usr/lib/postgresql/16/bin/psql")

def sql(query, stdin=None):
    return subprocess.run([psql, conn, "-v", "ON_ERROR_STOP=1", "-t", "-A", "-c", query],
                          input=stdin, text=True, check=True, capture_output=True).stdout.strip()

sql("DROP TABLE IF EXISTS tracker_snapshot, tracker_reading, tracker_trends, tracker_gym, tracker_state, tracker_announcement CASCADE")
schema = (Path(__file__).resolve().parents[1] / "migration/schema.sql").read_text()
subprocess.run([psql, conn, "-v", "ON_ERROR_STOP=1", "-q"], input=schema, text=True, check=True)
sql("""INSERT INTO tracker_gym(id,name,state,area_size,address,postcode,active,timezone,longitude,latitude,squat_racks)
VALUES ('a','O''Connor','WA',1000,'1 Test St',6000,true,'Australia/Perth',115.8,-31.9,5),
       ('b','Missing','WA',900,'2 Test St',6001,true,'Australia/Perth',115.9,-31.8,3)""")

gyms = [
    dict(id="a", name="O'Connor", area_size=1000, active=True, timezone="Australia/Perth"),
    dict(id="b", name="Missing", area_size=900, active=True, timezone="Australia/Perth"),
]
clubs = {
    "1": dict(name="OConnor", in_club="42"),
    "2": dict(name="Missing", in_club="0"),
    "3": dict(name="New Gym", in_club="7"),
    "4": dict(name="Closed", in_club="0"),
}
directory_names = ["OConnor", "Missing", "New Gym"] + [f"Gym {i}" for i in range(20)]
details_hits = []
counters = []

class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_): pass
    def reply(self, value, status=200):
        if isinstance(value, bytes): raw = value
        elif isinstance(value, str): raw = value.encode()
        else: raw = json.dumps(value).encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html" if isinstance(value, str) else "application/json")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)
    def do_GET(self):
        path = urlsplit(self.path).path
        if path == "/portal":
            counters.append(path)
            return self.reply('<script>var clubCounterLists = ' + json.dumps(clubs) + ';</script>')
        if path == "/gyms/":
            return self.reply("".join(json.dumps(dict(post_title=n, post_excerpt="", post_status="publish", post_type="gyms"), separators=(",", ":")) for n in directory_names))
        if path.startswith("/gyms/"):
            details_hits.append(path)
            if path == "/gyms/closed/":
                return self.reply("not found", 404)
            return self.reply("<span>12 Squat racks and 1,100 square metres</span><p>123 Test Street, Perth WA 6000</p>")
        self.reply({}, 404)
    def do_POST(self):
        data = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        if self.path.endswith("/v1/auth"):
            return self.reply(dict(memberId=1, accessToken="abc", refreshToken="def", status="Success"))
        if self.path.endswith("/v1/authRefresh"):
            return self.reply(dict(accessToken="abc", refreshToken="def", status="Success"))
        if self.path.endswith("/v1/webHandoff"):
            assert self.headers["Authorization"] == "Bearer abc"
            return self.reply(dict(ticket="local"))
        self.reply({}, 404)

mock = HTTPServer(("127.0.0.1", 0), Fixture)
threading.Thread(target=mock.serve_forever, daemon=True).start()
origin = f"http://127.0.0.1:{mock.server_port}"
with socket.socket() as s:
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
base = f"http://127.0.0.1:{port}"
env = dict(os.environ, HOST="127.0.0.1", PORT=str(port), REVO_PG=conn,
           SCHEDULER_ENABLED="0", ADMIN_ALLOW_LOOPBACK="0", ADMIN_TOKEN="test",
           REVO_API=origin, REVO_PORTAL=origin + "/portal",
           GYM_DIRECTORY=origin + "/gyms/", SCRAPE_EMAIL="test", SCRAPE_PASSWORD="test")
with tempfile.TemporaryDirectory() as cwd:
    proc = subprocess.Popen([binary], cwd=cwd, env=env)
    try:
        def get(path, status=200, body=None, headers=None, raw=False):
            req = Request(base + path, data=body, headers=headers or {})
            try:
                r = urlopen(req, timeout=15)
            except HTTPError as e:
                r = e
            data = r.read()
            assert r.status == status, (path, r.status, data[:300])
            if raw:
                return data
            return json.loads(data)
        for _ in range(200):
            try:
                if get("/", raw=True) == b"API Home":
                    break
            except OSError:
                time.sleep(.05)
        assert get("/snapshot", 503)
        for _ in range(100):
            counter = get("/gyms/counter-status")
            if isinstance(counter, dict) and counter.get("reachable") is True:
                break
            time.sleep(.05)
        assert isinstance(counter, dict) and counter["reachable"] is True
        get("/admin/health", 401)
        assert get("/admin/health?token=test")["success"]
        assert get("/admin/performance?token=test")["requests"] >= 1
        # scrape
        result = get("/gyms/stats/update")
        assert result["message"] == "Success"
        assert result["data"]["records"] == 3, result
        assert len(sql("SELECT * FROM tracker_reading")) >= 3 or sql("SELECT count(*) FROM tracker_reading") == "3"
        assert sql("SELECT count(*) FROM tracker_snapshot") == "1"
        assert sql("SELECT count(*) FROM tracker_gym") == "3"
        assert sql("SELECT active::text FROM tracker_gym WHERE name='New Gym'") == "true"
        snap = get("/snapshot")
        assert len(snap["gyms"]) == 3 and len(snap["records"]) == 3
        counts = {r["gym_id"]: r["count"] for r in snap["records"]}
        assert counts["a"] == 42 and counts["b"] == 0, counts
        new_id = [g["id"] for g in snap["gyms"] if g["name"] == "New Gym"][0]
        assert counts[new_id] == 7
        assert get("/gyms/snapshot")["timestamp"] == snap["timestamp"]
        latest = get("/gyms/stats/latest")["data"]
        assert latest[0]["percentage"] >= latest[-1]["percentage"]
        date = snap["timestamp"][:10]
        day = get(f"/gyms/a/{date}")
        assert day["rows"] and day["rows"][0]["count"] == 42
        assert get("/gyms/a/2026-02-30", 400)
        assert get("/admin/logs/scrape?token=test")["data"][0]["missingGyms"] == 0
        # enrich
        updated = get("/gyms/update")
        assert updated["data"]["gyms"] >= 2
        assert sql("SELECT squat_racks FROM tracker_gym WHERE id='a'") == "12"
        assert sql("SELECT area_size FROM tracker_gym WHERE id='a'") == "1100"
        assert "/gyms/oconnor/" in details_hits
        # trends
        assert get("/gyms/trends/generate?lookback=0", 400)
        assert get("/gyms/trends/generate", 202)["message"] == "Success"
        for _ in range(100):
            if sql("SELECT count(*) FROM tracker_trends") == "3":
                break
            time.sleep(.05)
        assert sql("SELECT count(*) FROM tracker_trends") == "3"
        trends = get("/gyms/trends")["data"]
        assert set(trends) == {"a", "b", new_id}
        slot = [s for d in trends["a"] for s in d["slots"] if s["sampleCount"]]
        assert slot and slot[0]["average"] == 42, slot
        assert get("/gyms/trends/a")["data"]
        # audit + reports
        audit_body = json.dumps({"options": {"confidence": "all", "minScore": 1}}).encode()
        audit = get("/admin/scripts/audit?token=test", body=audit_body,
                    headers={"Content-Type": "application/json", "Accept": "text/event-stream"}, raw=True)
        assert b'"type":"result"' in audit and b'"done"' in audit
        reports = get("/admin/logs/reports?token=test")["data"]
        assert len(reports) == 1 and reports[0]["filename"].startswith("stat-audit-")
        full = get("/admin/logs/reports/" + reports[0]["filename"] + "?token=test")["data"]
        assert full["summary"]["gymsScanned"] == 3
        stream = get("/admin/gyms/stats/latest-stream?token=test", raw=True)
        assert b'"done"' in stream and b'"result"' in stream
        # replay cache shape
        replay = get("/gyms/replay")
        assert isinstance(replay["data"], dict)
        # CLI command
        out = json.loads(subprocess.check_output([binary, "archive"], env=env, cwd=cwd, timeout=10))
        assert "eligible" in out
        print("Native PostgreSQL API integration checks passed")
    finally:
        proc.terminate()
        proc.wait(timeout=5)
mock.shutdown()
