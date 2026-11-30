import json
import sqlite3
import unittest
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
FLOW = json.loads((ROOT / "nodered/flows.json").read_text())


class HistoryTest(unittest.TestCase):
    def setUp(self):
        self.db = sqlite3.connect(":memory:")
        self.db.executescript((ROOT / "nodered/schema.sql").read_text())
        self.insert = next(n["sql"] for n in FLOW if n.get("name") == "Save reading prepared")

    def add(self, seq, status, temp, minute):
        params = {
            "device": "ts-01", "boot": "AAAABBBBCCCCDDDD", "seq": seq,
            "ts": f"2026-11-19T00:{minute:02d}:00Z", "temp": temp,
            "status": status, "low": 20, "high": 26.667,
            "buffered": 0, "sim": 0, "rssi": -50, "uptime": minute * 60,
            "dropped": 0,
        }
        self.db.execute(self.insert, params)

    def test_alarm_history_and_duplicate(self):
        self.add(1, "ok", 22, 1)
        self.add(2, "alarm", 27, 2)
        self.add(3, "alarm", 28, 3)
        self.add(3, "alarm", 28, 3)  # lost ACK: same reading arrives twice
        self.add(4, "ok", 22, 4)
        self.assertEqual(self.db.execute("SELECT COUNT(*) FROM readings").fetchone()[0], 4)
        self.assertEqual(
            self.db.execute("SELECT kind, peak_temp_c, duration_s FROM alarm_events").fetchall(),
            [("alarm", 28.0, 120.0)],
        )

    def test_fault_and_simulation(self):
        self.add(1, "fault", None, 1)
        self.add(2, "ok", 22, 2)
        self.db.execute(
            self.insert,
            {"device": "ts-01", "boot": "AAAABBBBCCCCDDDD", "seq": 3,
             "ts": "2026-11-19T00:03:00Z", "temp": 30, "status": "alarm",
             "low": 20, "high": 26.667, "buffered": 0, "sim": 1,
             "rssi": -50, "uptime": 180, "dropped": 0},
        )
        self.assertEqual(
            self.db.execute("SELECT kind, end_ts FROM alarm_events").fetchall(),
            [("fault", "2026-11-19T00:02:00Z")],
        )

    def test_flow_references_exist(self):
        ids = {n["id"] for n in FLOW}
        self.assertEqual(len(ids), len(FLOW))
        for node in FLOW:
            for outputs in node.get("wires", []):
                for target in outputs:
                    self.assertIn(target, ids, f"{node.get('name')} -> {target}")

    def test_offline_event_and_recovery(self):
        sql = {n.get("name"): n.get("sql") for n in FLOW}
        for state, minute in [("online", 1), ("offline", 2), ("online", 5)]:
            params = {"device": "ts-01", "state": state,
                      "when": f"2026-11-19T00:{minute:02d}:00Z"}
            self.db.execute(sql["Save connection state"], params)
            self.db.execute(sql["Close offline event"], params)
            self.db.execute(sql["Open offline event"], params)
        self.assertEqual(
            self.db.execute("SELECT kind,duration_s FROM alarm_events").fetchall(),
            [("offline", 180)],
        )

    def test_dashboard_statistics_and_chart_limit(self):
        self.add(1, "ok", 22, 1)
        self.add(2, "alarm", 28, 2)
        sql = {n.get("name"): n.get("sql") for n in FLOW}
        stats = self.db.execute(sql["Read dashboard v2 statistics"], {"since": None}).fetchone()
        self.assertEqual(stats, (2, 22.0, 28.0, 25.0, 1))
        chart = self.db.execute(sql["Read dashboard v2 chart"], {"since": None}).fetchall()
        self.assertEqual(len(chart), 2)

    def test_dashboard_decimation_keeps_extremes_and_gaps(self):
        rows = []
        for seq in range(1, 1502):
            minute = seq // 6 + (10 if seq >= 751 else 0)
            second = (seq % 6) * 10
            temp = 29.0 if seq == 900 else 18.0 if seq == 1100 else 22.0
            rows.append(("ts-01", "BOOT", seq,
                         f"2026-11-19T{minute // 60:02d}:{minute % 60:02d}:{second:02d}Z",
                         temp, "ok", 20.0, 26.667, 0, 0))
        self.db.executemany(
            "INSERT INTO readings(device_id,boot_id,seq,sample_ts,temp_c,status,low_c,high_c,buffered,sim) VALUES(?,?,?,?,?,?,?,?,?,?)",
            rows,
        )
        sql = next(n["sql"] for n in FLOW if n.get("name") == "Read dashboard v2 chart")
        chart = self.db.execute(sql, {"since": None}).fetchall()
        self.assertLessEqual(len(chart), 1200)
        self.assertIn(29.0, [r[1] for r in chart])
        self.assertIn(18.0, [r[1] for r in chart])
        self.assertGreater(len({r[2] for r in chart}), 1)

    def test_dashboard_keeps_legacy_ten_minute_series(self):
        minutes = list(range(0, 80, 10)) + [160, 170]
        rows = [("ts-01", "LEGACY", seq,
                 f"2026-11-19T{minute // 60:02d}:{minute % 60:02d}:00Z",
                 22.0, "ok", 20.0, 26.667, 0, 0)
                for seq, minute in enumerate(minutes, 1)]
        self.db.executemany(
            "INSERT INTO readings(device_id,boot_id,seq,sample_ts,temp_c,status,low_c,high_c,buffered,sim) VALUES(?,?,?,?,?,?,?,?,?,?)",
            rows,
        )
        sql = next(n["sql"] for n in FLOW if n.get("name") == "Read dashboard v2 chart")
        chart = self.db.execute(sql, {"since": None}).fetchall()
        self.assertEqual([r[2] for r in chart], [0] * 8 + [1] * 2)

    def test_dashboard_state_keeps_last_connected_time(self):
        save_state = next(n["sql"] for n in FLOW
                          if n.get("name") == "Save dashboard connection state")
        for state, minute in [("online", 1), ("offline", 2)]:
            self.db.execute(
                save_state,
                {"device": "ts-01", "state": state,
                 "when": f"2026-11-19T00:{minute:02d}:00Z"},
            )
        self.assertEqual(
            self.db.execute(
                "SELECT state,last_connected_ts FROM dashboard_connection_state "
                "WHERE device_id='ts-01'"
            ).fetchone(),
            ("offline", "2026-11-19T00:01:00Z"),
        )
        self.db.execute(
            save_state,
            {"device": "ts-01", "state": "online",
             "when": "2026-11-19T00:05:00Z"},
        )
        self.assertEqual(
            self.db.execute(
                "SELECT state,changed_ts,last_connected_ts "
                "FROM dashboard_connection_state WHERE device_id='ts-01'"
            ).fetchone(),
            ("online", "2026-11-19T00:05:00Z", "2026-11-19T00:05:00Z"),
        )

    def test_dashboard_state_migrates_existing_connection(self):
        self.db.execute("DROP TABLE dashboard_connection_state")
        self.db.execute(
            "INSERT INTO connection_state(device_id,state,changed_ts) "
            "VALUES('ts-01','offline','2026-11-19T00:10:00Z')"
        )
        self.db.execute(
            "INSERT INTO alarm_events(device_id,kind,start_ts,end_ts) "
            "VALUES('ts-01','offline','2026-11-19T00:05:00Z','2026-11-19T00:08:00Z')"
        )
        self.db.executescript((ROOT / "nodered/schema.sql").read_text())
        self.assertEqual(
            self.db.execute(
                "SELECT state,last_connected_ts FROM dashboard_connection_state "
                "WHERE device_id='ts-01'"
            ).fetchone(),
            ("offline", "2026-11-19T00:08:00Z"),
        )


if __name__ == "__main__":
    unittest.main()
