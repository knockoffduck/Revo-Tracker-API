import * as cheerio from "cheerio";
import { ClientResponseError } from "pocketbase";
import { GymInfo } from "./types";
import { file } from "bun";
import { pb, ensureAdminAuth, invalidateAdminAuth, toPbDate } from "./database";
import { readField, readString, simpleIntegerHash } from "./tools";
import { normalizeGymName, filterTrackableClubs, gymRecordScore, resolveTimezone } from "./gymFilter";
import { resolveClubGymName } from "./clubOverrides";
import { getOpenGymNames } from "./gymDirectory";
import { detailPageShowsRealGym, locationOwners, locationKey } from "./gymVerification";
import { getGymDetails, type GymDetails } from "./details";
import { axiosGetWithProxyFallback } from "./proxy";
import { PHPSerializer } from "../../Scraper/deserializer";
import { describeError, resolveAlert, sendAlert } from "./alerts";

/** Generate a PocketBase-compatible 15-char alphanumeric record ID. */
const generatePbId = (): string => {
	const chars = "abcdefghijklmnopqrstuvwxyz0123456789";
	const bytes = crypto.getRandomValues(new Uint8Array(15));
	return Array.from(bytes, (b) => chars[b % chars.length]).join("");
};

// ---- Logging helpers ----

const STAGE = {
	COOKIES: "\x1b[36m[COOKIES]\x1b[0m",
	FETCH: "\x1b[35m[FETCH]\x1b[0m",
	PARSE: "\x1b[34m[PARSE]\x1b[0m",
	DB: "\x1b[33m[DB]\x1b[0m",
	OK: "\x1b[32m✔\x1b[0m",
	WARN: "\x1b[33m⚠\x1b[0m",
	FAIL: "\x1b[31m✖\x1b[0m",
	INFO: "\x1b[90mℹ\x1b[0m",
};

type CookieAttempt = {
	index: number;
	label: string;
	duration_ms: number;
	gymsFound: number;
	proxy: string;
	status: "network_error" | "zero_gyms" | "valid";
	error?: string;
};

type ScrapeSession = {
	startedAt: string;
	cookiesAvailable: number;
	cookieAttempts: CookieAttempt[];
	workingCookieIndex?: number;
	totalGymsFound: number;
	missingGyms: number;
	totalKnownGyms: number;
	dbInserts: number;
	dbUpdates: number;
	duration_ms: number;
};

let currentSession: ScrapeSession | null = null;

/** Why the login/token path produced nothing, carried into the failure alert. */
let lastTokenPathResult = "not attempted";

const nowIso = () => new Date().toISOString();

const cookieToReadable = (cookie: string): string => {
	try {
		const serialized = cookie.includes("=") ? cookie.split("=")[1] : cookie;
		const decoded = decodeURIComponent(serialized);
		const serializer = new PHPSerializer();
		const obj = serializer.unserialize(decoded);
		return `${obj.firstName} ${obj.lastName} <${obj.email}>`;
	} catch {
		return cookie.length > 60 ? cookie.substring(0, 60) + "..." : cookie;
	}
};

/**
 * One alert for "the scrape produced no counts", carrying what each auth path
 * actually reported so the cause is visible without opening the logs.
 */
const alertScrapeFailed = (cookieCount: number) => {
	const attempts = currentSession?.cookieAttempts ?? [];
	const zeroGyms = attempts.filter((attempt) => attempt.status === "zero_gyms").length;
	const networkErrors = attempts.filter((attempt) => attempt.status === "network_error");
	const lastNetworkError = networkErrors.at(-1);

	const details = [
		`Login/token path: ${lastTokenPathResult}`,
		`Cookies: ${zeroGyms}/${cookieCount} returned 0 gyms, ${networkErrors.length} failed at the network level`,
		lastNetworkError ? `Last network error: ${lastNetworkError.error ?? "unknown"}` : null,
		`Proxy: ${process.env.DOMAIN_NAME ?? "direct"}`,
	]
		.filter((line): line is string => line !== null)
		.join("\n");

	void sendAlert({
		key: "scrape.fetch",
		severity: "error",
		title: "Scrape returned no gym counts",
		details,
		error: lastNetworkError?.error,
		hint: "bun run Scraper/test_cookies.ts, then bun run Scraper/generate_cookies.ts if the cookies are stale",
	});
};

// ---- Cookie management ----

const refreshCookies = async () => {
	console.log(`${STAGE.COOKIES} Refreshing cookies...`);
	try {
		const proc = Bun.spawn(["bun", "run", "Scraper/generate_cookies.ts"]);
		await proc.exited;
		if (proc.exitCode !== 0) {
			throw new Error(`generate_cookies.ts exited with code ${proc.exitCode}`);
		}
		console.log(`${STAGE.COOKIES} ${STAGE.OK} Refreshed successfully`);
		await resolveAlert("cookies.refresh");
	} catch (e) {
		console.error(`${STAGE.COOKIES} ${STAGE.FAIL} Refresh failed:`, e);
		await sendAlert({
			key: "cookies.refresh",
			severity: "error",
			title: "Cookie refresh failed",
			details: "Triggered because Scraper/cookies.json was missing or older than 24h; the scrape continues with the stale cookies",
			error: e,
			hint: "run bun run Scraper/generate_cookies.ts on the host and check write access to Scraper/ inside the container",
		});
	}
};

