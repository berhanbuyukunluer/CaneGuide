import base64
import json
import sqlite3
import wave
from datetime import datetime, timezone
from io import BytesIO

import pytest
from fastapi.testclient import TestClient

from app.main import app


TOKEN = "r4-test-device-token"
# A small JPEG fixture. The API checks the JPEG signature; keeping it inline
# avoids depending on an image library in the test environment.
JPEG_BYTES = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAAAQABAAD/2wBDAP//////////////////////////////////////////////////////////////////////////////////////"
    "2wBDAf//////////////////////////////////////////////////////////////////////////////////////wAARCAABAAEDASIAAhEBAxEB/8QAFQABAQAAAAAAAAAAAAAAAAAAAAX/"
    "xAAUEAEAAAAAAAAAAAAAAAAAAAAA/9oADAMBAAIQAxAAAAGZAP/EABQQAQAAAAAAAAAAAAAAAAAAAAD/2gAIAQEAAT8A"
    "f//EABQRAQAAAAAAAAAAAAAAAAAAAAD/2gAIAQMBAT8Af//EABQRAQAAAAAAAAAAAAAAAAAAAAD/2gAIAQIBAT8Af//Z"
)


@pytest.fixture
def client(tmp_path, monkeypatch):
    monkeypatch.setenv("DEVICE_API_TOKEN", TOKEN)
    monkeypatch.setenv("MOCK_MODE", "true")
    monkeypatch.setenv("SAVE_DEBUG_IMAGES", "false")
    monkeypatch.setenv("DATABASE_PATH", str(tmp_path / "r4.sqlite3"))
    monkeypatch.setenv("AUDIO_OUTPUT_DIR", str(tmp_path / "audio"))
    with TestClient(app) as test_client:
        yield test_client


def post_query(client, request_id="r4-request-001", *, image=JPEG_BYTES):
    return client.post(
        "/v1/query",
        headers={"X-Device-Token": TOKEN},
        data={
            "device_id": "r4-test-device",
            "request_id": request_id,
            "utc_capture_time": datetime.now(timezone.utc).isoformat(),
            "text_override": "Önümde ne var?",
        },
        files={"image": ("frame.jpg", image, "image/jpeg")},
    )


def test_r4_01_valid_query_returns_strict_json_and_logs_sqlite(client, tmp_path):
    response = post_query(client)

    assert response.status_code == 200
    payload = response.json()
    assert set(payload["result"]) == {"answer_text", "needs_new_frame", "clarification"}
    assert isinstance(payload["result"]["answer_text"], str)
    assert 0 < len(payload["result"]["answer_text"]) <= 350
    assert isinstance(payload["result"]["needs_new_frame"], bool)
    assert payload["result"]["clarification"] is None or isinstance(payload["result"]["clarification"], str)

    with sqlite3.connect(tmp_path / "r4.sqlite3") as connection:
        row = connection.execute(
            "SELECT device_id, stt_text, llm_json, status FROM queries WHERE request_id = ?",
            ("r4-request-001",),
        ).fetchone()
    assert row is not None
    assert row[0] == "r4-test-device"
    assert row[1] == "Önümde ne var?"
    assert set(json.loads(row[2])) == {"answer_text", "needs_new_frame", "clarification"}
    assert row[3] == "completed"


@pytest.mark.parametrize("headers", [{}, {"X-Device-Token": "wrong-token"}])
def test_r4_02_missing_or_invalid_token_is_rejected(client, headers):
    response = client.post(
        "/v1/query",
        headers=headers,
        data={
            "device_id": "r4-test-device",
            "request_id": "r4-unauthorized",
            "utc_capture_time": datetime.now(timezone.utc).isoformat(),
            "text_override": "Önümde ne var?",
        },
        files={"image": ("frame.jpg", JPEG_BYTES, "image/jpeg")},
    )
    assert response.status_code in (401, 403)


def test_r4_03_duplicate_request_id_returns_conflict(client):
    first = post_query(client, "r4-duplicate")
    second = post_query(client, "r4-duplicate")

    assert first.status_code == 200
    assert second.status_code == 409
    assert second.json()["detail"]["error_code"] == "DUPLICATE_REQUEST_ID"


@pytest.mark.parametrize("image", [b"not a JPEG file", b"\xff\xd8\xff\xd9"])
def test_r4_04_invalid_image_is_rejected(client, image):
    response = post_query(client, "r4-bad-image", image=image)

    assert response.status_code in (400, 422)
    assert response.json()["detail"]["error_code"] == "INVALID_IMAGE_FORMAT"


def test_r4_05_generated_audio_download_is_16khz_wav(client):
    request_id = "r4-audio-download"
    query_response = post_query(client, request_id)
    assert query_response.status_code == 200

    response = client.get(
        f"/v1/audio/{request_id}.wav",
        headers={"X-Device-Token": TOKEN},
    )
    assert response.status_code == 200
    with wave.open(BytesIO(response.content), "rb") as wav_file:
        assert wav_file.getframerate() == 16000
        assert wav_file.getnchannels() == 1
        assert wav_file.getsampwidth() == 2


def test_r4_06_played_status_is_saved_to_sqlite(client, tmp_path):
    request_id = "r4-status-played"
    assert post_query(client, request_id).status_code == 200

    response = client.post(
        "/v1/status",
        json={"request_id": request_id, "state": "played", "error_code": None},
    )
    assert response.status_code == 200
    assert response.json()["ack"] is True

    with sqlite3.connect(tmp_path / "r4.sqlite3") as connection:
        row = connection.execute(
            "SELECT device_ack_state FROM queries WHERE request_id = ?", (request_id,)
        ).fetchone()
    assert row == ("played",)
