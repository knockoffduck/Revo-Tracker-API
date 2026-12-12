/**
 * Trend Agent - Calculates and caches gym attendance trends
 *
 * This agent runs nightly to pre-calculate "Popular Times" data by:
 * 1. Fetching list of all gyms
 * 2. For each gym:
 *    a. Fetch historical data (last 90 days)
 *    b. Calculate trends (using gym's local timezone)
 *    c. Upsert results into gym_trend_cache
 *
 * Optimization: Batch processing per gym to reduce memory usage and query load.
 */

import { rollingTrends } from "./rolling";
import { pb, ensureAdminAuth, toSqlDate } from "../utils/database";
import { isSqlMirrorEnabled, noteSqlMirrorError, sqlDb } from "../db/database";
import { gymTrendCache } from "../db/schema";
import { resolveAlert, sendAlert } from "../utils/alerts";

/** Outcome of a trend run, as returned by runTrendAgent / generateTrendsForGyms. */
export interface TrendRunResult {
	success: boolean;
	gymsProcessed: number;
	errors: string[];
}

/**
 * Report one trend run. Gyms with no history in the lookback window are not
 * failures — only real processing errors alert, so the alert stays trustworthy.
 */
const reportTrendRun = async (label: string, result: TrendRunResult, cause?: unknown): Promise<void> => {
	const noHistory = result.errors.filter((error) => error.startsWith("No data for "));
	const failures = result.errors.filter((error) => !error.startsWith("No data for "));

	if (failures.length === 0) {
		await resolveAlert("trends.run");
		return;
	}

	await sendAlert({
		key: "trends.run",
		severity: "error",
		title: `Trend generation failed — ${failures.length} of ${result.gymsProcessed} gyms`,
		details: [
			`Run: ${label}`,
			...failures.slice(0, 5).map((error) => `• ${error}`),
			failures.length > 5 ? `… +${failures.length - 5} more` : null,
			noHistory.length > 0 ? `${noHistory.length} gym(s) had no history in the lookback window` : null,
		]
			.filter((line): line is string => line !== null)
			.join("\n"),
		error: cause,
		hint: "affected gyms keep serving their previous popular-times cache",
	});
};

// Type definitions
export interface TimeSlotAverage {
	time: string; // Format: "HH:MM"
	average: number;
	sampleCount: number;
}

export interface DayTrendData {
	dayOfWeek: number; // 0-6 (Sunday-Saturday)
	slots: TimeSlotAverage[];
}

export interface GymTrendResult {
	gymId: string;
	gymName: string;
	trends: DayTrendData[];
}

// Configuration
const DEFAULT_LOOKBACK_DAYS = 90;
const SLOT_DURATION_MINUTES = 15;

/**
 * Generates all 15-minute time slot keys for a day.
 * The result is cached since it never changes.
 */
let _timeSlots: string[] | null = null;
export const generateTimeSlots = (): string[] => {
	if (_timeSlots) return _timeSlots;
	const slots: string[] = [];
	for (let hour = 0; hour < 24; hour++) {
		for (let minute = 0; minute < 60; minute += SLOT_DURATION_MINUTES) {
			const timeStr = `${hour.toString().padStart(2, "0")}:${minute.toString().padStart(2, "0")}`;
			slots.push(timeStr);
		}
	}
	_timeSlots = slots;
	return slots;
};

/**
 * Helper to get local time parts from a date string and timezone.
 * Formatters are cached per timezone to avoid re-creating them for every record.
 */
const formatterCache = new Map<string, Intl.DateTimeFormat>();

const WEEKDAY_MAP: Record<string, number> = {
	Sun: 0, Mon: 1, Tue: 2, Wed: 3, Thu: 4, Fri: 5, Sat: 6,
};

const getFormatter = (timeZone: string): Intl.DateTimeFormat => {
	let fmt = formatterCache.get(timeZone);
	if (!fmt) {
		fmt = new Intl.DateTimeFormat("en-US", {
			timeZone,
			weekday: "short",
			hour: "numeric",
			minute: "numeric",
			hourCycle: "h23",
		});
		formatterCache.set(timeZone, fmt);
	}
	return fmt;
};