const checkAndRefreshCookies = async () => {
	const cookieFile = file("Scraper/cookies.json");
	if (await cookieFile.exists()) {
		const lastModified = cookieFile.lastModified;
		const now = Date.now();
		const oneDay = 24 * 60 * 60 * 1000;
		if (lastModified && now - lastModified > oneDay) {
			await refreshCookies();
		}
	} else {
		await refreshCookies();
	}
};

// ---- Fetch helpers ----

const SCRAPE_URL = "https://revocentral.revofitness.com.au/portal/club-counter.php";
const REVO_API = "https://api.revofitness.com.au/api";
const REVO_APP_ID = "178113";
const REVO_APP_UA = "RevoFitness/5.1";
const PORTAL_UA = "Mozilla/5.0 (iPhone; CPU iPhone OS 18_7 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko)";

type RevoSession = {
	memberId: string;
	accessToken: string;
	refreshToken: string;
};
type AuthFailure = { error: string; retryAt?: number; status?: number };
type SessionResult = { session: RevoSession } | AuthFailure;
type TicketResult = { ticket: string } | AuthFailure;

let authRetryAt = 0;
let authSession: RevoSession | null = null;

function authFailure(stage: string, response: Response): AuthFailure {
	const error = `${stage} rejected with HTTP ${response.status}`;
	if (![401, 403, 404, 429].includes(response.status) && !response.headers.has("retry-after")) {
		return { error, status: response.status };
	}
	const now = Date.now();
	const retry = response.headers.get("retry-after")?.trim() ?? "";
	const deadline = /^\d+$/.test(retry) ? now + Number(retry) * 1000 : Date.parse(retry);
	const minimum = now + 60 * 60 * 1000;
	const retryAt = Number.isFinite(new Date(deadline).getTime()) ? Math.max(minimum, deadline) : minimum;
	return { error, retryAt, status: response.status };
}

/** The new Revo app API reads email/password from JSON and rejects with a status body, not an HTTP error. */
const apiHeaders = (token?: string) => ({
	"Content-Type": "application/json",
	Accept: "application/json",
	"User-Agent": REVO_APP_UA,
	"x-app-id": REVO_APP_ID,
	...(token ? { Authorization: `Bearer ${token}` } : {}),
});

const readMemberId = (data: unknown) => {
	if (!data || typeof data !== "object") return null;
	const record = data as Record<string, unknown>;
	const value = record.memberId ?? record.memberid;
	if (typeof value === "string" && value.trim()) return value.trim();
	if (typeof value === "number" && Number.isFinite(value)) return String(value);
	return null;
};

const loginRevo = async (): Promise<SessionResult> => {
	const email = process.env.SCRAPE_EMAIL;
	const password = process.env.SCRAPE_PASSWORD;
	if (!email || !password) return { error: "SCRAPE_EMAIL/SCRAPE_PASSWORD not configured" };

	try {
		const loginRes = await fetch(`${REVO_API}/v1/auth`, {
			method: "POST",
			headers: apiHeaders(),
			body: JSON.stringify({ email, password }),
			signal: AbortSignal.timeout(15000),
		});
		if (!loginRes.ok) return authFailure("login", loginRes);

		const loginData = await loginRes.json();
		const status = readString(loginData, "status");
		const accessToken = readString(loginData, "accessToken");
		const refreshToken = readString(loginData, "refreshToken");
		const memberId = readMemberId(loginData);
		if (status !== "Success" || !accessToken || !refreshToken || !memberId) {
			const message = readString(loginData, "message");
			// Credential rejections arrive as HTTP 200 with status BLOCKED; stop
			// repeated login attempts for an hour instead of retrying every scrape.
			return {
				error: `login rejected${status ? ` (${status})` : ""}${message ? ` — ${message}` : ""}`,
				retryAt: Date.now() + 60 * 60 * 1000,
			};
		}
		return { session: { memberId, accessToken, refreshToken } };
	} catch (e) {
		return { error: describeError(e) };
	}
};

const refreshRevoSession = async (session: RevoSession): Promise<SessionResult> => {
	try {
		const tokenRes = await fetch(`${REVO_API}/v1/authRefresh`, {
			method: "POST",
			headers: apiHeaders(),
			body: JSON.stringify({
				memberid: session.memberId,
				refreshtoken: session.refreshToken,
			}),
			signal: AbortSignal.timeout(15000),
		});
		if (!tokenRes.ok) {
			return { error: `token refresh rejected with HTTP ${tokenRes.status}`, status: tokenRes.status };
		}
		const tokenData = await tokenRes.json();
		const accessToken = readString(tokenData, "accessToken") ?? readString(tokenData, "accesstoken");
		const refreshToken = readString(tokenData, "refreshToken") ?? readString(tokenData, "refreshtoken");
		if (!accessToken) return { error: "token refresh returned no access token" };
		return {
			session: {
				memberId: session.memberId,
				accessToken,
				refreshToken: refreshToken ?? session.refreshToken,
			},
		};
	} catch (e) {
		return { error: describeError(e) };
	}
};

