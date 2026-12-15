import { expect, test } from "bun:test";
import PocketBase from "pocketbase";
import { loadSnapshot } from "../src/agents/snapshot";

test("the public snapshot reads one timestamp and requests only public fields", async () => {
  const pb = new PocketBase("http://localhost");
  const stamp = "2026-12-15 03:55:00.000Z";
  const requests: URL[] = [];
  pb.beforeSend = (url, options) => {
    options.fetch = async input => {
      const u = new URL(String(input));
      requests.push(u);
      const items = u.pathname.includes("Revo_Gyms")
        ? [{ id: "gym", name: "Belmont" }]
        : [{ created: stamp, gym_id: "gym", count: 0, percentage: null }];
      return Response.json({ page: 1, totalPages: 1, items });
    };
    return { url, options };
  };
  const result = await loadSnapshot(pb);
  expect(result.timestamp).toBe(stamp);
  expect(result.records[0].percentage).toBeNull();
  expect(requests.length).toBe(3);
  expect(requests.every(u => !!u.searchParams.get("fields"))).toBe(true);
  expect(requests.some(u => u.searchParams.get("filter") === "active=true")).toBe(true);
  expect(requests.some(u => u.searchParams.get("filter")?.includes(stamp))).toBe(true);
});
