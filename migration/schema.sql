CREATE TABLE IF NOT EXISTS tracker_snapshot (
  captured timestamptz PRIMARY KEY,
  payload jsonb NOT NULL
);
CREATE TABLE IF NOT EXISTS tracker_reading (
  gym_id text NOT NULL,
  captured timestamptz NOT NULL,
  members integer NOT NULL CHECK(members >= 0),
  percentage double precision,
  PRIMARY KEY (gym_id, captured)
);
CREATE INDEX IF NOT EXISTS tracker_time ON tracker_reading(captured);
CREATE TABLE IF NOT EXISTS tracker_trends (
  gym_id text PRIMARY KEY,
  payload jsonb NOT NULL,
  updated timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS tracker_gym (
  id text PRIMARY KEY,
  name text NOT NULL,
  state text NOT NULL DEFAULT 'Unknown',
  area_size integer NOT NULL DEFAULT 0,
  address text NOT NULL DEFAULT '',
  postcode integer NOT NULL DEFAULT 0,
  active boolean NOT NULL DEFAULT true,
  timezone text NOT NULL DEFAULT 'Australia/Perth',
  longitude double precision NOT NULL DEFAULT 0,
  latitude double precision NOT NULL DEFAULT 0,
  squat_racks integer NOT NULL DEFAULT 0,
  last_updated timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS tracker_state (
  key text PRIMARY KEY,
  value jsonb NOT NULL,
  updated_at timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE IF NOT EXISTS tracker_announcement (
  id text PRIMARY KEY,
  title text NOT NULL,
  slug text NOT NULL UNIQUE,
  content text NOT NULL,
  category text NOT NULL,
  status text NOT NULL DEFAULT 'draft',
  published_at timestamptz,
  summary text NOT NULL DEFAULT '',
  created_at timestamptz NOT NULL DEFAULT now(),
  updated_at timestamptz NOT NULL DEFAULT now()
);
