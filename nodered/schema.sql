CREATE TABLE IF NOT EXISTS readings (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id TEXT NOT NULL,
  boot_id TEXT NOT NULL,
  seq INTEGER NOT NULL,
  sample_ts TEXT,
  received_ts TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ','now')),
  temp_c REAL,
  status TEXT NOT NULL,
  low_c REAL NOT NULL,
  high_c REAL NOT NULL,
  buffered INTEGER NOT NULL,
  sim INTEGER NOT NULL,
  rssi INTEGER,
  uptime_s INTEGER,
  dropped INTEGER NOT NULL DEFAULT 0,
  UNIQUE(device_id, boot_id, seq)
);
CREATE INDEX IF NOT EXISTS readings_time ON readings(device_id, sample_ts);

CREATE TABLE IF NOT EXISTS alarm_events (
  id INTEGER PRIMARY KEY AUTOINCREMENT,
  device_id TEXT NOT NULL,
  kind TEXT NOT NULL CHECK(kind IN ('alarm','fault','offline')),
  start_ts TEXT NOT NULL,
  end_ts TEXT,
  peak_temp_c REAL,
  duration_s INTEGER,
  start_boot_id TEXT,
  start_seq INTEGER,
  UNIQUE(device_id, kind, start_boot_id, start_seq)
);
CREATE INDEX IF NOT EXISTS alarm_events_active ON alarm_events(device_id, kind, end_ts);

CREATE TABLE IF NOT EXISTS connection_state (
  device_id TEXT PRIMARY KEY,
  state TEXT NOT NULL,
  changed_ts TEXT NOT NULL
);

CREATE TABLE IF NOT EXISTS dashboard_connection_state (
  device_id TEXT PRIMARY KEY,
  state TEXT NOT NULL CHECK(state IN ('online','offline')),
  changed_ts TEXT NOT NULL,
  last_connected_ts TEXT
);

INSERT OR IGNORE INTO dashboard_connection_state
  (device_id, state, changed_ts, last_connected_ts)
SELECT cs.device_id, cs.state, cs.changed_ts,
       CASE WHEN cs.state = 'online' THEN cs.changed_ts
            ELSE (SELECT end_ts FROM alarm_events
                   WHERE device_id = cs.device_id AND kind = 'offline'
                     AND end_ts IS NOT NULL
                   ORDER BY id DESC LIMIT 1)
       END
  FROM connection_state AS cs;

CREATE TRIGGER IF NOT EXISTS reading_alarm_history AFTER INSERT ON readings
WHEN NEW.sim = 0
BEGIN
  UPDATE alarm_events
     SET end_ts = COALESCE(NEW.sample_ts, NEW.received_ts),
         duration_s = MAX(0, ROUND((julianday(COALESCE(NEW.sample_ts, NEW.received_ts)) - julianday(start_ts)) * 86400))
   WHERE device_id = NEW.device_id AND kind IN ('alarm','fault')
     AND end_ts IS NULL AND kind <> NEW.status;

  INSERT INTO alarm_events(device_id,kind,start_ts,peak_temp_c,start_boot_id,start_seq)
  SELECT NEW.device_id, NEW.status, COALESCE(NEW.sample_ts, NEW.received_ts),
         NEW.temp_c, NEW.boot_id, NEW.seq
   WHERE NEW.status IN ('alarm','fault')
     AND NOT EXISTS (
       SELECT 1 FROM alarm_events
        WHERE device_id=NEW.device_id AND kind=NEW.status AND end_ts IS NULL
     );

  UPDATE alarm_events
     SET peak_temp_c = CASE
           WHEN NEW.temp_c IS NULL THEN peak_temp_c
           WHEN peak_temp_c IS NULL OR NEW.temp_c > peak_temp_c THEN NEW.temp_c
           ELSE peak_temp_c END
   WHERE device_id=NEW.device_id AND kind=NEW.status
     AND kind IN ('alarm','fault') AND end_ts IS NULL;
END;
