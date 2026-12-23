# Consolidated data service

Bun/Hono service for `revotracker.dvcklab.com` and `revotrackerapi.dvcklab.com`.
It replaces the former PocketBase storage, the separate sync worker and the
Blood/PocketBase API deployment.

## Responsibilities

- Scrapes Revo club counts through the Revo app API and portal handoff using
  `SCRAPE_EMAIL` and `SCRAPE_PASSWORD` (or a pre-issued `SCRAPE_TOKEN`).
- Tracks the open-gym directory and detail-page metadata (area, squat racks,
  address) and stores gyms in `tracker_gym`.
- Writes each scrape as one transactional snapshot in `tracker_snapshot` and
  `tracker_reading`, including zero-count rows for missing active gyms.
- Computes seven-day, 96-slot trends in `tracker_trends`.
- Stores announcements and rolling state (directory cache, scrape log, audit
  reports) in PostgreSQL.
- Runs the five-minute scrape scheduler, two-day metadata enrichment, hourly
  trends and weekly 90-day reading retention.

## Configuration

Required: `REVO_PG`, `SCRAPE_EMAIL`, `SCRAPE_PASSWORD` (or `SCRAPE_TOKEN`).

Optional: `ADMIN_TOKEN`, `ADMIN_ALLOW_LOOPBACK`, `SCHEDULER_ENABLED=0`,
`ARCHIVE_RETENTION_DAYS` (default 90), `BIND_HOST` (default 127.0.0.1),
`PORT` (default 4111), `DOMAIN_NAME`, `PROXY_PORT`, `PROXY_USERNAME`,
`PROXY_PASSWORD`, `PROXY_INSECURE_TLS`, `TELEGRAM_BOT_TOKEN`,
`TELEGRAM_USER_ID`, `CORS_ORIGINS`.

`migration/sync.ts` remains as a historical PocketBase backfill utility, but
the production stack no longer runs it and does not read PocketBase.

## Endpoints

Public/web: `GET /`, `/snapshot`, `/gyms/snapshot`, `/gyms/counter-status`,
`/gyms/replay`, `/gyms/stats/latest`, `/gyms/trends`, `/gyms/trends/:gymId`,
`/gyms/trends/generate`, `/gyms/:id/:date`, `/gyms/update`,
`/gyms/stats/update`.

Admin (Bearer `ADMIN_TOKEN` or loopback): `/admin/health`,
`/admin/performance`, `/admin/logs/scrape`, `/admin/logs/reports`,
`/admin/logs/reports/:name`, `/admin/logs/stream`,
`/admin/gyms/stats/update-stream`, `/admin/gyms/update-stream`,
`/admin/gyms/stats/latest-stream`,
`/admin/gyms/trends/generate-stream`,
`/admin/gyms/trends/generate-for-gyms-stream`, `/admin/scripts/audit`.

## Test

```sh
bun test migration
bunx tsc --noEmit
```