/** Ask the Revo API for a short-lived portal ticket (the app loads the WebView with ?display=app&ticket=…). */
const requestPortalTicket = async (session: RevoSession): Promise<TicketResult> => {
	try {
		const res = await fetch(`${REVO_API}/v1/webHandoff`, {
			method: "POST",
			headers: apiHeaders(session.accessToken),
			body: JSON.stringify({ url: SCRAPE_URL, memberid: session.memberId }),
			signal: AbortSignal.timeout(15000),
		});
		if (!res.ok) return authFailure("portal handoff", res);
		const data = await res.json();
		const ticket = readString(data, "ticket");
		const status = readString(data, "status");
		if (!ticket || (status && status !== "Success")) {
			return { error: `portal handoff returned no ticket${status ? ` (${status})` : ""}` };
		}
		return { ticket };
	} catch (e) {
		return { error: describeError(e) };
	}
};

const loginAndFetchTicket = async (): Promise<TicketResult> => {
	let session = authSession;
	if (!session) {
		const login = await loginRevo();
		if ("error" in login) return login;
		session = login.session;
		authSession = session;
	}

	let result = await requestPortalTicket(session);
	if ("ticket" in result) return result;

	// An expired access token is the common case: refresh it, then retry once.
	if (result.status === 401 || result.status === 403) {
		const refreshed = await refreshRevoSession(session);
		if ("session" in refreshed) {
			authSession = refreshed.session;
			result = await requestPortalTicket(authSession);
			if ("ticket" in result) return result;
		}
		// Refresh tokens can expire too: fall back to a fresh login once.
		authSession = null;
		const fresh = await loginRevo();
		if ("error" in fresh) return fresh;
		authSession = fresh.session;
		result = await requestPortalTicket(authSession);
		if ("ticket" in result) return result;
	}
	return result;
};

const fetchClubCounterWithTicket = async (ticket: string): Promise<{ $: cheerio.CheerioAPI; duration_ms: number } | { error: string; duration_ms: number }> => {
	const url = `${SCRAPE_URL}?display=app&ticket=${encodeURIComponent(ticket)}`;
	const startTime = Date.now();

	try {
		const response = await axiosGetWithProxyFallback<string>("Parser", url, {
			headers: {
				accept: "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
				"user-agent": PORTAL_UA,
			},
			timeout: 15000,
		});
		const duration_ms = Date.now() - startTime;
		return { $: cheerio.load(response.data), duration_ms };
	} catch (e) {
		const duration_ms = Date.now() - startTime;
		return { error: describeError(e), duration_ms };
	}
};

const fetchPHPDataWithCookie = async (
	cookie: string,
	cookieIndex: number,
	retries = 2
): Promise<{ $: cheerio.CheerioAPI; duration_ms: number } | { error: string; duration_ms: number }> => {
	const url = `${SCRAPE_URL}?id=10`;
	const startTime = Date.now();

	try {
		const response = await axiosGetWithProxyFallback<string>("Parser", url, {
			headers: {
				accept: "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
				cookie: cookie,
				referer: "https://revocentral.revofitness.com.au/portal/rewards/",
				"user-agent":
					"Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/26.2 Safari/605.1.15",
			},
			timeout: 15000,
		});
		const duration_ms = Date.now() - startTime;
		return { $: cheerio.load(response.data), duration_ms };
	} catch (e) {
		const duration_ms = Date.now() - startTime;
		return { error: describeError(e), duration_ms };
	}
};

// ---- Main scrape logic ----