export const getLocalTimeParts = (dateStr: string, timeZone: string) => {
	const utcDate = new Date(dateStr.endsWith("Z") ? dateStr : dateStr + "Z");

	const formatter = getFormatter(timeZone);

	const parts = formatter.formatToParts(utcDate);
	const partMap = new Map(parts.map((p) => [p.type, p.value]));

	const dayStr = partMap.get("weekday")!;
	const hourStr = partMap.get("hour")!;
	const minuteStr = partMap.get("minute")!;

	const minuteNum = parseInt(minuteStr, 10);
	const roundedMinute = Math.floor(minuteNum / SLOT_DURATION_MINUTES) * SLOT_DURATION_MINUTES;

	return {
		dayOfWeek: WEEKDAY_MAP[dayStr],
		timeSlot: `${hourStr.padStart(2, "0")}:${roundedMinute.toString().padStart(2, "0")}`,
	};
};

/**
 * Fetches raw gym count records for a SINGLE gym
 */
export const fetchGymData = async (gymId: string, lookbackDays: number = DEFAULT_LOOKBACK_DAYS) => {
	const lookbackDate = new Date();
	lookbackDate.setDate(lookbackDate.getDate() - lookbackDays);
	return readRange(gymId, lookbackDate.getTime(), Date.now());
};

const readRange = async (gymId: string, start: number, end: number) => {
	const lookbackIso = new Date(start).toISOString().replace("T", " ");

	await ensureAdminAuth();
	const records = await pb.collection("Revo_Gym_Count").getFullList<{
		created: string;
		count: number;
	}>({
		filter: `gym_id='${gymId}' && created>='${lookbackIso}' && created<'${new Date(end).toISOString().replace("T", " ")}'`,
		fields: "created,count",
		sort: "created",
		batch: 500,
	});

	return records;
};

/**
 * Calculates trends for a single gym given its records and timezone
 */
export const calculateTrends = (
	records: Array<{ created: string; count: number }>,
	timezone: string
): Map<number, Map<string, { sum: number; count: number }>> => {
	// Map: dayOfWeek → timeSlot → { sum, count }
	const dayMap = new Map<number, Map<string, { sum: number; count: number }>>();

	for (const record of records) {
		// Skip zero/negative counts so trend averages only reflect periods when the gym
		// was actually open and reporting members (0 usually means closed or missing data).
		if (record.count <= 0) {
			continue;
		}

		try {
			const { dayOfWeek, timeSlot } = getLocalTimeParts(record.created, timezone);

			if (!dayMap.has(dayOfWeek)) {
				dayMap.set(dayOfWeek, new Map());
			}
			const slotMap = dayMap.get(dayOfWeek)!;

			if (!slotMap.has(timeSlot)) {
				slotMap.set(timeSlot, { sum: 0, count: 0 });
			}
			const slotData = slotMap.get(timeSlot)!;

			slotData.sum += record.count;
			slotData.count += 1;
		} catch (error) {
			continue;
		}
	}

	return dayMap;
};

/**
 * Formats trend data for a specific gym and day into the JSON structure for storage
 */
export const formatTrendDataForDay = (
	dayMap: Map<string, { sum: number; count: number }> | undefined
): TimeSlotAverage[] => {
	const allSlots = generateTimeSlots();
	const result: TimeSlotAverage[] = [];

	for (const slot of allSlots) {
		const data = dayMap?.get(slot);
		if (data && data.count > 0) {
			result.push({
				time: slot,
				average: Math.round(data.sum / data.count),
				sampleCount: data.count,
			});
		} else {
			result.push({
				time: slot,
				average: 0,
				sampleCount: 0,
			});
		}
	}

	return result;
};

/**
 * Upserts trend data for a gym/day combination into the cache table
 */
export const upsertTrendCache = async (
	gymId: string,
	dayOfWeek: number,
	trendData: TimeSlotAverage[],
	week?: Map<number, string>,
): Promise<void> => {
	const now = new Date();
	const updatedAt = now.toISOString();
	// MySQL `DATETIME` rejects the ISO form ("2026-11-05T18:38:43.856Z" → errno 1292, "Incorrect
	// datetime value"), so the dual write below needs the SQL form; PocketBase keeps the ISO one.
	const updatedAtSql = toSqlDate(now);

	await ensureAdminAuth();
	const existingId = week ? week.get(dayOfWeek) :
		(await pb.collection("gym_trend_cache").getList(1, 1, {
			filter: `gym_id='${gymId}' && day_of_week=${dayOfWeek}`, skipTotal: true,
		})).items[0]?.id;

	const payload = {
		gym_id: gymId,
		day_of_week: dayOfWeek,
		trend_data: trendData,
		updated_at: updatedAt,
	};

	if (existingId) {
		await pb.collection("gym_trend_cache").update(existingId, payload);
	} else {
		await pb.collection("gym_trend_cache").create(payload);
	}

	if (sqlDb && isSqlMirrorEnabled()) {
		try {
			await sqlDb
				.insert(gymTrendCache)
				.values({
					gymId,
					dayOfWeek,
					trendData,
					updatedAt: updatedAtSql,
				})
				.onDuplicateKeyUpdate({
					set: {
						trendData,
						updatedAt: updatedAtSql,
					},
				});
		} catch (err) {
			console.error(`[TrendAgent] MySQL trend cache write failed for ${gymId}/${dayOfWeek}:`, err);
			// Unreachable or rejected credentials would otherwise cost a TCP timeout per
			// write, 7 per gym, for the whole run.
			noteSqlMirrorError(err);
		}
	}
};

