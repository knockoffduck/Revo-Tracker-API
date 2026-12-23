import { SQL } from "bun";

export type Club = {
  id: string;
  name: string;
  timezone: string;
  address: string;
  postcode: number;
  state: string;
  area_size: number;
  Squat_Racks: number;
  longitude: number;
  latitude: number;
};
export type Reading = {
  id?: string;
  gym_id: string;
  gym_name?: string;
  created: string;
  count: number;
  percentage: number | null;
  ratio?: number;
};
export type Snapshot = {
  timestamp: string;
  records: Reading[];
  gyms: Club[];
  hours?: Record<string, Record<number, unknown>>;
};
export type GymRecord = {
  id: string;
  name: string;
  state: string;
  area_size: number;
  address: string;
  postcode: number;
  active: boolean;
  timezone: string;
  longitude: number;
  latitude: number;
  Squat_Racks: number;
  last_updated: string;
};

export function connect() {
  if (!process.env.REVO_PG)
    throw Error("REVO_PG must point at the tracker database");
  return new SQL(process.env.REVO_PG);
}

export function validate(s: Snapshot) {
  const ids = new Set(s.gyms.map((g) => g.id));
  if (
    !ids.size ||
    ids.size !== s.gyms.length ||
    !Number.isFinite(Date.parse(s.timestamp.replace(" ", "T")))
  )
    throw Error("Invalid snapshot");
  for (const r of s.records) {
    if (
      !ids.delete(r.gym_id) ||
      r.created !== s.timestamp ||
      !Number.isInteger(r.count) ||
      r.count < 0 ||
      (r.percentage !== null && !Number.isFinite(r.percentage))
    )
      throw Error("Invalid or duplicate reading");
  }
  if (ids.size) throw Error("Incomplete snapshot");
}

export async function saveReadings(db: SQL, rows: Reading[]) {
  if (!rows.length) return;
  await db`INSERT INTO tracker_reading (gym_id,captured,members,percentage)
    SELECT gym_id,created,count,percentage FROM jsonb_to_recordset(${JSON.stringify(rows)}::text::jsonb)
    AS r(gym_id text,created timestamptz,count int,percentage float8)
    ON CONFLICT (gym_id,captured) DO UPDATE SET members=excluded.members,percentage=excluded.percentage`;
}

export async function saveGyms(db: SQL, gyms: Club[]) {
  if (!gyms.length) return;
  const rows = gyms.map((g) => ({
    id: g.id,
    name: g.name,
    state: g.state ?? "Unknown",
    area_size: g.area_size ?? 0,
    address: g.address ?? "",
    postcode: g.postcode ?? 0,
    active: (g as Club & { active?: boolean }).active ?? true,
    timezone: g.timezone || "Australia/Perth",
    longitude: g.longitude ?? 0,
    latitude: g.latitude ?? 0,
    squat_racks: g.Squat_Racks ?? 0,
  }));
  await db`INSERT INTO tracker_gym (id,name,state,area_size,address,postcode,active,timezone,longitude,latitude,squat_racks,last_updated)
    SELECT id,name,state,area_size,address,postcode,active,timezone,longitude,latitude,squat_racks,now()
    FROM jsonb_to_recordset(${JSON.stringify(rows)}::text::jsonb) AS g(
      id text,name text,state text,area_size int,address text,postcode int,active boolean,
      timezone text,longitude float8,latitude float8,squat_racks int)
    ON CONFLICT (id) DO UPDATE SET
      name=excluded.name,state=excluded.state,area_size=excluded.area_size,address=excluded.address,
      postcode=excluded.postcode,active=excluded.active,timezone=excluded.timezone,
      longitude=excluded.longitude,latitude=excluded.latitude,squat_racks=excluded.squat_racks,
      last_updated=now()`;
}

export async function publish(db: SQL, s: Snapshot) {
  validate(s);
  await db.begin(async (tx) => {
    await tx`SELECT pg_advisory_xact_lock(854121)`;
    const [last] =
      await tx`SELECT captured FROM tracker_snapshot ORDER BY captured DESC LIMIT 1`;
    if (last && Date.parse(s.timestamp.replace(" ", "T")) < +last.captured)
      throw Error("Snapshot predates current data");
    await saveGyms(tx, s.gyms);
    await saveReadings(tx, s.records);
    const payload = {
      timestamp: s.timestamp,
      gyms: s.gyms,
      records: s.records,
    };
    await tx`INSERT INTO tracker_snapshot(captured,payload) VALUES(${s.timestamp},${JSON.stringify(payload)}::text::jsonb)
      ON CONFLICT(captured) DO UPDATE SET payload=excluded.payload`;
    await tx`DELETE FROM tracker_snapshot WHERE captured < ${s.timestamp}::timestamptz - interval '1 day'`;
  });
}

export async function seedGymsFromSnapshot(db: SQL) {
  const [count] = await db`SELECT count(*)::int AS n FROM tracker_gym`;
  if (count?.n) return;
  const [latest] =
    await db`SELECT payload FROM tracker_snapshot ORDER BY captured DESC LIMIT 1`;
  const gyms = (latest?.payload as Snapshot | null)?.gyms;
  if (gyms?.length) await saveGyms(db, gyms);
}

export async function allGyms(db: SQL): Promise<GymRecord[]> {
  const rows = await db`SELECT id,name,state,area_size,address,postcode,active,timezone,longitude,latitude,squat_racks,last_updated FROM tracker_gym ORDER BY name`;
  return rows.map((r: any) => ({
    id: r.id,
    name: r.name,
    state: r.state,
    area_size: r.area_size,
    address: r.address,
    postcode: r.postcode,
    active: Boolean(r.active),
    timezone: r.timezone,
    longitude: Number(r.longitude),
    latitude: Number(r.latitude),
    Squat_Racks: r.squat_racks,
    last_updated: r.last_updated instanceof Date ? r.last_updated.toISOString() : String(r.last_updated),
  }));
}

export async function stateGet<T>(db: SQL, key: string): Promise<T | null> {
  const [row] = await db`SELECT value FROM tracker_state WHERE key=${key}`;
  return (row?.value as T) ?? null;
}

export async function stateSet(db: SQL, key: string, value: unknown): Promise<void> {
  await db`INSERT INTO tracker_state(key,value,updated_at) VALUES(${key},${JSON.stringify(value)}::text::jsonb,now())
    ON CONFLICT(key) DO UPDATE SET value=excluded.value,updated_at=now()`;
}