const fetchPHPData = async (): Promise<{
	$: cheerio.CheerioAPI;
	clubCounts: { name: string; count: number }[];
	session: ScrapeSession;
} | null> => {
	const sessionStart = Date.now();

	const useLogin = Boolean(process.env.SCRAPE_EMAIL && process.env.SCRAPE_PASSWORD);
	const useToken = process.env.SCRAPE_TOKEN;
	const authNotes: string[] = [];

	if (useLogin && Date.now() < authRetryAt) {
		console.warn(`${STAGE.FETCH} Authentication paused until ${new Date(authRetryAt).toISOString()}`);
		return null;
	}

	if (useLogin || useToken) {
		let ticket: string | null = null;

		if (useLogin) {
			console.log(`${STAGE.FETCH} Logging in with SCRAPE_EMAIL...`);
			const handoff = await loginAndFetchTicket();
			if ("ticket" in handoff) {
				ticket = handoff.ticket;
				authNotes.push("login and portal handoff ok");
				console.log(`${STAGE.FETCH} ${STAGE.OK} Portal ticket obtained`);
			} else {
				if (handoff.retryAt !== undefined) {
					authRetryAt = handoff.retryAt;
					authSession = null;
					currentSession = null;
					lastTokenPathResult = `${handoff.error}. Next attempt after ${new Date(authRetryAt).toISOString()}`;
					console.warn(`${STAGE.FETCH} ${lastTokenPathResult}`);
					await sendAlert({
						key: "scrape.fetch",
						severity: "error",
						title: "Revo authentication rejected",
						details: lastTokenPathResult,
						hint: "Verify account access in the official Revo app.",
					});
					return null;
				}
				authNotes.push(`login/handoff failed — ${handoff.error}`);
				console.log(`${STAGE.FETCH} ${STAGE.WARN} Login/handoff failed — ${handoff.error}`);
			}
		}

		if (!ticket && useToken) {
			// Local tests and manual checks can supply a pre-issued portal ticket.
			ticket = useToken;
			authNotes.push("used SCRAPE_TOKEN as portal ticket");
		}

		if (ticket) {
			const result = await fetchClubCounterWithTicket(ticket);
			if ("error" in result) {
				authNotes.push(`club-counter request failed — ${result.error}`);
			} else {
				const clubCounts = extractClubCounts(result.$);
				if (clubCounts.length > 0) {
					lastTokenPathResult = `${authNotes.join("; ")}; returned ${clubCounts.length} gyms`;
					currentSession = {
						startedAt: nowIso(),
						cookiesAvailable: 0,
						cookieAttempts: [],
						totalGymsFound: clubCounts.length,
						missingGyms: 0,
						totalKnownGyms: 0,
						dbInserts: 0,
						dbUpdates: 0,
						duration_ms: 0,
					};
					await resolveAlert("scrape.fetch");
					return { $: result.$, clubCounts, session: currentSession };
				}
				authNotes.push("club-counter returned 0 gyms — ticket rejected or portal markup changed");
			}
		}
		lastTokenPathResult = authNotes.join("; ");
		console.log(`${STAGE.FETCH} ${STAGE.WARN} Portal auth failed (${lastTokenPathResult}) — falling back to cookies`);
	} else {
		lastTokenPathResult = "not attempted (SCRAPE_EMAIL/SCRAPE_PASSWORD/SCRAPE_TOKEN unset)";
	}

	await checkAndRefreshCookies();
	const cookiesContent = await file("Scraper/cookies.json").text();
	const cookies = JSON.parse(cookiesContent);

	if (cookies.length === 0) {
		console.error(`${STAGE.FETCH} ${STAGE.FAIL} No cookies found in cookies.json`);
		await sendAlert({
			key: "scrape.fetch",
			severity: "error",
			title: "Scrape returned no gym counts",
			details: [
				`Login/token path: ${lastTokenPathResult}`,
				"Scraper/cookies.json holds 0 cookies and no working token was available",
			].join("\n"),
			hint: "bun run Scraper/generate_cookies.ts",
		});
		return null;
	}

	currentSession = {
		startedAt: nowIso(),
		cookiesAvailable: cookies.length,
		cookieAttempts: [],
		totalGymsFound: 0,
		missingGyms: 0,
		totalKnownGyms: 0,
		dbInserts: 0,
		dbUpdates: 0,
		duration_ms: 0,
	};

	console.log(`${STAGE.FETCH} Starting scrape session — ${cookies.length} cookies available`);
	console.log(`${STAGE.FETCH} ─── Cookie Attempt Log ───────────────────────────`);

	for (let i = 0; i < cookies.length; i++) {
		const cookie = cookies[i];
		const cookieLabel = cookieToReadable(cookie);
		const proxyLabel = process.env.DOMAIN_NAME ?? "direct";

		process.stdout.write(`${STAGE.FETCH} [${i + 1}/${cookies.length}] ${cookieLabel} ... `);

		const result = await fetchPHPDataWithCookie(cookie, i);
		const attempt: CookieAttempt = {
			index: i,
			label: cookieLabel,
			proxy: proxyLabel,
			duration_ms: result.duration_ms,
			gymsFound: 0,
			status: "network_error",
		};

		if ("error" in result) {
			process.stdout.write(`${STAGE.FAIL} network error (${result.duration_ms}ms)\n`);
			process.stdout.write(`       └─ ${result.error}\n`);
			attempt.error = result.error;
			if (currentSession) currentSession.cookieAttempts.push(attempt);
			continue;
		}

		const clubCounts = extractClubCounts(result.$);
		attempt.duration_ms = result.duration_ms;

		if (clubCounts.length === 0) {
			process.stdout.write(`${STAGE.WARN} 0 gyms returned (${result.duration_ms}ms)\n`);
			process.stdout.write(`       └─ cookie invalid or blocked\n`);
			attempt.status = "zero_gyms";
			attempt.gymsFound = 0;
			if (currentSession) currentSession.cookieAttempts.push(attempt);
			continue;
		}

		process.stdout.write(`${STAGE.OK} ${clubCounts.length} gyms (${result.duration_ms}ms)\n`);
		attempt.status = "valid";
		attempt.gymsFound = clubCounts.length;

		if (currentSession) {
			currentSession.cookieAttempts.push(attempt);
			currentSession.workingCookieIndex = i;
			currentSession.totalGymsFound = clubCounts.length;
		}

		console.log(`${STAGE.FETCH} ──────────────────────────────────────────────────`);
		lastTokenPathResult = "not needed — a cookie returned counts";
		await resolveAlert("scrape.fetch");
		return { $: result.$, clubCounts, session: currentSession! };
	}

	console.log(`${STAGE.FETCH} ──────────────────────────────────────────────────`);
	console.error(`${STAGE.FETCH} ${STAGE.FAIL} All ${cookies.length} cookies exhausted — no valid response`);
	await alertScrapeFailed(cookies.length);

	// Print summary of all attempts
	console.log(`${STAGE.FETCH} Attempt summary:`);
	if (currentSession) {
		for (const a of currentSession.cookieAttempts) {
			const icon = a.status === "valid" ? STAGE.OK : a.status === "zero_gyms" ? STAGE.WARN : STAGE.FAIL;
			console.log(`       ${icon} [#${a.index + 1}] ${a.label} | ${a.duration_ms}ms | gyms=${a.gymsFound} | ${a.error ?? ""}`);
		}
	}

	return null;
};

