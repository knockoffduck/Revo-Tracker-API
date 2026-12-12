import { test, expect } from "bun:test";
import { readCache } from "../src/utils/readCache";

test("concurrent consumers share one read and rejected requests can retry", async () => {
	let calls = 0;
	const get = readCache("test", 60000, async (id) => {
		if (++calls === 1) throw new Error("offline");
		return [id];
	});
	await expect(get("a")).rejects.toThrow("offline");
	expect(await Promise.all([get("a"), get("a"), get("b")])).toEqual([
		["a"],
		["a"],
		["b"],
	]);
	expect(calls).toBe(3);
});
