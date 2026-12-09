"""QianSheng AI realtime voice worker: shared-memory protocol v1 (docs/ai-voice-design.md section 6).

Usage::

    python -m qs_ai.worker --map NAME --request NAME --response NAME \
        --config JSON_OR_PATH --parent-pid PID [--fake-engine]

``--config`` is a JSON object: inline when the argument starts with ``{``, otherwise the path of a
UTF-8 JSON file. Fields: rvc_root, assets_root, model_path, index_path (may be empty), sample_rate
(48000), block_ms, crossfade_ms, extra_ms; optional heartbeat_s (default 3, 0 = off), load_timeout_s
(default 180, range 1..600; hard limit for imports, model/index loading and CUDA prewarm), auto_block
(default false: benchmark smaller blocks while loading and run the smallest one with enough
headroom, reported as block_ms= in the ready text) and, for --fake-engine only, fake_load_ms /
fake_infer_ms (simulated blocking load / processing time) and fake_block_ms (default 0 = report
nothing; otherwise the block size the fake engine answers with).

--fake-engine imports neither torch nor numpy and answers every request with the previous request's
input (exactly one block of delay), so the C++ side can be tested without a GPU or a model.

Attribution
-----------
Adapted from the RVC realtime worker ``RVCRealtimeVST/worker/rvc_worker.py`` and the streaming loop of
``realtime_gui.py`` in RVC-Project/Retrieval-based-Voice-Conversion-WebUI v2.3
(commit 81eed5e8f68b6bed1789f682fe78cdd324495afc).

    Copyright (c) 2023 liujing04, Copyright (c) 2023 源文雨, Copyright (c) 2023 Ftps (RVC WebUI)
    Copyright (c) 2026 RVC-BOSS (RVCRealtimeVST)

    Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
    associated documentation files (the "Software"), to deal in the Software without restriction,
    including without limitation the rights to use, copy, modify, merge, publish, distribute,
    sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
    furnished to do so, subject to the following conditions:

    The above copyright notice and this permission notice shall be included in all copies or
    substantial portions of the Software.

    THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
    NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
    NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
    OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN
    CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.

QianSheng changes: QSAI header layout; a request is pending while request_seq != response_seq;
frames == 0 requests are heartbeats; the state field is written only on transitions and never over a
stop request; a watchdog thread handles parent exit and stop also while loading; heartbeat timeout;
errors are published as "code: text"; every torch.load is forced to weights_only=True and the model is
validated before use; bounded model/index files and index reconstruction; an independent load watchdog
covers imports through CUDA warm-up; the faiss index is read through Python file I/O (non-ASCII paths);
the input gate follows realtime_gui.py (the VST worker raised a shape error with the gate on) and keeps
its RMS history current; RMS mixing has a +12 dB gain cap and final output limiting; non-finite model
output is zeroed; --fake-engine; automatic block-size selection at load time.
"""

from __future__ import annotations

import argparse
import ctypes
import functools
import importlib.util
import io
import json
import logging
import math
import mmap
import os
import struct
import sys
import threading
import time
import traceback
import types
from ctypes import wintypes
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any, Callable, Optional, Sequence

log = logging.getLogger("qs_ai.worker")

# ----------------------------------------------------------------------------- protocol v1
MAGIC = 0x49415351  # the bytes "QSAI" read as a little-endian u32
PROTOCOL_VERSION = 1
HEADER_BYTES = 4096
MAX_FRAMES = 131072
MAP_BYTES = HEADER_BYTES + 2 * MAX_FRAMES * 4
INPUT_OFFSET = HEADER_BYTES
OUTPUT_OFFSET = HEADER_BYTES + MAX_FRAMES * 4

OFF_MAGIC = 0  # u32
OFF_VERSION = 4  # u32
OFF_STATE = 8  # i32
OFF_REQUEST_SEQ = 12  # u32, written by the client
OFF_RESPONSE_SEQ = 16  # u32, written by the worker
OFF_FRAMES = 20  # u32, block length of the pending request (0 = heartbeat)
OFF_SAMPLE_RATE = 24  # u32
OFF_PITCH = 32  # f32 semitones
OFF_FORMANT = 36  # f32 semitones
OFF_INDEX_RATE = 40  # f32 0..1
OFF_RMS_MIX = 44  # f32 0..1
OFF_GATE_DB = 48  # f32, gate off at <= -60
OFF_INFER_MS = 56  # f32, written by the worker
OFF_F0_METHOD = 64  # u32: 0 rmvpe, 1 fcpe, 2 pm
OFF_HOST_PID = 68  # u32
OFF_STATUS_TEXT = 128  # UTF-8, NUL-terminated, bytes 128..639
STATUS_TEXT_BYTES = 512

STATE_STARTING = 1
STATE_LOADING = 2
STATE_READY = 3
STATE_ERROR = -1
STATE_STOP = -2

EXIT_OK = 0  # stopped by the client (state -2) or the parent process is gone
EXIT_ERROR = 1  # failure, published as state -1 + status text
EXIT_HEARTBEAT = 3  # no request for heartbeat_s seconds (also published as state -1)
EXIT_LOAD_TIMEOUT = 4  # total engine loading exceeded load_timeout_s

SERVE_POLL_MS = 200  # request wait slice; stop and heartbeat are checked between slices
WATCHDOG_POLL_MS = 100  # parent and stop checks, also while the main thread is loading
STOP_GRACE_S = 1.5  # the serving loop must honour a stop request within this time
ERROR_STATUS_CHARS = 500
F0_METHODS = ("rmvpe", "fcpe", "pm")

# ----------------------------------------------------------------------------- resource limits
MAX_MODEL_BYTES = 512 * 1024 * 1024
MAX_INDEX_BYTES = 512 * 1024 * 1024
MAX_INDEX_VECTORS = 250000
DEFAULT_LOAD_TIMEOUT_S = 180.0
MIN_LOAD_TIMEOUT_S = 1.0
MAX_LOAD_TIMEOUT_S = 600.0
MAX_RMS_GAIN_DB = 12.0
MAX_RMS_GAIN = 10.0 ** (MAX_RMS_GAIN_DB / 20.0)
RMS_FLOOR = 1e-12

# ----------------------------------------------------------------------------- block-size selection
BLOCK_STEPS = (60, 80, 100, 130, 160, 200, 250, 300)  # ms, block sizes that suit the RVC models
BLOCK_RATIOS = (0.67, 0.43, 0.27, 0.2)  # target fractions of the requested block, largest first
MAX_BLOCK_CANDIDATES = 5
MIN_BLOCK_MS = 40.0  # nothing below this is worth benchmarking
BLOCK_BUDGET = 0.25  # p95 inference time must stay below this fraction of the block
BLOCK_SPIKE = 0.5  # the slowest block must stay below this fraction of the block

# ----------------------------------------------------------------------------- Win32
WAIT_OBJECT_0 = 0x00000000
WAIT_TIMEOUT = 0x00000102
WAIT_FAILED = 0xFFFFFFFF
SYNCHRONIZE = 0x00100000
EVENT_MODIFY_STATE = 0x0002
PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
FILE_MAP_READ = 0x0004
ERROR_INVALID_PARAMETER = 87