// ---- Parsing helpers ----

type PbGym = {
	id: string;
	name: string;
	state: string;
	area_size: number;
	address: string;
	postcode: number;
	active: boolean;
	timezone: string;
	longitude?: number;
	latitude?: number;
	Squat_Racks?: number;
};

const buildGymsByNormalizedName = (gyms: PbGym[]) => {
	const gymsByNormalizedName = new Map<string, PbGym>();
	for (const gym of gyms) {
		const normalizedName = normalizeGymName(gym.name);
		const existingGym = gymsByNormalizedName.get(normalizedName);
		if (!existingGym || gymRecordScore(gym) > gymRecordScore(existingGym)) {
			gymsByNormalizedName.set(normalizedName, gym);
		}
	}
	return gymsByNormalizedName;
};

const calculateGymRatios = (size: number, count: number) => {
	if (size <= 0 || count <= 0) return { memberRatio: 0, percentage: 0 };
	const memberRatio = size / count;
	const estimatedCapacity = size / 10;
	const percentage = Math.min((count / estimatedCapacity) * 100, 100);
	return { memberRatio, percentage };
};

const extractClubCounts = ($: cheerio.CheerioAPI) => {
	const scripts = $("script").map((_, el) => $(el).html() || "").get();

	for (const script of scripts) {
		const match = script.match(/var\s+clubCounterLists\s*=\s*(\{[\s\S]*?\})\s*;/);
		if (!match) continue;
		try {
			const clubCounterLists = JSON.parse(match[1]) as Record<
				string,
				{ name?: string; shortname?: string; in_club?: string | number }
			>;
			return Object.values(clubCounterLists)
				.map((club) => ({
					name: String(club.name ?? club.shortname ?? "").replace(/\s+/g, " ").trim(),
					count: Number(club.in_club),
				}))
				.filter((club) => club.name && Number.isFinite(club.count));
		} catch {
			console.warn(`${STAGE.PARSE} ${STAGE.WARN} clubCounterLists JSON parse failed, falling back to DOM`);
		}
	}

	return $("a.club-shortname")
		.map((_, el) => ({
			name: String($(el).attr("data-club-name") ?? "").replace(/\s+/g, " ").trim(),
			count: Number($(el).attr("data-member-in-club")),
		}))
		.get()
		.filter((club) => club.name && Number.isFinite(club.count));
};

// ---- Public API ----

/**
 * Detail pages for the clubs without a gym record yet.
 *
 * That page is where the app reads gym size, squat racks and address from, so a
 * club whose page describes a real gym is a gym that exists — including one
 * that opened since the last time the gym directory was fetched. Fetching the
 * details here registers such a gym complete, rather than as an empty record
 * that only the two-day enrichment would fill in. Clubs already in `Revo_Gyms`
 * are skipped: their stored metadata is the app's current truth.
 */
const fetchDetailsForUnregisteredClubs = async (
	clubs: { name: string }[],
	gymsByNormalizedName: Map<string, PbGym>,
): Promise<Map<string, GymDetails>> => {
	const unregistered = clubs.filter(
		(club) => !gymsByNormalizedName.has(normalizeGymName(club.name)),
	);
	const detailsByName = new Map<string, GymDetails>();
	if (unregistered.length === 0) return detailsByName;

	// Same concurrency as the enrichment pass — the proxy dislikes bursts.
	const chunkSize = 5;
	for (let i = 0; i < unregistered.length; i += chunkSize) {
		const chunk = unregistered.slice(i, i + chunkSize);
		const results = await Promise.all(
			chunk.map(async (club) => ({ club, details: await getGymDetails(club.name) })),
		);
		for (const { club, details } of results) {
			detailsByName.set(normalizeGymName(club.name), details);
		}
	}

	return detailsByName;
};

