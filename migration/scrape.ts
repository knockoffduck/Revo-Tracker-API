import * as cheerio from "cheerio";
import type { SQL } from "bun";
import {
  allGyms,
  publish,
  saveGyms,
  stateGet,
  stateSet,
  type Club,
  type GymRecord,
  type Reading,
} from "./db";
import type { GymInfo } from "./lib/types";
import { readString, simpleIntegerHash } from "./lib/tools";
import {
  filterTrackableClubs,
  gymRecordScore,
  normalizeGymName,
  resolveTimezone,
} from "./lib/gymFilter";
import { resolveClubGymName } from "./lib/clubOverrides";
import { getOpenGymNames, setDirectoryStore } from "./lib/gymDirectory";
import {
  detailPageShowsRealGym,
  locationKey,
  locationOwners,
} from "./lib/gymVerification";
import { getGymDetails, enrichGymData, type GymDetails } from "./lib/details";
import { axiosGetWithProxyFallback } from "./lib/proxy";
import { describeError, resolveAlert, sendAlert } from "./lib/alerts";

const SCRAPE_URL =
  "https://revocentral.revofitness.com.au/portal/club-counter.php";
const REVO_API = "https://api.revofitness.com.au/api";
const REVO_APP_ID = "178113";
const REVO_APP_UA = "RevoFitness/5.1";
const PORTAL_UA =
  "Mozilla/5.0 (iPhone; CPU iPhone OS 18_7 like Mac OS X) AppleWebKit/605.1.15 (KHTML, like Gecko)";

type RevoSession = { memberId: string; accessToken: string; refreshToken: string };
type AuthFailure = { error: string; retryAt?: number; status?: number };
type SessionResult = { session: RevoSession } | AuthFailure;
type TicketResult = { ticket: string } | AuthFailure;

let authRetryAt = 0;
let authSession: RevoSession | null = null;

export function bindDirectoryStore(db: SQL): void {
  setDirectoryStore({
    read: () => stateGet(db, "open_gyms"),
    write: (cache) => stateSet(db, "open_gyms", cache),
  });
}

function authFailure(stage: string, response: Response): AuthFailure {
  const error = `${stage} rejected with HTTP ${response.status}`;
  if (![401, 403, 404, 429].includes(response.status) && !response.headers.has("retry-after"))
    return { error, status: response.status };
  const now = Date.now();
  const retry = response.headers.get("retry-after")?.trim() ?? "";
  const deadline = /^\d+$/.test(retry) ? now + Number(retry) * 1000 : Date.parse(retry);
  const minimum = now + 60 * 60 * 1000;
  const retryAt = Number.isFinite(new Date(deadline).getTime()) ? Math.max(minimum, deadline) : minimum;
  return { error, retryAt, status: response.status };
}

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

async function loginRevo(): Promise<SessionResult> {
  const email = process.env.SCRAPE_EMAIL;
  const password = process.env.SCRAPE_PASSWORD;
  if (!email || !password) return { error: "SCRAPE_EMAIL/SCRAPE_PASSWORD not configured" };
  try {
    const res = await fetch(`${REVO_API}/v1/auth`, {
      method: "POST",
      headers: apiHeaders(),
      body: JSON.stringify({ email, password }),
      signal: AbortSignal.timeout(15000),
    });
    if (!res.ok) return authFailure("login", res);
    const data = await res.json();
    const status = readString(data, "status");
    const accessToken = readString(data, "accessToken");
    const refreshToken = readString(data, "refreshToken");
    const memberId = readMemberId(data);
    if (status !== "Success" || !accessToken || !refreshToken || !memberId) {
      const message = readString(data, "message");
      return {
        error: `login rejected${status ? ` (${status})` : ""}${message ? ` — ${message}` : ""}`,
        retryAt: Date.now() + 60 * 60 * 1000,
      };
    }
    return { session: { memberId, accessToken, refreshToken } };
  } catch (e) {
    return { error: describeError(e) };
  }
}

