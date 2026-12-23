# Revo Tracker API

The backend is a Blood executable compiled from [`native/app/main.blood`](native/app/main.blood) with a C++ adapter. It serves the Revo Tracker frontend and admin API on port 3001, stores gyms, snapshots, readings, trends, scrape state and announcements in PostgreSQL, and runs the scrape, enrichment, trend, counter and retention schedules.

The C++ library ([`native/server.cpp`](native/server.cpp) and headers) owns the HTTP listener, libpq connections, libcurl requests, HTML parsing, caches and scheduler threads. Blood owns CLI configuration, request classification, portal counter parsing, registry planning, snapshot record generation, trend-week formatting and domain calculations.

The default Docker image requires neither Bun nor Node.js. The legacy Bun/TypeScript PostgreSQL implementation is retained in `migration/` for rollback via `docker build -f Dockerfile.bun .`.

## Run

Set PostgreSQL and scraper credentials in a local `.env` (see `.env.example`), then:

```sh
docker compose up --build -d
curl -fsS http://localhost:3001/
```

The service reads `REVO_PG` (or `DATABASE_URL`), `SCRAPE_EMAIL`, `SCRAPE_PASSWORD` (or `SCRAPE_TOKEN`), `ADMIN_TOKEN`, `SCHEDULER_ENABLED`, `ARCHIVE_RETENTION_DAYS`, `DOMAIN_NAME`, `PROXY_PORT`, `PROXY_USERNAME`, `PROXY_PASSWORD`, `PROXY_INSECURE_TLS`, `TELEGRAM_BOT_TOKEN`, `TELEGRAM_USER_ID`, `ALERTS_MUTE` and `CORS_ORIGINS`. Scheduled job alerts are sent to Telegram on failure, suppressed for 10 minutes per job, and followed by a recovery notice when the job succeeds again. Set `ALERTS_MUTE` to comma-separated job names (`Scrape`, `Replay`, `Trends`, etc.) or `*` to silence Telegram delivery without stopping the logs.

The schema lives in `migration/schema.sql` and is applied by the frontend Compose stack and by `migration/server.ts`; apply it before starting against an empty database.

## Local build and tests

```sh
make -C native server
REVO_PG=postgresql://... python3 native/integration.py
node scripts/bench-api.mjs http://127.0.0.1:3001 /tmp/bench.json
```

See [native/README.md](native/README.md) for the native build prerequisites, endpoint list and maintenance commands, and [BENCHMARK.md](BENCHMARK.md) for the Bun-to-Blood comparison.