export const parseHTML = async (): Promise<GymInfo[]> => {
	const parseStart = Date.now();
	console.log(`\n${STAGE.PARSE} ═══════════════════════════════════════════════════`);
	console.log(`${STAGE.PARSE} PHASE 1: Fetch & Parse`);

	const result = await fetchPHPData();
	if (result == null) {
		console.error(`${STAGE.PARSE} ${STAGE.FAIL} Scrape failed — no counts available\n`);
		return [];
	}

	const { $, clubCounts } = result;
	const parseDuration = Date.now() - parseStart;

	await ensureAdminAuth();
	// One read, two uses: only active records may supply metadata for a scraped
	// club, while every record — including a deactivated one — claims its location,
	// so the alias club of a closed gym cannot be registered as a new gym.
	const allGyms = await pb.collection("Revo_Gyms").getFullList<PbGym>({
		batch: 200,
	});
	const existingGyms = allGyms.filter((gym) => gym.active);
	const gymsByNormalizedName = buildGymsByNormalizedName(existingGyms);
	const gymData: GymInfo[] = [];

	// Portal clubs whose gym is not the club of the same name (a relocated site
	// reports the new building under a suffixed club name). Translate once, then
	// everything downstream — the filter, the detail pages, the database — works
	// in gym names. See clubOverrides.ts.
	const clubs = clubCounts.map((club) => ({
		portalName: club.name,
		name: resolveClubGymName(club.name),
		count: club.count,
	}));
	const renamedClubs = clubs.filter((club) => club.portalName !== club.name);
	if (renamedClubs.length > 0) {
		console.log(
			`${STAGE.PARSE} ${STAGE.INFO} Relocated club name(s): ${renamedClubs
				.map((club) => `${club.portalName} → ${club.name}`)
				.join(", ")}`,
		);
	}
	const clubLabel = (club: { portalName: string; name: string }) =>
		club.portalName === club.name ? club.name : `${club.portalName} → ${club.name}`;

	// The portal reports clubs that are not gyms — unopened sites, retired clubs
	// of relocated gyms (see gymDirectory.ts). A club is a gym when it is already
	// tracked, when the public gym directory lists it, or when its own detail
	// page describes a real gym (see gymVerification.ts), which is how a gym that
	// has just opened gets picked up. Everything else is logged and dropped.
	const { tracked } = filterTrackableClubs(clubs, {
		knownGymNames: existingGyms.map((gym) => gym.name),
		openGymNames: await getOpenGymNames(),
	});
	const listedNames = new Set(tracked.map((club) => normalizeGymName(club.name)));
	const detailsByName = await fetchDetailsForUnregisteredClubs(clubs, gymsByNormalizedName);
	const claimedLocations = locationOwners(allGyms);

	const newGyms: string[] = [];
	const notGyms: string[] = [];
	const aliases: string[] = [];

	for (const club of clubs) {
		const scrapedName = club.name;
		const memberCount = club.count;
		const normalized = normalizeGymName(scrapedName);
		const metadata = gymsByNormalizedName.get(normalized);
		const details = metadata ? null : detailsByName.get(normalized);
		const isRealGym = details ? detailPageShowsRealGym(details) : false;

		if (!metadata && !isRealGym && !listedNames.has(normalized)) {
			// Neither tracked, listed, nor backed by a gym page: a club, not a location.
			notGyms.push(clubLabel(club));
			continue;
		}

		const location = details ? locationKey(details) : null;
		const owner = !metadata && location ? claimedLocations.get(location) : undefined;
		if (owner) {
			// The club points at a gym that is already tracked — an alias such as
			// "Knox" for "Knoxfield" shares the address.
			aliases.push(`${clubLabel(club)} → ${owner}`);
			continue;
		}

		if (metadata) {
			const size = metadata.area_size || 0;
			const count = memberCount > 0 ? memberCount : 0;
			const { memberRatio, percentage } = calculateGymRatios(size, count);
			gymData.push({
				name: metadata.name,
				address: metadata.address || "",
				postcode: metadata.postcode || 0,
				size: size,
				state: metadata.state || "",
				member_count: count,
				member_ratio: memberRatio,
				percentage: percentage,
			});
			continue;
		}

		const size = details?.areaSize ?? 0;
		const count = memberCount > 0 ? memberCount : 0;
		const { memberRatio, percentage } = calculateGymRatios(size, count);
		if (isRealGym) newGyms.push(clubLabel(club));
		gymData.push({
			name: scrapedName,
			// A listed gym without a readable page keeps the placeholder the
			// enrichment pass replaces on its next run.
			address: details?.address ?? "Pending Update",
			postcode: details?.postcode ?? 0,
			size: size,
			state: details?.state ?? "Unknown",
			member_count: count,
			member_ratio: memberRatio,
			percentage: percentage,
			...(details?.squatRacks != null ? { squat_racks: details.squatRacks } : {}),
		});
	}

	if (newGyms.length > 0) {
		console.log(
			`${STAGE.PARSE} ${STAGE.INFO} New gym(s) confirmed by their detail page: ${newGyms.join(", ")}`,
		);
	}
	if (aliases.length > 0) {
		console.log(
			`${STAGE.PARSE} ${STAGE.WARN} Skipped ${aliases.length} club(s) pointing at an existing gym: ${aliases.join(", ")}`,
		);
	}
	if (notGyms.length > 0) {
		console.log(
			`${STAGE.PARSE} ${STAGE.WARN} Skipped ${notGyms.length} club(s) that are not Revo gyms: ${notGyms.join(", ")}`,
		);
	}

	// Log sample gyms
	const sampleGyms = gymData.slice(0, 3).map((g) => `${g.name} (${g.member_count})`).join(", ");
	console.log(`${STAGE.PARSE} Parsed ${gymData.length} gyms in ${parseDuration}ms`);
	console.log(`${STAGE.PARSE} Samples: [${sampleGyms}${gymData.length > 3 ? ", ..." : ""}]`);
	console.log(`${STAGE.PARSE} ═══════════════════════════════════════════════════\n`);

	return gymData;
};

