# Tests and benchmarks / Testler ve performans

## R4 backend acceptance tests

Run `python -m pytest -q tests/test_r4_backend.py`. The suite uses mock mode and a temporary SQLite database; it does not test live cloud services or hardware. Verified locally: **8/8 passed** (six scenarios, with R4-02 and R4-04 each parametrized twice).

| Scenario | Acceptance check |
| --- | --- |
| R4-01 | Valid query returns the expected JSON fields and is saved to SQLite. |
| R4-02 | Missing or invalid device token is rejected. |
| R4-03 | Duplicate request ID returns a conflict. |
| R4-04 | Invalid JPEG input is rejected. |
| R4-05 | Generated audio downloads as 16 kHz, mono, 16-bit WAV. |
| R4-06 | Played status is recorded in SQLite. |

## End-to-end AWS EC2 latency / Uçtan uca gecikme

Project measurements supplied for individual requests; these are illustrative observations, not averages or a guarantee. Playback duration varies with the response.

| Version | Request ID suffix | AI | Download wait / playback start | Playback | Total |
| --- | --- | ---: | ---: | ---: | ---: |
| Initial | …25909 | 6 s | 6 s download wait | 17 s | 29 s |
| Intermediate | …9672 | 3 s | 0 s wait | 11 s | 14 s |
| Final stable | …19673 | 3 s | 1 s start | 5 s | 9 s |

## Audio quality and stability / Ses kalitesi ve kararlılık

| Setting | Value |
| --- | --- |
| Playback software gain | `0.35f`, clamped to int16 range |
| HTTP mono audio buffer | 2048 bytes |
| Stereo I2S buffer | 4096 bytes |
| Output I2S DMA | 8 buffers × 512 samples |

These playback settings are distinct from the microphone input gain and DMA configuration.
