import { ensureAdminAuth, pb } from "../src/utils/database";

await ensureAdminAuth();
const collection = await pb.collections.getOne("gym_trend_cache");
if (
	!collection.indexes.some((sql: string) =>
		/unique index.*\(gym_id,day_of_week\)/i.test(
			sql.replace(/["`[\]]/g, "").replace(/,\s+/g, ","),
		),
	)
) {
	const rows = await pb
		.collection(collection.name)
		.getFullList({ fields: "gym_id,day_of_week" });
	if (
		new Set(rows.map((r) => JSON.stringify([r.gym_id, r.day_of_week]))).size !==
		rows.length
	)
		throw new Error(
			"Duplicate gym/day keys. Resolve duplicates before indexing.",
		);
	const sql =
		"CREATE UNIQUE INDEX idx_trend_gym_day ON gym_trend_cache (gym_id, day_of_week)";
	if (process.argv.includes("--apply"))
		await pb.collections.update(collection.id, {
			indexes: [...collection.indexes, sql],
		});
	console.log(process.argv.includes("--apply") ? "Applied" : "Proposed", sql);
} else console.log("Unique gym/day index present");
