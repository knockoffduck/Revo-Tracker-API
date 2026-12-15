import PocketBase from "pocketbase";

// Use public permissions and explicit columns. Never publish admin-only fields.
export async function loadSnapshot(pb: PocketBase) {
  const expiresAt = Date.now() + 60000;
  const counts = pb.collection("Revo_Gym_Count");
  const [records, gyms] = await Promise.all([
    counts.getList(1, 1, { sort: "-created", fields: "created", skipTotal: true })
      .then(page => {
        const timestamp = page.items[0]?.created;
        if (!timestamp) throw new Error("Missing snapshot timestamp");
        return counts.getFullList({
          filter: pb.filter("created={:timestamp}", { timestamp }),
          fields: "id,gym_id,gym_name,name,count,ratio,percentage,created", batch: 200,
        });
      }),
    pb.collection("Revo_Gyms").getFullList({
      filter: "active=true", batch: 200,
      fields: "id,name,timezone,address,postcode,state,area_size,latitude,longitude,Squat_Racks",
    }),
  ]);
  if (!records.length || !gyms.length) throw new Error("Empty snapshot");
  return { expiresAt, timestamp: records[0].created, records, gyms };
}

let cached: Promise<Awaited<ReturnType<typeof loadSnapshot>>> | undefined;
let expires = 0;
export function snapshot(refresh = false) {
  if (!refresh && cached && expires > Date.now()) return cached;
  const pb = new PocketBase(process.env.POCKETBASE_URL ?? "https://pb.dvcklab.work");
  pb.beforeSend = (url, options) => ({ url, options: { ...options, signal: AbortSignal.timeout(5000) } });
  expires = Date.now() + 60000;
  const pending = loadSnapshot(pb);
  cached = pending;
  pending.catch(() => { if (cached === pending) cached = undefined; });
  return pending;
}
