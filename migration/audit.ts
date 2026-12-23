import type { SQL } from "bun";
import {
  analyzeGymDropouts,
  buildTrendDaysFromLookup,
  confidencePassesThreshold,
  getAuditLocalTime,
  type AuditGym,
  type AuditRow,
  type AuditRunResult,
  type ConfidenceLevel,
  type RepairProposal,
} from "./lib/statAudit";
import { stateGet, stateSet } from "./db";

export type AuditOptions = {
  apply?: boolean;
  gym?: string;
  from?: string;
  to?: string;
  minScore?: number;
  confidence?: "high" | "medium" | "all";
  verbose?: boolean;
};

export type AuditReport = {
  filename: string;
  generatedAt: string;
  mode: "dry-run" | "apply";
  filters: {
    gym: string | null;
    from: string | null;
    to: string | null;
    minScore: number;
    confidence: "high" | "medium" | "all";
  };
  summary: AuditRunResult["summary"];
  proposals: RepairProposal[];
};

function calculateGymRatios(size: number, count: number) {
  if (size <= 0 || count <= 0) return { memberRatio: 0, percentage: 0 };
  return {
    memberRatio: size / count,
    percentage: Math.min((count / (size / 10)) * 100, 100),
  };
}

const emptySummary = (): AuditRunResult["summary"] => ({
  gymsScanned: 0,
  daysScanned: 0,
  rowsInspected: 0,
  suspiciousZerosFound: 0,
  fixesProposed: 0,
  fixesApplied: 0,
  rowsSkipped: 0,
});

