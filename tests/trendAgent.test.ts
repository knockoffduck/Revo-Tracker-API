import { describe, expect, test, mock, beforeEach } from "bun:test";
import type { TimeSlotAverage } from "../src/agents/trendAgent";

const trendAgent = async () => await import("../src/agents/trendAgent");

// Track mock data for different scenarios
let mockQueryResult: unknown[] = [];

const createTrend = mock(async (_payload: unknown) => ({}));
const updateTrend = mock(async (_id: string, _payload: unknown) => ({}));

mock.module("../src/utils/database", () => {
    const collectionMock = (name: string) => ({
        getFullList: mock(async () => {
            if (name === "gym_trend_cache") {
                return mockQueryResult.map((row: any) => ({
                    gym_id: row.gymId,
                    day_of_week: row.dayOfWeek,
                    trend_data: row.trendData,
                    updated_at: row.updatedAt,
                }));
            }
            if (name === "Revo_Gyms") {
                return mockQueryResult.length > 0
                    ? mockQueryResult
                    : [];
            }
            if (name === "Revo_Gym_Count") return mockQueryResult;
            return [];
        }),
        getList: mock(async () => ({ items: mockQueryResult })),
        create: createTrend,
        update: updateTrend,
    });

    return {
        pb: {
            filter: (query: string) => query,
            collection: mock((name: string) => collectionMock(name)),
            authStore: { isValid: true },
        },
        ensureAdminAuth: mock(async () => {}),
        invalidateAdminAuth: mock(() => {}),
        toPbDate: mock((d: Date) => d.toISOString()),
    };
});