@functools.lru_cache(maxsize=1)
def kernel32() -> Any:
    """Private kernel32 instance with explicit prototypes (does not touch ctypes.windll)."""
    k = ctypes.WinDLL("kernel32", use_last_error=True)
    handle, dword, boolean = wintypes.HANDLE, wintypes.DWORD, wintypes.BOOL
    k.OpenEventW.argtypes = [dword, boolean, wintypes.LPCWSTR]
    k.OpenEventW.restype = handle
    k.OpenFileMappingW.argtypes = [dword, boolean, wintypes.LPCWSTR]
    k.OpenFileMappingW.restype = handle
    k.OpenProcess.argtypes = [dword, boolean, dword]
    k.OpenProcess.restype = handle
    k.SetEvent.argtypes = [handle]
    k.SetEvent.restype = boolean
    k.WaitForSingleObject.argtypes = [handle, dword]
    k.WaitForSingleObject.restype = dword
    k.CloseHandle.argtypes = [handle]
    k.CloseHandle.restype = boolean
    return k


class WorkerError(Exception):
    """Expected failure, published to the client as the status text "code: message"."""

    def __init__(self, code: str, message: str, exit_code: int = EXIT_ERROR) -> None:
        super().__init__(f"{code}: {message}")
        self.code = code
        self.message = message
        self.exit_code = exit_code


class StopRequested(Exception):
    """The client asked the worker to stop (state -2), or there is no parent to serve."""


# ----------------------------------------------------------------------------- status text
def _fit_utf8(text: str, limit: int, keep_tail: bool = False) -> str:
    data = text.encode("utf-8", errors="replace")
    if len(data) <= limit:
        return text
    cut = data[-limit:] if keep_tail else data[:limit]
    return cut.decode("utf-8", errors="ignore")  # drops a split multi-byte character


def status_text(code: str, text: str) -> str:
    return _fit_utf8(f"{code}: {text}", STATUS_TEXT_BYTES - 1)


def error_status_text(code: str, detail: str) -> str:
    """'code: <tail of detail>': at most 500 characters and 511 UTF-8 bytes, code always kept."""
    prefix = f"{code}: "
    tail = detail.strip()[-(ERROR_STATUS_CHARS - len(prefix)):]
    room = STATUS_TEXT_BYTES - 1 - len(prefix.encode("utf-8"))
    return prefix + _fit_utf8(tail, room, keep_tail=True)


# ----------------------------------------------------------------------------- shared memory
class SharedMemory:
    """The protocol mapping: 4096-byte header, input area, output area (little-endian)."""

    def __init__(self, name: str) -> None:
        k = kernel32()
        probe = k.OpenFileMappingW(FILE_MAP_READ, False, name)
        if not probe:  # mmap(tagname=...) would silently create a new, empty mapping instead
            raise WorkerError("ipc_failed", f"shared memory {name!r} does not exist "
                                            f"(error {ctypes.get_last_error()})")
        k.CloseHandle(probe)
        try:
            self.mm = mmap.mmap(-1, MAP_BYTES, tagname=name, access=mmap.ACCESS_WRITE)
        except OSError as exc:
            raise WorkerError("ipc_failed", f"cannot map {MAP_BYTES} bytes of {name!r}: {exc}") from exc

    def u32(self, offset: int) -> int:
        return struct.unpack_from("<I", self.mm, offset)[0]

    def i32(self, offset: int) -> int:
        return struct.unpack_from("<i", self.mm, offset)[0]

    def f32(self, offset: int) -> float:
        return struct.unpack_from("<f", self.mm, offset)[0]

    def set_u32(self, offset: int, value: int) -> None:
        struct.pack_into("<I", self.mm, offset, value & 0xFFFFFFFF)

    def set_i32(self, offset: int, value: int) -> None:
        struct.pack_into("<i", self.mm, offset, value)

    def set_f32(self, offset: int, value: float) -> None:
        struct.pack_into("<f", self.mm, offset, value)

    @property
    def state(self) -> int:
        return self.i32(OFF_STATE)

    def check_protocol(self) -> None:
        magic, version = self.u32(OFF_MAGIC), self.u32(OFF_VERSION)
        if magic != MAGIC or version != PROTOCOL_VERSION:
            raise WorkerError("protocol_mismatch", f"expected magic 0x{MAGIC:08X} version {PROTOCOL_VERSION}, "
                                                   f"found magic 0x{magic:08X} version {version}")

    def check_sample_rate(self, sample_rate: int) -> None:
        header_rate = self.u32(OFF_SAMPLE_RATE)
        if header_rate != sample_rate:
            raise WorkerError("protocol_mismatch", f"header sample_rate {header_rate} != config sample_rate {sample_rate}")

    def write_text(self, text: str) -> None:
        data = text.encode("utf-8", errors="replace")[: STATUS_TEXT_BYTES - 1]
        self.mm[OFF_STATUS_TEXT:OFF_STATUS_TEXT + STATUS_TEXT_BYTES] = data.ljust(STATUS_TEXT_BYTES, b"\0")

    def transition(self, state: int, code: str, text: str) -> None:
        """Publish the status text, then the state; never overwrite a stop request (-2)."""
        current = self.state
        if current == STATE_STOP:
            raise StopRequested("stop requested")
        self.write_text(status_text(code, text))
        if current != state:
            self.set_i32(OFF_STATE, state)
        log.info("state %d %s: %s", state, code, text)

    def report_error(self, text: str) -> None:
        self.write_text(text)
        self.set_i32(OFF_STATE, STATE_ERROR)


class WinEvent:
    """A named auto-reset event created by the client."""

    def __init__(self, name: str) -> None:
        self.name = name
        self.handle = kernel32().OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, False, name)
        if not self.handle:
            raise WorkerError("ipc_failed", f"event {name!r} does not exist (error {ctypes.get_last_error()})")

    def wait(self, timeout_ms: int) -> int:
        return int(kernel32().WaitForSingleObject(self.handle, timeout_ms))

    def set(self) -> None:
        if not kernel32().SetEvent(self.handle):
            raise OSError(ctypes.get_last_error(), f"SetEvent failed: {self.name}")


# ----------------------------------------------------------------------------- configuration
@dataclass(frozen=True)
class WorkerConfig:
    sample_rate: int
    block_ms: float
    crossfade_ms: float
    extra_ms: float
    rvc_root: Optional[Path] = None
    assets_root: Optional[Path] = None
    model_path: Optional[Path] = None
    index_path: Optional[Path] = None
    heartbeat_s: float = 3.0
    load_timeout_s: float = DEFAULT_LOAD_TIMEOUT_S
    auto_block: bool = False
    fake_load_ms: float = 0.0
    fake_infer_ms: float = 0.0
    fake_block_ms: float = 0.0

    @property
    def zc(self) -> int:
        """Samples per 10 ms."""
        return self.sample_rate // 100

    @property
    def block_frame(self) -> int:
        return int(round(self.block_ms / 10.0)) * self.zc


RVC_FILES = ("infer/rtrvc.py", "infer/hubert.py", "infer/rmvpe.py", "configs/config.py", "tools/cuda_graph.py")
ASSET_FILES = ("hubert_base/config.json", "rmvpe/rmvpe.pt")


def _invalid(message: str) -> WorkerError:
    return WorkerError("config_invalid", message)


def _number(raw: dict, key: str, lo: float, hi: float, default: Optional[float] = None) -> float:
    value = raw.get(key, default)
    if value is None:
        raise _invalid(f"missing field '{key}'")
    if isinstance(value, bool) or not isinstance(value, (int, float)) or not math.isfinite(value):
        raise _invalid(f"'{key}' must be a number")
    if not lo <= value <= hi:
        raise _invalid(f"'{key}' = {value:g} is outside {lo:g}..{hi:g}")
    return float(value)


