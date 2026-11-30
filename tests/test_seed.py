import sqlite3
import tempfile
import unittest
from pathlib import Path

from nodered.restore_seed import restore


ROOT = Path(__file__).resolve().parents[1]
SEED = ROOT / "nodered/data/temperasure-history.sql"


class SeedTest(unittest.TestCase):
    def test_fresh_volume_gets_history_without_live_connection(self):
        with tempfile.TemporaryDirectory() as directory:
            destination = Path(directory) / "temperasure.sqlite"
            self.assertTrue(restore(SEED, destination))
            with sqlite3.connect(destination) as db:
                self.assertEqual(db.execute("PRAGMA integrity_check").fetchone()[0], "ok")
                self.assertEqual(db.execute("SELECT COUNT(*) FROM readings").fetchone()[0], 1227)
                self.assertEqual(db.execute("SELECT COUNT(*) FROM alarm_events").fetchone()[0], 14)
                self.assertEqual(db.execute("SELECT COUNT(*) FROM connection_state").fetchone()[0], 0)
                self.assertEqual(
                    db.execute("SELECT COUNT(*) FROM dashboard_connection_state").fetchone()[0], 0
                )
            before = destination.read_bytes()
            self.assertFalse(restore(SEED, destination))
            self.assertEqual(destination.read_bytes(), before)

    def test_existing_database_is_never_replaced(self):
        with tempfile.TemporaryDirectory() as directory:
            destination = Path(directory) / "temperasure.sqlite"
            with sqlite3.connect(destination) as db:
                db.execute("CREATE TABLE existing(value TEXT)")
                db.execute("INSERT INTO existing VALUES('keep')")
            self.assertFalse(restore(SEED, destination))
            with sqlite3.connect(destination) as db:
                self.assertEqual(db.execute("SELECT value FROM existing").fetchone()[0], "keep")


if __name__ == "__main__":
    unittest.main()
