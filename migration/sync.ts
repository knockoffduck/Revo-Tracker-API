import PocketBase from "pocketbase";
import { connect, publish, saveReadings, type Snapshot } from "./db";
const db = connect();
const source = process.env.SOURCE_API;
if (!source) throw Error("Set SOURCE_API to the original Hono service");
async function get(path: string) {
  const r = await fetch(source + path, { signal: AbortSignal.timeout(20000) });
  if (!r.ok) throw Error(path + " HTTP " + r.status);
  return r.json();
}
async function sync() {
  const snapshot: Snapshot = await get("/gyms/snapshot");
  await publish(db, snapshot);
  console.log("Published", snapshot.timestamp, snapshot.gyms.length);
  const [due] =
    await db`select count(*) as n from tracker_trends where updated > now() - interval '1 hour'`;
  if (!Number(due.n)) {
    const trends = await get("/gyms/trends");
    if (!trends.data || !Object.keys(trends.data).length)
      throw Error("Empty trends");
    await db`INSERT INTO tracker_trends(gym_id,payload) SELECT key,value FROM jsonb_each(${JSON.stringify(trends.data)}::text::jsonb)
      ON CONFLICT(gym_id) DO UPDATE SET payload=excluded.payload,updated=now()`;
  }
}
async function backfill(days: number) {
  if (!process.env.SOURCE_PB || !Number.isInteger(days) || days < 1)
    throw Error("Set SOURCE_PB and a positive number of days");
  const pb = new PocketBase(process.env.SOURCE_PB);
  const stamp = (ms: number) => new Date(ms).toISOString().replace("T", " ");
  const end = Date.now();
  for (let to = end; to > end - days * 86400000; to -= 86400000) {
    const filter = pb.filter("created >= {:start} && created < {:end}", {
      start: stamp(to - 86400000),
      end: stamp(to),
    });
    for (let page = 1; ; page++) {
      const { items } = await pb
        .collection("Revo_Gym_Count")
        .getList<Snapshot["records"][number]>(page, 1000, {
          filter,
          sort: "-created,id",
          fields: "gym_id,created,count,percentage",
          skipTotal: true,
          signal: AbortSignal.timeout(30000),
        });
      await saveReadings(db, items);
      if (items.length < 1000) break;
    }
    console.log("Imported day ending", stamp(to));
  }
}
await db.file(import.meta.dir + "/schema.sql");
if (Bun.argv[2] === "backfill") await backfill(Number(Bun.argv[3]));
else if (Bun.argv[2] === "watch") {
  for (;;) {
    try {
      await sync();
    } catch (e) {
      console.error("Sync failed", e);
    }
    await Bun.sleep(60000);
  }
} else await sync();
await db.close();
