import { observe } from "./metrics";

// Shared by all frontend workers hitting this API process. Only cache
// successful non-empty reads. Remove rejected promises before the next call.
export function readCache<T>(
	name: string,
	ttl: number,
	load: (id: string) => Promise<T[]>,
) {
	const entries = new Map<string, { expires: number; value: Promise<T[]> }>();
	return (id: string) => {
		const now = Date.now();
		const hit = entries.get(id);
		if (hit && hit.expires > now) {
			observe(`${name}.hit`);
			return hit.value;
		}
		observe(`${name}.miss`);
		for (const [key, entry] of entries)
			if (entry.expires <= now) entries.delete(key);
		const value = load(id);
		entries.set(id, { expires: now + ttl, value });
		const discard = () => {
			if (entries.get(id)?.value === value) entries.delete(id);
		};
		value.then((rows) => {
			if (!rows.length) discard();
		}, discard);
		return value;
	};
}
