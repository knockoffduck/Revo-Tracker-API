import http from "node:http";
import { performance } from "node:perf_hooks";
import fs from "node:fs";

const base = new URL(process.argv[2] || "http://127.0.0.1:4111");
const token = process.env.ADMIN_TOKEN || "";
const agent = new http.Agent({ keepAlive: true, maxSockets: 128 });
function req(path, headers = {}) {
  return new Promise((resolve, reject) => {
    const start = performance.now();
    const r = http.request({
      hostname: base.hostname, port: base.port, path, method: "GET",
      headers: { "user-agent": "revo-bench/1", ...headers }, agent,
    }, (res) => {
      let bytes = 0;
      res.on("data", (c) => { bytes += c.length; });
      res.on("end", () => resolve({ status: res.statusCode, ms: performance.now() - start, bytes }));
    });
    r.on("error", reject);
    r.end();
  });
}
async function json(path, headers) {
  return new Promise((resolve, reject) => {
    const r = http.request({ hostname: base.hostname, port: base.port, path, headers: { "user-agent": "revo-bench/1", ...headers }, agent }, (res) => {
      let body = ""; res.on("data", (c) => body += c); res.on("end", () => resolve({ status: res.statusCode, json: () => JSON.parse(body) }));
    });
    r.on("error", reject); r.end();
  });
}
const pct = (sorted, p) => sorted[Math.min(sorted.length - 1, Math.max(0, Math.ceil(p * sorted.length) - 1))];
const round = (n) => Math.round(n * 100) / 100;
function summarize(lat, wallMs, bytes, errors, statuses) {
  lat.sort((a, b) => a - b);
  const sum = lat.reduce((a, b) => a + b, 0);
  return {
    requests: lat.length, errors,
    rps: round(lat.length / (wallMs / 1000)),
    minMs: round(lat[0] ?? 0), meanMs: round(sum / (lat.length || 1)),
    p50Ms: round(pct(lat, 0.5)), p90Ms: round(pct(lat, 0.9)),
    p95Ms: round(pct(lat, 0.95)), p99Ms: round(pct(lat, 0.99)), maxMs: round(lat[lat.length - 1] ?? 0),
    avgBytes: Math.round(bytes / (lat.length || 1)),
    mbPerSec: round(bytes / 1e6 / (wallMs / 1000)),
  };
}
async function load(path, { concurrency = 16, count = 200, headers = {}, warmup = 20 } = {}) {
  for (let i = 0; i < warmup; i++) await req(path, headers);
  const lat = []; let bytes = 0, errors = 0; const statuses = {};
  let next = 0; const start = performance.now();
  await Promise.all(Array.from({ length: concurrency }, async () => {
    while (true) {
      const i = next++;
      if (i >= count) break;
      try {
        const r = await req(path, headers);
        statuses[r.status] = (statuses[r.status] || 0) + 1;
        if (r.status >= 400) errors++; else { lat.push(r.ms); bytes += r.bytes; }
      } catch { errors++; }
    }
  }));
  const wall = performance.now() - start;
  return { endpoint: path, concurrency, count, wallMs: round(wall), statuses, ...summarize(lat, wall, bytes, errors, statuses) };
}
const snapshotRes = await json("/snapshot");
const snap = snapshotRes.json();
const sample = snap.records?.[0] ?? {};
const id = sample.gym_id;
const date = (snap.timestamp || "").slice(0, 10);
const admin = token ? { authorization: `Bearer ${token}` } : {};
console.log(`data: gyms=${snap.gyms?.length} records=${snap.records?.length} hours=${Object.keys(snap.hours || {}).length} sample=${id}/${date}`);

const suite = [
  ["/", { concurrency: 24, count: 600 }],
  ["/snapshot", { concurrency: 16, count: 300 }],
  ["/gyms/snapshot", { concurrency: 16, count: 300 }],
  ["/gyms/counter-status", { concurrency: 16, count: 300 }],
  ["/gyms/replay", { concurrency: 8, count: 80 }],
  ["/gyms/stats/latest", { concurrency: 16, count: 300 }],
  ["/gyms/trends", { concurrency: 8, count: 40 }],
  [`/gyms/trends/${id}`, { concurrency: 16, count: 200 }],
  [`/gyms/${id}/${date}`, { concurrency: 16, count: 200 }],
  ["/admin/health", { concurrency: 16, count: 300, headers: admin }],
  ["/admin/performance", { concurrency: 16, count: 300, headers: admin }],
  ["/admin/logs/scrape", { concurrency: 16, count: 200, headers: admin }],
  ["/admin/logs/reports", { concurrency: 16, count: 200, headers: admin }],
];
const results = [];
for (const [path, opts] of suite) {
  const r = await load(path, opts);
  results.push(r);
  console.log(JSON.stringify(r));
}
// Mixed realistic read workload for 5 seconds.
const mixed = [
  ["/snapshot", 4], ["/gyms/snapshot", 2], ["/gyms/replay", 1], ["/gyms/stats/latest", 2],
  [`/gyms/trends/${id}`, 4], [`/gyms/${id}/${date}`, 5], ["/gyms/counter-status", 2],
];
const weights = mixed.flatMap(([p, w]) => Array(w).fill(p));
const lat = []; let bytes = 0, errors = 0, seq = 0;
const start = performance.now();
await Promise.all(Array.from({ length: 24 }, async () => {
  while (performance.now() - start < 5000) {
    const path = weights[(seq++) % weights.length];
    try {
      const r = await req(path);
      if (r.status >= 400) errors++; else { lat.push(r.ms); bytes += r.bytes; }
    } catch { errors++; }
  }
}));
const mixedWall = performance.now() - start;
const mixedResult = { endpoint: "MIXED 5s", concurrency: 24, ...summarize(lat, mixedWall, bytes, errors, {}) };
console.log(JSON.stringify(mixedResult));
const out = { base: base.origin, node: process.version, timestamp: new Date().toISOString(), data: { gyms: snap.gyms?.length, records: snap.records?.length, sample: { id, date } }, endpoints: results, mixed: mixedResult };
await fs.promises.writeFile(process.argv[3] || "/tmp/bench-api-result.json", JSON.stringify(out, null, 2));
agent.destroy();