type GymInfo = { id: string; name: string; timezone: string };

/**
 * One trend run at a time, process-wide.
 *
 * The routes used to guard only `/gyms/trends/generate` with a flag of their own, so the
 * admin SSE endpoint (`/admin/gyms/trends/generate-stream`, which calls runTrendAgent
 * directly) could start a second run alongside it. Two runs over the same gym overlap in
 * `upsertTrendCache` (read-then-create with no unique index in PocketBase), so they can
 * duplicate cache rows and double the load on a job that already scans 90 days per gym.
 */
let trendRunActive = false;

const claimTrendRun = (): boolean => {
	if (trendRunActive) return false;
	trendRunActive = true;
	return true;
};

const releaseTrendRun = (): void => {
	trendRunActive = false;
};

const ALREADY_RUNNING = "Trend generation already in progress";

/**
 * Processes trend data for a single gym and upserts all 7 days into the cache.
 */
export const processGymTrends = async (
	gym: GymInfo,
	lookbackDays: number = DEFAULT_LOOKBACK_DAYS,
): Promise<{ success: true } | { success: false; error: string }> => {
	try {
		const end = Date.now();
		if (!Number.isInteger(lookbackDays) || lookbackDays < 1 || lookbackDays > 3660)
			throw new Error("Lookback must be 1–3660 days");
		const { rows, trends: dayTrends } = await rollingTrends(
			`v1-${gym.id}-${gym.timezone}-${SLOT_DURATION_MINUTES}`, end - lookbackDays * 86400000, end,
			(from, until) => readRange(gym.id, from, until),
			records => calculateTrends(records, gym.timezone),
		);
		if (!rows) return { success: false, error: `No data for ${gym.name} (${gym.id})` };
		const existing = await pb.collection("gym_trend_cache").getFullList({
			filter: `gym_id='${gym.id}'`, fields: "id,day_of_week",
		});
		const week = new Map(existing.map(row => [Number(row.day_of_week), row.id]));

		for (let dayOfWeek = 0; dayOfWeek < 7; dayOfWeek++) {
			const dayData = dayTrends.get(dayOfWeek);
			const formattedData = formatTrendDataForDay(dayData);
			await upsertTrendCache(gym.id, dayOfWeek, formattedData, week);
		}

		return { success: true };
	} catch (err) {
		const error = `Failed processing gym ${gym.name} (${gym.id}): ${err}`;
		console.error(`[TrendAgent] ${error}`);
		return { success: false, error };
	}
};

/**
 * Generates trend data for a specific gym ID or a list of gym IDs.
 * Missing/invalid IDs are reported in the errors array but don't stop processing.
 */
