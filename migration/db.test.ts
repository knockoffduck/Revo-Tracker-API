import { expect, test } from "bun:test";
import { validate, type Snapshot } from "./db";
const timestamp = "2026-01-01T00:01:00Z";
const snapshot: Snapshot = {
  timestamp,
  gyms: ["a", "b"].map((id) => ({
    id,
    name: id,
    timezone: "Australia/Perth",
    address: "",
    postcode: 6000,
    state: "WA",
    area_size: 100,
    Squat_Racks: 1,
    longitude: 115,
    latitude: -32,
  })),
  records: ["a", "b"].map((gym_id, i) => ({
    gym_id,
    created: timestamp,
    count: i,
    percentage: i === 0 ? 0 : null,
  })),
};
test("preserve zero and unknown crowd readings", () =>
  expect(() => validate(snapshot)).not.toThrow());
test("reject missing, duplicate, stale and invalid readings", () => {
  const [a, b] = snapshot.records;
  for (const records of [
    [a],
    [b, b],
    [a, { ...b, created: "2000-01-01" }],
    [a, { ...b, count: -1 }],
    [a, { ...b, percentage: NaN }],
  ])
    expect(() => validate({ ...snapshot, records })).toThrow();
});
