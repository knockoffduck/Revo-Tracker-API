FROM oven/bun:1.4.4
WORKDIR /app
COPY package.json bun.lockb ./
RUN bun install --production --frozen-lockfile
COPY migration/ ./migration/
USER bun
CMD ["bun","migration/server.ts"]
