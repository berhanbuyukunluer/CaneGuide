"""Small SQLite persistence layer for query and device acknowledgement logs."""

import os
import sqlite3
from datetime import datetime, timezone
from pathlib import Path
from typing import Optional


DEFAULT_DB_PATH = Path(__file__).resolve().parent.parent / "data" / "caneguide.sqlite3"


def database_path() -> Path:
    return Path(os.getenv("DATABASE_PATH", str(DEFAULT_DB_PATH))).expanduser()


def get_connection() -> sqlite3.Connection:
    path = database_path()
    path.parent.mkdir(parents=True, exist_ok=True)
    connection = sqlite3.connect(path, timeout=15)
    connection.row_factory = sqlite3.Row
    connection.execute("PRAGMA foreign_keys = ON")
    return connection


def initialize_database() -> None:
    with get_connection() as connection:
        connection.execute(
            """CREATE TABLE IF NOT EXISTS queries (
                request_id TEXT PRIMARY KEY,
                device_id TEXT NOT NULL,
                utc_capture_time TEXT NOT NULL,
                stt_text TEXT,
                llm_json TEXT,
                status TEXT NOT NULL,
                error_code TEXT,
                latency_ms INTEGER,
                device_ack_state TEXT,
                created_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP,
                updated_at TEXT NOT NULL DEFAULT CURRENT_TIMESTAMP
            )"""
        )


def create_query(request_id: str, device_id: str, utc_capture_time: datetime) -> bool:
    """Insert a processing row; return False when this request ID already exists."""
    try:
        with get_connection() as connection:
            connection.execute(
                """INSERT INTO queries
                   (request_id, device_id, utc_capture_time, status)
                   VALUES (?, ?, ?, 'processing')""",
                (request_id, device_id, utc_capture_time.astimezone(timezone.utc).isoformat()),
            )
        return True
    except sqlite3.IntegrityError:
        return False


def update_query(
    request_id: str,
    *,
    stt_text: Optional[str] = None,
    llm_json: Optional[str] = None,
    status: str,
    error_code: Optional[str] = None,
    latency_ms: Optional[int] = None,
) -> None:
    with get_connection() as connection:
        connection.execute(
            """UPDATE queries SET stt_text = ?, llm_json = ?, status = ?,
               error_code = ?, latency_ms = ?, updated_at = CURRENT_TIMESTAMP
               WHERE request_id = ?""",
            (stt_text, llm_json, status, error_code, latency_ms, request_id),
        )


def record_device_status(request_id: str, state: str, error_code: Optional[str]) -> bool:
    with get_connection() as connection:
        cursor = connection.execute(
            """UPDATE queries SET device_ack_state = ?,
               error_code = COALESCE(?, error_code), updated_at = CURRENT_TIMESTAMP
               WHERE request_id = ?""",
            (state, error_code, request_id),
        )
        return cursor.rowcount > 0
