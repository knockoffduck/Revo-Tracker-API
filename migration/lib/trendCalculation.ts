export const SLOT_DURATION_MINUTES = 15;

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
	Sun: 0,
	Mon: 1,
	Tue: 2,
	Wed: 3,
	Thu: 4,
	Fri: 5,
	Sat: 6,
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
	const roundedMinute =
		Math.floor(minuteNum / SLOT_DURATION_MINUTES) * SLOT_DURATION_MINUTES;

	return {
		dayOfWeek: WEEKDAY_MAP[dayStr],
		timeSlot: `${hourStr.padStart(2, "0")}:${roundedMinute.toString().padStart(2, "0")}`,
	};
};

/**
 * Calculates trends for a single gym given its records and timezone
 */
export const calculateBunTrends = (
	records: Array<{ created: string; count: number }>,
	timezone: string,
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
			const { dayOfWeek, timeSlot } = getLocalTimeParts(
				record.created,
				timezone,
			);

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

type Records = Parameters<typeof calculateBunTrends>[0];

function localSamples(records: Records, timezone: string) {
	const samples = [];
	// PocketBase returns sorted UTC rows. Refresh the offset only at a transition
	// or when a caller supplies an earlier timestamp.
	let start = Infinity,
		end = Infinity,
		offset = 0;
	for (const { created, count } of records) {
		if (count <= 0) continue;
		if (!Number.isSafeInteger(count))
			throw Error("Expected integer attendance");
		const ms = Date.parse(created.endsWith("Z") ? created : created + "Z");
		if (!Number.isFinite(ms)) continue;
		if (ms < start || ms >= end) {
			const local =
				Temporal.Instant.fromEpochMilliseconds(ms).toZonedDateTimeISO(timezone);
			start = ms;
			end = local.getTimeZoneTransition("next")?.epochMilliseconds ?? Infinity;
			offset = local.offsetNanoseconds / 1e6;
		}
		samples.push({ minute: Math.floor((ms + offset) / 60000), count });
	}
	return samples;
}

export function calculateBloodTrends(groups: Records[], timezone: string) {
	const samples = groups.map((rows) => localSamples(rows, timezone));
	const result = Bun.spawnSync(
		[new URL("../../native/native", import.meta.url).pathname],
		{
			stdin: Buffer.from(JSON.stringify(samples)),
			stderr: "pipe",
		},
	);
	if (!result.success)
		throw Error(result.stderr.toString() || "Blood aggregation failed");
	const results: number[][] = JSON.parse(result.stdout.toString());
	if (results.length !== groups.length) throw Error("Missing daily totals");
	return results.map(decodeDay);
}

function decodeDay(totals: number[]) {
	if (totals.length !== 1344 || !totals.every(Number.isSafeInteger))
		throw Error("Invalid totals");
	const days: ReturnType<typeof calculateBunTrends> = new Map();
	const slots = generateTimeSlots();
	for (let i = 0; i < 672; i++) {
		const count = totals[2 * i + 1];
		if (!count) continue;
		const day = Math.floor(i / 96);
		if (!days.has(day)) days.set(day, new Map());
		days.get(day)!.set(slots[i % 96], { sum: totals[2 * i], count });
	}
	return days;
}

export function calculateGroups(groups: Records[], timezone: string) {
	if (process.env.TREND_ENGINE === "blood") {
		try {
			return calculateBloodTrends(groups, timezone);
		} catch (error) {
			console.warn("Blood unavailable, using Bun", error);
		}
	}
	return groups.map((rows) => calculateBunTrends(rows, timezone));
}

export function calculateTrends(records: Records, timezone: string) {
	return calculateGroups([records], timezone)[0];
}