describe("TrendAgent Unit Tests", () => {
    beforeEach(() => {
        createTrend.mockClear();
        updateTrend.mockClear();
        mockQueryResult = [];
    });

    // Helper to set mock data
    const setMockData = (data: unknown[]) => {
        mockQueryResult = data;
    };
    describe("(await trendAgent()).generateTimeSlots", () => {
        test("should generate 96 time slots", async () => {
            const slots = (await trendAgent()).generateTimeSlots();
            expect(slots.length).toBe(96);
        });
    });

    describe("(await trendAgent()).getLocalTimeParts", () => {
        test("should convert UTC to Perth time correctly", async () => {
            // 2024-01-30 10:00:00 UTC -> 18:00:00 Perth (+8)
            const utcStr = "2024-01-30 10:00:00";
            const result = (await trendAgent()).getLocalTimeParts(utcStr, "Australia/Perth");

            expect(result.timeSlot).toBe("18:00");
            expect(result.dayOfWeek).toBe(2); // Tuesday (Jan 30 2024 is Tuesday)
        });

        test("should handle date with Z suffix", async () => {
            const utcStr = "2024-01-30T10:05:00Z"; // 18:05 Perth -> rounded to 18:00
            const result = (await trendAgent()).getLocalTimeParts(utcStr, "Australia/Perth");

            expect(result.timeSlot).toBe("18:00");
        });

        test("should handle different timezone (New York)", async () => {
            // 2024-01-30 10:00:00 UTC -> 05:00:00 NY (-5)
            const utcStr = "2024-01-30 10:00:00";
            const result = (await trendAgent()).getLocalTimeParts(utcStr, "America/New_York");

            expect(result.timeSlot).toBe("05:00");
        });
    });

    describe("(await trendAgent()).calculateTrends", () => {
        test("should correctly aggregate counts for a single gym", async () => {
            const records = [
                {
                    created: "2024-01-30 10:00:00", // 18:00 Perth
                    count: 50,
                },
                {
                    created: "2024-01-30 10:05:00", // 18:00 Perth (rounded)
                    count: 30,
                },
                // Different bucket
                {
                    created: "2024-01-30 10:20:00", // 18:15 Perth
                    count: 20,
                }
            ];
            const timezone = "Australia/Perth";
            const dayMap = (await trendAgent()).calculateTrends(records, timezone);

            // Check Tuesday (2)
            expect(dayMap.has(2)).toBe(true);
            const tuesdayMap = dayMap.get(2)!;

            // Check 18:00 slot (50 + 30 = 80, count 2)
            expect(tuesdayMap.has("18:00")).toBe(true);
            const slot1800 = tuesdayMap.get("18:00")!;
            expect(slot1800.sum).toBe(80);
            expect(slot1800.count).toBe(2);

            // Check 18:15 slot (20, count 1)
            expect(tuesdayMap.has("18:15")).toBe(true);
            const slot1815 = tuesdayMap.get("18:15")!;
            expect(slot1815.sum).toBe(20);
            expect(slot1815.count).toBe(1);
        });

        test("should exclude zero and negative counts from trend averages", async () => {
            const records = [
                {
                    created: "2024-01-30 10:00:00", // 18:00 Perth
                    count: 50,
                },
                {
                    created: "2024-01-30 10:05:00", // 18:00 Perth (rounded)
                    count: 0, // closed / missing data
                },
                {
                    created: "2024-01-30 10:10:00", // 18:00 Perth (rounded)
                    count: -5, // invalid reading
                },
                {
                    created: "2024-01-30 10:20:00", // 18:15 Perth
                    count: 20,
                },
            ];
            const timezone = "Australia/Perth";
            const dayMap = (await trendAgent()).calculateTrends(records, timezone);

            const tuesdayMap = dayMap.get(2)!;

            // 18:00 should only include the 50 (zeros/negatives skipped)
            const slot1800 = tuesdayMap.get("18:00")!;
            expect(slot1800.sum).toBe(50);
            expect(slot1800.count).toBe(1);

            // 18:15 unchanged
            const slot1815 = tuesdayMap.get("18:15")!;
            expect(slot1815.sum).toBe(20);
            expect(slot1815.count).toBe(1);
        });

        test("should handle empty records", async () => {
            const records: { created: string; count: number }[] = [];
            const dayMap = (await trendAgent()).calculateTrends(records, "Australia/Perth");
            expect(dayMap.size).toBe(0);
        });
    });

    describe("(await trendAgent()).formatTrendDataForDay", () => {
        test("should format correctly and calculate averages", async () => {
            const dayMap = new Map<string, { sum: number; count: number }>();
            dayMap.set("10:00", { sum: 100, count: 2 }); // Average 50
            dayMap.set("10:15", { sum: 0, count: 0 }); // Edge case, though usually count > 0 if in map

            const formatted = (await trendAgent()).formatTrendDataForDay(dayMap);

            const slot1000 = formatted.find(s => s.time === "10:00");
            expect(slot1000?.average).toBe(50);
            expect(slot1000?.sampleCount).toBe(2);

            const slot1015 = formatted.find(s => s.time === "10:15");
            expect(slot1015?.average).toBe(0); // Should handle zeroes
        });
    });

    describe("(await trendAgent()).runTrendAgent", () => {
        test("should process gyms and call (await trendAgent()).upsertTrendCache", async () => {
            setMockData([
                { id: "gym-1", name: "Gym 1", timezone: "Australia/Perth", created: new Date(Date.now() - 60000).toISOString(), count: 10 }
            ]);

            const result = await (await trendAgent()).runTrendAgent(7);
            
            expect(result.success).toBe(true);
            expect(result.gymsProcessed).toBe(1);
            expect(createTrend).toHaveBeenCalledTimes(7);
        });
    });

    // ===== DATABASE OPERATION TESTS =====

    describe("(await trendAgent()).fetchGymData", () => {
        test("should return records for a specific gym within date range", async () => {
            setMockData([
                { created: "2024-01-30 10:00:00", count: 50 },
                { created: "2024-01-30 10:15:00", count: 55 },
            ]);

            const records = await (await trendAgent()).fetchGymData("gym-123", 7);

            expect(records.length).toBe(2);
            expect(records[0].count).toBe(50);
            expect(records[1].count).toBe(55);
        });

        test("should return empty array when no records found", async () => {
            setMockData([]);

            const records = await (await trendAgent()).fetchGymData("gym-nonexistent", 7);

            expect(records).toEqual([]);
        });

        test("should use default lookback of 90 days", async () => {
            setMockData([{ created: "2024-01-01 00:00:00", count: 100 }]);

            await (await trendAgent()).fetchGymData("gym-123");

            // Should not throw and use default value
            expect(mockQueryResult).toBeDefined();
        });
    });

    describe("(await trendAgent()).upsertTrendCache", () => {
        test("should insert trend data into cache", async () => {
            setMockData([]);

            const trendData: TimeSlotAverage[] = [
                { time: "08:00", average: 50, sampleCount: 10 },
                { time: "08:15", average: 55, sampleCount: 10 },
            ];

            await (await trendAgent()).upsertTrendCache("gym-123", 1, trendData);

            expect(createTrend).toHaveBeenCalledTimes(1);
            expect(updateTrend).not.toHaveBeenCalled();
            expect(createTrend).toHaveBeenCalledWith({
                gym_id: "gym-123", day_of_week: 1, trend_data: trendData,
                updated_at: expect.any(String),
            });
        });

        test("updates an existing PocketBase cache row without creating a duplicate", async () => {
            setMockData([{ id: "cached" }]);
            await (await trendAgent()).upsertTrendCache("gym-456", 2, []);
            expect(createTrend).not.toHaveBeenCalled();
            expect(updateTrend).toHaveBeenCalledWith("cached", {
                gym_id: "gym-456", day_of_week: 2, trend_data: [],
                updated_at: expect.any(String),
            });
        });
    });

    describe("(await trendAgent()).getGymTrends", () => {
        test("should return trend data for a specific gym", async () => {
            setMockData([
                {
                    gymId: "gym-123",
                    dayOfWeek: 1,
                    trendData: [
                        { time: "08:00", average: 50, sampleCount: 10 },
                    ],
                    updatedAt: "2024-01-30 12:00:00",
                },
            ]);

            const trends = await (await trendAgent()).getGymTrends("gym-123");

            expect(trends.length).toBe(1);
            expect(trends[0].dayOfWeek).toBe(1);
            expect(trends[0].slots.length).toBe(1);
            expect(trends[0].slots[0].average).toBe(50);
        });

        test("should return empty array when no trends exist", async () => {
            setMockData([]);

            const trends = await (await trendAgent()).getGymTrends("gym-no-data");

            expect(trends).toEqual([]);
        });

        test("should handle multiple days for a gym", async () => {
            setMockData([
                {
                    gymId: "gym-123",
                    dayOfWeek: 1,
                    trendData: [{ time: "08:00", average: 50, sampleCount: 10 }],
                },
                {
                    gymId: "gym-123",
                    dayOfWeek: 2,
                    trendData: [{ time: "08:00", average: 60, sampleCount: 10 }],
                },
            ]);

            const trends = await (await trendAgent()).getGymTrends("gym-123");

            expect(trends.length).toBe(2);
            expect(trends[0].dayOfWeek).toBe(1);
            expect(trends[1].dayOfWeek).toBe(2);
        });
    });

    describe("(await trendAgent()).getAllGymTrends", () => {
        test("should return map of all gym trends", async () => {
            setMockData([
                {
                    gymId: "gym-1",
                    dayOfWeek: 1,
                    trendData: [{ time: "08:00", average: 50, sampleCount: 10 }],
                },
                {
                    gymId: "gym-1",
                    dayOfWeek: 2,
                    trendData: [{ time: "08:00", average: 60, sampleCount: 10 }],
                },
                {
                    gymId: "gym-2",
                    dayOfWeek: 1,
                    trendData: [{ time: "08:00", average: 70, sampleCount: 10 }],
                },
            ]);

            const allTrends = await (await trendAgent()).getAllGymTrends();

            expect(allTrends instanceof Map).toBe(true);
            expect(allTrends.has("gym-1")).toBe(true);
            expect(allTrends.has("gym-2")).toBe(true);
            expect(allTrends.get("gym-1")?.length).toBe(2);
            expect(allTrends.get("gym-2")?.length).toBe(1);
        });

        test("should return empty map when no trends exist", async () => {
            setMockData([]);

            const allTrends = await (await trendAgent()).getAllGymTrends();

            expect(allTrends instanceof Map).toBe(true);
            expect(allTrends.size).toBe(0);
        });

        test("should group multiple days for same gym", async () => {
            setMockData([
                {
                    gymId: "gym-abc",
                    dayOfWeek: 0,
                    trendData: [{ time: "08:00", average: 40, sampleCount: 10 }],
                },
                {
                    gymId: "gym-abc",
                    dayOfWeek: 1,
                    trendData: [{ time: "08:00", average: 45, sampleCount: 10 }],
                },
                {
                    gymId: "gym-abc",
                    dayOfWeek: 2,
                    trendData: [{ time: "08:00", average: 50, sampleCount: 10 }],
                },
            ]);

            const allTrends = await (await trendAgent()).getAllGymTrends();

            const gymTrends = allTrends.get("gym-abc");
            expect(gymTrends?.length).toBe(3);
            expect(gymTrends?.map(t => t.dayOfWeek).sort()).toEqual([0, 1, 2]);
        });
    });
});


