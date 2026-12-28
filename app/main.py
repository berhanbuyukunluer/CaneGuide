"""FastAPI application for the CaneGuide AI device API."""

import hmac
import html
import json
import logging
import math
import os
import re
import shutil
import sqlite3
import struct
import tempfile
import time
import wave
from contextlib import asynccontextmanager, closing
from pathlib import Path
from typing import Optional

from fastapi import FastAPI, File, Form, Header, HTTPException, UploadFile
from fastapi.responses import FileResponse, HTMLResponse
from starlette.concurrency import run_in_threadpool
from dotenv import load_dotenv

load_dotenv(dotenv_path=Path(__file__).resolve().parent.parent / ".env")

logger = logging.getLogger(__name__)

from app import database
from app.schemas import DeviceStatusRequest, QueryRequest
from app.services.pipeline import PipelineError, run_pipeline


MAX_IMAGE_BYTES = 12 * 1024 * 1024
MAX_AUDIO_BYTES = 20 * 1024 * 1024
DEFAULT_AUDIO_DIR = Path(__file__).resolve().parent.parent / "data" / "audio"
PROJECT_ROOT = Path(__file__).resolve().parent.parent
NO_STORE = {"Cache-Control": "no-store"}


@asynccontextmanager
async def lifespan(_: FastAPI):
    database.initialize_database()
    Path(os.getenv("AUDIO_OUTPUT_DIR", str(DEFAULT_AUDIO_DIR))).expanduser().mkdir(parents=True, exist_ok=True)
    yield


app = FastAPI(title="CaneGuide AI API", version="1.0.0", lifespan=lifespan)


def _newest_wav(directory: Path) -> Optional[Path]:
    try:
        return max(
            (path for path in directory.glob("*.wav") if path.is_file()),
            key=lambda path: path.stat().st_mtime_ns,
            default=None,
        )
    except OSError:
        return None


def _debug_media_path(kind: str) -> Optional[Path]:
    if kind == "image":
        path = PROJECT_ROOT / "debug_latest.jpg"
        return path if path.is_file() else None
    if kind == "mic":
        path = PROJECT_ROOT / "debug_latest.wav"
        return path if path.is_file() else _newest_wav(PROJECT_ROOT / "debug_audio")
    path = PROJECT_ROOT / "son_yanit.wav"
    audio_dir = Path(os.getenv("AUDIO_OUTPUT_DIR", str(DEFAULT_AUDIO_DIR))).expanduser()
    return path if path.is_file() else _newest_wav(audio_dir)


def _debug_file(kind: str, media_type: str) -> FileResponse:
    path = _debug_media_path(kind)
    if path is None:
        raise HTTPException(status_code=404, detail="Henüz kayıt yok", headers=NO_STORE)
    return FileResponse(path, media_type=media_type, headers=NO_STORE)


@app.get("/debug/latest-image")
def debug_latest_image():
    return _debug_file("image", "image/jpeg")


@app.get("/debug/latest-mic")
def debug_latest_mic():
    return _debug_file("mic", "audio/wav")


@app.get("/debug/latest-answer")
def debug_latest_answer():
    return _debug_file("answer", "audio/wav")


