const counters = new Map<
	string,
	{ calls: number; totalMs: number; maxMs: number }
>();
export function observe(name: string, ms = 0) {
	const value = counters.get(name) ?? { calls: 0, totalMs: 0, maxMs: 0 };
	value.calls++;
	value.totalMs += ms;
	value.maxMs = Math.max(value.maxMs, ms);
	counters.set(name, value);
}
export const metrics = () =>
	Object.fromEntries(
		[...counters].map(([name, value]) => [
			name,
			{
				calls: value.calls,
				averageMs: Math.round(value.totalMs / value.calls),
				maxMs: Math.round(value.maxMs),
			},
		]),
	);