// PocketBase wraps a rejected batch operation in HTTP 400, even when the
// underlying request was unauthenticated and the JWT has not yet expired.
function snapshotFailure(error: unknown) {
	if (!(error instanceof ClientResponseError)) return { status: 0 };
	if (error.status === 400) {
		const requests = readField(readField(error.response, "data"), "requests");
		if (requests && typeof requests === "object") {
			for (const [index, item] of Object.entries(requests)) {
				const response = readField(item, "response");
				const status = readField(response, "status");
				if (typeof status === "number") {
					return { status, detail: `request ${index}: HTTP ${status} — ${readString(response, "message") ?? "failed"}` };
				}
			}
		}
	}
	return { status: error.status };
}

export const insertGymStats = async (gymData: GymInfo[]) => {
	const dbStart = Date.now();
	console.log(`${STAGE.DB} ═══════════════════════════════════════════════════`);
	console.log(`${STAGE.DB} PHASE 2: Database Write`);

	const currentTime = toPbDate(new Date());
	await ensureAdminAuth();
	let gymList = await pb.collection("Revo_Gyms").getFullList<PbGym>({
		filter: "active=true",
		batch: 200,
	});
	let gymsByNormalizedName = buildGymsByNormalizedName(gymList);

	// A club that parseHTML confirmed as a real gym from its detail page has no
	// record yet. Create it here, with the size, racks and address that page
	// carried, so a newly opened gym appears in the app without anyone editing
	// the database; the enrichment pass fills in whatever is still missing.
	const newGyms = gymData.filter((gym) => !gymsByNormalizedName.has(normalizeGymName(gym.name)));
	if (newGyms.length > 0) {
		console.log(
			`${STAGE.DB} ${STAGE.INFO} Registering ${newGyms.length} new gym(s): ${newGyms.map((gym) => gym.name).join(", ")}`,
		);
		await updateGymInfo(newGyms);
		gymList = await pb.collection("Revo_Gyms").getFullList<PbGym>({
			filter: "active=true",
			batch: 200,
		});
		gymsByNormalizedName = buildGymsByNormalizedName(gymList);
	}

	// All rows share an exact UTC timestamp, the snapshot key. One transaction
	// makes the previous snapshot visible until every row has committed.
	const payloads: Record<string, unknown>[] = [];
	for (const gym of gymData) {
		const existingGym = gymsByNormalizedName.get(normalizeGymName(gym.name));
		const canonicalName = existingGym?.name ?? gym.name;
		const canonicalPostcode = existingGym?.postcode || gym.postcode;
		const canonicalSize = existingGym?.area_size || gym.size;
		const count = gym.member_count > 0 ? gym.member_count : 0;
		const { memberRatio, percentage } = calculateGymRatios(canonicalSize, count);
		const gymId = existingGym?.id ?? simpleIntegerHash(canonicalName + canonicalPostcode.toString()).toString();
		payloads.push({
			id: generatePbId(),
			created: currentTime,
			count,
			ratio: memberRatio,
			gym_name: canonicalName,
			percentage,
			gym_id: gymId,
			...(existingGym?.id ? { gym_id_rel: existingGym.id } : {}),
		});
	}

	const scrapedGymNames = new Set(gymData.map((g) => normalizeGymName(g.name)));
	const missingGyms = gymList.filter((g) => !scrapedGymNames.has(normalizeGymName(g.name)));

	if (missingGyms.length > 0) {
		console.log(`${STAGE.DB} ${STAGE.WARN} ${missingGyms.length} known gyms missing from scrape:`);
		for (const gym of missingGyms) {
			console.log(`${STAGE.DB}       - ${gym.name} (${gym.postcode})`);
		}
		const missingPayloads = missingGyms.map((gym) => ({
			id: generatePbId(),
			created: currentTime,
			count: 0,
			ratio: 0,
			gym_name: gym.name,
			percentage: 0,
			gym_id: gym.id,
			gym_id_rel: gym.id,
		}));
		payloads.push(...missingPayloads);
	}

	const inserts = payloads.length;
	if (!inserts) throw new Error("Empty snapshot");
	for (let attempt = 0, refreshed = false; ; ) {
		try {
			const batch = pb.createBatch();
			for (const payload of payloads) batch.collection("Revo_Gym_Count").create(payload);
			await batch.send();
			break;
		} catch (error) {
			const { status, detail } = snapshotFailure(error);
			if (!refreshed && (status === 401 || status === 403)) {
				refreshed = true;
				console.warn(`[DB] Snapshot rejected (HTTP ${status}), refreshing PocketBase authentication once`);
				invalidateAdminAuth();
				await ensureAdminAuth();
				continue;
			}
			// Reuse row IDs on retry, even when a response was lost after commit.
			if ((status >= 500 || status === 429 || !status) && attempt++ < 2) {
				await Bun.sleep(100 * attempt);
				continue;
			}
			await sendAlert({
				key: "write.snapshot", severity: "error",
				title: "Snapshot transaction failed",
				details: `${currentTime} — ${inserts} gyms: ${detail ?? describeError(error)}`,
				error, hint: "Check PocketBase batch limits and write permissions. Never split a snapshot.",
			});
			throw new Error(`Revo_Gym_Count inserts failed for snapshot ${currentTime}`, { cause: error });
		}
	}
	await resolveAlert("write.snapshot");

	// Persist session log
	const logPath = process.env.SNAPSHOT_LOG_PATH ?? "logs/updated_stats.json";
	let logs: any[] = [];
	try {
		const logContent = await file(logPath).text();
		logs = JSON.parse(logContent);
	} catch {}

	const fullData = [
		...gymData,
		...missingGyms.map((g) => ({
			name: g.name,
			address: g.address || "Pending Update",
			postcode: g.postcode || 0,
			size: g.area_size || 0,
			state: g.state || "Unknown",
			member_count: 0,
			member_ratio: 0,
			percentage: 0,
		})),
	];

	const sessionEntry = {
		timestamp: currentTime,
		gymCount: gymData.length,
		missingGyms: missingGyms.length,
		totalKnownGyms: gymList.length,
		data: fullData,
	};

	logs.unshift(sessionEntry);
	await Bun.write(logPath, JSON.stringify(logs.slice(0, 5), null, 2));

	const dbDuration = Date.now() - dbStart;
	console.log(`${STAGE.DB} ${STAGE.OK} ${inserts} rows inserted (${dbDuration}ms)`);
	console.log(`${STAGE.DB}       gyms=${gymData.length} | missing=${missingGyms.length} | total=${gymList.length}`);
	console.log(`${STAGE.DB} ═══════════════════════════════════════════════════\n`);
};