@app.get("/debug", response_class=HTMLResponse)
def debug_page():
    rows = []
    try:
        if database.database_path().is_file():
            with closing(database.get_connection()) as connection:
                rows = connection.execute(
                    "SELECT request_id, stt_text, llm_json, status FROM queries "
                    "ORDER BY created_at DESC, rowid DESC LIMIT 5"
                ).fetchall()
    except (OSError, sqlite3.Error):
        logger.warning("Debug query records could not be read", exc_info=True)

    table_rows = []
    for row in rows:
        try:
            answer = json.loads(row["llm_json"] or "{}")
        except (TypeError, ValueError):
            answer = {}
        answer_text = answer.get("answer_text", "") if isinstance(answer, dict) else ""
        values = (row["request_id"], row["stt_text"], answer_text, row["status"])
        table_rows.append("<tr>" + "".join(f"<td>{html.escape(str(value or ''))}</td>" for value in values) + "</tr>")
    table_content = "".join(table_rows) or '<tr><td colspan="4">Henüz kayıt yok</td></tr>'
    timestamp = time.time_ns()

    def media(kind: str, tag: str) -> str:
        if _debug_media_path(kind) is None:
            return '<p class="empty">Henüz kayıt yok</p>'
        source = f"/debug/latest-{kind}?t={timestamp}"
        if tag == "img":
            return f'<img src="{source}" alt="Son kamera görüntüsü">'
        return f'<audio controls preload="none" src="{source}"></audio>'

    page = f"""<!doctype html>
<html lang="tr"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>CaneGuide Debug</title><style>
*{{box-sizing:border-box}} body{{margin:0;background:#10151e;color:#e4eaf2;font:15px system-ui,sans-serif}}
main{{max-width:1000px;margin:auto;padding:24px}} header{{display:flex;align-items:center;justify-content:space-between;gap:12px}}
h1,h2{{margin:0 0 12px}} h2{{font-size:18px}} section{{background:#1b2330;border:1px solid #303b4b;border-radius:12px;padding:18px;margin:16px 0}}
button{{background:#315caa;color:white;border:0;border-radius:8px;padding:10px 16px;cursor:pointer}}
img{{display:block;max-width:100%;max-height:65vh;border-radius:8px}} audio{{width:100%}} .empty{{color:#a6b1c2}}
.table{{overflow-x:auto}} table{{border-collapse:collapse;width:100%;text-align:left}} th,td{{padding:10px;border-bottom:1px solid #303b4b;vertical-align:top;overflow-wrap:anywhere}}
</style></head><body><main><header><h1>CaneGuide Debug</h1><button onclick="location.reload()">Yenile</button></header>
<section><h2>Son fotoğraf</h2>{media('image', 'img')}</section>
<section><h2>Son mikrofon kaydı</h2>{media('mic', 'audio')}</section>
<section><h2>Son ses yanıtı</h2>{media('answer', 'audio')}</section>
<section><h2>Son 5 sorgu</h2><div class="table"><table><thead><tr><th>Request ID</th><th>Transkript</th><th>Yanıt</th><th>Durum</th></tr></thead>
<tbody>{table_content}</tbody></table></div></section></main></body></html>"""
    return HTMLResponse(page, headers=NO_STORE)


def _require_device_token(provided: Optional[str]) -> None:
    expected = os.getenv("DEVICE_API_TOKEN", "").strip()
    if not expected:
        raise HTTPException(status_code=503, detail={"error_code": "DEVICE_AUTH_NOT_CONFIGURED"})
    if provided is None or not hmac.compare_digest(provided, expected):
        raise HTTPException(status_code=401, detail={"error_code": "INVALID_DEVICE_TOKEN"})


def _audio_output_path(request_id: str) -> Path:
    return Path(os.getenv("AUDIO_OUTPUT_DIR", str(DEFAULT_AUDIO_DIR))).expanduser() / f"{request_id}.wav"


def _save_debug_image(image_bytes: bytes, request_id: str) -> None:
    project_root = Path(__file__).resolve().parent.parent
    frames_dir = project_root / "debug_frames"
    frames_dir.mkdir(parents=True, exist_ok=True)
    (project_root / "debug_latest.jpg").write_bytes(image_bytes)
    (frames_dir / f"{request_id}.jpg").write_bytes(image_bytes)


def _save_debug_audio(audio_path: str, request_id: str) -> None:
    project_root = Path(__file__).resolve().parent.parent
    debug_audio_dir = project_root / "debug_audio"
    try:
        os.makedirs(debug_audio_dir, exist_ok=True)
        shutil.copyfile(audio_path, debug_audio_dir / f"{request_id}.wav")
    except OSError as exc:
        logger.warning(
            "Could not save debug WAV for request_id=%s: %s", request_id, exc
        )

    try:
        shutil.copyfile(audio_path, project_root / "debug_latest.wav")
    except OSError as exc:
        logger.warning(
            "Could not update debug_latest.wav for request_id=%s: %s", request_id, exc
        )


