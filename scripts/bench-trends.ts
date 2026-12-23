import {
	calculateBloodTrends,
	calculateBunTrends,
} from "../src/agents/trendCalculation";
import { deepStrictEqual } from "node:assert";
const records = Array.from({ length: 90 * 288 }, (_, i) => ({
	created: new Date(Date.UTC(2025, 8, 1) + i * 300000).toISOString(),
	count: i % 151,
}));
const groups = Array.from({ length: 90 }, (_, day) =>
	records.slice(day * 288, (day + 1) * 288),
);
for (const zone of [
	"Australia/Sydney",
	"Australia/Adelaide",
	"Australia/Perth",
]) {
	deepStrictEqual(
		calculateBloodTrends(groups, zone),
		groups.map((rows) => calculateBunTrends(rows, zone)),
	);
}
for (const engine of ["bun", "blood"]) {
	const times = [];
	for (let i = 0; i < 13; i++) {
		const start = performance.now();
		if (engine === "blood") calculateBloodTrends(groups, "Australia/Sydney");
		else groups.map((rows) => calculateBunTrends(rows, "Australia/Sydney"));
		if (i >= 2) times.push(performance.now() - start);
	}
	console.log(engine, "median ms", times.sort((a, b) => a - b)[5]);
}
