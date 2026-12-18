# Revo Tracker API — Agent Guide

**Project:** Revo Tracker API
**Purpose:** Scrapes live member counts from Revo Fitness gyms, stores historical data, and exposes an API.
**Runtime:** Bun (JavaScript/TypeScript)
**Framework:** Hono (lightweight web API)
**Databases:** [PocketBase](https://pocketbase.io/) (primary) + optional MySQL (trend cache only)
**Github:** `https://github.com/knockoffduck/Revo-Tracker-API`

---

## 1. Project Structure

```
/src
  index.ts              # API server entry — routes, scheduler, startup
  auto.ts               # Standalone cron script for remote/offsite triggers
  agents/
    trendAgent.ts       # Pre-computes gym attendance trends (popular times)
    statAudit.ts        # Detects and repairs anomalous zero-occupancy readings
  db/
    database.ts         # Optional MySQL Drizzle client
    schema.ts           # MySQL Drizzle schema for Revo_Gyms, Revo_Gym_Count, gym_trend_cache
  utils/
    parser.ts           # Core scraping — fetch, cookie cycling, parse, PocketBase write
    details.ts          # Scrapes individual gym pages for squat rack counts
    database.ts         # PocketBase admin client and helpers
    proxy.ts            # HTTP proxy with fallback logic (Webshare)
    tools.ts            # simpleIntegerHash() — deterministic gym ID from name+postcode
    gymDirectory.ts     # Open gyms from revofitness.com.au/gyms (cached 24h in logs/open_gyms.json)
    gymFilter.ts        # normalizeGymName(), filterTrackableClubs(), resolveTimezone()
    gymVerification.ts  # detailPageShowsRealGym()/verifyRealGym() — is this a real gym, and where?
    handlers.ts         # API response helpers (handleSuccess / handleError)
    types.ts            # GymInfo type definition
    gyms.json           # Static registry of ~50 known gym names and sizes
    geocoder.ts         # (present but not referenced in core flows)
/Scraper
  generate_cookies.ts   # Generates PHP-serialized member cookies (default: 10)
  cookies.json          # Rotating cookie jar — refreshed daily, 10 members
  deserializer.ts       # PHPSerializer class — unserializes PHP format to JSON
  test_cookies.ts       # Validates cookies by proxy; reports which are broken
  test_proxies.ts       # Proxy health checker (auto + manual modes)
  cookie_editor.ts      # Manual cookie editor
  club-counter.php      # PHP scraper (reference only, not used at runtime)
  proxies.json          # List of known Webshare proxy IPs
/reports
  dropouts*.json        # statAudit repair reports
/scripts
  repair-gym-dropouts.ts # CLI tool for running statAudit (see §6)
  archive-gym-count.ts   # Retention archiver (see §6)
  purge-non-gyms.ts      # Removes phantom/duplicate gyms from Revo_Gyms (see §6)
/tests
  *.test.ts             # Bun test suite (98 tests)
/logs
  updated_stats.json     # Last 5 scrape sessions (rolling)
  open_gyms.json         # Cached gym directory (24h TTL, written by gymDirectory.ts)
/Dockerfile              # Multi-stage bun build — production deps only
docker-compose.yml       # Single-service compose for local dev
.env                     # POCKETBASE_*, PROXY_*, etc.
package.json
```

---

## 2. Database Schema

Data is stored in a PocketBase instance. The active collections are `Revo_Gyms`, `Revo_Gym_Count`, and `gym_trend_cache`. Legacy collections (`motherboards`, `bios_links`, `account`, `user`, etc.) are present from a prior import but are not used by the app.

### Revo_Gyms — Gym registry
| Field | Type | Notes |
|--------|------|-------|
| id | text PK | Hash of name+postcode via `simpleIntegerHash()` |
| name | text | Display name |
| state | text | Australian state |
| area_size | number | Gym floor area in m^2 |
| address | text | Street address |
| postcode | number | |
| active | bool | true = active |
| timezone | text | IANA tz derived from the gym's state (`resolveTimezone()`); a record still on `Australia/Perth` is re-derived once its state is known |
| longitude/latitude | number | Optional geocoding |
| Squat_Racks | number | Scraped from gym detail page |
| last_updated | date | |

### Revo_Gym_Count — Historical snapshots
| Field | Type | Notes |
|--------|------|-------|
| id | text PK | UUID |
| created | date | Snapshot timestamp |
| count | number | Live member count at that time |
| ratio | number | area_size / count |
| percentage | number | (count / estimatedCapacity) * 100, capped at 100 |
| gym_name | text | Denormalized gym name |
| gym_id | text | Links to Revo_Gyms |
| gym_id_rel | relation | Relation to Revo_Gyms |

### gym_trend_cache — Pre-computed trends (popular times)
| Field | Type | Notes |
|--------|------|-------|
| id | text PK | Auto-generated |
| gym_id | text | |
| day_of_week | number | 0-6, Sunday=0 |
| trend_data | json | Array of 96 slots: `{ time: "HH:MM", average, sampleCount }` |
| updated_at | date | |

---

## 3. Core API Endpoints

All responses follow `{ success: true, data: ... }` or `{ success: false, error: ... }`.

| Endpoint | Method | Description |
|----------|--------|-------------|
| `/` | GET | Health check — returns `"API Home"` |
| `/gyms/update` | GET | Fetches current counts, enriches with squat rack data, upserts gym metadata |
| `/gyms/stats/update` | GET | Full scrape: fetches counts, upserts metadata, inserts new snapshot row per gym (including 0-count for missing gyms) |
| `/gyms/stats/latest` | GET | Returns most recent snapshot for all gyms, ordered by percentage desc |
| `/gyms/trends/generate` | GET | Runs trend agent in background (202 Accepted). Accepts `?lookback=90`. Only one run at a time (409 if already running) |
| `/gyms/trends/:gymId` | GET | Returns cached trend data for one gym (7 day objects, 96 slots each) |
| `/gyms/trends` | GET | Returns cached trend data for all gyms as a `{ gymId: [...] }` map |

---

## 4. How Data Flows

### Scraping (parseHTML → insertGymStats)

1. `fetchPHPData()` — signs in to the Revo app API (`POST https://api.revofitness.com.au/api/v1/auth` with `x-app-id: 178113`), exchanges the access token for a short-lived portal ticket (`POST /api/v1/webHandoff`) and fetches `club-counter.php?display=app&ticket=…` through the proxy. Expired access tokens are refreshed via `/api/v1/authRefresh`, then retried with a fresh login. If the API auth path fails, it falls back to the legacy cookie jar (`Scraper/cookies.json`).
2. Each cookie fallback attempt calls `fetchPHPDataWithCookie()` (up to 2 retries on network errors)
3. After a successful fetch, `extractClubCounts()` parses `var clubCounterLists = {...}` JSON block; fallback is DOM parsing via `.attr('data-member-in-club')`
4. `parseHTML()` — joins scraped counts with gym metadata from `Revo_Gyms` using **normalized name matching** (NFKD normalization, apostrophe strip, lowercase) to handle `O'Connor` vs `OConnor`
5. `filterTrackableClubs()` (src/utils/gymFilter.ts) — a club is a gym when it is already in `Revo_Gyms` or listed by the public gym directory (`getOpenGymNames()`)
6. Clubs with **no gym record yet** get their own detail page fetched (`getGymDetails()`, src/utils/details.ts) — the page the app reads size, squat racks and address from. A page describing a real gym (floor area, or a street address with postcode) at a location no tracked gym claims is a gym that has just opened: it is tracked, logged as `ℹ New gym(s) confirmed by their detail page: …`, and registered by `insertGymStats()`
7. Rejected clubs are logged as `⚠ Skipped N club(s) pointing at an existing gym` (an alias — its page shares a tracked gym's address, e.g. `Knox` → Knoxfield) or `⚠ Skipped N club(s) that are not Revo gyms` (no page at all), and dropped, so neither can create a gym
8. `insertGymStats()` — inserts one row per gym to `Revo_Gym_Count`. A gym without a record yet is created first (`updateGymInfo()`), so a newly opened gym appears in the app on its first reading — with the size, racks, address and state-timezone its detail page carried; the two-day enrichment fills in the rest. For gyms that were in the DB but not in the scrape, inserts a 0-count row. Writes a rolling log to `logs/updated_stats.json`

### How a club is judged a real gym

`revocentral`'s `clubCounterLists` is Revo's chain database, not a list of gyms. It contains clubs for sites that have not opened (e.g. Trinity Gardens, Busselton), the retired club of a relocated site (e.g. `Nunawading - (Original)`, `Cockburn2`) and aliases of an already-tracked gym (e.g. `Knox` for Knoxfield). Creating a gym from every club name is what produced phantom locations in `Revo_Gyms`, each accumulating a 0-count snapshot every five minutes forever. Two independent sources decide, both already used by the app:

**The open-gym directory** — `https://revofitness.com.au/gyms/` publishes a WordPress `gyms` post per open gym; only `post_status: "publish"` titles count (`gymDirectory.ts`).

- Fetched at most once a day and cached in `logs/open_gyms.json`; a page yielding fewer than 20 names is treated as broken markup and the cached list is reused
- Alerts: key `directory.gyms` (warning) when the page cannot be fetched or parsed

**The gym's own detail page** — `https://revofitness.com.au/gyms/<slug>/`, scraped by `details.ts` (`gymVerification.ts`).

- Real when the page states a floor area, or a street address with a postcode. Coming-soon sites and retired clubs have no page at all; squat racks alone do not count (a closed gym's page keeps them — Shenton Park still shows 11)
- A club whose page shows an address that any known record already claims — **active or deactivated** — is an alias of that gym, not a new gym: the portal keeps `Knox` for `Knoxfield`, and a deactivated record must still prevent its alias from being registered (the log names both: `Knox → Knoxfield`)
- Only fetched for clubs without a record yet, five at a time
- This is what picks up a gym that has opened since the directory was last fetched: the club counter reports it, its page proves it, and `insertGymStats()` registers it
- A club whose name matches a *deactivated* record reactivates that record under its existing id rather than creating a second one (`updateGymInfo()` reads `Revo_Gyms` unfiltered for this)

### Cookie Rotation (legacy fallback)

The old Netpulse member cookies are no longer accepted by the portal; current scrapes authenticate through the Revo app API and portal ticket instead.

- `Scraper/cookies.json` holds 10 PHP-serialized member cookie strings
- Refreshed daily (if file older than 24h) OR if file doesn't exist via `bun run Scraper/generate_cookies.ts`
- `fetchPHPData()` cycles through all cookies sequentially — the first one to return > 0 gyms is used; all others are skipped
- If a cookie returns 0 gyms, it is marked invalid and logged with `⚠ 0 gyms returned`
- If a cookie fails on network level, it is logged with `✖ network error` and the actual error message
- **Critical:** Write path in `generate_cookies.ts` uses `join(__dirname, "cookies.json")` — do not hardcode absolute paths
- **Critical:** `Scraper/deserializer.ts` uses `if (import.meta.main)` guard — `run()` only executes when the file is run directly, not when imported as a module

### Cookie Validation

```bash
bun run Scraper/test_cookies.ts
```

- Reads `cookies.json` and `proxies.json`
- Tests each cookie via a different proxy (round-robin) against the club-counter endpoint
- Reports gym count per cookie: `✔ 75 gyms` or `⚠ 0 gyms` or `✖ network error`
- Exits 1 if any cookie is invalid — useful for CI/health checks
- Run `bun run Scraper/generate_cookies.ts` to regenerate invalid cookies

### Cookie Identity Logging

Cookies are deserialized via `PHPSerializer` for human-readable logging:
```
[FETCH] [1/10] James Wilson <james.wilson@gmail.com> ... ✔ 85 gyms (3102ms)
```
If deserialization fails, falls back to the raw truncated string.

### Gym ID Generation

- `simpleIntegerHash(name + postcode)` — deterministic 24-bit hash
- Used as the primary key when inserting new gyms (before they exist in DB)
- Not globally unique — collisions possible but probabilistically negligible

### Ratio Calculation
```
memberRatio  = areaSize / count
estimatedCapacity = areaSize / 6
percentage   = min((count / estimatedCapacity) * 100, 100)
```

---

## 5. Known Fragilities

### Scraping is fragile
The PHP portal page structure is the single point of failure:
- Looks for `var clubCounterLists = {...}` in `<script>` tags
- Fallback: `<a class="club-shortname" data-member-in-club="N">`
- If Revo Fitness changes class names, attributes, or the JS variable — scraping breaks silently and returns 0 gyms

### Missing gyms
Gyms that exist in `Revo_Gyms` but not in the scrape get a 0-count inserted. Common reasons: gym temporarily unavailable, proxy failure, cookie expiry. These appear in logs as "known gyms missing from scrape" and are listed individually by name and postcode.

### O'Connor / OConnor naming
The scraper source uses `OConnor` (no apostrophe). Normalization in `normalizeGymName()` (src/utils/gymFilter.ts) strips both `'` and `’` to match. Be aware when adding gym filters or comparing names.

### Gym directory is the second point of failure
`src/utils/gymDirectory.ts` reads `https://revofitness.com.au/gyms/` and matches `"post_title":"…"` against `"post_status":"publish"` and `"post_type":"gyms"` inside the page's embedded WordPress payload. If the theme stops embedding that payload, fewer than 20 names come back, the page is rejected and the cached `logs/open_gyms.json` keeps being used — for at most one more day, after which the filter falls back to "already in `Revo_Gyms`". A warning alert (`directory.gyms`) fires on both the fetch and the parse failure.

### Proxy dependency
All HTTP requests go through Webshare proxy (`p.webshare.io:80`) with TLS verification disabled. If proxies fail, requests fall back to direct connection.

---

## 6. Maintenance Scripts

### StatAudit — Repair zero-count anomalies
```bash
bun run scripts/repair-gym-dropouts.ts [options]
```
Detects suspicious zero-occupancy readings (where trend data says the gym should be busy) and repairs them via interpolation or trend-based estimation.

Options:
- `--apply` — actually write repairs (default dry-run)
- `--gym "Gym Name"` — filter to one gym
- `--from YYYY-MM-DD` / `--to YYYY-MM-DD` — date range (local gym time)
- `--min-score N` — anomaly threshold (default 30)
- `--confidence high|medium|all` — minimum confidence to apply (default high)
- `--report path.json` — write JSON report
- `--verbose` — detailed per-gym progress

Outputs:
- Reports written to `reports/stat-audit-TIMESTAMP.json`
- Console summary: gyms scanned, suspicious zeros found, fixes proposed/applied

### Purge non-gyms — Remove phantom and duplicate gyms
```bash
bun run scripts/purge-non-gyms.ts           # dry run (default)
bun run scripts/purge-non-gyms.ts --apply   # delete
```
Deletes `Revo_Gyms` records that are not real locations and the snapshots/trend rows that belong to them. A record survives when the public gym directory lists it, or — for a record the directory has not caught up with — when its own detail page describes a real gym at an address no open gym claims; that second case is what keeps a newly opened gym from being deleted the day after the scrape registered it. Records deleted:

- not in the directory and no detail page (unopened sites, retired clubs of relocated gyms)
- not in the directory, real page, but the same address as an open gym — an alias such as `Knox` for Knoxfield
- the poorer of two records for one location — `gymRecordScore()` prefers active, with postcode, area size and a real address

Snapshots are matched by `gym_id` **and** `gym_name`, so rows written before the gym had an ID go too. The script aborts rather than delete anything while the directory is unreachable.

Outputs:
- Console list of every record removed, with the reason and the rows it owns; records kept are listed too

### Archive Revo_Gym_Count — 90-day retention
```bash
bun run scripts/archive-gym-count.ts [--retention-days 90] [--dry-run]
```
Deletes snapshots older than the retention window (`ARCHIVE_RETENTION_DAYS`, default 90). The scheduler runs it weekly.

---

## 7. Environment Variables

| Variable | Required | Description |
|----------|----------|-------------|
| `POCKETBASE_URL` | Yes | PocketBase instance URL e.g. `https://pb.dvcklab.work` |
| `POCKETBASE_ADMIN_EMAIL` | Yes | PocketBase admin email for privileged writes |
| `POCKETBASE_ADMIN_PASSWORD` | Yes | PocketBase admin password |
| `DATABASE_URL` | No | MySQL URL for the optional trend cache mirror (e.g. `mysql://user:pass@host:3306/db`). Omit to write only to PocketBase. |
| `PROXY_USERNAME` | No | Webshare proxy username |
| `PROXY_PASSWORD` | No | Webshare proxy password |
| `DOMAIN_NAME` | No | Proxy host e.g. `p.webshare.io` |
| `PROXY_PORT` | No | Proxy port, default 80 |
| `PROXY_INSECURE_TLS` | No | Set to `1` to disable TLS cert verification for proxies |
| `SCRAPE_EMAIL` | Yes | Revo app login email used for API auth and portal handoff |
| `SCRAPE_PASSWORD` | Yes | Revo app login password |
| `SCRAPE_TOKEN` | No | Pre-issued portal ticket override for local tests/manual checks |
| `PORT` | No | Server port, default `3001` |

---

## 8. Development Commands

```bash
bun install              # Install dependencies
bun run dev              # Start dev server (port 3001, hot reload)
bun run start            # Start production server
bun test                 # Run all tests (98 tests)
bunx typescript --noEmit # Type-check (tsconfig: target esnext, skipLibCheck)
bun run audit:dropouts   # Run statAudit (dry-run by default)
bun run archive:gym-count # Archive snapshots past the retention window
bun run purge:non-gyms   # Remove phantom/duplicate gyms (dry-run by default)

# Cookie management
bun run Scraper/generate_cookies.ts  # Generate 10 fresh cookies
bun run Scraper/test_cookies.ts      # Validate all cookies via proxy
bun run Scraper/test_proxies.ts      # Check proxy health
```

### Deployment

**Docker:**
```bash
docker build -t revo-tracker-api .
docker compose up -d
```
- Uses multi-stage Dockerfile (deps stage + runtime stage)
- Runs as non-root user `appuser` (UID 1001)
- `logs/` directory created with correct ownership in image
- `Scraper/` directory included in image (required for cookie generation at runtime)
- Healthcheck: `curl http://localhost:3001/` every 30s
- Memory limit: 512MB (via compose deploy config)

**Dokploy:**
- Push to GitHub — Dokploy pulls from the configured branch
- Use Dokploy dashboard env panel for `POCKETBASE_URL`, `POCKETBASE_ADMIN_EMAIL`, `POCKETBASE_ADMIN_PASSWORD`, `DOMAIN_NAME`, `PROXY_*` vars (not `.env`)
- Dokploy injects env vars at container runtime — `env_file` directive in compose is ignored
- Set build method: Dockerfile, port: 3001, health check path: `/`

**Local cron (auto.ts):**
- Server runs on `dvcklab2` (Tailscale IP `100.78.72.83`)
- Scheduler (`callEveryFiveMinutes`) self-pings `https://revotrackerapi.dvcklab.com/gyms/stats/update`
- `src/auto.ts` is a standalone version for remote/offsite cron triggers against `https://revotracker.daffydvck.live/api/gyms/stats/update`

---

## 9. Key Constants

| Constant | Value | Location |
|----------|-------|----------|
| Revo app API | `https://api.revofitness.com.au/api` (`x-app-id: 178113`) | parser.ts |
| Scrape URL | `https://revocentral.revofitness.com.au/portal/club-counter.php?display=app&ticket=…` | parser.ts |
| Scheduler interval | 5 minutes | index.ts |
| Cookie refresh | 24 hours | parser.ts (checkAndRefreshCookies) |
| Cookie count | 10 | generate_cookies.ts |
| Cookie cycle | Sequential (first valid wins) | parser.ts (fetchPHPData) |
| Cookie network retries | 2 per cookie | parser.ts (fetchPHPDataWithCookie) |
| Proxy | `p.webshare.io:80` | proxy.ts |
| Trend lookback | 90 days | trendAgent.ts |
| Trend slot | 15 minutes → 96 slots/day | trendAgent.ts |
| Audit slot | 30 minutes | statAudit.ts |
| Stat audit min score | 30 | statAudit.ts DEFAULT_MIN_SCORE |
| Stat audit min trend avg | 20 | statAudit.ts DEFAULT_MIN_TREND_AVERAGE |
| Stat audit min trend samples | 4 | statAudit.ts DEFAULT_MIN_TREND_SAMPLE_COUNT |
| Estimated capacity divisor | 10 | parser.ts, statAudit.ts |
| API server port | 3001 | index.ts |

---

## 10. Logging

All output uses structured, phase-based logging with colored icons:

| Icon | Meaning |
|------|---------|
| `✔` | Success |
| `⚠` | Warning (e.g., cookie returned 0 gyms, missing gyms) |
| `✖` | Failure (network error, all cookies exhausted) |

**Stage prefixes:**

| Prefix | Component |
|--------|-----------|
| `[COOKIES]` | Cookie refresh/generation |
| `[FETCH]` | HTTP fetch and cookie cycling |
| `[PARSE]` | HTML parsing and data transformation |
| `[DB]` | Database write operations |
| `[Details]` | Squat rack enrichment |

**Example scrape session:**
```
[PARSE] ═══════════════════════════════════════════════════
[PARSE] PHASE 1: Fetch & Parse
[FETCH] Starting scrape session — 10 cookies available
[FETCH] ─── Cookie Attempt Log ───────────────────────────
[FETCH] [1/10] James Wilson <james.wilson@gmail.com> ... ✖ network error (1203ms)
[FETCH]        └─ connect ECONNREFUSED
[FETCH] [2/10] Emma Taylor <emma.taylor@gmail.com> ... ⚠ 0 gyms returned (4821ms)
[FETCH]        └─ cookie invalid or blocked
[FETCH] [3/10] Liam Anderson <liam.anderson@gmail.com> ... ✔ 85 gyms (3102ms)
[FETCH] ──────────────────────────────────────────────────
[FETCH] ✔ Cookie valid — 85 gyms found
[PARSE] Parsed 85 gyms in 3145ms
[PARSE] Samples: [Ballarat (0), Braybrook (1), Chadstone (0), ...]
[DB] ═══════════════════════════════════════════════════
[DB] PHASE 2: Database Write
[DB] ⚠ 3 known gyms missing from scrape:
[DB]       - The Glenelg (5045)
[DB]       - Southland (3193)
[DB]       - Bunbury (6230)
[DB] ✔ 88 rows inserted (1240ms)
[DB]       gyms=85 | missing=3 | total=85
```

**When all cookies fail:**
```
[FETCH] All 10 cookies exhausted — no valid response
[FETCH] Attempt summary:
[FETCH]    ✖ [#1] James Wilson  | 1203ms | gyms=0 | connect ECONNREFUSED
[FETCH]    ⚠ [#2] Emma Taylor   | 4821ms | gyms=0 | cookie invalid or blocked
[FETCH]    ✔ [#3] Liam Anderson | 3102ms | gyms=85 |
```