def _log_audio_stats(audio_path: str, request_id: str) -> None:
    try:
        file_size = os.path.getsize(audio_path)
        with wave.open(audio_path, "rb") as wav_file:
            sample_rate = wav_file.getframerate()
            channels = wav_file.getnchannels()
            frame_count = wav_file.getnframes()
            duration = frame_count / sample_rate if sample_rate else 0.0
            total_samples = frame_count * channels
            nonzero_samples = 0
            peak = 0
            sum_squares = 0
            samples_seen = 0

            while True:
                pcm_chunk = wav_file.readframes(8192)
                if not pcm_chunk:
                    break
                for (sample,) in struct.iter_unpack("<h", pcm_chunk):
                    magnitude = abs(sample)
                    if sample != 0:
                        nonzero_samples += 1
                    if magnitude > peak:
                        peak = magnitude
                    sum_squares += sample * sample
                    samples_seen += 1

        rms = math.sqrt(sum_squares / samples_seen) if samples_seen else 0.0
        peak_ratio = peak / 32767.0
        logging.getLogger("uvicorn.error").info(
            "Microphone WAV request_id=%s bytes=%d duration_s=%.3f sample_rate=%d "
            "channels=%d total_samples=%d nonzero_samples=%d peak=%d "
            "peak_ratio_32767=%.6f rms=%.2f",
            request_id,
            file_size,
            duration,
            sample_rate,
            channels,
            total_samples,
            nonzero_samples,
            peak,
            peak_ratio,
            rms,
        )
    except (OSError, wave.Error, EOFError, struct.error):
        logging.getLogger("uvicorn.error").exception(
            "Microphone WAV stats could not be read (request_id=%s)", request_id
        )


async def _read_limited(upload: UploadFile, limit: int, error_code: str) -> bytes:
    content = await upload.read(limit + 1)
    if len(content) > limit:
        raise HTTPException(status_code=413, detail={"error_code": error_code})
    return content


def _validate_wav(data: bytes) -> None:
    try:
        import io
        with wave.open(io.BytesIO(data), "rb") as wav_file:
            valid = (
                wav_file.getnchannels() == 1
                and wav_file.getsampwidth() == 2
                and wav_file.getframerate() == 16000
                and wav_file.getcomptype() == "NONE"
            )
    except (wave.Error, EOFError):
        valid = False
    if not valid:
        raise HTTPException(
            status_code=422,
            detail={"error_code": "INVALID_AUDIO_FORMAT", "message": "audio must be 16 kHz, 16-bit mono PCM WAV"},
        )


def _is_valid_jpeg(data: bytes) -> bool:
    """Check JPEG framing and require a valid frame header before image data."""
    if len(data) < 4 or not data.startswith(b"\xff\xd8") or not data.endswith(b"\xff\xd9"):
        return False

    frame_markers = {
        0xC0, 0xC1, 0xC2, 0xC3, 0xC5, 0xC6, 0xC7,
        0xC9, 0xCA, 0xCB, 0xCD, 0xCE, 0xCF,
    }
    standalone_markers = {0x01, *range(0xD0, 0xD9)}
    position = 2
    has_frame = False

    while position < len(data):
        if data[position] != 0xFF:
            return False
        while position < len(data) and data[position] == 0xFF:
            position += 1
        if position >= len(data):
            return False
        marker = data[position]
        position += 1

        if marker == 0xD9:
            return has_frame and position == len(data)
        if marker in standalone_markers:
            continue
        if position + 2 > len(data):
            return False
        segment_length = int.from_bytes(data[position : position + 2], "big")
        if segment_length < 2 or position + segment_length > len(data):
            return False
        if marker in frame_markers:
            if segment_length < 8:
                return False
            height = int.from_bytes(data[position + 3 : position + 5], "big")
            width = int.from_bytes(data[position + 5 : position + 7], "big")
            if width == 0 or height == 0:
                return False
            has_frame = True
        if marker == 0xDA:  # Start of scan; the final EOI marker closes entropy data.
            return has_frame and data.endswith(b"\xff\xd9")
        position += segment_length
    return False


