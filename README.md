# Revo Tracker API

The default Docker image starts the [Blood executable](native/app/main.blood)
on port 3001. Blood handles CLI options, job intervals, routing, portal
counter parsing, gym selection, snapshot construction, trends, replay and
repair scoring. The [C++ library](native/server.cpp) runs the HTTP listener,
job threads and admin handlers. It also coordinates authentication, network
requests, gym detail extraction, database operations and file persistence.
The image requires neither Bun nor Node.js.

## Run

Set the PocketBase and Revo credentials in a local `.env` file using
`.env.example` as a reference. Run only one scheduler against each database.

```sh
docker compose up --build -d
curl -fsS http://localhost:3001/
```

To test the service without connecting it to a database or running any jobs,
build the image and run the health endpoint with scheduling disabled.

```sh
docker build -t revo-native .
docker run --rm -p 127.0.0.1:3001:3001 -e SCHEDULER_ENABLED=0 revo-native
```

The build runs the Blood release tests and an offline integration suite against
local HTTP fixtures. See [native operations](native/README.md) for settings,
maintenance and compatibility notes. The TypeScript implementation is retained
for regression testing and rollback via `docker build -f Dockerfile.bun .`.
