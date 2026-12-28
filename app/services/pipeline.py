"""STT -> vision LLM -> TTS pipeline, with a fully local mock implementation."""

import base64
import io
import json
import math
import os
import struct
import queue
import threading
import time
import wave
from dataclasses import dataclass
from pathlib import Path
from typing import Optional

from dotenv import load_dotenv

from app.schemas import PipelineAnswer

load_dotenv(dotenv_path=Path(__file__).resolve().parents[2] / ".env")

UPSTREAM_TIMEOUT_SECONDS = 20.0
AWS_SDK_TIMEOUT_SECONDS = 5


@dataclass
class PipelineResult:
    transcript: str
    answer: PipelineAnswer
    audio_wav: bytes


class PipelineError(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code = code


def _is_timeout_exception(exc: BaseException) -> bool:
    name = type(exc).__name__.lower()
    message = str(exc).lower()
    return isinstance(exc, TimeoutError) or "timeout" in name or "timeout" in message or "timed out" in message


def _run_before_deadline(function, *args, deadline: float):
    """Run a blocking SDK call without letting it exceed the shared deadline."""
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise PipelineError("UPSTREAM_TIMEOUT", "STT ve OpenAI toplam zaman aşımı (20 saniye) aşıldı")

    result_queue = queue.Queue(maxsize=1)

    def invoke():
        try:
            result_queue.put((True, function(*args)))
        except BaseException as exc:
            result_queue.put((False, exc))

    worker = threading.Thread(target=invoke, daemon=True)
    worker.start()
    try:
        success, result = result_queue.get(timeout=remaining)
    except queue.Empty as exc:
        raise PipelineError("UPSTREAM_TIMEOUT", "STT ve OpenAI toplam zaman aşımı (20 saniye) aşıldı") from exc
    if not success:
        if _is_timeout_exception(result):
            raise PipelineError("UPSTREAM_TIMEOUT", "STT ve OpenAI toplam zaman aşımı (20 saniye) aşıldı") from result
        raise result
    return result


def _mock_wav() -> bytes:
    """Create a 1.5-second, audible two-tone 16 kHz mono PCM WAV sample."""
    sample_rate = 16000
    tone_samples = sample_rate * 3 // 4  # 0.75 seconds per tone
    amplitude = 12000
    samples = bytearray()
    for frequency in (440, 587):
        for index in range(tone_samples):
            value = round(amplitude * math.sin(2 * math.pi * frequency * index / sample_rate))
            samples.extend(struct.pack("<h", value))

    buffer = io.BytesIO()
    with wave.open(buffer, "wb") as wav_file:
        wav_file.setnchannels(1)
        wav_file.setsampwidth(2)
        wav_file.setframerate(sample_rate)
        wav_file.writeframes(samples)
    return buffer.getvalue()


def _aws_client(service_name: str):
    try:
        import boto3
        from botocore.config import Config
    except ImportError as exc:
        raise PipelineError("AWS_SDK_MISSING", "boto3 is not installed") from exc

    access_key = os.getenv("AWS_ACCESS_KEY_ID", "").strip()
    secret_key = os.getenv("AWS_SECRET_ACCESS_KEY", "").strip()
    region = os.getenv("AWS_REGION", "eu-central-1").strip() or "eu-central-1"
    if bool(access_key) != bool(secret_key):
        raise PipelineError("AWS_CONFIG_ERROR", "AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY must be set together")
    credentials = {}
    if access_key:
        credentials = {"aws_access_key_id": access_key, "aws_secret_access_key": secret_key}
    # Without explicit keys, boto3 can use the App Runner instance role.
    session = boto3.session.Session(region_name=region, **credentials)
    return session.client(
        service_name,
        config=Config(
            connect_timeout=AWS_SDK_TIMEOUT_SECONDS,
            read_timeout=AWS_SDK_TIMEOUT_SECONDS,
            retries={"max_attempts": 0},
        ),
    )


def _transcribe(audio_path: str, *, deadline: float) -> str:
    api_key = os.getenv("OPENAI_API_KEY", "").strip()
    if not api_key:
        raise PipelineError("STT_FAILED", "OPENAI_API_KEY is missing for speech transcription")
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise PipelineError("UPSTREAM_TIMEOUT", "STT ve OpenAI toplam zaman aşımı (20 saniye) aşıldı")

    try:
        from openai import OpenAI

        client = OpenAI(api_key=api_key, timeout=remaining, max_retries=0)
        audio_file = (Path(audio_path).name, Path(audio_path).read_bytes(), "audio/wav")
        result = _run_before_deadline(
            lambda: client.audio.transcriptions.create(
                model="whisper-1",
                file=audio_file,
                language="tr",
            ),
            deadline=deadline,
        )
        transcript = (getattr(result, "text", "") or "").strip()
        if not transcript:
            raise PipelineError("STT_EMPTY", "OpenAI boş transkript döndürdü; lütfen tekrar konuşun")
        return transcript
    except PipelineError:
        raise
    except Exception as exc:
        if _is_timeout_exception(exc):
            raise PipelineError("UPSTREAM_TIMEOUT", "STT ve OpenAI toplam zaman aşımı (20 saniye) aşıldı") from exc
        raise PipelineError("STT_FAILED", f"OpenAI speech transcription failed: {exc}") from exc


def _vision_answer(transcript: str, image: bytes, *, deadline: float) -> PipelineAnswer:
    from openai import OpenAI

    api_key = os.getenv("OPENAI_API_KEY", "").strip()
    if not api_key:
        raise PipelineError("OPENAI_CONFIG_ERROR", "OPENAI_API_KEY is missing")
    model = os.getenv("OPENAI_MODEL", "gpt-5.4-mini-2026-03-17")
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise PipelineError("UPSTREAM_TIMEOUT", "STT ve OpenAI toplam zaman aşımı (20 saniye) aşıldı")
    client = OpenAI(api_key=api_key, timeout=remaining, max_retries=0)
    schema = {
        "type": "object",
        "properties": {
            "answer_text": {"type": "string", "minLength": 1, "maxLength": 350},
            "needs_new_frame": {"type": "boolean"},
            "clarification": {"type": ["string", "null"], "maxLength": 150},
        },
        "required": ["answer_text", "needs_new_frame", "clarification"],
        "additionalProperties": False,
    }
    image_data = base64.b64encode(image).decode("ascii")
    def request_response():
        return client.responses.create(
            model=model,
            instructions=(
                "Sen CaneGuide AI adlı, görme engelli kişilere yürürken ve çevrelerini anlamakta yardımcı olan "
                "Türkçe bir görme asistanısın. Kullanıcının serbest Türkçe sorusunu (ör. 'Önümde ne var?', "
                "'Kapı açık mı?', 'Üzerinde ne yazıyor?') fotoğrafla birlikte değerlendir. Kısa, somut, "
                "doğrudan ve güvenli yanıt ver; görüntü gerçekten destekliyorsa 'solunuzda', 'sağınızda', "
                "'tam önünüzde' gibi yön ifadeleri kullan. Tehlike veya engel görüyorsan konumunu ve güvenli "
                "mesafeyi belirt, ancak kullanıcının güvenli olduğunu varsayma ve kesin olmayan ayrıntıları "
                "uydurma. Yazı sorulursa yalnızca görüntüden okunabilen metni aktar. Görüntü bulanık, karanlık, "
                "eksik ya da soruyu yanıtlamak için kadraj dışıysa needs_new_frame=true yap ve clarification "
                "alanında kısa Türkçe bir yeniden çekim yönlendirmesi ver (ör. 'Kamerayı hafifçe sağa çevirip "
                "biraz yaklaştırın.'). Uygun ve net görüntüde needs_new_frame=false, clarification=null kullan. "
                "Hızlı ve net geri bildirim için answer_text tek kısa Türkçe cümle olmalı, tercihen 80–100 "
                "karakteri hedeflemeli ve 100 karakteri aşmamalı. Yönü ve somut bilgiyi doğrudan söyle; "
                "gereksiz giriş ve kapanış cümleleri kullanma. Yanıtın yalnızca verilen "
                "strict JSON şemasına uysun; başka anahtar veya açıklama ekleme."
            ),
            input=[{
                "role": "user",
                "content": [
                    {"type": "input_text", "text": f"Kullanıcı isteği/transkript: {transcript}"},
                    {"type": "input_image", "image_url": f"data:image/jpeg;base64,{image_data}"},
                ],
            }],
            text={"format": {"type": "json_schema", "name": "cane_guide_answer", "strict": True, "schema": schema}},
        )

    try:
        response = _run_before_deadline(request_response, deadline=deadline)
    except PipelineError:
        raise
    except Exception as exc:
        raise PipelineError("LLM_FAILED", f"Vision model isteği başarısız: {exc}") from exc

    for item in getattr(response, "output", []) or []:
        for content in getattr(item, "content", []) or []:
            if getattr(content, "type", "") == "refusal":
                raise PipelineError("LLM_REFUSAL", "Vision model refused the request")
    raw = getattr(response, "output_text", None)
    if not raw:
        raise PipelineError("LLM_SCHEMA_ERROR", "Vision model katı JSON yanıtı döndürmedi")
    try:
        decoded = json.loads(raw)
        return PipelineAnswer.parse_obj(decoded)
    except Exception as exc:
        raise PipelineError("LLM_SCHEMA_ERROR", "Vision model yanıtı beklenen katı JSON şemasına uymuyor") from exc


def _synthesize(text: str) -> bytes:
    try:
        polly = _aws_client("polly")
        response = polly.synthesize_speech(
            Text=text,
            VoiceId="Filiz",
            LanguageCode="tr-TR",
            OutputFormat="pcm",
            SampleRate="16000",
        )
        stream = response.get("AudioStream")
        if stream is None:
            raise PipelineError("TTS_FAILED", "Amazon Polly returned no audio stream")
        try:
            pcm_audio = stream.read()
        finally:
            stream.close()
    except PipelineError:
        raise
    except Exception as exc:
        if _is_timeout_exception(exc):
            raise PipelineError("UPSTREAM_TIMEOUT", "Amazon Polly zaman aşımına uğradı") from exc
        raise PipelineError("TTS_FAILED", f"Amazon Polly başarısız: {exc}") from exc

    if not pcm_audio:
        raise PipelineError("TTS_FAILED", "Amazon Polly boş ses döndürdü")
    wav_buffer = io.BytesIO()
    with wave.open(wav_buffer, "wb") as wav_file:
        wav_file.setnchannels(1)
        wav_file.setsampwidth(2)
        wav_file.setframerate(16000)
        wav_file.writeframes(pcm_audio)
    return wav_buffer.getvalue()


def run_pipeline(image: bytes, *, audio_path: Optional[str] = None, text_override: Optional[str] = None) -> PipelineResult:
    mock_mode = os.getenv("MOCK_MODE", "true").strip().lower() in {"1", "true", "yes", "on"}
    if mock_mode:
        transcript = (text_override if text_override is not None else "Önümde ne var?").strip()
        if not transcript:
            raise PipelineError("STT_EMPTY", "Transkript boş; lütfen sorunuzu yeniden ifade edin")
        return PipelineResult(
            transcript=transcript,
            answer=PipelineAnswer(
                answer_text="Önünüzde bir nesne var; daha iyi tarif edebilmem için kamerayı biraz yaklaştırın.",
                needs_new_frame=False,
                clarification=None,
            ),
            audio_wav=_mock_wav(),
        )

    deadline = time.monotonic() + UPSTREAM_TIMEOUT_SECONDS
    transcript = (text_override or "").strip() if text_override is not None else ""
    if text_override is None:
        if not audio_path:
            raise PipelineError("AUDIO_REQUIRED", "Provide audio or text_override")
        transcript = _transcribe(audio_path, deadline=deadline)
    if not transcript:
        raise PipelineError("STT_EMPTY", "Transkript boş; lütfen sorunuzu yeniden ifade edin")
    answer = _vision_answer(transcript, image, deadline=deadline)
    audio_wav = _synthesize(answer.answer_text)
    return PipelineResult(transcript=transcript, answer=answer, audio_wav=audio_wav)