export const updateGymInfo = async (gymData: GymInfo[]) => {
	const currentTime = toPbDate(new Date());
	await ensureAdminAuth();
	// Deliberately unrestricted: a gym whose club reappears after it was
	// deactivated must be updated back to active under its existing record, not
	// created a second time under a hash id.
	const gymList = await pb.collection("Revo_Gyms").getFullList<PbGym>({ batch: 200 });
	const gymsByNormalizedName = buildGymsByNormalizedName(gymList);

	let updates = 0;
	for (const gym of gymData) {
		const existingGym = gymsByNormalizedName.get(normalizeGymName(gym.name));
		const postcode = gym.postcode || existingGym?.postcode || 0;
		const gymId = existingGym?.id ?? simpleIntegerHash((existingGym?.name ?? gym.name) + postcode.toString()).toString();
		const info = {
			id: gymId,
			name: existingGym?.name ?? gym.name,
			address: gym.address !== "Pending Update" ? gym.address : (existingGym?.address ?? gym.address),
			postcode,
			state: gym.state !== "Unknown" ? gym.state : (existingGym?.state ?? gym.state),
			area_size: gym.size || existingGym?.area_size || 0,
			last_updated: currentTime,
			active: true,
			timezone: resolveTimezone(existingGym?.timezone, gym.state ?? existingGym?.state),
			longitude: existingGym?.longitude ?? 0,
			latitude: existingGym?.latitude ?? 0,
			Squat_Racks: gym.squat_racks ?? existingGym?.Squat_Racks ?? 0,
		};

		try {
			await pb.collection("Revo_Gyms").update(gymId, info);
			updates++;
		} catch (err: any) {
			if (err?.status === 404) {
				try {
					await pb.collection("Revo_Gyms").create(info);
					updates++;
				} catch (createErr) {
					console.error(`${STAGE.DB} ${STAGE.FAIL} Failed to create gym ${info.name}:`, createErr);
				}
			} else {
				console.error(`${STAGE.DB} ${STAGE.FAIL} Failed to update gym ${info.name}:`, err);
			}
		}
	}

	console.log(`${STAGE.DB} ${STAGE.OK} Gym metadata updated: ${updates} rows`);
};
