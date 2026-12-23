import { Hono } from "hono";
import type { SQL } from "bun";
import {
  allGyms,
  connect,
  seedGymsFromSnapshot,
  stateGet,
  type Snapshot,
} from "./db";
import {
  bindDirectoryStore,
  enrich,
  parseClubs,
  scrape,
  updateGymInfo,
} from "./scrape";
import { getAllGymTrends, getGymTrends, generateAllTrends } from "./trends";
import { enrichGymData } from "./lib/details";
import { getAuditReport, listAuditReports, runAudit } from "./audit";

const db = connect();
await db.file(import.meta.dir + "/schema.sql");
await seedGymsFromSnapshot(db);
bindDirectoryStore(db);

const app = new Hono();
app.use("*", async (c, next) => {
  const origin = c.req.header("Origin");
  const allowed = (process.env.CORS_ORIGINS ?? "")
    .split(",")
    .map((item) => item.trim())
    .filter(Boolean);
  if (origin && allowed.includes(origin)) {
    c.header("Access-Control-Allow-Origin", origin);
    c.header("Vary", "Origin");
    c.header("Access-Control-Allow-Credentials", "true");
  }
  if (c.req.method === "OPTIONS") {
    c.header("Access-Control-Allow-Headers", "Content-Type, Authorization, X-Admin-Token");
    c.header("Access-Control-Allow-Methods", "GET, POST, PATCH, DELETE, OPTIONS");
    return c.body(null, 204);
  }
  await next();
});
const startedAt = Date.now();
type Metric = { count: number; totalMs: number; maxMs: number };
const metrics = new Map<string, Metric>();
let errors = 0;
let requests = 0;
let replayCache: { at: number; until: number; data: Record<string, unknown> } | null = null;
let generating = false;
let scraping = false;
let lastScrapeAt = 0;
let lastTrendsAt = 0;

app.use("*", async (c, next) => {
  const start = performance.now();
  requests++;
  try {
    await next();
  } finally {
    const ms = performance.now() - start;
    const key = "http." + (c.req.routePath || "unmatched");
    const current = metrics.get(key) ?? { count: 0, totalMs: 0, maxMs: 0 };
    current.count++;
    current.totalMs += ms;
    current.maxMs = Math.max(current.maxMs, ms);
    metrics.set(key, current);
    if (c.res.status >= 500) errors++;
  }
});

function ok(c: any, data: unknown, status = 200) {
  return c.json({ message: "Success", data }, status);
}
function fail(c: any, error: unknown, status = 500) {
  const message = error instanceof Error ? error.message : String(error);
  if (status >= 500) console.error("[API]", error);
  return c.json({ message: "Failed", error: message }, status);
}

function makeSse(startWork: (send: (event: Record<string, unknown>) => void) => Promise<void>) {
  const stream = new ReadableStream<Uint8Array>({
    async start(controller) {
      const encoder = new TextEncoder();
      const send = (event: Record<string, unknown>) => {
        try {
          controller.enqueue(encoder.encode(`data: ${JSON.stringify(event)}\n\n`));
        } catch {
          // closed
        }
      };
      const keepAlive = setInterval(() => {
        try {
          controller.enqueue(encoder.encode(": keep-alive\n\n"));
        } catch {
          // closed
        }
      }, 15000);
      send({ type: "progress", percent: 0, phase: "starting" });
      try {
        await startWork(send);
      } catch (error) {
        send({
          type: "error",
          message: error instanceof Error ? error.message : String(error),
        });
      } finally {
        clearInterval(keepAlive);
        send({ type: "done" });
        try {
          controller.close();
        } catch {
          // already closed
        }
      }
    },
  });
  return new Response(stream, {
    headers: {
      "Content-Type": "text/event-stream",
      "Cache-Control": "no-cache",
      Connection: "keep-alive",
    },
  });
}

const wantsSse = (req: Request) =>
  (req.headers.get("accept") ?? "").includes("text/event-stream");

