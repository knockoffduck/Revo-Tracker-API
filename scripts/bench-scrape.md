# Scrape benchmark

Run `python3 scripts/bench-scrape.py` on Linux with Bun dependencies installed and
the native server built. The default fixture is synthetic. To replay privately
captured inputs, pass `--capture DIR` containing the HTML files `portal`,
`directory`, and `detail` (served as a 404 for unregistered clubs), and an
active PocketBase gym array in `gyms`. Keep these outside the repository.
Use `--native PATH` to compare a candidate binary.

The harness copies the Bun source to a temporary directory, redirects origins
to loopback, starts each server without scheduling or inherited credentials,
and records the batch instead of writing to PocketBase. It checks gym IDs,
names, counts, ratios and percentages (floating point rounded to eight places).
The measured endpoint is GET /gyms/stats/update. Four requests warm the
servers and directory caches. CPU time covers all server threads including
30 ms of follow-up observation for the asynchronous Bun snapshot refresh.
Wall time ends at the HTTP response. Memory is the process high-water RSS
from Linux /proc, including startup. Fixture server costs are excluded.

## Live capture replay, 23 December 2026

One live read yielded 88 clubs and 87 active gyms. The extra club's detail
page returned 404. All 87 rows matched in each run. Raw HTML was discarded.
Three fresh processes per configuration, 30 measured scrapes each. The table
reports medians of the three run statistics. The trial was compiled separately
with static regex objects in the scraper and directory helpers.

| Implementation | Median wall ms | Mean CPU ms | Peak RSS MiB |
|---|---:|---:|---:|
| Bun 1.4.4 | 21.02 | 39.33 | 104.20 |
| Blood 0.0.19 and C++ | 62.19 | 62.97 | 27.16 |
| Native regex reuse trial | 25.55 | 23.62 | 27.16 |

The first two rows are paired runs. The trial had its own Bun control
(22.88 ms wall, 41.50 ms CPU, 105.88 MiB peak). Warm Bun issued nine
upstream requests including the post-response refresh. Native issued five
and invalidated its snapshot cache for the next reader.

Single-request live timings in milliseconds using a separate Python client
were 815 for login, 83 for handoff, 1945 for the proxied counter, 347 for
the public registry, 1376 for the missing detail page and 1695 for the
directory. These are individual samples, not an end-to-end production run.

## Optimized native scraper, 23 December 2026

A fresh capture yielded 87 matching rows in every paired run. Results below
use three independent server starts per implementation and 30 measured warm
scrapes each. Each cell is the median of the three run statistics.

| Implementation | Median wall ms | p95 wall ms | Mean CPU ms | Peak RSS MiB |
|---|---:|---:|---:|---:|
| Bun | 24.70 | 53.47 | 41.46 | 102.95 |
| Native | 16.98 | 24.15 | 11.85 | 25.04 |

Paired median latencies in milliseconds (Bun / native) were 26.22 / 20.54,
22.13 / 10.19 and 24.70 / 16.98. Native issued four warm requests versus
nine for Bun, which includes its asynchronous snapshot refresh. Native
invalidates that cache and defers reloading to the next snapshot reader.
Production latency will depend on the proxy and remote services.

The native service overlaps the registry read with portal authentication,
reuses libcurl connections within each worker, normalizes text without
per-row regex compilation, batches random ID generation and reuses encoded
log entries. It remembers detail-page 404s for 24 hours in memory only
for unlisted, untracked clubs with zero attendance. A directory listing
or positive attendance bypasses this cache immediately. Transport errors
and server errors are retried on the next scrape.

## Blood executable and snapshot planner

After moving the entry point, registry planning, portal JSON parsing and
batch construction to Blood, the same harness replayed a fresh live
capture. All 87 rows matched on every run. Three runs of 30 measured warm
scrapes per implementation gave the following medians of run statistics.

| Implementation | Median wall ms | p95 wall ms | Mean CPU ms | Peak RSS MiB |
|---|---:|---:|---:|---:|
| Bun | 22.95 | 50.27 | 38.96 | 103.57 |
| Blood executable with C++ library | 10.83 | 24.69 | 10.64 | 26.46 |

Paired median wall times (Bun / Blood) were 34.11 / 10.83, 22.95 / 8.46
and 21.34 / 14.06 ms. These results include both languages and local HTTP
fixtures. They cannot isolate language performance or predict live network latency.