export const generateTrendsForGyms = async (
	gymIds: string | string[],
	lookbackDays: number = DEFAULT_LOOKBACK_DAYS,
): Promise<{ success: boolean; gymsProcessed: number; errors: string[] }> => {
	const ids = Array.isArray(gymIds) ? gymIds : [gymIds];
	const errors: string[] = [];
	let gymsProcessed = 0;

	if (ids.length === 0) {
		return { success: true, gymsProcessed: 0, errors: [] };
	}

	console.log(`[TrendAgent] Generating trends for ${ids.length} gym(s) with ${lookbackDays}-day lookback...`);

	if (!claimTrendRun()) {
		console.warn(`[TrendAgent] ${ALREADY_RUNNING} — refusing the selected-gym run`);
		return { success: false, gymsProcessed: 0, errors: [ALREADY_RUNNING] };
	}

	try {
		await ensureAdminAuth();
		const filter = ids.map((id) => `id='${id}'`).join(" || ");
		const gyms = await pb.collection("Revo_Gyms").getFullList<GymInfo>({
			filter,
			batch: 200,
		});

		const foundIds = new Set(gyms.map((g) => g.id));
		for (const id of ids) {
			if (!foundIds.has(id)) {
				errors.push(`Gym not found: ${id}`);
			}
		}

		for (let i = 0; i < gyms.length; i++) {
			const gym = gyms[i];
			gymsProcessed++;
			console.log(`[TrendAgent] Processing ${i + 1}/${gyms.length}: ${gym.name} (${gym.id})`);

			const result = await processGymTrends(gym, lookbackDays);
			if (!result.success) {
				errors.push(result.error);
			}
		}

		console.log(`[TrendAgent] Completed. Processed ${gymsProcessed} gym(s).`);
		const result: TrendRunResult = { success: errors.length === 0, gymsProcessed, errors };
		await reportTrendRun(`selected gyms (${ids.length})`, result);
		return result;
	} catch (error) {
		console.error("[TrendAgent] Fatal error:", error);
		const result: TrendRunResult = { success: false, gymsProcessed, errors: [String(error)] };
		await reportTrendRun(`selected gyms (${ids.length})`, result, error);
		return result;
	} finally {
		releaseTrendRun();
	}
};

/**
 * Main agent function
 */
export const runTrendAgent = async (
	lookbackDays: number = DEFAULT_LOOKBACK_DAYS
): Promise<{ success: boolean; gymsProcessed: number; errors: string[] }> => {
	console.log(`[TrendAgent] Starting optimized trend calculation with ${lookbackDays}-day lookback...`);

	const errors: string[] = [];
	let gymsProcessed = 0;

	if (!claimTrendRun()) {
		console.warn(`[TrendAgent] ${ALREADY_RUNNING} — refusing the full run`);
		return { success: false, gymsProcessed: 0, errors: [ALREADY_RUNNING] };
	}

	try {
		// Step 1: Fetch list of all gyms
		await ensureAdminAuth();
		const allGyms = await pb.collection("Revo_Gyms").getFullList<GymInfo>({
			filter: "active=true",
			batch: 200,
		});

		console.log(`[TrendAgent] Found ${allGyms.length} active gyms to process.`);

		// Step 2: Iterate and process each gym
		for (const gym of allGyms) {
			gymsProcessed++;
			console.log(`[TrendAgent] Processing ${gymsProcessed}/${allGyms.length}: ${gym.name} (${gym.id})`);

			const result = await processGymTrends(gym, lookbackDays);
			if (!result.success) {
				errors.push(result.error);
			}
		}

		console.log(`[TrendAgent] Completed. Processed ${gymsProcessed} gyms.`);
		const result: TrendRunResult = { success: errors.length === 0, gymsProcessed, errors };
		await reportTrendRun(`all gyms (lookback ${lookbackDays}d)`, result);
		return result;
	} catch (error) {
		console.error("[TrendAgent] Fatal error:", error);
		const result: TrendRunResult = { success: false, gymsProcessed, errors: [String(error)] };
		await reportTrendRun(`all gyms (lookback ${lookbackDays}d)`, result, error);
		return result;
	} finally {
		releaseTrendRun();
	}
};

/**
 * Retrieves cached trend data for a specific gym
 */
export const getGymTrends = async (gymId: string): Promise<DayTrendData[]> => {
	await ensureAdminAuth();
	const rows = await pb.collection("gym_trend_cache").getFullList<{
		gym_id: string;
		day_of_week: number;
		trend_data: unknown;
	}>({
		filter: pb.filter("gym_id={:id}", { id: gymId }),
		fields: "day_of_week,trend_data",
		batch: 50,
	});

	return rows.map((row) => ({
		dayOfWeek: row.day_of_week,
		slots: row.trend_data as TimeSlotAverage[],
	}));
};

/**
 * Retrieves cached trend data for all gyms
 */
export const getAllGymTrends = async (): Promise<Map<string, DayTrendData[]>> => {
	await ensureAdminAuth();
	const rows = await pb.collection("gym_trend_cache").getFullList<{
		gym_id: string;
		day_of_week: number;
		trend_data: unknown;
	}>({
		batch: 500,
	});

	const resultMap = new Map<string, DayTrendData[]>();

	for (const row of rows) {
		if (!resultMap.has(row.gym_id)) {
			resultMap.set(row.gym_id, []);
		}
		resultMap.get(row.gym_id)!.push({
			dayOfWeek: row.day_of_week,
			slots: row.trend_data as TimeSlotAverage[],
		});
	}

	return resultMap;
};