const ADMIN_TOKEN = process.env.ADMIN_TOKEN ?? "";
const ALLOW_LOOPBACK = (process.env.ADMIN_ALLOW_LOOPBACK ?? "1") !== "0";

function isLocalRequest(req: Request): boolean {
  const host = (req.headers.get("host") ?? "").replace(/:\d+$/, "");
  const forwarded = req.headers.get("x-forwarded-for")?.split(",")[0]?.trim();
  const realIp = req.headers.get("x-real-ip")?.trim();
  return [host, forwarded, realIp].filter(Boolean).some(
    (value) =>
      value === "127.0.0.1" ||
      value === "::1" ||
      value === "localhost" ||
      value === "::ffff:127.0.0.1",
  );
}

function isAuthorized(req: Request): boolean {
  if (ALLOW_LOOPBACK && isLocalRequest(req)) return true;
  if (!ADMIN_TOKEN) return false;
  const auth = req.headers.get("authorization") ?? "";
  if (auth === `Bearer ${ADMIN_TOKEN}`) return true;
  const token = new URL(req.url).searchParams.get("token");
  return Boolean(token && token === ADMIN_TOKEN);
}

function requireAdmin(c: any) {
  if (!isAuthorized(c.req.raw))
    return c.json({ success: false, error: "Unauthorized" }, 401);
}

