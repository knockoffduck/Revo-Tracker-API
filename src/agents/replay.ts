import { pb, ensureAdminAuth } from "../utils/database";
import { observe } from "../utils/metrics";
import { rename, mkdir } from "node:fs/promises";

type Reading = {
	gym_id: string;
	created: string;
	count: number;
	percentage: number | null;
};
type Bucket = { count: number; n: number; percentage: number; p: number };
type Hours = Record<string, Record<string, Bucket>>;
const interval = 1800000;
const path = "logs/rollups/replay.json";
type Window = { until: number; segments: Record<string, Hours> };
let current: Window | undefined;

export function aggregate(rows: Reading[], zones: Map<string, string>) {
	const hours: Hours = Object.create(null);
	const clocks = new Map<string, Intl.DateTimeFormat>();
	for (const row of rows) {
		const zone = zones.get(row.gym_id);
		if (!zone || row.count == null) continue;
		let clock = clocks.get(zone);
		if (!clock) {
			clock = new Intl.DateTimeFormat("sv-SE", {
				timeZone: zone,
				year: "numeric",
				month: "2-digit",
				day: "2-digit",
				hour: "2-digit",
				hourCycle: "h23",
			});
			clocks.set(zone, clock);
		}
		const parts = Object.fromEntries(
			clock
				.formatToParts(new Date(row.created.replace(" ", "T")))
				.map((p) => [p.type, p.value]),
		);
		const key = `${parts.year}-${parts.month}-${parts.day}T${parts.hour}`;
		hours[row.gym_id] ??= {};
		const gym = hours[row.gym_id];
		gym[key] ??= { count: 0, n: 0, percentage: 0, p: 0 };
		const bucket = gym[key];
		bucket.count += row.count;
		bucket.n++;
		if (row.percentage != null) {
			bucket.percentage += row.percentage;
			bucket.p++;
		}
	}
	return hours;
}

export function combine(segments: Hours[]) {
	const result: Hours = Object.create(null);
	for (const segment of segments) {
		for (const [id, hours] of Object.entries(segment)) {
			result[id] ??= {};
			const gym = result[id];
			for (const [key, b] of Object.entries(hours)) {
				gym[key] ??= { count: 0, n: 0, percentage: 0, p: 0 };
				const total = gym[key];
				total.count += b.count;
				total.n += b.n;
				total.percentage += b.percentage;
				total.p += b.p;
			}
		}
	}
	const data: Record<string, Record<string, [number, number | null]>> = {};
	for (const [id, hours] of Object.entries(result)) {
		data[id] = {};
		for (const [key, b] of Object.entries(hours))
			data[id][key] = [
				Math.round(b.count / b.n),
				b.p ? b.percentage / b.p : null,
			];
	}
	return data;
}

let published: { until: number; data: ReturnType<typeof combine> } | null =
	null;
export function replay() {
	return published;
}

function publish(window: Window) {
	published = {
		until: window.until,
		data: combine(Object.values(window.segments)),
	};
	current = window;
}

let busy = false;
export async function refreshReplay(now = Date.now()) {
	// Australian zones include half-hour offsets. Replace whole UTC
	// segments so a refresh cannot truncate an hour or double count samples.
	const until = Math.floor((now - 120000) / interval) * interval;
	if (busy || (current && current.until >= until)) return;
	busy = true;
	const started = performance.now();
	try {
		await mkdir("logs/rollups", { recursive: true });
		if (!current) {
			const saved = await Bun.file(path)
				.json()
				.catch(() => null);
			if (saved?.segments && saved.until <= until) publish(saved);
		}
		if (current && current.until >= until) return;
		await ensureAdminAuth();
		const from = Math.max(
			until - 27 * 3600000,
			(current?.until ?? 0) - interval,
		);
		const stamp = (ms: number) => new Date(ms).toISOString().replace("T", " ");
		const [gyms, rows] = await Promise.all([
			pb
				.collection("Revo_Gyms")
				.getFullList({ filter: "active=true", fields: "id,timezone" }),
			pb.collection("Revo_Gym_Count").getFullList<Reading>({
				filter: `created>='${stamp(from)}' && created<'${stamp(until)}'`,
				fields: "gym_id,created,count,percentage",
				batch: 1000,
			}),
		]);
		const zones = new Map(
			gyms.map((g) => [g.id, g.timezone || "Australia/Perth"]),
		);
		const segments: Window["segments"] = {};
		for (const [time, segment] of Object.entries(current?.segments ?? {}))
			if (+time >= until - 27 * 3600000 && +time < from)
				segments[time] = segment;
		const groups = new Map<number, Reading[]>();
		for (const row of rows) {
			const time =
				Math.floor(Date.parse(row.created.replace(" ", "T")) / interval) *
				interval;
			const group = groups.get(time) ?? [];
			group.push(row);
			groups.set(time, group);
		}
		for (const [time, group] of groups)
			segments[time] = aggregate(group, zones);
		const next = { until, segments };
		await Bun.write(`${path}.tmp`, JSON.stringify(next));
		await rename(`${path}.tmp`, path);
		publish(next);
		observe("replay.refresh", performance.now() - started);
	} catch (error) {
		observe("replay.failure");
		console.error("Replay refresh failed", error);
	} finally {
		busy = false;
	}
}
