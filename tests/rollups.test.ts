import { expect, test, mock } from "bun:test";
import { mkdtemp, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { rollingTrends } from "../src/agents/rolling";
mock.module("../src/utils/database", () => ({
	pb: {},
	ensureAdminAuth: async () => {},
	toSqlDate: () => "",
}));
mock.module("../src/db/database", () => ({
	sqlDb: null,
	isSqlMirrorEnabled: () => false,
	noteSqlMirrorError: () => {},
}));
const { aggregate, combine } = await import("../src/agents/replay");
const { calculateTrends } = await import("../src/agents/trendAgent");

const row = (
	created: string,
	count: number,
	percentage: number | null = null,
) => ({ gym_id: "gym", created, count, percentage });
test("repeated Sydney hour uses weighted samples, unknown percentages stay unknown", () => {
	const zones = new Map([["gym", "Australia/Sydney"]]);
	const result = combine([
		aggregate(
			[row("2026-04-04T15:05:00Z", 0), row("2026-04-04T15:10:00Z", 12, 10)],
			zones,
		),
		aggregate(
			[row("2026-04-04T16:05:00Z", 18, 20), row("2026-04-04T17:05:00Z", 40)],
			zones,
		),
	]);
	expect(result.gym["2026-04-05T02"]).toEqual([10, 15]);
	expect(result.gym["2026-04-05T03"]).toEqual([40, null]);
});
test("spring DST gap and Adelaide half-hour boundary", () => {
	const zones = new Map([["gym", "Australia/Adelaide"]]);
	const result = combine([
		aggregate(
			[row("2026-10-03T16:25:00Z", 5), row("2026-10-03T16:30:00Z", 7)],
			zones,
		),
	]);
	expect(Object.keys(result.gym)).toEqual(["2026-10-04T01", "2026-10-04T03"]);
});
test("warm rolling window matches full calculation and reads under four days of samples", async () => {
	const dir = await mkdtemp(`${tmpdir()}/revo-`);
	const day = 86400000;
	const start = Date.parse("2026-02-01T05:18:00Z");
	const samples = Array.from({ length: 92 * 288 }, (_, i) =>
		row(new Date(start + i * 300000).toISOString(), i % 42),
	);
	let readCount = 0;
	const read = async (a: number, b: number) => {
		const result = samples.filter(
			(r) => Date.parse(r.created) >= a && Date.parse(r.created) < b,
		);
		readCount += result.length;
		return result;
	};
	const calculate = (rows: { created: string; count: number }[]) =>
		calculateTrends(rows, "Australia/Adelaide");
	try {
		await rollingTrends("test", start, start + 90 * day, read, calculate, dir);
		readCount = 0;
		const warm = await rollingTrends(
			"test",
			start + day,
			start + 91 * day,
			read,
			calculate,
			dir,
		);
		expect(readCount).toBeLessThan(4 * 288);
		expect(warm.rows).toBe(90 * 288);
		expect(warm.trends).toEqual(calculate(samples.slice(288, 91 * 288)));
	} finally {
		await rm(dir, { recursive: true });
	}
});
