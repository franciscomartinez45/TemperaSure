"""Restore the committed history into a new Node-RED data volume only."""

import os
import sqlite3
import sys
import tempfile
from pathlib import Path


def restore(source: Path, destination: Path) -> bool:
    if destination.exists():
        return False

    descriptor, temporary_name = tempfile.mkstemp(
        prefix=".temperasure-seed-", suffix=".sqlite", dir=destination.parent
    )
    os.close(descriptor)
    temporary = Path(temporary_name)
    try:
        database = sqlite3.connect(temporary)
        try:
            database.executescript(source.read_text())
            if database.execute("PRAGMA integrity_check").fetchone()[0] != "ok":
                raise RuntimeError("Seed database failed its integrity check")
        finally:
            database.close()

        try:
            os.link(temporary, destination)
            return True
        except FileExistsError:
            return False
    finally:
        temporary.unlink(missing_ok=True)


if __name__ == "__main__":
    if restore(Path(sys.argv[1]), Path(sys.argv[2])):
        print("Restored committed TemperaSure history into the new data volume")
