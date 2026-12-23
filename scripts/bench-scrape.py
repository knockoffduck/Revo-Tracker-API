"""Replay a counter response against both servers with loopback-only dependencies."""
import argparse
import base64
import json
import os
import shutil
import socket
import statistics
import subprocess
import tempfile
import threading
import time
from collections import Counter
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlsplit
from urllib.request import urlopen

root = Path(__file__).resolve().parents[1]
cli = argparse.ArgumentParser(description=__doc__)
cli.add_argument("--capture", type=Path, help="Directory containing portal, gyms, directory and detail")
cli.add_argument("--runs", type=int, default=30)
cli.add_argument("--native", type=Path, default=root / "native/server", help="Native executable to compare")
args = cli.parse_args()
if args.capture:
    portal, registry, directory, detail = [
        (args.capture / key).read_bytes() for key in ("portal", "gyms", "directory", "detail")]
    gyms = json.loads(registry)
else:
    gyms = [dict(id=str(i), name=f"Gym {i}", active=True, area_size=1200,
                 address=f"{i} Example Road", postcode=6000, state="WA") for i in range(87)]
    clubs = {g["id"]: dict(name=g["name"], in_club=i) for i, g in enumerate(gyms)}
    clubs["extra"] = dict(name="Closed", in_club=0)
    portal = ("<script>var clubCounterLists = " + json.dumps(clubs) + ";</script>" +
              '<a class="club-shortname">Example</a>' * 2200).encode()
    directory = "".join(json.dumps(dict(post_title=g["name"], post_excerpt="",
        post_status="publish", post_type="gyms"), separators=(",", ":")) for g in gyms).encode()
    detail = b"Not found"
calls = Counter()
batches = []
token = "local." + base64.urlsafe_b64encode(b'{"exp":4102444800}').decode().strip("=") + ".test"


