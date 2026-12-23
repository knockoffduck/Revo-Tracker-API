import { mkdir, rename } from "node:fs/promises";

type Reading = { created: string; count: number };
type Slot = { sum: number; count: number };
type Trends = Map<number, Map<string, Slot>>;
type Day = { rows: number; slots: [number, string, number, number][] };
const DAY = 86400000;

// Cache only complete UTC days. Both boundary days remain exact even for
// fractional-hour timezones, DST transitions and non-midnight runs.
export async function rollingTrends(
	key: string,
	start: number,
	end: number,
	read: (from: number, until: number) => Promise<Reading[]>,
	calculate: (rows: Reading[]) => Trends,
	dir = "logs/rollups",
	batch?: (groups: Reading[][]) => Trends[],
) {
	const path = `${dir}/${encodeURIComponent(key)}.json`;
	const saved: Record<string, Day> =
		process.env.REBUILD_TRENDS === "1"
			? {}
			: await Bun.file(path)
					.json()
					.catch(() => ({}));
	const keep: Record<string, Day> = {};
	const trends: Trends = new Map();
	let rows = 0;
	function merge(day: Day) {
		rows += day.rows;
		for (const [weekday, slot, sum, count] of day.slots) {
			const slots = trends.get(weekday) ?? new Map<string, Slot>();
			trends.set(weekday, slots);
			const old = slots.get(slot);
			slots.set(slot, {
				sum: sum + (old?.sum ?? 0),
				count: count + (old?.count ?? 0),
			});
		}
	}
	const floor = (t: number) => Math.floor(t / DAY) * DAY;
	// Always refresh yesterday to incorporate delayed writes and corrections.
	const reusable = (t: number) =>
		t >= start && t < floor(end) - DAY && saved[t];
	for (let t = floor(start); t < end; ) {
		if (reusable(t)) {
			keep[t] = saved[t];
			merge(saved[t]);
			t += DAY;
			continue;
		}
		const first = t;
		do {
			t += DAY;
		} while (t < end && !reusable(t));
		const groups = new Map<number, Reading[]>();
		for (const row of await read(Math.max(start, first), Math.min(t, end))) {
			const date = floor(Date.parse(row.created.replace(" ", "T")));
			const group = groups.get(date) ?? [];
			group.push(row);
			groups.set(date, group);
		}
		const days = Array.from({ length: (t - first) / DAY }, (_, i) => groups.get(first + i * DAY) ?? []);
		const results = batch ? batch(days) : days.map(calculate);
		for (let date = first; date < t; date += DAY) {
			const group = groups.get(date) ?? [];
			const day: Day = { rows: group.length, slots: [] };
			for (const [weekday, slots] of results[(date - first) / DAY])
				for (const [slot, value] of slots)
					day.slots.push([weekday, slot, value.sum, value.count]);
			if (date >= start && date + DAY <= end) keep[date] = day;
			merge(day);
		}
	}
	await mkdir(dir, { recursive: true });
	await Bun.write(`${path}.tmp`, JSON.stringify(keep));
	await rename(`${path}.tmp`, path);
	return { rows, trends };
}
