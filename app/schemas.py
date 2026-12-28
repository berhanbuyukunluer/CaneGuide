"""Request and strict model response schemas for CaneGuide AI."""

import re
from datetime import datetime
from typing import Literal, Optional

from pydantic import BaseModel, Field, StrictBool, validator


class QueryRequest(BaseModel):
    device_id: str = Field(..., min_length=1, max_length=128)
    request_id: str = Field(..., min_length=1, max_length=128)
    utc_capture_time: datetime

    @validator("device_id")
    def device_id_not_blank(cls, value: str) -> str:
        value = value.strip()
        if not value:
            raise ValueError("device_id cannot be blank")
        return value

    @validator("request_id")
    def safe_request_id(cls, value: str) -> str:
        if not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", value):
            raise ValueError("request_id may contain only letters, digits, '_' and '-'")
        return value

    @validator("utc_capture_time")
    def capture_time_must_be_utc_aware(cls, value: datetime) -> datetime:
        if value.tzinfo is None or value.utcoffset() is None:
            raise ValueError("utc_capture_time must include a timezone")
        return value


class PipelineAnswer(BaseModel):
    """The only JSON shape accepted from the vision model."""

    answer_text: str = Field(..., min_length=1, max_length=350)
    needs_new_frame: StrictBool
    clarification: Optional[str] = Field(..., max_length=150)

    class Config:
        extra = "forbid"

    @validator("answer_text")
    def answer_must_not_be_blank(cls, value: str) -> str:
        if not value.strip():
            raise ValueError("answer_text cannot be blank")
        return value


class DeviceStatusRequest(BaseModel):
    request_id: str = Field(..., min_length=1, max_length=128)
    state: Literal["played", "failed"]
    error_code: Optional[str] = Field(None, max_length=64)

    @validator("request_id")
    def safe_request_id(cls, value: str) -> str:
        if not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", value):
            raise ValueError("invalid request_id")
        return value