export async function runAudit(db: SQL, input: AuditOptions = {}): Promise<AuditReport> {
  const options = {
    apply: Boolean(input.apply),
    gym: input.gym?.trim() || null,
    from: input.from?.trim() || null,
    to: input.to?.trim() || null,
    minScore: Number.isFinite(Number(input.minScore)) ? Number(input.minScore) : 30,
    confidence: (input.confidence ?? "high") as "high" | "medium" | "all",
    verbose: Boolean(input.verbose),
  };
  if (!["high", "medium", "all"].includes(options.confidence))
    throw Error(`Unsupported confidence value: ${options.confidence}`);
  if (!/^(\d{4}-\d\d-\d\d)?$/.test(options.from ?? ""))
    throw Error("Invalid from date");
  if (!/^(\d{4}-\d\d-\d\d)?$/.test(options.to ?? ""))
    throw Error("Invalid to date");

  const gymRows = await db`
    SELECT id,name,timezone,area_size FROM tracker_gym ORDER BY name`;
  const norm = (value: string) => value.trim().toLowerCase();
  const gyms: AuditGym[] = (gymRows as any[])
    .map((row: any): AuditGym => ({
      id: String(row.id),
      name: String(row.name),
      timezone: String(row.timezone || "Australia/Perth"),
      areaSize: Number(row.area_size || 0),
    }))
    .filter((gym: AuditGym) =>
      !options.gym
        ? true
        : gym.id.toLowerCase() === norm(options.gym) ||
          gym.name.toLowerCase().includes(norm(options.gym)),
    );
  if (!gyms.length) throw Error("No gyms matched the provided filters");

  const gymIds = gyms.map((gym) => gym.id);
  const fromStamp = options.from
    ? new Date(Date.parse(`${options.from}T00:00:00Z`) - 86400000).toISOString()
    : null;
  const toStamp = options.to
    ? new Date(Date.parse(`${options.to}T23:59:59.999Z`) + 86400000).toISOString()
    : null;
  const rows = await db`
    SELECT r.gym_id, r.captured, r.members, r.percentage, g.name AS gym_name, g.timezone, g.area_size
    FROM tracker_reading r
    JOIN tracker_gym g ON g.id = r.gym_id
    WHERE r.gym_id = ANY(${gymIds}::text[])
      AND (${fromStamp}::timestamptz IS NULL OR r.captured >= ${fromStamp}::timestamptz)
      AND (${toStamp}::timestamptz IS NULL OR r.captured <= ${toStamp}::timestamptz)
    ORDER BY r.gym_id, r.captured`;
  const trendRows = await db`
    SELECT gym_id,payload FROM tracker_trends WHERE gym_id = ANY(${gymIds}::text[])`;

  const rowsByGym = new Map<string, AuditRow[]>();
  for (const row of rows) {
    const created =
      row.captured instanceof Date ? row.captured.toISOString() : String(row.captured);
    if (
      !(
        !options.from && !options.to
          ? true
          : (() => {
              const local = getAuditLocalTime(created, String(row.timezone)).localDate;
              return (
                (!options.from || local >= options.from) &&
                (!options.to || local <= options.to)
              );
            })()
      )
    )
      continue;
    const count = Number(row.members);
    const { memberRatio, percentage } = calculateGymRatios(Number(row.area_size), count);
    const list = rowsByGym.get(String(row.gym_id)) ?? [];
    list.push({
      id: `${row.gym_id}|${created}`,
      gymId: String(row.gym_id),
      gymName: String(row.gym_name),
      created,
      count,
      ratio: memberRatio,
      percentage: row.percentage == null ? percentage : Number(row.percentage),
    });
    rowsByGym.set(String(row.gym_id), list);
  }
  const trendsByGym = new Map<string, Array<{ dayOfWeek: number; slots: any[] }>>();
  for (const row of trendRows) {
    const payload = Array.isArray(row.payload) ? row.payload : [];
    trendsByGym.set(
      String(row.gym_id),
      payload.map((day: any) => ({
        dayOfWeek: Number(day.dayOfWeek),
        slots: Array.isArray(day.slots) ? day.slots : [],
      })),
    );
  }

  let summary = emptySummary();
  const proposals: RepairProposal[] = [];
  for (const gym of gyms) {
    const gymRowsForAudit = rowsByGym.get(gym.id) ?? [];
    const trends = buildTrendDaysFromLookup(trendsByGym.get(gym.id) ?? []);
    const result = analyzeGymDropouts(gym, gymRowsForAudit, trends, {
      minScore: options.minScore,
    });
    const accepted = result.proposals.filter((proposal) =>
      confidencePassesThreshold(proposal.confidence, options.confidence),
    );
    proposals.push(...accepted);
    summary = {
      gymsScanned: summary.gymsScanned + 1,
      daysScanned: summary.daysScanned + result.summary.daysScanned,
      rowsInspected: summary.rowsInspected + result.summary.rowsInspected,
      suspiciousZerosFound:
        summary.suspiciousZerosFound + result.summary.suspiciousZerosFound,
      fixesProposed: summary.fixesProposed + accepted.length,
      fixesApplied: summary.fixesApplied,
      rowsSkipped: summary.rowsSkipped + result.summary.rowsSkipped,
    };
    if (options.verbose) console.log(`[StatAudit] Scanned ${gym.name}: ${accepted.length} proposal(s)`);
  }

  if (options.apply && proposals.length) {
    await db.begin(async (tx) => {
      for (const proposal of proposals) {
        await tx`UPDATE tracker_reading SET members=${proposal.repairedCount}, percentage=${proposal.repairedPercentage}
          WHERE gym_id=${proposal.gymId} AND captured=${proposal.utcTimestamp}::timestamptz`;
      }
    });
    summary.fixesApplied = proposals.length;
  }

  const generatedAt = new Date().toISOString();
  const filename = `stat-audit-${generatedAt.replace(/[:.]/g, "-")}.json`;
  const report: AuditReport = {
    filename,
    generatedAt,
    mode: options.apply ? "apply" : "dry-run",
    filters: {
      gym: options.gym,
      from: options.from,
      to: options.to,
      minScore: options.minScore,
      confidence: options.confidence,
    },
    summary,
    proposals,
  };
  const existing = (await stateGet<AuditReport[]>(db, "audit_reports")) ?? [];
  await stateSet(db, "audit_reports", [report, ...existing].slice(0, 50));
  console.log(
    `[StatAudit] ${report.mode}: gyms=${summary.gymsScanned} rows=${summary.rowsInspected} suspicious=${summary.suspiciousZerosFound} proposed=${summary.fixesProposed} applied=${summary.fixesApplied}`,
  );
  return report;
}

export async function listAuditReports(db: SQL) {
  const reports = (await stateGet<AuditReport[]>(db, "audit_reports")) ?? [];
  return reports.map((report) => ({
    filename: report.filename,
    generatedAt: report.generatedAt,
    mode: report.mode,
    summary: report.summary,
    proposalCount: report.proposals.length,
  }));
}

export async function getAuditReport(db: SQL, filename: string) {
  const reports = (await stateGet<AuditReport[]>(db, "audit_reports")) ?? [];
  return reports.find((report) => report.filename === filename) ?? null;
}
