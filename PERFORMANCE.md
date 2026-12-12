# Operating the performance changes

Deploy the API before the web app. Verify that every snapshot writer uses the transactional collector before switching readers to exact timestamps. A scrape uses one PocketBase batch request with one operation per gym, including missing gyms. Keep the configured maximum above the active gym count. The verified limit was 100 for 86 active gyms. If PocketBase rejects the batch, the prior snapshot remains visible and the collector raises an alert. Do not split a scrape across transactions.

Use `bun scripts/ensure-trend-index.ts` to check for duplicate gym/day entries and preview the unique index. Run with `--apply` during the database rollout. Re-run the dry check to confirm. The time and history indexes on Revo_Gym_Count and name index on Revo_Gyms were already present during review.

The Compose volume at `/app/logs/rollups` holds derived data. A single API process owns each volume. The first replay refresh reads 27 hours. Each subsequent half-hour refresh replaces the latest two UTC half-hours. GET `/gyms/replay` returns 503 until a rollup is available. The frontend falls back to raw readings. The local-hour results combine repeated DST hours and leave missing hours empty.

The first trend run reads the requested window. Later runs reuse complete UTC days and refresh yesterday and the partial boundary days. After historical corrections older than yesterday, run the trend generator with `REBUILD_TRENDS=1` in its environment once, then unset it. Rollups are disposable. The raw history and existing archive policy are unchanged.

The frontend uses `TRACKER_API_URL` for replay, counter health and individual trends. Its default is the hosted API. The admin diagnostics performance card requires the frontend's ADMIN_API_TOKEN to match the API's ADMIN_TOKEN. Request metrics are per process and reset at restart. Check replay failures and misses after warmup, request times and PocketBase latency. The replay and trend caches are shared by frontend workers using the same API process.

Run `bun run test` to isolate module mocks per file. CI also runs lint and type checks. The web repository checks the production server with delayed replay data and a local PocketBase fixture.