def _bool(raw: dict, key: str, default: bool = False) -> bool:
    value = raw.get(key, default)
    if not isinstance(value, bool):
        raise _invalid(f"'{key}' must be true or false")
    return value


def _path(raw: dict, key: str, required: bool = True) -> Optional[Path]:
    value = raw.get(key)
    if value in (None, ""):
        if required:
            raise _invalid(f"missing field '{key}'")
        return None
    if not isinstance(value, str):
        raise _invalid(f"'{key}' must be a path string")
    return Path(value).expanduser().resolve()


def load_config_source(source: str) -> Any:
    """Inline JSON when the argument starts with '{', otherwise a UTF-8 JSON file."""
    try:
        if source.lstrip().startswith("{"):
            return json.loads(source)
        return json.loads(Path(source).read_text(encoding="utf-8-sig"))
    except FileNotFoundError:
        raise _invalid(f"config file not found: {source}") from None
    except (OSError, ValueError) as exc:
        raise _invalid(f"cannot read config: {exc}") from exc


def parse_config(raw: Any, fake: bool) -> WorkerConfig:
    if not isinstance(raw, dict):
        raise _invalid("config must be a JSON object")
    rate = _number(raw, "sample_rate", 16000, 192000, default=48000)
    if rate != 48000:
        raise _invalid("'sample_rate' must be 48000 for protocol v1")
    sample_rate = int(rate)
    block_ms = _number(raw, "block_ms", 10, 1000)
    if abs(block_ms / 10.0 - round(block_ms / 10.0)) > 1e-6:
        raise _invalid("'block_ms' must be a multiple of 10 ms")
    if int(round(block_ms / 10.0)) * (sample_rate // 100) > MAX_FRAMES:
        raise _invalid(f"'block_ms' = {block_ms:g} exceeds {MAX_FRAMES} frames")
    fake_block_ms = _number(raw, "fake_block_ms", 0, 500, default=0.0)
    if fake_block_ms and (fake_block_ms < MIN_BLOCK_MS
                          or abs(fake_block_ms / 10.0 - round(fake_block_ms / 10.0)) > 1e-6):
        raise _invalid("'fake_block_ms' must be 0 or a multiple of 10 ms between 40 and 500")
    values: dict[str, Any] = dict(
        sample_rate=sample_rate,
        block_ms=block_ms,
        crossfade_ms=_number(raw, "crossfade_ms", 10, 500),
        extra_ms=_number(raw, "extra_ms", 0, 5000),
        heartbeat_s=_number(raw, "heartbeat_s", 0, 3600, default=3.0),
        load_timeout_s=_number(raw, "load_timeout_s", MIN_LOAD_TIMEOUT_S, MAX_LOAD_TIMEOUT_S,
                               default=DEFAULT_LOAD_TIMEOUT_S),
        auto_block=_bool(raw, "auto_block", False),
        fake_load_ms=_number(raw, "fake_load_ms", 0, 600000, default=0.0),
        fake_infer_ms=_number(raw, "fake_infer_ms", 0, 60000, default=0.0),
        fake_block_ms=fake_block_ms,
    )
    if not fake:  # validate every path before the slow imports
        rvc_root = _path(raw, "rvc_root")
        for rel in RVC_FILES:
            if not (rvc_root / rel).is_file():
                raise WorkerError("rvc_missing", f"RVC code not found: {rvc_root / rel}")
        assets_root = _path(raw, "assets_root")
        for rel in ASSET_FILES:
            if not (assets_root / rel).is_file():
                raise WorkerError("assets_missing", f"missing {assets_root / rel}")
        model_path = _path(raw, "model_path")
        if not model_path.is_file():
            raise WorkerError("model_missing", f"model file not found: {model_path}")
        values.update(rvc_root=rvc_root, assets_root=assets_root, model_path=model_path,
                      index_path=_path(raw, "index_path", required=False))
    return WorkerConfig(**values)


# ----------------------------------------------------------------------------- block-size selection
def p95_index(count: int) -> int:
    """Rank of the p95 sample in a sorted list; same rounding as the C++ side (10 samples: the max)."""
    return min(count - 1, int(math.floor(0.95 * (count - 1) + 0.5)))


def block_candidates(requested_ms: float) -> list[float]:
    """The requested block first, then up to four smaller steps to benchmark, largest first.

    Every ratio takes the largest step not above ratio * requested * 1.05; slots that no ratio
    fills go to the largest remaining steps below the request (100 ms -> [100, 80, 60]).
    """
    picked = [float(requested_ms)]

    def add(step: float) -> None:
        if len(picked) < MAX_BLOCK_CANDIDATES and MIN_BLOCK_MS <= step < requested_ms and step not in picked:
            picked.append(float(step))

    for ratio in BLOCK_RATIOS:
        limit = ratio * requested_ms * 1.05
        step = max((s for s in BLOCK_STEPS if s <= limit), default=None)
        if step is not None:
            add(step)
    for step in sorted(BLOCK_STEPS, reverse=True):
        add(step)
    return sorted(picked, reverse=True)


def choose_block(requested_ms: float, samples: Sequence[tuple[float, float, float]],
                 budget: float = BLOCK_BUDGET, spike: float = BLOCK_SPIKE) -> float:
    """Smallest measured block whose p95 <= budget * block and max <= spike * block.

    ``samples`` are ``(block_ms, p95_ms, max_ms)`` in measurement order. Unusable samples
    (non-finite or negative values, a block outside 40..requested ms or not a multiple of 10 ms,
    or max above 3 * p95) are ignored; without a passing sample the requested block is kept, so
    the result never exceeds it.
    """
    best: Optional[float] = None
    for block_ms, p95_ms, max_ms in samples:
        if not all(math.isfinite(v) and v >= 0 for v in (block_ms, p95_ms, max_ms)):
            continue
        if (not MIN_BLOCK_MS <= block_ms <= requested_ms
                or abs(block_ms / 10.0 - round(block_ms / 10.0)) > 1e-6):
            continue
        if max_ms > 3.0 * p95_ms:
            continue
        if p95_ms <= budget * block_ms and max_ms <= spike * block_ms:
            best = block_ms if best is None else min(best, block_ms)
    return float(requested_ms if best is None else best)


# ----------------------------------------------------------------------------- per-request parameters
@dataclass(frozen=True)
class Params:
    pitch: float = 0.0
    formant: float = 0.0
    index_rate: float = 0.0
    rms_mix: float = 1.0
    gate_db: float = -60.0
    f0_method: int = 0


def _clamp(value: float, lo: float, hi: float, default: float) -> float:
    return default if not math.isfinite(value) else min(hi, max(lo, value))


def read_params(shm: SharedMemory) -> Params:
    method = shm.u32(OFF_F0_METHOD)
    return Params(
        pitch=_clamp(shm.f32(OFF_PITCH), -36.0, 36.0, 0.0),
        formant=_clamp(shm.f32(OFF_FORMANT), -12.0, 12.0, 0.0),
        index_rate=_clamp(shm.f32(OFF_INDEX_RATE), 0.0, 1.0, 0.0),
        rms_mix=_clamp(shm.f32(OFF_RMS_MIX), 0.0, 1.0, 1.0),
        gate_db=_clamp(shm.f32(OFF_GATE_DB), -120.0, 0.0, -60.0),
        f0_method=method if method < len(F0_METHODS) else 0,
    )


# ----------------------------------------------------------------------------- engines
class FakeEngine:
    """Deterministic stand-in: each request returns the previous request's input (one block delay)."""

    def __init__(self, cfg: WorkerConfig, shm: SharedMemory) -> None:
        # fake_block_ms lets the C++ side exercise another block size without a GPU or a model.
        self.block_ms = cfg.fake_block_ms or cfg.block_ms
        self.block_frame = int(round(self.block_ms / 10.0)) * cfg.zc
        self._mm = shm.mm
        self._nbytes = self.block_frame * 4
        self._previous = bytes(self._nbytes)
        self._delay_ms = self.block_ms
        self._report_block = bool(cfg.fake_block_ms)
        self._infer_s = cfg.fake_infer_ms / 1000.0
        if cfg.fake_load_ms > 0:  # blocks the main thread like a real model load
            time.sleep(cfg.fake_load_ms / 1000.0)

    def process_block(self, params: Params) -> None:
        current = self._mm[INPUT_OFFSET:INPUT_OFFSET + self._nbytes]
        self._mm[OUTPUT_OFFSET:OUTPUT_OFFSET + self._nbytes] = self._previous
        self._previous = current
        if self._infer_s:
            time.sleep(self._infer_s)

    def ready_text(self) -> str:
        text = f"engine=fake device=cpu delay_ms={self._delay_ms:.0f}"
        return f"{text} block_ms={self.block_ms:.0f}" if self._report_block else text


@dataclass(frozen=True)
class ModelInfo:
    version: str
    f0: int
    sample_rate: int


def install_weights_only_guard(torch: Any) -> None:
    """Route every torch.load in this process through weights_only=True (design section 4)."""
    original = torch.load
    if getattr(original, "_qs_weights_only", False):
        return

    @functools.wraps(original)
    def load(*args: Any, **kwargs: Any) -> Any:
        if kwargs.get("weights_only") is False:
            log.warning("torch.load(weights_only=False) requested; forcing weights_only=True")
        kwargs["weights_only"] = True
        return original(*args, **kwargs)

    load._qs_weights_only = True  # type: ignore[attr-defined]
    torch.load = load


def install_import_shims() -> set[str]:
    """Let an upstream rtrvc.py import in the QianSheng venv; returns the names that were stubbed.

    praat-parselmouth (F0 method 'pm') is not in ai/requirements.txt and rtrvc.py imports it at
    module level; the i18n helper may have been removed from the vendored tree.
    """
    stubbed: set[str] = set()
    if importlib.util.find_spec("parselmouth") is None:
        # Do not install a raising module stub: transformers probes optional dependencies with
        # getattr() during import. rtrvc imports parselmouth only when the PM method is selected.
        stubbed.add("parselmouth")
    try:
        has_i18n = importlib.util.find_spec("i18n.i18n") is not None
    except ModuleNotFoundError:
        has_i18n = False
    if not has_i18n:
        package = types.ModuleType("i18n")
        package.__path__ = []  # type: ignore[attr-defined]
        module = types.ModuleType("i18n.i18n")

        class I18nAuto:
            def __init__(self, language: Optional[str] = None) -> None:
                self.language = "en_US"

            def __call__(self, key: str) -> str:
                return key

        module.I18nAuto = I18nAuto  # type: ignore[attr-defined]
        package.i18n = module  # type: ignore[attr-defined]
        sys.modules["i18n"], sys.modules["i18n.i18n"] = package, module
        stubbed.add("i18n")
    return stubbed


def check_file_size(path: Path, limit: int, kind: str) -> None:
    """Shared preflight for model import and worker loading (also catches a growing source file)."""
    size = path.stat().st_size
    if size > limit:
        raise ValueError(f"{kind} file is {size} bytes; limit is {limit} bytes ({limit // (1024 * 1024)} MiB)")


def read_index_bytes(np: Any, path: Path) -> Any:
    """Read at most the index limit, rechecking in case the file grew after stat()."""
    check_file_size(path, MAX_INDEX_BYTES, "index")
    data = np.fromfile(str(path), dtype=np.uint8, count=MAX_INDEX_BYTES + 1)
    if data.size > MAX_INDEX_BYTES:
        raise ValueError(f"index file exceeds {MAX_INDEX_BYTES} bytes ({MAX_INDEX_BYTES // (1024 * 1024)} MiB)")
    return data


def validate_index_metadata(index: Any, expected_dim: int) -> None:
    """Reject unusable/oversized indexes before reconstruct_n can allocate their vectors."""
    dimension, vectors = int(index.d), int(index.ntotal)
    if dimension != expected_dim:
        raise ValueError(f"index dimension {dimension}, model features have {expected_dim}")
    if vectors <= 0:
        raise ValueError("index holds no vectors (use the added_*.index file)")
    if vectors > MAX_INDEX_VECTORS:
        raise ValueError(f"index holds {vectors} vectors; limit is {MAX_INDEX_VECTORS}")


def inspect_model(torch: Any, path: Path) -> ModelInfo:
    """Load the checkpoint with weights_only=True and check that it is an RVC inference model."""
    try:
        check_file_size(path, MAX_MODEL_BYTES, "model")
        cpt = torch.load(str(path), map_location="cpu", weights_only=True)
    except Exception as exc:
        reason = str(exc).strip().splitlines()[0] if str(exc).strip() else ""
        raise WorkerError("model_invalid", f"{path.name} cannot be loaded safely (weights_only): "
                                           f"{type(exc).__name__}: {reason[:200]}") from exc
    try:
        config = list(cpt["config"])
        cpt["weight"]["emb_g.weight"]
        info = ModelInfo(str(cpt.get("version", "v1")), int(cpt.get("f0", 1)), int(config[-1]))
    except Exception as exc:
        raise WorkerError("model_invalid", f"{path.name} is not an RVC inference model "
                                           f"({type(exc).__name__}: {exc})") from exc
    if info.version not in ("v1", "v2"):
        raise WorkerError("model_invalid", f"unsupported RVC version {info.version!r}")
    return info


class _Tee(io.TextIOBase):
    def __init__(self, *streams: Any) -> None:
        self._streams = streams

    def write(self, text: str) -> int:
        for stream in self._streams:
            stream.write(text)
        return len(text)

    def flush(self) -> None:
        for stream in self._streams:
            stream.flush()


def create_rvc(rtrvc: Any, model_path: Path, config: Any) -> Any:
    """rtrvc.RVC() swallows load errors (it prints the traceback); detect that and say why."""
    captured = io.StringIO()
    previous = sys.stdout
    sys.stdout = _Tee(previous, captured)
    try:
        rvc = rtrvc.RVC(0.0, 0.0, str(model_path), "", 0.0, config, None)
    finally:
        sys.stdout = previous
    if getattr(rvc, "net_g", None) is None or getattr(rvc, "model", None) is None or not hasattr(rvc, "tgt_sr"):
        lines = [line.strip() for line in captured.getvalue().splitlines() if line.strip()]
        raise WorkerError("load_failed", f"RVC could not load the model: {lines[-1] if lines else 'see worker log'}")
    return rvc


def rms_mix_gain(input_rms: float, output_rms: float, rate: float) -> float:
    """Dependency-free RMS gain policy shared with the tensor implementation and unit tests."""
    if not math.isfinite(input_rms) or not math.isfinite(output_rms):
        return 0.0
    source = max(0.0, input_rms)
    target = max(RMS_FLOOR, output_rms)
    return min(MAX_RMS_GAIN, (source / target) ** (1.0 - rate))


def limit_output_sample(value: float) -> float:
    """Final safety policy: non-finite samples become zero; normal in-range samples are unchanged."""
    return 0.0 if not math.isfinite(value) else min(1.0, max(-1.0, value))


class RvcEngine:
    """Streaming RVC conversion, same algorithm as RVC realtime_gui.py / the RVCRealtimeVST worker:
    sliding window (extra + crossfade + SOLA search + block), 16 kHz resampling, rtrvc.RVC.infer with
    skip_head / return_length, optional RMS envelope mix, SOLA alignment with a sin^2 crossfade."""

    def __init__(self, cfg: WorkerConfig, shm: SharedMemory, stage: Callable[[str, str], None]) -> None:
        assert cfg.rvc_root and cfg.assets_root and cfg.model_path
        os.environ["QS_AI_ASSETS"] = str(cfg.assets_root)
        os.environ.setdefault("OPENBLAS_NUM_THREADS", "1")
        os.environ.setdefault("OMP_NUM_THREADS", "4")
        os.chdir(cfg.rvc_root)  # upstream code resolves some resources relative to the RVC root
        if str(cfg.rvc_root) not in sys.path:
            sys.path.insert(0, str(cfg.rvc_root))
        sys.argv = sys.argv[:1]  # configs.config.Config parses the RVC WebUI flags from sys.argv

        stage("load_torch", "Loading PyTorch")
        import librosa
        import numpy as np
        import torch
        import torch.nn.functional as F
        import torchaudio.transforms as tat

        install_weights_only_guard(torch)
        torch.set_grad_enabled(False)
        self.np, self.torch, self.F, self.librosa = np, torch, F, librosa

        stage("load_rvc", "Initializing RVC and the GPU")
        stubbed = install_import_shims()
        from configs.config import Config
        from infer import rtrvc
        from tools.cuda_graph import run_cuda_graph

        self.run_cuda_graph = run_cuda_graph
        self.f0_available = {
            "rmvpe": True,
            "fcpe": importlib.util.find_spec("torchfcpe") is not None,
            "pm": "parselmouth" not in stubbed,
        }
        self._f0_warned: set[str] = set()

        stage("load_model", "Loading the voice model")
        self.model = inspect_model(torch, cfg.model_path)
        self.rvc = create_rvc(rtrvc, cfg.model_path, Config())
        self.device = self.rvc.device
        self.is_half = bool(self.rvc.is_half)

        if self.model.f0:
            stage("load_f0", "Loading the pitch model")
            if not hasattr(self.rvc, "model_rmvpe"):
                from infer.rmvpe import RMVPE

                self.rvc.model_rmvpe = RMVPE(str(cfg.assets_root / "rmvpe" / "rmvpe.pt"),
                                             is_half=self.is_half, device=self.device)
        self.index_state = "0"
        if cfg.index_path is not None:
            stage("load_index", "Loading the retrieval index")
            self.index_state = self._load_index(cfg.index_path)

        self._tat = tat  # kept: the block benchmark rebuilds the stream for other block sizes
        self._init_stream(cfg, tat)
        self.input_view = np.ndarray((MAX_FRAMES,), dtype=np.float32, buffer=shm.mm, offset=INPUT_OFFSET)
        self.output_view = np.ndarray((MAX_FRAMES,), dtype=np.float32, buffer=shm.mm, offset=OUTPUT_OFFSET)

        stage("prewarm", "Warming up the GPU")
        started = time.perf_counter()
        self.prewarm()
        log.info("prewarm %.2f s", time.perf_counter() - started)

        candidates: list[float] = []
        if cfg.auto_block:
            stage("benchmark", "Choosing the block size")
            candidates = block_candidates(cfg.block_ms)
            started = time.perf_counter()
            try:
                chosen = choose_block(cfg.block_ms, self.benchmark_blocks(cfg, self._tat, candidates))
            except Exception as exc:  # a failed benchmark must never keep the worker from starting
                log.warning("block benchmark failed (%s: %s); keeping the requested block",
                            type(exc).__name__, exc)
                chosen = float(cfg.block_ms)
                self._init_stream(cfg, self._tat)  # the benchmark may have left another shape behind
            log.info("block benchmark %.2f s", time.perf_counter() - started)
            if chosen != self.block_ms:  # the stream still has the shape of the last measured block
                self._init_stream(replace(cfg, block_ms=chosen), self._tat)
            self.reset()
            self.prewarm()
            self.block_ms = float(chosen)
        log.info("block size: requested %.0f ms, candidates %s, chosen %.0f ms",
                 cfg.block_ms, candidates or [self.block_ms], self.block_ms)

    def _load_index(self, path: Path) -> str:
        """Attach a faiss index to the RVC object; problems disable retrieval instead of failing."""
        np = self.np
        try:
            import faiss

            # faiss.read_index cannot open non-ASCII paths on Windows; read through Python instead.
            data = read_index_bytes(np, path)
            index = faiss.deserialize_index(data)
            want = 768 if self.model.version == "v2" else 256
            validate_index_metadata(index, want)
            big_npy = index.reconstruct_n(0, index.ntotal)
        except Exception as exc:
            log.warning("retrieval index disabled (%s): %s: %s", path, type(exc).__name__, exc)
            return "error"
        self.rvc.index, self.rvc.big_npy, self.rvc.index_path = index, big_npy, str(path)
        log.info("index %s: %d vectors", path.name, index.ntotal)
        return "1"

    def _init_stream(self, cfg: WorkerConfig, tat: Any) -> None:
        torch, np, device = self.torch, self.np, self.device
        self.block_ms = float(cfg.block_ms)  # the shape this stream is built for
        self.sample_rate = cfg.sample_rate
        self.zc = zc = cfg.zc
        self.block_frame = cfg.block_frame
        self.block_frame_16k = 160 * self.block_frame // zc
        self.crossfade_frame = int(round(cfg.crossfade_ms / 10.0)) * zc
        # As in realtime_gui.py the SOLA overlap is capped at 40 ms, independent of the block length.
        self.sola_buffer_frame = min(self.crossfade_frame, 4 * zc)
        self.sola_search_frame = zc
        self.extra_frame = int(round(cfg.extra_ms / 10.0)) * zc
        # Guarantee enough context for the gated resample lookback (block + 4 * zc) even when
        # extra_ms == 0 and crossfade_ms < 30 ms.
        total = max(
            self.extra_frame + self.crossfade_frame + self.sola_search_frame + self.block_frame,
            self.block_frame + 4 * zc,
        )
        self.input_wav = torch.zeros(total, device=device, dtype=torch.float32)
        self.input_wav_res = torch.zeros(160 * total // zc, device=device, dtype=torch.float32)
        self.rms_buffer = np.zeros(4 * zc, dtype=np.float32)
        self.sola_buffer = torch.zeros(self.sola_buffer_frame, device=device, dtype=torch.float32)
        self.sola_den_kernel = torch.ones(1, 1, self.sola_buffer_frame, device=device, dtype=torch.float32)
        self.skip_head = self.extra_frame // zc
        self.return_length = (self.block_frame + self.sola_buffer_frame + self.sola_search_frame) // zc
        ramp = torch.linspace(0.0, 1.0, steps=self.sola_buffer_frame, device=device, dtype=torch.float32)
        self.fade_in_window = torch.sin(0.5 * np.pi * ramp) ** 2
        self.fade_out_window = 1 - self.fade_in_window
        self.resampler = tat.Resample(orig_freq=cfg.sample_rate, new_freq=16000, dtype=torch.float32).to(device)
        tgt_sr = int(self.rvc.tgt_sr)
        self.resampler2 = None
        if tgt_sr != cfg.sample_rate:
            self.resampler2 = tat.Resample(orig_freq=tgt_sr, new_freq=cfg.sample_rate, dtype=torch.float32).to(device)
        self.last_pitch: Optional[float] = None
        self.last_formant: Optional[float] = None

    def reset(self) -> None:
        self.input_wav.zero_()
        self.input_wav_res.zero_()
        self.rms_buffer.fill(0.0)
        self.sola_buffer.zero_()
        self.rvc.cache_pitch.zero_()
        self.rvc.cache_pitchf.zero_()

    def benchmark_blocks(self, cfg: WorkerConfig, tat: Any, candidates: Sequence[float], timed: int = 10,
                         per_candidate_budget_s: float = 2.0,
                         total_budget_s: float = 12.0) -> list[tuple[float, float, float]]:
        """Measure the candidates in order and return [(block_ms, p95_ms, max_ms)] of the timed blocks.

        The first block of a shape pays for the CUDA graph capture and is not timed. The loop stops
        at the first candidate that misses BLOCK_BUDGET / BLOCK_SPIKE (its sample is kept), when a
        candidate cannot deliver four samples within per_candidate_budget_s, when the total budget
        runs out (a half-measured candidate is dropped), or when process() raises.
        """
        np = self.np
        params = Params(gate_db=-60.0, rms_mix=0.5, index_rate=0.5 if self.index_state == "1" else 0.0)
        timed = max(1, int(timed))
        results: list[tuple[float, float, float]] = []
        started = time.perf_counter()
        for candidate in candidates:
            block_ms = float(candidate)
            if time.perf_counter() - started > total_budget_s:
                log.info("block benchmark: total budget of %.1f s reached before %.0f ms",
                         total_budget_s, block_ms)
                break
            try:
                self._init_stream(replace(cfg, block_ms=block_ms), tat)
                self.reset()
                phase = np.arange(self.block_frame, dtype=np.float32)
                probe = (0.05 * np.sin(2 * np.pi * 220.0 * phase / self.sample_rate)).astype(np.float32)
                candidate_started = time.perf_counter()
                self.process(probe, params)  # first block of this shape: CUDA graph capture, not timed
                durations: list[float] = []
                while len(durations) < timed:
                    block_started = time.perf_counter()
                    self.process(probe, params)
                    durations.append((time.perf_counter() - block_started) * 1000.0)
                    if len(durations) < 4 and time.perf_counter() - candidate_started > per_candidate_budget_s:
                        log.warning("block benchmark: %.0f ms is too slow to measure; stopping", block_ms)
                        return results
                    if time.perf_counter() - started > total_budget_s:
                        log.info("block benchmark: total budget of %.1f s reached during %.0f ms",
                                 total_budget_s, block_ms)
                        return results
            except Exception:
                log.warning("block benchmark: %.0f ms failed; stopping", block_ms, exc_info=True)
                return results
            durations.sort()
            p95_ms, max_ms = durations[p95_index(len(durations))], durations[-1]
            results.append((block_ms, p95_ms, max_ms))
            log.info("block benchmark: %.0f ms p95 %.1f max %.1f ms", block_ms, p95_ms, max_ms)
            if not (p95_ms <= BLOCK_BUDGET * block_ms and max_ms <= BLOCK_SPIKE * block_ms):
                break  # a smaller block has even less time per block: nothing below it can pass
        return results

    def prewarm(self) -> None:
        """Capture the CUDA graphs (gate off and on) and the F0/index paths, then clear all state."""
        np = self.np
        phase = np.arange(self.block_frame, dtype=np.float32)
        probe = (0.05 * np.sin(2 * np.pi * 220.0 * phase / self.sample_rate)).astype(np.float32)
        for _ in range(3):
            self.process(probe, Params())
        self.process(probe, Params(gate_db=-50.0, rms_mix=0.5, index_rate=0.5))
        if str(self.device).startswith("cuda"):
            self.torch.cuda.synchronize(self.device)
        self.reset()

    def _f0_method(self, code: int) -> str:
        name = F0_METHODS[code] if 0 <= code < len(F0_METHODS) else "rmvpe"
        if not self.f0_available.get(name, False):
            if name not in self._f0_warned:
                log.warning("F0 method %s is not installed; using rmvpe", name)
                self._f0_warned.add(name)
            name = "rmvpe"
        return name

    def _apply_params(self, params: Params) -> None:
        if params.pitch != self.last_pitch:
            self.rvc.change_key(params.pitch)
            self.last_pitch = params.pitch
        if params.formant != self.last_formant:
            self.rvc.change_formant(params.formant)
            self.last_formant = params.formant
        # Set directly: change_index_rate() would re-read the index with faiss.read_index.
        self.rvc.index_rate = params.index_rate if self.index_state == "1" else 0.0

    def _gate(self, indata: Any, threshold_db: float) -> Any:
        """realtime_gui.py input gate: returns block + 2 * zc samples (the last 20 ms are re-gated)."""
        np, zc = self.np, self.zc
        gated = np.append(self.rms_buffer, indata)
        rms = self.librosa.feature.rms(y=gated, frame_length=4 * zc, hop_length=zc)[:, 2:]
        gated = gated[2 * zc - zc // 2:]
        below = self.librosa.amplitude_to_db(rms, ref=1.0)[0] < threshold_db
        for i in np.flatnonzero(below):
            gated[i * zc:(i + 1) * zc] = 0
        return gated[zc // 2:]

    def _rms_envelope_gpu(self, wav: Any) -> Any:
        """Pure-PyTorch centered RMS envelope equivalent to librosa.feature.rms (no GPU->CPU sync)."""
        torch, F, zc = self.torch, self.F, self.zc
        frame_len = 4 * zc
        pad = frame_len // 2
        sq = wav.float().view(1, 1, -1)
        sq = sq * sq
        sq_pad = F.pad(sq, (pad, pad), mode="constant", value=0.0)
        mean_sq = F.avg_pool1d(sq_pad, kernel_size=frame_len, stride=zc)
        safe = torch.where(torch.isfinite(mean_sq), mean_sq.clamp_min(0.0), mean_sq)
        return torch.sqrt(safe)

    def _mix_rms(self, infer_wav: Any, rate: float) -> Any:
        torch, F = self.torch, self.F
        input_wav = self.input_wav[self.extra_frame:]
        rms1 = self._rms_envelope_gpu(input_wav[: infer_wav.shape[0]])
        rms1 = F.interpolate(rms1, size=infer_wav.shape[0] + 1, mode="linear", align_corners=True)[0, 0, :-1]
        rms2 = self._rms_envelope_gpu(infer_wav)
        rms2 = F.interpolate(rms2, size=infer_wav.shape[0] + 1, mode="linear", align_corners=True)[0, 0, :-1]
        # Remove the old 1e-3 denominator floor: it amplified near-silence by up to 1000x.
        # Zero/non-finite envelopes disable the mix; tiny valid levels get at most +12 dB.
        valid = torch.isfinite(rms1) & torch.isfinite(rms2)
        rms1 = torch.nan_to_num(rms1, nan=0.0, posinf=0.0, neginf=0.0).clamp_min(0.0)
        rms2 = torch.nan_to_num(rms2, nan=0.0, posinf=0.0, neginf=0.0).clamp_min(RMS_FLOOR)
        gain = torch.clamp(torch.pow(rms1 / rms2, 1.0 - rate), max=MAX_RMS_GAIN)
        infer_wav *= torch.where(valid, gain, torch.zeros_like(gain))
        return torch.nan_to_num(infer_wav, nan=0.0, posinf=0.0, neginf=0.0)

    def process(self, block: Any, params: Params) -> Any:
        np, torch, F = self.np, self.torch, self.F
        if block.shape[0] != self.block_frame:
            raise WorkerError("block_mismatch", f"request has {block.shape[0]} frames, worker block is {self.block_frame}")
        self._apply_params(params)
        indata = np.array(block, dtype=np.float32, copy=True)  # never alias the shared input area
        history = np.append(self.rms_buffer, indata)[-4 * self.zc:]
        if params.gate_db > -60.0:
            indata = self._gate(indata, params.gate_db)
        self.rms_buffer[:] = history  # kept current even while the gate is off

        n = indata.shape[0]
        self.input_wav[:-self.block_frame] = self.input_wav[self.block_frame:].clone()
        self.input_wav[-n:] = torch.from_numpy(indata).to(self.device)
        self.input_wav_res[:-self.block_frame_16k] = self.input_wav_res[self.block_frame_16k:].clone()
        resample_input = self.input_wav[-n - 2 * self.zc:]
        self.input_wav_res[-160 * (n // self.zc + 1):] = self.run_cuda_graph(
            self.resampler, "qs-input-resample", lambda audio: self.resampler(audio), resample_input)[160:]

        infer_wav = self.rvc.infer(self.input_wav_res, self.block_frame_16k, self.skip_head,
                                   self.return_length, self._f0_method(params.f0_method))
        if self.resampler2 is not None:
            infer_wav = self.run_cuda_graph(
                self.resampler2, "qs-output-resample", lambda audio: self.resampler2(audio), infer_wav)
        infer_wav = torch.nan_to_num(infer_wav.float(), nan=0.0, posinf=0.0, neginf=0.0)
        if params.rms_mix < 1.0:
            infer_wav = self._mix_rms(infer_wav, params.rms_mix)

        # SOLA (from DDSP-SVC, as in realtime_gui.py)
        conv_input = infer_wav[None, None, : self.sola_buffer_frame + self.sola_search_frame]
        cor_nom = F.conv1d(conv_input, self.sola_buffer[None, None, :])
        cor_den = torch.sqrt(F.conv1d(conv_input**2, self.sola_den_kernel) + 1e-8)
        sola_offset = int(torch.argmax(cor_nom[0, 0] / cor_den[0, 0]))
        infer_wav = infer_wav[sola_offset:]
        infer_wav[: self.sola_buffer_frame] *= self.fade_in_window
        infer_wav[: self.sola_buffer_frame] += self.sola_buffer * self.fade_out_window
        self.sola_buffer[:] = infer_wav[self.block_frame:self.block_frame + self.sola_buffer_frame]
        output = infer_wav[: self.block_frame].cpu().numpy()
        output = np.nan_to_num(output, copy=False, nan=0.0, posinf=0.0, neginf=0.0)
        np.clip(output, -1.0, 1.0, out=output)  # final limiter, including crossfade overshoot
        return output

    def process_block(self, params: Params) -> None:
        self.output_view[: self.block_frame] = self.process(self.input_view[: self.block_frame], params)

    def ready_text(self) -> str:
        crossfade_ms = 1000.0 * self.sola_buffer_frame / self.sample_rate
        delay_ms = 1000.0 * (self.crossfade_frame + self.sola_search_frame) / self.sample_rate
        return (f"engine=rvc device={self.device} half={int(self.is_half)} version={self.model.version} "
                f"tgt_sr={self.model.sample_rate} f0={self.model.f0} index={self.index_state} "
                f"crossfade_ms={crossfade_ms:.0f} delay_ms={delay_ms:.0f} block_ms={self.block_ms:.0f}")


# ----------------------------------------------------------------------------- lifetime
def flush_logs() -> None:
    for handler in logging.getLogger().handlers:
        try:
            handler.flush()
        except Exception:
            pass
    for stream in (sys.stdout, sys.stderr):
        try:
            if stream is not None:
                stream.flush()
        except Exception:
            pass


def hard_exit(code: int, reason: str) -> None:
    log.info("exiting with code %d: %s", code, reason)
    flush_logs()
    os._exit(code)


def open_parent(pid: int) -> Optional[int]:
    """Handle to wait on; raises StopRequested when the process no longer exists."""
    if pid <= 0:
        log.warning("no parent process to watch")
        return None
    handle = kernel32().OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, False, pid)
    if handle:
        return handle
    error = ctypes.get_last_error()
    if error == ERROR_INVALID_PARAMETER:
        raise StopRequested(f"parent process {pid} is not running")
    log.warning("cannot watch parent process %d (error %d)", pid, error)
    return None


class LoadWatchdog(threading.Thread):
    """Independent hard deadline for the entire engine constructor, including imports and prewarm."""

    def __init__(self, timeout_s: float, shm: Optional[SharedMemory] = None) -> None:
        super().__init__(name="qs-load-watchdog", daemon=True)
        self.timeout_s = timeout_s
        self._shm = shm
        self.finished = threading.Event()
        self._lock = threading.Lock()
        self._complete = False

    def complete(self) -> None:
        with self._lock:
            self._complete = True
            self.finished.set()

    def run(self) -> None:
        if self.finished.wait(self.timeout_s):
            return
        with self._lock:
            if self._complete:  # completion raced the deadline
                return
            self._complete = True
        reason = f"engine loading exceeded {self.timeout_s:g} s"
        if self._shm is not None:
            try:
                self._shm.transition(STATE_ERROR, "load_timeout", reason)
            except StopRequested:
                os._exit(EXIT_OK)
        # Logging and flushing may block on a broken disk; the deadline must not depend on either.
        os._exit(EXIT_LOAD_TIMEOUT)


class Watchdog(threading.Thread):
    """Ends the process when the parent exits, or when a stop request is not honoured - also while
    the main thread is busy loading (imports, model load, CUDA warm-up) and cannot poll."""

    def __init__(self, shm: SharedMemory, parent: Optional[int], parent_pid: int) -> None:
        super().__init__(name="qs-watchdog", daemon=True)
        self._shm = shm
        self._parent = parent
        self._parent_pid = parent_pid
        self.serving = threading.Event()

    def run(self) -> None:
        stop_seen: Optional[float] = None
        while True:
            if self._parent:
                result = kernel32().WaitForSingleObject(self._parent, WATCHDOG_POLL_MS)
                if result == WAIT_OBJECT_0:
                    hard_exit(EXIT_OK, f"parent process {self._parent_pid} exited")
                if result == WAIT_FAILED:
                    log.warning("parent wait failed (error %d); parent no longer watched", ctypes.get_last_error())
                    self._parent = None
            else:
                time.sleep(WATCHDOG_POLL_MS / 1000.0)
            if self._shm.state != STATE_STOP:
                stop_seen = None
            elif not self.serving.is_set():
                hard_exit(EXIT_OK, "stop requested while loading")
            elif stop_seen is None:
                stop_seen = time.monotonic()
            elif time.monotonic() - stop_seen > STOP_GRACE_S:
                hard_exit(EXIT_OK, "stop requested; the serving loop did not exit in time")


class TimingLog:
    """Logs an infer_ms summary every `every` blocks."""

    def __init__(self, block_ms: float, every: int = 500) -> None:
        self.block_ms = block_ms
        self.every = every
        self.values: list[float] = []

    def add(self, value_ms: float) -> None:
        self.values.append(value_ms)
        if len(self.values) >= self.every:
            values = sorted(self.values)
            log.info("infer_ms over %d blocks: p50 %.1f p95 %.1f max %.1f (block %.0f ms)", len(values),
                     values[len(values) // 2], values[int(0.95 * (len(values) - 1))], values[-1], self.block_ms)
            self.values.clear()


def serve(shm: SharedMemory, request: WinEvent, response: WinEvent, engine: Any, cfg: WorkerConfig,
          watchdog: Watchdog) -> int:
    watchdog.serving.set()
    timing = TimingLog(engine.block_ms)  # the benchmark may have picked another block
    last_request = time.monotonic()
    while True:
        result = request.wait(SERVE_POLL_MS)
        if shm.state == STATE_STOP:
            log.info("stop requested")
            response.set()
            return EXIT_OK
        if result == WAIT_TIMEOUT:
            if cfg.heartbeat_s > 0 and time.monotonic() - last_request > cfg.heartbeat_s:
                raise WorkerError("heartbeat_timeout", f"no request for {cfg.heartbeat_s:g} s", EXIT_HEARTBEAT)
            continue
        if result != WAIT_OBJECT_0:
            raise OSError(ctypes.get_last_error(), "WaitForSingleObject(request) failed")
        sequence = shm.u32(OFF_REQUEST_SEQ)
        if sequence == shm.u32(OFF_RESPONSE_SEQ):
            continue  # spurious wake-up: nothing pending
        last_request = time.monotonic()
        frames = shm.u32(OFF_FRAMES)
        started = time.perf_counter()
        if frames:  # frames == 0 is a heartbeat: answer without touching the stream
            if frames != engine.block_frame:
                raise WorkerError("block_mismatch", f"request has {frames} frames, worker block is {engine.block_frame}")
            engine.process_block(read_params(shm))
        elapsed_ms = (time.perf_counter() - started) * 1000.0
        shm.set_f32(OFF_INFER_MS, elapsed_ms)
        shm.set_u32(OFF_RESPONSE_SEQ, sequence)
        response.set()
        if frames:
            timing.add(elapsed_ms)


def run(args: argparse.Namespace) -> int:
    log.info("worker start: pid %d, parent %d, python %s, fake_engine=%s, map %s",
             os.getpid(), args.parent_pid, sys.version.split()[0], args.fake_engine, args.map)
    shm: Optional[SharedMemory] = None
    response: Optional[WinEvent] = None
    try:
        shm = SharedMemory(args.map)
        request = WinEvent(args.request)
        response = WinEvent(args.response)
        shm.check_protocol()
        host_pid = shm.u32(OFF_HOST_PID)
        if host_pid and host_pid != args.parent_pid:
            log.warning("header host_pid %d differs from --parent-pid %d", host_pid, args.parent_pid)
        watchdog = Watchdog(shm, open_parent(args.parent_pid), args.parent_pid)
        watchdog.start()
        shm.transition(STATE_STARTING, "starting", f"Worker started (pid {os.getpid()})")
        cfg = parse_config(load_config_source(args.config), fake=args.fake_engine)
        shm.check_sample_rate(cfg.sample_rate)
        log.info("config: %s", cfg)
        shm.transition(STATE_LOADING, "loading", "Loading the voice engine")
        started = time.perf_counter()
        load_watchdog = LoadWatchdog(cfg.load_timeout_s, shm)
        load_watchdog.start()
        try:
            if args.fake_engine:
                engine: Any = FakeEngine(cfg, shm)
            else:
                engine = RvcEngine(cfg, shm, lambda code, text: shm.transition(STATE_LOADING, code, text))
        finally:
            load_watchdog.complete()  # never let a completed load trigger the serving-loop watchdog
        log.info("engine loaded in %.2f s", time.perf_counter() - started)
        shm.transition(STATE_READY, "ready", engine.ready_text())
        code = serve(shm, request, response, engine, cfg, watchdog)
        loaded = sorted(name for name in ("numpy", "torch", "torchaudio", "librosa") if name in sys.modules)
        log.info("heavy modules loaded: %s", ", ".join(loaded) or "none")
        return code
    except StopRequested as exc:
        log.info("exiting: %s", exc)
        if response is not None:
            response.set()
        return EXIT_OK
    except BaseException as exc:  # report everything so the client never waits forever
        if isinstance(exc, WorkerError):
            code, detail, exit_code = exc.code, exc.message, exc.exit_code
            log.error("%s: %s", code, detail, exc_info=exc.__cause__ is not None)
        else:
            code, detail, exit_code = "exception", traceback.format_exc(), EXIT_ERROR
            log.error("unhandled exception\n%s", detail)
        try:
            if shm is not None:
                shm.report_error(error_status_text(code, detail))
            if response is not None:
                response.set()
        except Exception:
            log.exception("could not publish the error")
        return exit_code


def configure_logging() -> None:
    stream = sys.stderr
    if stream is None:  # started without a console and without redirection
        stream = sys.stderr = open(os.devnull, "w", encoding="utf-8")
    else:
        try:
            stream.reconfigure(encoding="utf-8", errors="backslashreplace", line_buffering=True)
        except (AttributeError, ValueError):
            pass
    sys.stdout = stream  # RVC reports through print(); keep a single, ordered log stream
    logging.basicConfig(level=logging.INFO, stream=stream, force=True,
                        format="%(asctime)s.%(msecs)03d %(levelname).1s %(name)s: %(message)s",
                        datefmt="%Y-%m-%d %H:%M:%S")
    logging.getLogger("numba").setLevel(logging.WARNING)


def parse_args(argv: Optional[Sequence[str]] = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(prog="python -m qs_ai.worker", description="QianSheng AI realtime voice worker")
    parser.add_argument("--map", required=True, help="shared memory name")
    parser.add_argument("--request", required=True, help="request event name (auto-reset)")
    parser.add_argument("--response", required=True, help="response event name (auto-reset)")
    parser.add_argument("--config", required=True, help="JSON object, or the path of a UTF-8 JSON file")
    parser.add_argument("--parent-pid", type=int, required=True, help="exit when this process ends (0: not watched)")
    parser.add_argument("--fake-engine", action="store_true", help="one-block delay, no torch (for tests)")
    return parser.parse_args(argv)


def main(argv: Optional[Sequence[str]] = None) -> int:
    args = parse_args(argv)
    configure_logging()
    return run(args)


if __name__ == "__main__":
    exit_code = main()
    flush_logs()
    os._exit(exit_code)  # skip interpreter teardown (CUDA graphs, daemon watchdog): exit promptly