type ServerLogEntry = {
  type: "log";
  level: "info" | "warn" | "error" | "success" | "debug" | "stdout" | "stderr";
  stage?: string;
  message: string;
  timestamp: string;
};
const logListeners = new Set<(entry: ServerLogEntry) => void>();
const STAGE_REGEX = /^\s*\[(FETCH|PARSE|DB|Details|TrendAgent|Archive|Scheduler|API)\]\s*(.*)$/;
const ANSI_REGEX = /\x1b\[[0-9;]*m/g;
let consoleHooked = false;
function hookConsole() {
  if (consoleHooked) return;
  consoleHooked = true;
  const origLog = console.log;
  const origErr = console.error;
  const origWarn = console.warn;
  const format = (args: unknown[]) =>
    args
      .map((a) =>
        typeof a === "string"
          ? a
          : (() => {
              try {
                return JSON.stringify(a);
              } catch {
                return String(a);
              }
            })(),
      )
      .join(" ");
  const send = (level: ServerLogEntry["level"], args: unknown[]) => {
    const raw = format(args).replace(ANSI_REGEX, "");
    if (!raw.trim()) return;
    const match = raw.match(STAGE_REGEX);
    const entry: ServerLogEntry = {
      type: "log",
      level,
      stage: match?.[1],
      message: match ? match[2].trim() : raw,
      timestamp: new Date().toISOString(),
    };
    for (const fn of logListeners) {
      try {
        fn(entry);
      } catch {
        // ignore listener errors
      }
    }
  };
  console.log = (...args: unknown[]) => {
    send("info", args);
    origLog(...args);
  };
  console.warn = (...args: unknown[]) => {
    send("warn", args);
    origWarn(...args);
  };
  console.error = (...args: unknown[]) => {
    send("error", args);
    origErr(...args);
  };
}
hookConsole();

// ---- Snapshot preparation -------------------------------------------------

async function prepare() {
  const [latest] =
    await db`SELECT payload FROM tracker_snapshot ORDER BY captured DESC LIMIT 1`;
  if (!latest) throw Error("Awaiting first import");
  const s: Snapshot = latest.payload;
  const rows = await db`WITH local AS (
    SELECT gym_id, members, percentage, captured AT TIME ZONE g.timezone AS wall,
      ${s.timestamp}::timestamptz AT TIME ZONE g.timezone AS clock
    FROM tracker_reading JOIN jsonb_to_recordset(${JSON.stringify(s.gyms)}::text::jsonb) AS g(id text,timezone text) ON g.id=gym_id
    WHERE captured BETWEEN ${s.timestamp}::timestamptz - interval '27 hours' AND ${s.timestamp}::timestamptz
  ) SELECT gym_id,extract(hour from wall)::int as hour, round(avg(members))::int AS count, avg(percentage) AS percentage
    FROM local WHERE wall::date=clock::date AND wall<date_trunc('hour',clock) GROUP BY gym_id,hour`;
  const hours: Record<string, Record<number, unknown>> = Object.create(null);
  for (const row of rows)
    (hours[row.gym_id] ??= {})[row.hour] = {
      count: row.count,
      percentage: row.percentage,
    };
  return { ...s, hours };
}
let snapshot: Awaited<ReturnType<typeof prepare>> | undefined;
async function refresh() {
  try {
    snapshot = await prepare();
  } catch (error) {
    console.error("Snapshot unavailable", error);
  }
}
await refresh();
setInterval(refresh, 15000);

// ---- Counter status -------------------------------------------------------

let counter: { reachable: boolean; checkedAt: string } | null = null;
async function checkCounter() {
  let reachable = false;
  try {
    const response = await fetch(
      "https://revocentral.revofitness.com.au/portal/club-counter.php",
      { signal: AbortSignal.timeout(8000) },
    );
    reachable = response.status < 500;
    await response.body?.cancel();
  } catch {
    // unreachable
  }
  counter = { reachable, checkedAt: new Date().toISOString() };
}

// ---- Jobs -----------------------------------------------------------------

async function runScrape() {
  if (scraping) throw Error("A scrape is already in progress");
  scraping = true;
  try {
    const result = await scrape(db);
    lastScrapeAt = Date.now();
    await refresh();
    return result;
  } finally {
    scraping = false;
  }
}

async function runUpdateMetadata() {
  const gymData = await parseClubs(db);
  if (!gymData.length) throw Error("Scrape returned 0 gyms");
  const enriched = await enrichGymData(gymData);
  const updated = await updateGymInfo(db, enriched);
  await refresh();
  return { gyms: updated };
}

async function executeTrends(lookback: number) {
  const result = await generateAllTrends(db, lookback);
  lastTrendsAt = Date.now();
  return result;
}

async function runTrends(lookback = 90) {
  if (generating) throw Error("Trend generation already running");
  generating = true;
  try {
    return await executeTrends(lookback);
  } finally {
    generating = false;
  }
}

async function archiveOldReadings(retentionDays: number) {
  const cutoff = new Date(Date.now() - retentionDays * 86400000).toISOString();
  const result = await db`DELETE FROM tracker_reading WHERE captured < ${cutoff}::timestamptz`;
  console.log(`[Archive] Removed readings older than ${retentionDays} days (${result.count ?? 0})`);
}

async function loadReplay() {
  if (replayCache && Date.now() - replayCache.at < 60000) return replayCache;
  const until = Math.floor((Date.now() - 120000) / 1800000) * 1800000;
  const rows = await db`
    SELECT r.gym_id,
      to_char(date_trunc('hour', r.captured AT TIME ZONE g.timezone), 'YYYY-MM-DD"T"HH24') AS key,
      round(avg(r.members))::int AS count,
      avg(r.percentage) AS percentage
    FROM tracker_reading r
    JOIN tracker_gym g ON g.id = r.gym_id
    WHERE r.captured >= now() - interval '27 hours' AND r.captured < ${new Date(until).toISOString()}::timestamptz
    GROUP BY 1,2`;
  const data: Record<string, Record<string, [number, number | null]>> = {};
  for (const row of rows) {
    (data[row.gym_id] ??= {})[row.key] = [
      Number(row.count),
      row.percentage == null ? null : Number(row.percentage),
    ];
  }
  replayCache = { at: Date.now(), until, data };
  return replayCache;
}

// ---- Routes ---------------------------------------------------------------

app.get("/", (c) => c.text("API Home"));

app.get("/snapshot", (c) =>
  snapshot ? c.json(snapshot) : c.json({ error: "No snapshot" }, 503),
);

app.get("/gyms/snapshot", (c) =>
  snapshot ? c.json(snapshot) : c.json({ message: "Snapshot unavailable" }, 503),
);

app.get("/gyms/counter-status", (c) => c.json(counter));

app.get("/gyms/replay", async (c) => {
  try {
    const replay = await loadReplay();
    c.header("Cache-Control", "public, max-age=60");
    return c.json(replay);
  } catch {
    return c.json({ message: "Replay unavailable" }, 503);
  }
});

app.get("/gyms/stats/latest", async (c) => {
  try {
    const [latest] =
      await db`SELECT payload FROM tracker_snapshot ORDER BY captured DESC LIMIT 1`;
    const records = ((latest?.payload as Snapshot | null)?.records ?? []).slice().sort(
      (a, b) => (b.percentage ?? 0) - (a.percentage ?? 0),
    );
    return ok(c, records);
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/gyms/trends", async (c) => {
  try {
    return ok(c, await getAllGymTrends(db));
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/gyms/trends/:gymId", async (c) => {
  try {
    const trends = await getGymTrends(db, c.req.param("gymId"));
    if (!trends.length)
      return fail(
        c,
        { message: `No trend data found for gym ${c.req.param("gymId")}. Run /gyms/trends/generate first.` },
      );
    return ok(c, trends);
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/gyms/trends/generate", async (c) => {
  if (generating)
    return fail(c, { message: "Trend generation is already running. Check server logs for progress." }, 409);
  const lookback = Number(c.req.query("lookback") ?? 90);
  if (!Number.isInteger(lookback) || lookback < 1 || lookback > 3660)
    return fail(c, { message: "Lookback must be 1–3660 days" }, 400);
  generating = true;
  void executeTrends(lookback)
    .then((result) => console.log(`[Trends] Completed ${result.gymsProcessed} gyms`))
    .catch((error) => console.error("[Trends] Failed", error))
    .finally(() => {
      generating = false;
    });
  return ok(c, { message: "Trend generation started in background. Check server logs for progress." }, 202);
});

app.get("/gyms/:id/:date", async (c) => {
  const { id, date } = c.req.param();
  const gym = snapshot?.gyms.find((g) => g.id === id);
  if (!gym) return c.notFound();
  if (
    !/^\d{4}-\d\d-\d\d$/.test(date) ||
    !Number.isFinite(Date.parse(date)) ||
    new Date(date).toISOString().slice(0, 10) !== date
  )
    return c.json({ error: "Invalid date" }, 400);
  const zone = gym.timezone;
  const [rows, trends] = await Promise.all([
    db`SELECT to_char(captured AT TIME ZONE ${zone},'YYYY-MM-DD"T"HH24:MI:SS"Z"') AS created, members AS count
       FROM tracker_reading WHERE gym_id=${id} AND captured >= (${date}::date::timestamp AT TIME ZONE ${zone})
       AND captured < ((${date}::date + 1)::timestamp AT TIME ZONE ${zone}) ORDER BY captured`,
    db`SELECT payload FROM tracker_trends WHERE gym_id=${id}`,
  ]);
  return c.json({ rows, trends: trends[0]?.payload ?? [] });
});

app.get("/gyms/update", async (c) => {
  if (wantsSse(c.req.raw)) {
    return makeSse(async (send) => {
      send({ type: "progress", percent: 10, message: "Updating gym metadata..." });
      const result = await runUpdateMetadata();
      send({ type: "result", data: { success: true, message: "Data updated successfully", ...result } });
    });
  }
  try {
    const result = await runUpdateMetadata();
    return ok(c, { message: "Data updated successfully", ...result });
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/gyms/stats/update", async (c) => {
  if (scraping) return fail(c, { message: "A scrape is already in progress" }, 409);
  if (wantsSse(c.req.raw)) {
    return makeSse(async (send) => {
      send({ type: "log", level: "info", stage: "PARSE", message: "Starting scrape..." });
      send({ type: "progress", percent: 25, message: "Fetching counts..." });
      const result = await runScrape();
      send({ type: "progress", percent: 100, message: "Done" });
      send({
        type: "result",
        data: { success: true, message: "Gym stats updated successfully", ...result },
      });
    });
  }
  try {
    const result = await runScrape();
    return ok(c, { message: "Gym stats updated successfully", ...result });
  } catch (error) {
    return fail(c, error);
  }
});

// ---- Admin ----------------------------------------------------------------

app.get("/admin/health", (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  return c.json({
    success: true,
    data: {
      authenticatedAs: isLocalRequest(c.req.raw) ? "loopback" : "token",
      consoleHooked: true,
    },
  });
});

app.get("/admin/performance", (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  const endpoints: Record<string, { count: number; avgMs: number; maxMs: number }> = {};
  for (const [key, value] of metrics)
    endpoints[key] = {
      count: value.count,
      avgMs: value.count ? value.totalMs / value.count : 0,
      maxMs: value.maxMs,
    };
  return c.json({
    requests,
    errors,
    uptimeSeconds: Math.round((Date.now() - startedAt) / 1000),
    endpoints,
    replayCache: replayCache ? { until: replayCache.until } : null,
  });
});

app.get("/admin/logs/scrape", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  try {
    return c.json({ success: true, data: (await stateGet(db, "updated_stats")) ?? [] });
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/admin/logs/stream", (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  const stream = new ReadableStream<Uint8Array>({
    start(controller) {
      const encoder = new TextEncoder();
      const write = (data: string) => {
        try {
          controller.enqueue(encoder.encode(data));
        } catch {
          // closed
        }
      };
      write("retry: 1000\n\n");
      const listener = (entry: ServerLogEntry) =>
        write(`data: ${JSON.stringify(entry)}\n\n`);
      logListeners.add(listener);
      const keepAlive = setInterval(() => write(": keep-alive\n\n"), 15000);
      (controller as ReadableStreamDefaultController & { _cleanup?: () => void })._cleanup = () => {
        clearInterval(keepAlive);
        logListeners.delete(listener);
      };
    },
    cancel() {
      // cleanup is best-effort when the client disconnects
    },
  });
  return new Response(stream, {
    headers: {
      "Content-Type": "text/event-stream",
      "Cache-Control": "no-cache",
      Connection: "keep-alive",
    },
  });
});

app.get("/admin/logs/reports", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  try {
    return c.json({ success: true, data: await listAuditReports(db) });
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/admin/logs/reports/:name", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  const name = c.req.param("name");
  if (!/^[\w\-.]+$/.test(name))
    return c.json({ success: false, error: "Invalid filename" }, 400);
  try {
    const report = await getAuditReport(db, name);
    if (!report) return c.json({ success: false, error: "Not found" }, 404);
    return c.json({ success: true, data: report });
  } catch (error) {
    return fail(c, error);
  }
});

app.get("/admin/gyms/stats/update-stream", (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  return makeSse(async (send) => {
    const result = await runScrape();
    send({ type: "progress", percent: 100, message: "Done" });
    send({ type: "result", data: { success: true, message: "Gym stats updated successfully", ...result } });
  });
});

app.get("/admin/gyms/update-stream", (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  return makeSse(async (send) => {
    const result = await runUpdateMetadata();
    send({ type: "progress", percent: 100, message: "Done" });
    send({ type: "result", data: { success: true, message: "Data updated successfully", ...result } });
  });
});

app.get("/admin/gyms/stats/latest-stream", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  return makeSse(async (send) => {
    const [latest] =
      await db`SELECT payload FROM tracker_snapshot ORDER BY captured DESC LIMIT 1`;
    const records = ((latest?.payload as Snapshot | null)?.records ?? []).slice().sort(
      (a, b) => (b.percentage ?? 0) - (a.percentage ?? 0),
    );
    send({ type: "progress", phase: "fetching", percent: 100 });
    send({ type: "result", data: { success: true, message: "Latest", data: records } });
  });
});

app.post("/admin/gyms/trends/generate-stream", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  let lookback = 90;
  try {
    const body = await c.req.json().catch(() => ({}));
    if (body && typeof body.lookback === "number") lookback = body.lookback;
  } catch {
    // ignore
  }
  return makeSse(async (send) => {
    const total = (await allGyms(db)).length;
    send({ type: "progress", phase: "processing", total, current: 0, percent: 0 });
    const result = await runTrends(lookback);
    send({ type: "progress", phase: "processing", total, current: total, percent: 100 });
    send({ type: "result", data: { success: true, gymsProcessed: result.gymsProcessed, errors: result.errors } });
  });
});

app.post("/admin/gyms/trends/generate-for-gyms-stream", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  let lookback = 90;
  try {
    const body = await c.req.json().catch(() => ({}));
    if (body && typeof body.lookback === "number") lookback = body.lookback;
  } catch {
    // ignore
  }
  return makeSse(async (send) => {
    send({ type: "progress", phase: "processing", percent: 0 });
    const result = await runTrends(lookback);
    send({ type: "progress", phase: "processing", percent: 100 });
    send({ type: "result", data: { success: true, gymsProcessed: result.gymsProcessed, errors: result.errors } });
  });
});