@app.post("/v1/query")
async def create_query(
    device_id: str = Form(...),
    request_id: str = Form(...),
    utc_capture_time: str = Form(...),
    image: UploadFile = File(...),
    audio: Optional[UploadFile] = File(None),
    text_override: Optional[str] = Form(None),
    x_device_token: Optional[str] = Header(None, alias="X-Device-Token"),
):
    _require_device_token(x_device_token)
    try:
        query = QueryRequest(device_id=device_id, request_id=request_id, utc_capture_time=utc_capture_time)
    except Exception as exc:
        raise HTTPException(status_code=422, detail={"error_code": "INVALID_REQUEST", "message": str(exc)}) from exc

    image_bytes = await _read_limited(image, MAX_IMAGE_BYTES, "IMAGE_TOO_LARGE")
    if image.content_type not in ("image/jpeg", "image/jpg") or not _is_valid_jpeg(image_bytes):
        raise HTTPException(status_code=422, detail={"error_code": "INVALID_IMAGE_FORMAT", "message": "image must be JPEG"})
    audio_bytes = await _read_limited(audio, MAX_AUDIO_BYTES, "AUDIO_TOO_LARGE") if audio is not None else None
    if audio_bytes is not None:
        _validate_wav(audio_bytes)
    if audio_bytes is None and text_override is None and os.getenv("MOCK_MODE", "true").lower() not in {"1", "true", "yes", "on"}:
        raise HTTPException(status_code=422, detail={"error_code": "AUDIO_REQUIRED"})

    if not database.create_query(query.request_id, query.device_id, query.utc_capture_time):
        raise HTTPException(status_code=409, detail={"error_code": "DUPLICATE_REQUEST_ID"})

    started = time.perf_counter()
    transcript = None
    llm_json = None
    try:
        save_debug_images = os.getenv("SAVE_DEBUG_IMAGES", "true").strip().lower() in {
            "1", "true", "yes", "on"
        }
        save_debug_audio = os.getenv("SAVE_DEBUG_AUDIO", "true").strip().lower() in {
            "1", "true", "yes", "on"
        }
        if save_debug_images:
            _save_debug_image(image_bytes, query.request_id)

        # Raw input files live only for the duration of this request and are removed automatically.
        with tempfile.TemporaryDirectory(prefix="caneguide-") as temp_dir:
            audio_path = None
            if audio_bytes is not None:
                audio_path = str(Path(temp_dir) / "input.wav")
                Path(audio_path).write_bytes(audio_bytes)
                if save_debug_audio:
                    await run_in_threadpool(_save_debug_audio, audio_path, query.request_id)
                await run_in_threadpool(_log_audio_stats, audio_path, query.request_id)
            result = await run_in_threadpool(
                run_pipeline,
                image_bytes,
                audio_path=audio_path,
                text_override=text_override,
            )
        transcript = result.transcript
        # Pydantic 2 rejects json(ensure_ascii=...), while dict() is compatible
        # with both supported Pydantic generations.
        model_dump = getattr(result.answer, "model_dump", None)
        answer_data = model_dump() if model_dump is not None else result.answer.dict()
        llm_json = json.dumps(answer_data, ensure_ascii=False)
        output_path = _audio_output_path(query.request_id)
        output_path.parent.mkdir(parents=True, exist_ok=True)
        output_path.write_bytes(result.audio_wav)
        latency_ms = int((time.perf_counter() - started) * 1000)
        database.update_query(
            query.request_id,
            stt_text=transcript,
            llm_json=llm_json,
            status="completed",
            latency_ms=latency_ms,
        )
        return {
            "request_id": query.request_id,
            "transcript": transcript,
            "result": answer_data,
            "audio_url": f"/v1/audio/{query.request_id}.wav",
            "status": "completed",
        }
    except PipelineError as exc:
        latency_ms = int((time.perf_counter() - started) * 1000)
        database.update_query(
            query.request_id,
            stt_text=transcript,
            llm_json=llm_json,
            status="failed",
            error_code=exc.code,
            latency_ms=latency_ms,
        )
        raise HTTPException(status_code=422, detail={"error_code": exc.code, "message": str(exc)}) from exc
    except Exception as exc:
        logger.exception("Query failed")
        latency_ms = int((time.perf_counter() - started) * 1000)
        database.update_query(
            query.request_id,
            stt_text=transcript,
            llm_json=llm_json,
            status="failed",
            error_code="INTERNAL_ERROR",
            latency_ms=latency_ms,
        )
        raise HTTPException(status_code=500, detail={"error_code": "INTERNAL_ERROR"}) from exc
    finally:
        await image.close()
        if audio is not None:
            await audio.close()


@app.get("/v1/audio/{request_id}.wav")
def get_audio(request_id: str, x_device_token: Optional[str] = Header(None, alias="X-Device-Token")):
    _require_device_token(x_device_token)
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", request_id):
        raise HTTPException(status_code=422, detail={"error_code": "INVALID_REQUEST_ID"})
    path = _audio_output_path(request_id)
    if not path.is_file():
        raise HTTPException(status_code=404, detail={"error_code": "AUDIO_NOT_FOUND"})
    return FileResponse(path, media_type="audio/wav", filename=f"{request_id}.wav")


@app.post("/v1/status")
def device_status(payload: DeviceStatusRequest):
    database.initialize_database()
    if not database.record_device_status(payload.request_id, payload.state, payload.error_code):
        raise HTTPException(status_code=404, detail={"error_code": "REQUEST_NOT_FOUND"})
    return {"ack": True, "request_id": payload.request_id, "state": payload.state}
