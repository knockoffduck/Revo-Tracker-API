import type { SQL } from "bun";
import { generateTimeSlots } from "./lib/trendCalculation";

export type TrendSlot = { time: string; average: number; sampleCount: number };
export type DayTrend = { dayOfWeek: number; slots: TrendSlot[] };

const SLOTS = generateTimeSlots();

function buildWeek(
  rows: Array<{ dow: number; slot: string; average: number; sample: number }>,
): DayTrend[] {
  const byDay = new Map<number, Map<string, { average: number; sampleCount: number }>>();
  for (const row of rows) {
    const day = Number(row.dow);
    let slots = byDay.get(day);
    if (!slots) {
      slots = new Map();
      byDay.set(day, slots);
    }
    slots.set(row.slot, {
      average: Number(row.average),
      sampleCount: Number(row.sample),
    });
  }
  return Array.from({ length: 7 }, (_, dayOfWeek) => {
    const data = byDay.get(dayOfWeek);
    return {
      dayOfWeek,
      slots: SLOTS.map((time) => {
        const value = data?.get(time);
        return value
          ? { time, average: value.average, sampleCount: value.sampleCount }
          : { time, average: 0, sampleCount: 0 };
      }),
    };
  });
}

export async function generateAllTrends(
  db: SQL,
  lookbackDays = 90,
): Promise<{ gymsProcessed: number; errors: string[] }> {
  const cutoff = new Date(Date.now() - lookbackDays * 86400000).toISOString();
  const gyms: Array<{ id: string }> = await db`SELECT id FROM tracker_gym WHERE active = true ORDER BY name`;
  const rows = await db`
    WITH local AS (
      SELECT r.gym_id, r.captured AT TIME ZONE g.timezone AS ts, r.members
      FROM tracker_reading r
      JOIN tracker_gym g ON g.id = r.gym_id
      WHERE r.captured >= ${cutoff}::timestamptz AND r.members > 0 AND g.active = true
    )
    SELECT gym_id,
      extract(dow FROM ts)::int AS dow,
      to_char(
        date_trunc('hour', ts)
          + floor(extract(minute FROM ts) / 15)::int * interval '15 minutes',
        'HH24:MI'
      ) AS slot,
      round(avg(members))::int AS average,
      count(*)::int AS sample
    FROM local
    GROUP BY 1,2,3`;
  const byGym = new Map<string, typeof rows>();
  for (const row of rows) {
    const list = byGym.get(row.gym_id) ?? [];
    list.push(row);
    byGym.set(row.gym_id, list);
  }
  const payload = gyms.map((gym) => ({
    gym_id: gym.id,
    payload: buildWeek(byGym.get(gym.id) ?? []),
  }));
  if (payload.length) {
    await db.begin(async (tx) => {
      await tx`INSERT INTO tracker_trends(gym_id,payload,updated)
        SELECT gym_id,payload,now()
        FROM jsonb_to_recordset(${JSON.stringify(payload)}::text::jsonb)
          AS t(gym_id text,payload jsonb)
        ON CONFLICT(gym_id) DO UPDATE SET payload=excluded.payload,updated=now()`;
    });
  }
  return { gymsProcessed: payload.length, errors: [] };
}

export async function getGymTrends(db: SQL, gymId: string): Promise<DayTrend[]> {
  const [row] = await db`SELECT payload FROM tracker_trends WHERE gym_id=${gymId}`;
  return (row?.payload as DayTrend[] | undefined) ?? [];
}

export async function getAllGymTrends(db: SQL): Promise<Record<string, DayTrend[]>> {
  const rows = await db`SELECT gym_id,payload FROM tracker_trends`;
  const result: Record<string, DayTrend[]> = {};
  for (const row of rows) result[row.gym_id] = row.payload as DayTrend[];
  return result;
}
