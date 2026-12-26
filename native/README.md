# Native service

The supported build target is Ubuntu 24.04 on Linux amd64 and arm64. The root Dockerfile pins Blood 0.0.19 by archive digest. The build produces three files:

- `server` is compiled by Blood from [app/main.blood](app/main.blood).
- `librevo.so` contains the Blood domain logic: route classification, counter parsing, registry planning, snapshot generation, week formatting and calculations.
- `app/libtracker_io.so` is the C++17 library that connects the Blood executable to HTTP, PostgreSQL (libpq), libcurl and the scheduler. It also owns request handlers, HTML/XML detail parsing, caches, metrics and SSE streams.

Keep these relative paths when copying a build. HTTPS uses libcurl with certificate verification. Terminate incoming TLS at the reverse proxy.

## Database

The service uses PostgreSQL only (`REVO_PG` or `DATABASE_URL`). The schema is `migration/schema.sql`:

- `tracker_gym`: gym directory metadata.
- `tracker_reading`: primary key `(gym_id, captured)`.
- `tracker_snapshot`: latest snapshot payloads; only the last day is retained.
- `tracker_trends`: seven-day 96-slot payload per gym.
- `tracker_state`: `updated_stats`, `open_gyms` directory cache and `audit_reports`.

The service keeps an in-memory snapshot/latest cache keyed by the latest captured timestamp (with a one-second version-check cache so cached reads avoid a database round trip), a 60-second replay/trends/day cache, and a 30-minute counter health cache refreshed in the background. `/gyms/counter-status` returns `null` until the first check completes and never waits on the upstream portal. Replay, all-trends and counter caches serve the previous body while one background refresh runs; snapshot/day caches are invalidated after scrapes and trend generation.

## Configuration

Required: `REVO_PG` (or `DATABASE_URL`), `SCRAPE_EMAIL` and `SCRAPE_PASSWORD` (or `SCRAPE_TOKEN`).

Optional: `ADMIN_TOKEN`, `ADMIN_ALLOW_LOOPBACK` (default `1`), `SCHEDULER_ENABLED=0`, `ARCHIVE_RETENTION_DAYS` (default 90), `HOST` (default `0.0.0.0`), `PORT` (default `3001`), `REVO_API`, `REVO_PORTAL`, `GYM_DIRECTORY`, `DOMAIN_NAME`, `PROXY_PORT`, `PROXY_USERNAME`, `PROXY_PASSWORD`, `PROXY_INSECURE_TLS`, `TELEGRAM_BOT_TOKEN`, `TELEGRAM_USER_ID`, `ALERTS_MUTE`, `CORS_ORIGINS`. Scheduled job failures send a Telegram alert with the error detail, repeat at most once per 10 minutes per job, and send a recovery notice when the job next succeeds. `ALERTS_MUTE` accepts comma-separated job names or `*` to keep logging without Telegram delivery.

Admin routes accept `Authorization: Bearer <ADMIN_TOKEN>`, `X-Admin-Token`, `?token=` or an allowed loopback request when `ADMIN_ALLOW_LOOPBACK` is not `0`.

## Endpoints

Public/web: `GET /`, `/snapshot`, `/gyms/snapshot`, `/gyms/counter-status`, `/gyms/replay`, `/gyms/stats/latest`, `/gyms/trends`, `/gyms/trends/:gymId`, `/gyms/trends/generate`, `/gyms/:id/:date`, `/gyms/update`, `/gyms/stats/update` (SSE when `Accept: text/event-stream`).

Admin: `GET /admin/health`, `/admin/performance`, `/admin/logs/scrape`, `/admin/logs/reports`, `/admin/logs/reports/:name`, `/admin/logs/stream`, `/admin/gyms/stats/latest-stream`, `/admin/gyms/update-stream`, `/admin/gyms/stats/update-stream`, `POST /admin/gyms/trends/generate-stream`, `POST /admin/gyms/trends/generate-for-gyms-stream`, `POST /admin/scripts/audit`.

## Maintenance commands

```sh
docker compose run --rm api scrape
docker compose run --rm api enrich
docker compose run --rm api generate --lookback 90
docker compose run --rm api audit --confidence high --from 2026-01-01 --to 2026-01-31
docker compose run --rm api archive --retention-days 90 --apply
docker compose run --rm api trigger
```

`audit`, `archive` and `purge` are dry runs unless given `--apply`.

## Tests and benchmark

`blood check`, `blood lint`, `blood test --release` and `cd app && blood test --engine vm` cover the Blood package. `python3 native/integration.py` runs a black-box PostgreSQL/HTTP-fixture suite against `native/server`; set `REVO_PG` to a disposable database and ensure `psql` is on `PATH`. For local builds without system packages the project can use a local prefix:

```sh
make -C native PREFIX="$HOME/.local/revo-native/usr" server
REVO_PG=postgresql://... python3 native/integration.py
```