async function refreshRevoSession(session: RevoSession): Promise<SessionResult> {
  try {
    const res = await fetch(`${REVO_API}/v1/authRefresh`, {
      method: "POST",
      headers: apiHeaders(),
      body: JSON.stringify({ memberid: session.memberId, refreshtoken: session.refreshToken }),
      signal: AbortSignal.timeout(15000),
    });
    if (!res.ok) return { error: `token refresh rejected with HTTP ${res.status}`, status: res.status };
    const data = await res.json();
    const accessToken = readString(data, "accessToken") ?? readString(data, "accesstoken");
    const refreshToken = readString(data, "refreshToken") ?? readString(data, "refreshtoken");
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
}

async function requestPortalTicket(session: RevoSession): Promise<TicketResult> {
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
}

async function loginAndFetchTicket(): Promise<TicketResult> {
  let session = authSession;
  if (!session) {
    const login = await loginRevo();
    if ("error" in login) return login;
    session = login.session;
    authSession = session;
  }
  let result = await requestPortalTicket(session);
  if ("ticket" in result) return result;
  if (result.status === 401 || result.status === 403) {
    const refreshed = await refreshRevoSession(session);
    if ("session" in refreshed) {
      authSession = refreshed.session;
      result = await requestPortalTicket(authSession);
      if ("ticket" in result) return result;
    }
    authSession = null;
    const fresh = await loginRevo();
    if ("error" in fresh) return fresh;
    authSession = fresh.session;
    result = await requestPortalTicket(authSession);
    if ("ticket" in result) return result;
  }
  return result;
}

async function fetchClubCounterWithTicket(ticket: string) {
  const url = `${SCRAPE_URL}?display=app&ticket=${encodeURIComponent(ticket)}`;
  const response = await axiosGetWithProxyFallback<string>("Parser", url, {
    headers: {
      accept: "text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8",
      "user-agent": PORTAL_UA,
    },
    timeout: 15000,
  });
  return cheerio.load(response.data);
}

function extractClubCounts($: cheerio.CheerioAPI) {
  for (const script of $("script").map((_, el) => $(el).html() || "").get()) {
    const match = script.match(/var\s+clubCounterLists\s*=\s*(\{[\s\S]*?\})\s*;/);
    if (!match) continue;
    try {
      const lists = JSON.parse(match[1]) as Record<
        string,
        { name?: string; shortname?: string; in_club?: string | number }
      >;
      return Object.values(lists)
        .map((club) => ({
          name: String(club.name ?? club.shortname ?? "").replace(/\s+/g, " ").trim(),
          count: Number(club.in_club),
        }))
        .filter((club) => club.name && Number.isFinite(club.count));
    } catch {
      console.warn("[PARSE] clubCounterLists JSON parse failed, falling back to DOM");
    }
  }
  return $("a.club-shortname")
    .map((_, el) => ({
      name: String($(el).attr("data-club-name") ?? "").replace(/\s+/g, " ").trim(),
      count: Number($(el).attr("data-member-in-club")),
    }))
    .get()
    .filter((club) => club.name && Number.isFinite(club.count));
}

export async function fetchClubCounts(): Promise<{ name: string; count: number }[]> {
  const token = process.env.SCRAPE_TOKEN;
  const canLogin = Boolean(process.env.SCRAPE_EMAIL && process.env.SCRAPE_PASSWORD);
  if (!token && !canLogin)
    throw Error("SCRAPE_EMAIL/SCRAPE_PASSWORD or SCRAPE_TOKEN is required");
  if (canLogin && Date.now() < authRetryAt)
    throw Error(`Revo authentication paused until ${new Date(authRetryAt).toISOString()}`);

  let ticket: string | null = token ?? null;
  if (!ticket) {
    const handoff = await loginAndFetchTicket();
    if ("ticket" in handoff) ticket = handoff.ticket;
    else {
      if (handoff.retryAt !== undefined) {
        authRetryAt = handoff.retryAt;
        authSession = null;
      }
      const message = handoff.error;
      await sendAlert({
        key: "scrape.fetch",
        severity: "error",
        title: "Revo authentication rejected",
        details: message,
        hint: "Verify SCRAPE_EMAIL and SCRAPE_PASSWORD against the official Revo app.",
      });
      throw Error(`Revo authentication failed: ${message}`);
    }
  }

  try {
    const $ = await fetchClubCounterWithTicket(ticket);
    const clubs = extractClubCounts($);
    if (!clubs.length) throw Error("Portal returned 0 gyms — ticket rejected or markup changed");
    await resolveAlert("scrape.fetch");
    return clubs;
  } catch (e) {
    await sendAlert({
      key: "scrape.fetch",
      severity: "error",
      title: "Scrape returned no gym counts",
      details: `Portal: ${SCRAPE_URL}`,
      error: e,
      hint: "Check portal availability and Revo auth credentials.",
    });
    throw e;
  }
}

const generateRecordId = (): string => {
  const chars = "abcdefghijklmnopqrstuvwxyz0123456789";
  const bytes = crypto.getRandomValues(new Uint8Array(15));
  return Array.from(bytes, (b) => chars[b % chars.length]).join("");
};

export const snapshotStamp = (date = new Date()): string =>
  date.toISOString().replace("T", " ");

export function calculateGymRatios(size: number, count: number) {
  if (size <= 0 || count <= 0) return { memberRatio: 0, percentage: 0 };
  const memberRatio = size / count;
  const estimatedCapacity = size / 10;
  const percentage = Math.min((count / estimatedCapacity) * 100, 100);
  return { memberRatio, percentage };
}

const buildGymsByNormalizedName = (gyms: GymRecord[]) => {
  const map = new Map<string, GymRecord>();
  for (const gym of gyms) {
    const key = normalizeGymName(gym.name);
    const existing = map.get(key);
    if (!existing || gymRecordScore(gym) > gymRecordScore(existing)) map.set(key, gym);
  }
  return map;
};

const toClub = (gym: GymRecord): Club => ({
  id: gym.id,
  name: gym.name,
  state: gym.state,
  address: gym.address,
  latitude: gym.latitude,
  longitude: gym.longitude,
  timezone: gym.timezone,
  area_size: gym.area_size,
  postcode: gym.postcode,
  Squat_Racks: gym.Squat_Racks,
});

async function fetchDetailsForUnregisteredClubs(
  clubs: { name: string }[],
  gymsByNormalizedName: Map<string, GymRecord>,
): Promise<Map<string, GymDetails>> {
  const unregistered = clubs.filter(
    (club) => !gymsByNormalizedName.has(normalizeGymName(club.name)),
  );
  const detailsByName = new Map<string, GymDetails>();
  if (!unregistered.length) return detailsByName;
  for (let i = 0; i < unregistered.length; i += 5) {
    const chunk = unregistered.slice(i, i + 5);
    const results = await Promise.all(
      chunk.map(async (club) => ({ club, details: await getGymDetails(club.name) })),
    );
    for (const { club, details } of results)
      detailsByName.set(normalizeGymName(club.name), details);
  }
  return detailsByName;
}

export async function parseClubs(db: SQL): Promise<GymInfo[]> {
  const clubCounts = await fetchClubCounts();
  const all = await allGyms(db);
  const existingGyms = all.filter((gym) => gym.active);
  const gymsByNormalizedName = buildGymsByNormalizedName(existingGyms);
  const gymData: GymInfo[] = [];

  const clubs = clubCounts.map((club) => ({
    portalName: club.name,
    name: resolveClubGymName(club.name),
    count: club.count,
  }));
  const { tracked } = filterTrackableClubs(clubs, {
    knownGymNames: existingGyms.map((gym) => gym.name),
    openGymNames: await getOpenGymNames(),
  });
  const listedNames = new Set(tracked.map((club) => normalizeGymName(club.name)));
  const detailsByName = await fetchDetailsForUnregisteredClubs(clubs, gymsByNormalizedName);
  const claimedLocations = locationOwners(all);
  const notGyms: string[] = [];
  const aliases: string[] = [];

  for (const club of clubs) {
    const normalized = normalizeGymName(club.name);
    const metadata = gymsByNormalizedName.get(normalized);
    const details = metadata ? null : detailsByName.get(normalized);
    const isRealGym = details ? detailPageShowsRealGym(details) : false;
    if (!metadata && !isRealGym && !listedNames.has(normalized)) {
      notGyms.push(club.portalName === club.name ? club.name : `${club.portalName} → ${club.name}`);
      continue;
    }
    const location = details ? locationKey(details) : null;
    const owner = !metadata && location ? claimedLocations.get(location) : undefined;
    if (owner) {
      aliases.push(`${club.portalName} → ${owner}`);
      continue;
    }
    if (metadata) {
      const size = metadata.area_size || 0;
      const count = club.count > 0 ? club.count : 0;
      const { memberRatio, percentage } = calculateGymRatios(size, count);
      gymData.push({
        name: metadata.name,
        address: metadata.address || "",
        postcode: metadata.postcode || 0,
        size,
        state: metadata.state || "",
        member_count: count,
        member_ratio: memberRatio,
        percentage,
      });
      continue;
    }
    const size = details?.areaSize ?? 0;
    const count = club.count > 0 ? club.count : 0;
    const { memberRatio, percentage } = calculateGymRatios(size, count);
    gymData.push({
      name: club.name,
      address: details?.address ?? "Pending Update",
      postcode: details?.postcode ?? 0,
      size,
      state: details?.state ?? "Unknown",
      member_count: count,
      member_ratio: memberRatio,
      percentage,
      ...(details?.squatRacks != null ? { squat_racks: details.squatRacks } : {}),
    });
  }

  if (aliases.length)
    console.warn(`[PARSE] Skipped ${aliases.length} club(s) pointing at an existing gym: ${aliases.join(", ")}`);
  if (notGyms.length)
    console.warn(`[PARSE] Skipped ${notGyms.length} club(s) that are not Revo gyms: ${notGyms.join(", ")}`);
  console.log(`[PARSE] Parsed ${gymData.length} gyms`);
  return gymData;
}

export async function updateGymInfo(db: SQL, gymData: GymInfo[]): Promise<number> {
  const all = await allGyms(db);
  const gymsByNormalizedName = buildGymsByNormalizedName(all);
  const updates: Club[] = [];
  for (const gym of gymData) {
    const existingGym = gymsByNormalizedName.get(normalizeGymName(gym.name));
    const postcode = gym.postcode || existingGym?.postcode || 0;
    const gymId =
      existingGym?.id ??
      simpleIntegerHash((existingGym?.name ?? gym.name) + postcode.toString()).toString();
    const club = {
      id: gymId,
      name: existingGym?.name ?? gym.name,
      address:
        gym.address !== "Pending Update"
          ? gym.address
          : (existingGym?.address ?? gym.address),
      postcode,
      state:
        gym.state !== "Unknown" ? gym.state : (existingGym?.state ?? gym.state),
      area_size: gym.size || existingGym?.area_size || 0,
      active: true,
      timezone: resolveTimezone(existingGym?.timezone, gym.state ?? existingGym?.state),
      longitude: existingGym?.longitude ?? 0,
      latitude: existingGym?.latitude ?? 0,
      Squat_Racks: gym.squat_racks ?? existingGym?.Squat_Racks ?? 0,
    };
    updates.push(club as Club);
  }
  if (updates.length) await saveGyms(db, updates);
  return updates.length;
}

export async function insertGymStats(db: SQL, gymData: GymInfo[]): Promise<void> {
  if (!gymData.length) throw Error("Empty scrape");
  const currentTime = snapshotStamp();
  let activeGyms = (await allGyms(db)).filter((gym) => gym.active);
  let byName = buildGymsByNormalizedName(activeGyms);

  const newGyms = gymData.filter((gym) => !byName.has(normalizeGymName(gym.name)));
  if (newGyms.length) {
    console.log(`[DB] Registering ${newGyms.length} new gym(s): ${newGyms.map((g) => g.name).join(", ")}`);
    await updateGymInfo(db, newGyms);
    activeGyms = (await allGyms(db)).filter((gym) => gym.active);
    byName = buildGymsByNormalizedName(activeGyms);
  }

  const records: Reading[] = [];
  const scrapedNames = new Set<string>();
  for (const gym of gymData) {
    const key = normalizeGymName(gym.name);
    scrapedNames.add(key);
    const existing = byName.get(key);
    const canonicalName = existing?.name ?? gym.name;
    const canonicalPostcode = existing?.postcode || gym.postcode;
    const canonicalSize = existing?.area_size || gym.size;
    const count = gym.member_count > 0 ? gym.member_count : 0;
    const { memberRatio, percentage } = calculateGymRatios(canonicalSize, count);
    const gymId = existing?.id ?? simpleIntegerHash(canonicalName + canonicalPostcode.toString()).toString();
    records.push({
      id: generateRecordId(),
      gym_id: gymId,
      gym_name: canonicalName,
      created: currentTime,
      count,
      ratio: memberRatio,
      percentage,
    });
  }

  const missing = activeGyms.filter((gym) => !scrapedNames.has(normalizeGymName(gym.name)));
  for (const gym of missing) {
    records.push({
      id: generateRecordId(),
      gym_id: gym.id,
      gym_name: gym.name,
      created: currentTime,
      count: 0,
      ratio: 0,
      percentage: 0,
    });
  }

  const gyms = activeGyms.map(toClub);
  await publish(db, { timestamp: currentTime, gyms, records });

  const currentLog = (await stateGet<unknown[]>(db, "updated_stats")) ?? [];
  const fullData = [
    ...gymData,
    ...missing.map((gym) => ({
      name: gym.name,
      address: gym.address || "Pending Update",
      postcode: gym.postcode || 0,
      size: gym.area_size || 0,
      state: gym.state || "Unknown",
      member_count: 0,
      member_ratio: 0,
      percentage: 0,
    })),
  ];
  const entry = {
    timestamp: currentTime,
    gymCount: gymData.length,
    missingGyms: missing.length,
    totalKnownGyms: activeGyms.length,
    data: fullData,
  };
  await stateSet(db, "updated_stats", [entry, ...currentLog].slice(0, 5));
  console.log(`[DB] Snapshot committed ${currentTime}: ${records.length} rows (${gymData.length} scraped, ${missing.length} missing)`);
}

export async function scrape(db: SQL): Promise<{ timestamp: string; records: number }> {
  const gymData = await parseClubs(db);
  if (!gymData.length) throw Error("Scrape returned 0 gyms — no snapshot written");
  await insertGymStats(db, gymData);
  const [latest] =
    await db`SELECT captured, jsonb_array_length(payload->'records')::int AS records FROM tracker_snapshot ORDER BY captured DESC LIMIT 1`;
  return {
    timestamp: latest.captured instanceof Date ? latest.captured.toISOString() : String(latest.captured),
    records: latest.records,
  };
}

export async function enrich(db: SQL): Promise<number> {
  const active = (await allGyms(db)).filter((gym) => gym.active);
  if (!active.length) return 0;
  const gyms: GymInfo[] = active.map((gym) => ({
    name: gym.name,
    size: gym.area_size,
    member_count: 0,
    member_ratio: 0,
    percentage: 0,
    address: gym.address,
    postcode: gym.postcode,
    state: gym.state,
    squat_racks: gym.Squat_Racks,
  }));
  const enriched = await enrichGymData(gyms);
  return updateGymInfo(db, enriched);
}