app.post("/admin/scripts/audit", async (c) => {
  const denied = requireAdmin(c);
  if (denied) return denied;
  let options: Record<string, unknown> = {};
  try {
    const body = await c.req.json().catch(() => ({}));
    options =
      body && typeof body === "object" && "options" in body
        ? ((body as { options: unknown }).options as Record<string, unknown>)
        : ((body as Record<string, unknown>) ?? {});
  } catch {
    options = {};
  }
  return makeSse(async (send) => {
    send({ type: "progress", phase: "running", percent: 5 });
    const report = await runAudit(db, options);
    send({ type: "progress", phase: "done", percent: 100 });
    send({
      type: "result",
      data: {
        success: true,
        generatedAt: report.generatedAt,
        mode: report.mode,
        summary: report.summary,
        proposals: report.proposals,
      },
    });
  });
});

// ---- Scheduler ------------------------------------------------------------

void checkCounter();
setInterval(checkCounter, 30 * 60 * 1000);

if (process.env.SCHEDULER_ENABLED !== "0") {

  const runScheduledScrape = async () => {
    try {
      const result = await runScrape();
      console.log(`[Scheduler] Snapshot committed ${result.timestamp} (${result.records} rows)`);
    } catch (error) {
      console.error("[Scheduler] Scrape failed", error);
    }
    if (Date.now() - lastTrendsAt > 60 * 60 * 1000) {
      try {
        const result = await runTrends(90);
        console.log(`[Scheduler] Trends updated for ${result.gymsProcessed} gyms`);
      } catch (error) {
        console.error("[Scheduler] Trend generation failed", error);
      }
    }
  };

  setTimeout(() => void runScheduledScrape(), 5000);
  setInterval(() => void runScheduledScrape(), 5 * 60 * 1000);

  setInterval(async () => {
    try {
      const result = await runUpdateMetadata();
      console.log(`[Scheduler] Metadata enriched for ${result.gyms} gyms`);
    } catch (error) {
      console.error("[Scheduler] Enrichment failed", error);
    }
  }, 2 * 24 * 60 * 60 * 1000);

  const retentionDays = Number(process.env.ARCHIVE_RETENTION_DAYS ?? "90");
  setTimeout(() => {
    void archiveOldReadings(retentionDays).catch((error) =>
      console.error("[Scheduler] Archive failed", error),
    );
  }, 5 * 60 * 1000);
  setInterval(
    () => {
      void archiveOldReadings(retentionDays).catch((error) =>
        console.error("[Scheduler] Archive failed", error),
      );
    },
    7 * 24 * 60 * 60 * 1000,
  );
}

export default {
  hostname: process.env.BIND_HOST ?? "127.0.0.1",
  port: Number(process.env.PORT ?? 4111),
  fetch: app.fetch,
};