class Fixture(BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def reply(self, data, status=200):
        html = isinstance(data, bytes)
        buf = data if html else json.dumps(data).encode()
        self.send_response(status)
        self.send_header("Content-Type", "text/html" if html else "application/json")
        self.send_header("Content-Length", str(len(buf)))
        self.end_headers()
        self.wfile.write(buf)

    def do_GET(self):
        path = urlsplit(self.path).path
        calls[path] += 1
        if path == "/portal":
            return self.reply(portal)
        if path == "/gyms/":
            return self.reply(directory)
        if path.startswith("/gyms/"):
            return self.reply(detail, 404)
        if path.endswith("/Revo_Gyms/records"):
            items = gyms
        elif path.endswith("/Revo_Gym_Count/records"):
            items = [dict(created="2026-01-01 00:00:00.000Z")]
        else:
            return self.reply({}, 404)
        self.reply(dict(page=1, totalPages=1, perPage=500, totalItems=len(items), items=items))

    def do_POST(self):
        path = urlsplit(self.path).path
        calls[path] += 1
        raw = self.rfile.read(int(self.headers["Content-Length"]))
        if path.endswith("/auth-with-password"):
            return self.reply(dict(token=token, record=dict(id="test")))
        if path == "/v1/auth":
            return self.reply(dict(memberId=1, accessToken="test", refreshToken="test", status="Success"))
        if path == "/v1/webHandoff":
            return self.reply(dict(ticket="test"))
        if path != "/api/batch":
            return self.reply({}, 400)
        if "multipart" in self.headers["Content-Type"]:
            raw = raw.split(b"\r\n\r\n", 1)[1].split(b"\r\n--", 1)[0]
        rows = [item["body"] for item in json.loads(raw)["requests"]]
        batches.append(sorted((r["gym_id"], r["gym_name"], r["count"], round(r["ratio"], 8),
                               round(r["percentage"], 8)) for r in rows))
        self.reply([dict(status=200, body={}) for _ in rows])


def memory(pid):
    fields = Path(f"/proc/{pid}/status").read_text().splitlines()
    return {k: round(int(v.split()[0]) / 1024, 2) for k, v in
            (line.split(":", 1) for line in fields) if k in ("VmRSS", "VmHWM")}


def run(engine, origin, work):
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    env = dict(PATH=os.environ["PATH"], HOST="127.0.0.1", PORT=str(port), SCHEDULER_ENABLED="0",
               POCKETBASE_URL=origin, REVO_API=origin, REVO_PORTAL=origin + "/portal",
               GYM_DIRECTORY=origin + "/gyms/", POCKETBASE_ADMIN_EMAIL="local",
               POCKETBASE_ADMIN_PASSWORD="local", SCRAPE_EMAIL="local", SCRAPE_PASSWORD="local")
    (work / "logs").mkdir(parents=True)
    cmd = [args.native.resolve()]
    if engine == "bun":
        shutil.copytree(root / "src", work / "src")
        (work / "Scraper").mkdir()
        shutil.copy(root / "Scraper/deserializer.ts", work / "Scraper")
        (work / "node_modules").symlink_to(root / "node_modules")
        for name in ("parser", "details", "gymDirectory"):
            path = work / "src/utils" / (name + ".ts")
            path.write_text(path.read_text()
                .replace("https://revocentral.revofitness.com.au/portal/club-counter.php", origin + "/portal")
                .replace("https://api.revofitness.com.au/api", origin)
                .replace("https://revofitness.com.au/gyms/", origin + "/gyms/"))
        (work / "start.ts").write_text('import app from "./src/index"; Bun.serve({...app,hostname:"127.0.0.1"});')
        cmd = ["bun", "--no-env-file", "start.ts"]
    base = f"http://127.0.0.1:{port}"
    with (work / "log").open("wb") as log:
        proc = subprocess.Popen(cmd, cwd=work, env=env, stdout=log, stderr=log)
    try:
        for _ in range(200):
            try:
                if urlopen(base, timeout=1).read() == b"API Home":
                    break
            except OSError:
                time.sleep(.01)
        cpu = ((~proc.pid) << 3) | 2  # Linux process CPU clock, all threads
        idle = memory(proc.pid)
        times = []
        usage = []
        batches.clear()
        for i in range(args.runs + 4):
            calls.clear()
            before = time.clock_gettime(cpu)
            t = time.perf_counter()
            with urlopen(base + "/gyms/stats/update", timeout=20) as response:
                assert json.load(response)["message"] == "Success"
            ms = 1000 * (time.perf_counter() - t)
            time.sleep(.03)  # allow the Bun post-response snapshot refresh to finish
            cost = 1000 * (time.clock_gettime(cpu) - before)
            assert len(batches) == i + 1 and len(batches[-1]) == len(gyms)
            assert batches[0] == batches[-1]
            if i == 0:
                print(engine, "first scrape ms", round(ms, 2), "calls", dict(calls))
            if i >= 4:
                times.append(ms)
                usage.append(cost)
        print(engine, "warm calls", dict(calls))
        print(engine, dict(median_ms=round(statistics.median(times), 2),
              p95_ms=round(sorted(times)[int(.95*len(times)-.00001)], 2),
              mean_cpu_ms=round(statistics.mean(usage), 2), idle_MiB=idle["VmRSS"],
              **memory(proc.pid)), flush=True)
        return batches[0]
    except Exception:
        print((work / "log").read_text()[-1200:])
        raise
    finally:
        proc.terminate()
        proc.wait(timeout=5)


if __name__ == "__main__":
    server = ThreadingHTTPServer(("127.0.0.1", 0), Fixture)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    origin = f"http://127.0.0.1:{server.server_port}"
    with tempfile.TemporaryDirectory() as d:
        results = [run(engine, origin, Path(d)/engine) for engine in ("bun", "native")]
        if results[0] != results[1]:
            raise ValueError(f"Different rows: {len(set(results[0]) ^ set(results[1]))}")
        print("Matched rows:", len(results[0]))
    server.shutdown()
