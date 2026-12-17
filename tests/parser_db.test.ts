import { describe, expect, test, mock } from "bun:test";
import { ClientResponseError } from "pocketbase";
import { GymInfo } from "../src/utils/types";

const mockUpdate = mock(async () => ({}));
const mockEnsureAdminAuth = mock(async () => {});
const mockInvalidateAdminAuth = mock(() => {});

// Rows that PocketBase would have persisted; a test can swap `createImpl` to
// simulate the server rejecting a write.
const createdRows: Record<string, unknown>[] = [];
let createImpl: (payload: Record<string, unknown>) => Promise<unknown> = async () => ({});

const mockCreate = mock(async (payload: Record<string, unknown>) => {
    const result = await createImpl(payload);
    createdRows.push(payload);
    return result;
});

// Mock the PocketBase client with a fixed gym list
mock.module("../src/utils/database", () => ({
    pb: {
            createBatch() {
                const rows: Record<string, unknown>[] = [];
                return {
                    collection: () => ({ create: (row: Record<string, unknown>) => rows.push(row) }),
                    async send() {
                        for (const row of rows) await createImpl(row);
                        createdRows.push(...rows);
                    },
                };
            },
        collection: mock(() => ({
            getFullList: mock(async () => [
                { id: "test-gym", name: "Test Gym", postcode: 6000, active: true, area_size: 1000, address: "123 Test St", state: "WA", squat_racks: 0, timezone: "Australia/Perth" },
                { id: "other-gym", name: "Other Gym", postcode: 6001, active: true, area_size: 800, address: "456 Other St", state: "WA", squat_racks: 0, timezone: "Australia/Perth" },
            ]),
            getList: mock(async () => ({ items: [] })),
            create: mockCreate,
            update: mockUpdate,
        })),
        authStore: { isValid: true },
    },
    ensureAdminAuth: mockEnsureAdminAuth,
    invalidateAdminAuth: mockInvalidateAdminAuth,
    toPbDate: mock((d: Date) => d.toISOString()),
}));

const sampleGymData: GymInfo[] = [
    {
        name: "Test Gym",
        address: "123 Test St",
        postcode: 6000,
        state: "WA",
        size: 1000,
        member_count: 100,
        member_ratio: 10,
        percentage: 50,
    },
];

describe("Parser Database Operations", () => {
    test("updateGymInfo updates gym metadata in PocketBase", async () => {
        const { updateGymInfo } = await import("../src/utils/parser");
        await updateGymInfo(sampleGymData);

        expect(mockUpdate).toHaveBeenCalledWith("test-gym", expect.objectContaining({ name: "Test Gym" }));
    });

    test("insertGymStats writes one PocketBase snapshot for scraped gyms and missing gyms", async () => {
        const { insertGymStats } = await import("../src/utils/parser");
        createdRows.length = 0;
        await insertGymStats(sampleGymData);

        expect(createdRows).toHaveLength(2);
        expect(createdRows[0]).toMatchObject({ gym_id: "test-gym", count: 100 });
        expect(createdRows[1]).toMatchObject({ gym_id: "other-gym", count: 0, created: createdRows[0].created });
    });
});

describe("Parser auth recovery", () => {
    test("a token rejected by PocketBase is refreshed and the row is still written", async () => {
        let createAttempts = 0;
        createdRows.length = 0;
        mockEnsureAdminAuth.mockClear();
        mockInvalidateAdminAuth.mockClear();
        createImpl = async () => {
            createAttempts++;
            if (createAttempts === 1) {
                throw new ClientResponseError({
                    url: "https://pb.test/api/collections/Revo_Gym_Count/records",
                    status: 403,
                    response: { error: "Only superusers can perform this action." },
                });
            }
            return {};
        };

        const { insertGymStats } = await import("../src/utils/parser");
        await insertGymStats(sampleGymData);

        expect(createdRows.map((row) => row.gym_name)).toEqual(["Test Gym", "Other Gym"]);
        expect(mockInvalidateAdminAuth).toHaveBeenCalledTimes(1);
        expect(mockEnsureAdminAuth).toHaveBeenCalledTimes(2); // startup + after the rejection

        createImpl = async () => ({});
    });

    test("a nested 403 refreshes auth and retries the same snapshot exactly once", async () => {
        const { insertGymStats } = await import("../src/utils/parser");
        const attempts: unknown[] = [];
        createdRows.length = 0;
        mockInvalidateAdminAuth.mockClear();
        createImpl = async row => {
            attempts.push(row.id);
            if (attempts.length === 1) throw new ClientResponseError({
                status: 400,
                response: { message: "Batch transaction failed.", data: { requests: {
                    "0": { code: "batch_request_failed", response: { status: 403, message: "Only superusers can perform this action." } },
                } } },
            });
        };
        try {
            await insertGymStats(sampleGymData);
            expect(mockInvalidateAdminAuth).toHaveBeenCalledTimes(1);
            expect(attempts).toEqual([createdRows[0].id, createdRows[0].id, createdRows[1].id]);
            expect(createdRows).toHaveLength(2);
        } finally { createImpl = async () => ({}); }
    });

    test("a failed second row leaves the previous snapshot intact", async () => {
        const { insertGymStats } = await import("../src/utils/parser");
        createdRows.length = 0;
        createImpl = async row => {
            if (row.gym_name === "Other Gym") throw new ClientResponseError({ status: 400 });
        };
        try {
            await expect(insertGymStats(sampleGymData)).rejects.toThrow(/inserts failed/);
            expect(createdRows).toHaveLength(0);
        } finally { createImpl = async () => ({}); }
    });

    test("a run that writes nothing fails instead of reporting success", async () => {
        createdRows.length = 0;
        createImpl = async () => {
            throw new ClientResponseError({
                url: "https://pb.test/api/collections/Revo_Gym_Count/records",
                status: 403,
                response: { error: "Only superusers can perform this action." },
            });
        };

        const { insertGymStats } = await import("../src/utils/parser");
        await expect(insertGymStats(sampleGymData)).rejects.toThrow(/inserts failed/i);

        createImpl = async () => ({});
    });
});
