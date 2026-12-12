// Never load deployment credentials or call external services in unit tests.
for (const key of Object.keys(process.env)) {
	if (
		/^(POCKETBASE_|TELEGRAM_|SCRAPE_|DATABASE_URL|MYSQL_|ADMIN_TOKEN)/.test(key)
	)
		process.env[key] = "";
}
process.env.SCRAPE_TOKEN = "test-only";
process.env.POCKETBASE_URL = "http://127.0.0.1:1";
globalThis.fetch = (async () => {
	throw new Error("Unexpected test network request");
}) as unknown as typeof fetch;
process.env.SNAPSHOT_LOG_PATH = "/dev/null";
