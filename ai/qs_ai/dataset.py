"""Training-data folder scanning, decoding and the dataset rules of design section 4."""

from __future__ import annotations

import math
import os
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import numpy as np

AUDIO_EXTENSIONS = (".wav", ".flac", ".mp3", ".ogg", ".m4a", ".aac", ".opus", ".mp4")
MIN_TOTAL_SECONDS = 60.0  # below: refuse to train
WARN_TOTAL_SECONDS = 300.0  # below: train, but warn that quality will suffer


@dataclass
class AudioFile:
    path: Path
    seconds: float
    sample_rate: int
    channels: int


@dataclass
class ScanResult:
    files: list[AudioFile] = field(default_factory=list)
    skipped: list[tuple[Path, str]] = field(default_factory=list)  # (path, reason)

    @property
    def total_seconds(self) -> float:
        return float(sum(f.seconds for f in self.files))


# ---------------------------------------------------------------- rules


def check_total(seconds: float) -> tuple[bool, str | None]:
    """(ok, warning code). < 60 s is refused, < 5 min is accepted with a warning."""
    if seconds < MIN_TOTAL_SECONDS:
        return False, "dataset_too_short"
    if seconds < WARN_TOTAL_SECONDS:
        return True, "dataset_short"
    return True, None


def default_epochs(seconds: float) -> int:
    """< 5 min: 300, 5-15 min: 250, 15-30 min: 200, > 30 min: 150."""
    if seconds < 5 * 60:
        return 300
    if seconds < 15 * 60:
        return 250
    if seconds <= 30 * 60:
        return 200
    return 150


def default_batch_size(vram_bytes: int | None) -> int:
    """RVC WebUI default: half the GPU memory in GB (16 GB -> 8); 1 without a usable GPU."""
    if not vram_bytes:
        return 1
    mem_gb = vram_bytes / (1024**3) + 0.4  # same rounding as RVC configs/config.py
    return max(1, min(40, int(mem_gb) // 2))


# ---------------------------------------------------------------- scanning


def find_audio_files(folder: Path) -> list[Path]:
    """All files with a supported extension below `folder`, in a stable order."""
    found: list[Path] = []
    for root, dirs, files in os.walk(folder):
        dirs.sort(key=str.lower)
        for name in sorted(files, key=str.lower):
            if os.path.splitext(name)[1].lower() in AUDIO_EXTENSIONS:
                found.append(Path(root) / name)
    return found


def _probe_soundfile(path: Path) -> AudioFile | None:
    import soundfile as sf

    try:
        info = sf.info(str(path))
    except Exception:  # noqa: BLE001 - not a libsndfile format; try PyAV
        return None
    if info.frames <= 0 or info.samplerate <= 0:
        return None
    return AudioFile(path, info.frames / info.samplerate, int(info.samplerate), int(info.channels))


def _probe_pyav(path: Path) -> AudioFile:
    import av

    with av.open(str(path), "r") as container:
        if not container.streams.audio:
            raise ValueError("no audio stream")
        stream = container.streams.audio[0]
        sr = int(stream.codec_context.sample_rate or 0)
        channels = int(stream.codec_context.channels or 0)
        seconds = 0.0
        if stream.duration and stream.time_base:
            seconds = float(stream.duration * stream.time_base)
        elif container.duration:
            seconds = container.duration / 1_000_000
    if seconds <= 0 or sr <= 0:  # no usable header: count decoded samples
        audio, sr = decode_audio(path)
        seconds = audio.shape[0] / sr
        channels = channels or 1
    return AudioFile(path, seconds, sr, max(1, channels))


def probe_audio(path: Path) -> AudioFile:
    """Duration and format from the file header (decodes only if the header has no length)."""
    return _probe_soundfile(path) or _probe_pyav(path)


def scan_dataset(folder: Path, on_file: Callable[[int, int, Path], None] | None = None) -> ScanResult:
    result = ScanResult()
    paths = find_audio_files(folder)
    for i, path in enumerate(paths):
        if on_file is not None:
            on_file(i, len(paths), path)
        try:
            item = probe_audio(path)
        except Exception as e:  # noqa: BLE001 - one bad file must not stop the scan
            result.skipped.append((path, f"unreadable: {type(e).__name__}: {e}"[:200]))
            continue
        if item.seconds <= 0:
            result.skipped.append((path, "empty"))
            continue
        result.files.append(item)
    return result


# ---------------------------------------------------------------- decoding


def decode_audio(path: Path, sample_rate: int | None = None) -> tuple[np.ndarray, int]:
    """Decode to mono float32, optionally resampled; returns (samples, rate).

    Uses PyAV (FFmpeg + libswresample) exactly like the vendored RVC loader
    (ai/rvc/infer/audio.py), so the prepared files equal what RVC would read
    from the originals. Falls back to soundfile for files PyAV cannot open.
    """
    try:
        return _decode_pyav(path, sample_rate)
    except Exception:  # noqa: BLE001
        return _decode_soundfile(path, sample_rate)


def _decode_pyav(path: Path, sample_rate: int | None) -> tuple[np.ndarray, int]:
    import av

    with av.open(str(path), "r") as container:
        if not container.streams.audio:
            raise ValueError("no audio stream")
        stream = container.streams.audio[0]
        resampler = av.AudioResampler(format="fltp", layout="mono", rate=sample_rate or None)
        chunks = []
        for frame in container.decode(stream):
            for converted in resampler.resample(frame):
                chunks.append(converted.to_ndarray())
        for converted in resampler.resample(None):
            chunks.append(converted.to_ndarray())
        rate = int(sample_rate or stream.codec_context.sample_rate)
    if not chunks:
        raise ValueError("no audio samples")
    audio = np.concatenate(chunks, axis=1)[0]
    return np.ascontiguousarray(audio, dtype=np.float32), rate


def _decode_soundfile(path: Path, sample_rate: int | None) -> tuple[np.ndarray, int]:
    import soundfile as sf

    data, sr = sf.read(str(path), dtype="float32", always_2d=True)
    audio = data.mean(axis=1).astype(np.float32)
    if sample_rate and sample_rate != sr:
        import librosa

        audio = librosa.resample(audio, orig_sr=sr, target_sr=sample_rate).astype(np.float32)
        sr = sample_rate
    if audio.size == 0:
        raise ValueError("no audio samples")
    return audio, int(sr)


def peak_dbfs(audio: np.ndarray) -> float:
    peak = float(np.max(np.abs(audio))) if audio.size else 0.0
    return -math.inf if peak <= 0 else 20.0 * math.log10(peak)
