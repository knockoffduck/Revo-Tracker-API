# Native service

The supported build target is Ubuntu 24.04 on Linux amd64 and arm64. The root Dockerfile
pins Blood 0.0.19 by archive digest. The build produces three files.

- `server` is compiled by Blood from [app/main.blood](app/main.blood).
- `librevo.so` contains the Blood domain logic, including [scrape.blood](scrape.blood).
- `app/libtracker_io.so` is the C++17 library that connects the Blood executable
  to HTTP, storage and external services. It also contains the request handlers,
  scheduling threads, detail-page and DOM fallback parsers, and write retries.

Keep these relative paths when copying a build. HTTPS uses libcurl with
certificate verification. Terminate incoming TLS at the reverse proxy.

For local development install the build dependencies listed in the Dockerfile,
put Blood and Clang 18 on PATH, then run `make -C native test`. Run
`./native/server` with variables exported. The binary reads the environment
directly. The Docker equivalent uses `docker run --env-file .env`.
Running `blood build` inside `native/` alone builds the optional JSON trend
benchmark worker. The Makefile builds the service, tests the core in release
mode, runs the configuration tests in the Blood VM and exercises the linked
executable against local HTTP fixtures.

## Configuration

- Set `POCKETBASE_URL`, `POCKETBASE_ADMIN_EMAIL`, `POCKETBASE_ADMIN_PASSWORD`,
  `SCRAPE_EMAIL` and `SCRAPE_PASSWORD`. PocketBase must allow a single batch
  large enough to insert all gyms atomically. `SCRAPE_TOKEN` overrides login.
- The Docker image expects Traefik to overwrite `X-Real-IP` for per-client rate limits.
  Use `TRUST_PROXY=0` when directly exposed, as local Compose does.
- Set `ADMIN_TOKEN` for remote admin requests, and use a bearer header.
  Set `ADMIN_ALLOW_LOOPBACK=0` behind a local reverse proxy. All admin routes
  require authorization. Configure browser origins in `CORS_ORIGINS`.
- `HOST` defaults to 0.0.0.0 and `PORT` to 3001. Restrict public access to
  update and generation routes at the reverse proxy. They trigger writes.
- `SCHEDULER_ENABLED=0` disables scheduled work. The scheduler runs the scrape
  every five minutes, enrichment every two days, and retention weekly
  (`ARCHIVE_RETENTION_DAYS`, default 90). Do not run concurrent schedulers.
- Optional `TREND_MYSQL_URL` enables a MySQL trend mirror. Provision the table
  with a unique key on gym_id and day_of_week. Use a trusted network.
- Proxy settings use `DOMAIN_NAME`, `PROXY_PORT`, `PROXY_USERNAME` and
  `PROXY_PASSWORD`. Portal and gym-page requests retry directly on failure.
- `TELEGRAM_BOT_TOKEN` and `TELEGRAM_USER_ID` enable job failure alerts.
- Mount writable logs and reports directories as UID 1001 for persistence.
  `REBUILD_TRENDS=1` ignores local daily totals after historical repairs.

## Maintenance

Pass a command after the image name. Archive, audit, purge and ensure-index
are dry runs unless given `--apply`. Scheduled retention applies deletions.

```sh
docker compose run --rm api audit --gym Perth --confidence high --from 2026-01-01 --to 2026-01-31
docker compose run --rm api archive --retention-days 90
docker compose run --rm api purge
docker compose run --rm api ensure-index
docker compose run --rm api generate --lookback 90
```

The commands `scrape`, `enrich` and `generate` write immediately. The
`trigger` command calls `SCHEDULER_URL`. Run jobs from a single instance.
The native daily cache is separate from the TypeScript cache.

## Compatibility

The native service uses Revo app authentication and portal tickets. It omits
the obsolete synthetic cookie workflow and its two admin endpoints. The
one-time commands `split-cockburn` and `reattribute-cockburn-history` default
to dry runs and accept `--apply`. Admin SSE jobs
send start, result or error, and completion events. Progress granularity,
alert grouping, scrape logs and audit report fields differ from the Bun
implementation. Purge skips ambiguous detail pages. Validate proposed changes
against a staging database before applying them.

The legacy `bun run bench:trends` measures the JSON worker and Bun time-zone
conversion. Its results do not measure this server's native ICU path.
