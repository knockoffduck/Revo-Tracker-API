# Backend benchmark — 23 December 2026

Measured on the production Oracle VPS (arm64) against the production PostgreSQL
database (87 gyms, 2.13 million readings, 2.75 MB all-gyms trends payload).
Both services ran on the same Docker network, and the same Node 24 HTTP client
inside the web container drove both. Keep-alive HTTP/1.1; each endpoint had
20 warm-up requests; concurrency and counts are shown below. CPU, latency and
memory were independent of the client for each run.

## API throughput and latency

The counts are per endpoint: `/` 24×600, `/snapshot` 16×300,
`/gyms/counter-status` 16×300, `/gyms/replay` 8×80,
`/gyms/stats/latest` 16×300, `/gyms/trends` 8×40,
`/gyms/trends/:id` 16×200, `/gyms/:id/:date` 16×200,
`/admin/health` 16×300, `/admin/performance` 16×300,
`/admin/logs/scrape` 16×200, `/admin/logs/reports` 16×200.
Mixed was 24 concurrent workers for 5 seconds over snapshot, replay, latest,
gym trends, gym day and counter endpoints.

| Endpoint | Bun rps | Blood rps | Speed-up | Bun p50 | Blood p50 |
|---|---:|---:|---:|---:|---:|
| `/` | 3254.6 | 2183.0 | 0.67× | 6.69 ms | 9.94 ms |
| `/snapshot` | 632.4 | 2430.1 | 3.84× | 24.21 ms | 5.63 ms |
| `/gyms/snapshot` | 623.8 | 2573.3 | 4.12× | 24.59 ms | 5.00 ms |
| `/gyms/counter-status` | 4991.8 | 4033.6 | 0.81× | 2.99 ms | 3.33 ms |
| `/gyms/replay` | 744.2 | 2807.2 | 3.77× | 8.90 ms | 2.16 ms |
| `/gyms/stats/latest` | 1637.5 | 4580.7 | 2.80× | 9.17 ms | 3.14 ms |
| `/gyms/trends` | 22.4 | 329.3 | 14.7× | 340.95 ms | 18.60 ms |
| `/gyms/trends/:id` | 1214.8 | 2094.0 | 1.72× | 12.62 ms | 6.71 ms |
| `/gyms/:id/:date` | 930.4 | 2044.9 | 2.20× | 16.58 ms | 6.26 ms |
| `/admin/health` | 6178.3 | 4331.2 | 0.70× | 2.39 ms | 3.40 ms |
| `/admin/performance` | 5638.0 | 4355.7 | 0.77× | 2.61 ms | 3.44 ms |
| `/admin/logs/scrape` | 655.2 | 570.2 | 0.87× | 23.19 ms | 23.24 ms |
| `/admin/logs/reports` | 2839.6 | 4108.5 | 1.45× | 5.47 ms | 3.15 ms |
| Mixed 5 s | 872.7 | 3991.6 | 4.57× | 25.23 ms | 4.89 ms |

Mixed p95 was 49.72 ms for Bun and 14.83 ms for Blood; p99 was 60.23 ms and
22.47 ms. All requests succeeded for both services. The large improvements on
snapshot, replay and trends come from caching the serialised response instead
of re-querying and JSON-encoding multi-megabyte payloads on every request.
Small fixed-response and admin endpoints are roughly comparable; C++ HTTP
framing is slightly slower than Bun on the smallest responses.

## Scrape, enrichment, trends and audit

| Workload | Bun | Blood | Notes |
|---|---:|---:|---|
| Live scrape (4 warm runs) | 6027, 4283, 2456, 3065 ms | 2168, 897, 960, 917 ms | Both wrote 87 matched rows to identical PostgreSQL fixtures. |
| Metadata enrichment (86 gyms) | Aborted by Bun's 10 s server idle timeout | 19.55 s (8 concurrent detail fetches) | All 87 gyms' metadata matched the Bun values byte-for-byte after enrichment. |
| 90-day trend generation | 3745 ms | 3918 ms | Output was deep-equal across all 87 gyms; the PostgreSQL aggregate dominates. |
| Stat audit dry-run (2.13M rows) | 191.94 s | 15.39 s | Same summary and all 61,205 proposals deep-equal (12.5× faster). |

Idle RSS after the runs was 69.94 MiB for the Bun data container and 99.05 MiB
for the Blood candidate container (which retains the response caches).

## Correctness checks

Before cutover, both services answered from the same production PostgreSQL
database. Responses were deep-equal (ignoring JSON key order and timestamp-only
fields) for `/`, `/snapshot`, `/gyms/snapshot`, `/gyms/stats/latest`,
`/gyms/replay` data, `/gyms/trends`, `/gyms/trends/:id`,
`/gyms/:id/:date`, `/admin/health`, `/admin/logs/scrape` and
`/admin/logs/reports`. Counter reachability, both SSE audit reports and the
service integration suite also passed.
