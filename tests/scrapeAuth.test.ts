import { expect, mock, spyOn, test } from "bun:test";

const portal = mock(async () => ({
	data: '<script>var clubCounterLists = {"Test":{"name":"Test","in_club":"1"}};</script>',
}));
const alert = mock(async (_options: { details: string }) => {});
mock.module("../src/utils/proxy", () => ({
	axiosGetWithProxyFallback: portal,
}));
mock.module("../src/utils/alerts", () => ({
	sendAlert: alert,
	resolveAlert: async () => {},
	describeError: () => "failed",
}));
mock.module("../src/utils/database", () => ({
	pb: {},
	ensureAdminAuth: async () => {
		throw Error("unexpected database call");
	},
	invalidateAdminAuth() {},
	toPbDate: String,
}));

test("a denied login stops alternate attempts and respects the retry window", async () => {
	const { parseHTML } = await import("../src/utils/parser");
	process.env.SCRAPE_EMAIL = "test@example.invalid";
	process.env.SCRAPE_PASSWORD = "test-only";
	const realFetch = globalThis.fetch;
	const clock = spyOn(Date, "now").mockReturnValue(100000);
	const login = mock(async (_url: string, _init?: RequestInit) =>
		Response.json(
			{ message: "Access denied", secret: "sensitive" },
			{ status: 403, headers: { "Retry-After": "7200" } },
		),
	);
	globalThis.fetch = login as unknown as typeof fetch;
	try {
		expect(await parseHTML()).toEqual([]);
		clock.mockReturnValue(100000 + 3600000);
		expect(await parseHTML()).toEqual([]);
		expect(login).toHaveBeenCalledTimes(1);
		expect(alert.mock.calls[0][0].details).toContain("403");
		expect(JSON.stringify(alert.mock.calls)).not.toContain("sensitive");
		clock.mockReturnValue(100000 + 7200000);
		expect(await parseHTML()).toEqual([]);
		expect(login).toHaveBeenCalledTimes(2);
		expect(portal).not.toHaveBeenCalled();
		const loginHeaders = login.mock.calls[0][1]?.headers as unknown as Record<string, string>;
		expect(loginHeaders["x-app-id"]).toBe("178113");
	} finally {
		clock.mockRestore();
		globalThis.fetch = realFetch;
	}
});

test("a 200 response with status BLOCKED is treated as a credential rejection", async () => {
	const { parseHTML } = await import("../src/utils/parser");
	process.env.SCRAPE_EMAIL = "test@example.invalid";
	process.env.SCRAPE_PASSWORD = "test-only";
	const realFetch = globalThis.fetch;
	const login = mock(async () =>
		Response.json({ status: "BLOCKED", message: "Authorisation Failure", secret: "sensitive" }),
	);
	globalThis.fetch = login as unknown as typeof fetch;
	try {
		const before = alert.mock.calls.length;
		expect(await parseHTML()).toEqual([]);
		expect(login).toHaveBeenCalledTimes(1);
		expect(alert.mock.calls.length).toBeGreaterThan(before);
		expect(alert.mock.calls[before][0].details).toContain("BLOCKED");
		expect(JSON.stringify(alert.mock.calls)).not.toContain("sensitive");
		expect(portal).not.toHaveBeenCalled();
	} finally {
		globalThis.fetch = realFetch;
	}
});
