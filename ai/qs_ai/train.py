"""Train an RVC v2 48 kHz voice: python -m qs_ai.train --data DIR --name NAME --consent

Stages: scan -> prepare -> preprocess -> f0 -> features -> filelist -> train -> index -> package.
Every stage reports on stdout as single-line JSON:
    QS_TRAIN {"stage": ..., "status": "running|ok|error", "progress": 0..1, "message": ...}
(train lines add epoch / total_epochs / eta_s; every line adds "overall" 0..1; error
lines add a machine-readable "code"). Other stdout lines are log text (UTF-8).
Exit codes: 0 ok, 1 failed, 2 usage error or missing --consent, 130 interrupted.
The RVC steps run the vendored scripts in ai/rvc exactly as the RVC WebUI runs them.
"""

from __future__ import annotations

import argparse
import json
import math
import os
import queue
import random
import re
import shutil
import stat
import subprocess
import sys
import threading
import time
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any, Callable

import numpy as np

from qs_ai import dataset
from qs_ai.paths import (
    QS_AI_VERSION,
    RVC_DIR,
    Layout,
    is_ascii,
    resolve_ai_root,
    rvc_env,
    validate_voice_name,
    work_id,
)

STAGES = ("scan", "prepare", "preprocess", "f0", "features", "filelist", "train", "index", "package")
# Share of the whole run per stage, for the "overall" field (training dominates).
STAGE_WEIGHTS = {
    "scan": 0.01, "prepare": 0.03, "preprocess": 0.04, "f0": 0.04, "features": 0.05,
    "filelist": 0.01, "train": 0.78, "index": 0.03, "package": 0.01,
}

CONSENT_TEXT = "我确认这些录音是我本人的声音，或我已获得声音主人的明确授权；我不会用它冒充他人或进行欺诈。"

SAMPLE_RATE = 48000
SR_TAG = "48k"
VERSION = "v2"
FEATURE_DIM = 768
SPEAKER_ID = 0
MUTE_SECONDS = 3
INPUT_DIR = "_input"  # prepared copies of the user's files (48 kHz mono float WAV)
MUTE_DIR = "mute"  # generated silence sample (RVC WebUI: logs/mute)
PACKAGE_TMP = "_package"
OLD_MODEL = "_old_model"

EXIT_OK, EXIT_FAILED, EXIT_USAGE, EXIT_INTERRUPTED = 0, 1, 2, 130


class TrainError(Exception):
    def __init__(self, stage: str, code: str, message: str):
        super().__init__(message)
        self.stage = stage
        self.code = code
        self.message = message


# ---------------------------------------------------------------- reporting


class Reporter:
    """QS_TRAIN lines and forwarded RVC output on stdout, everything mirrored to the log."""

    def __init__(self) -> None:
        self.log_file = None
        self.overall_done = 0.0  # sum of weights of finished stages
        self.lock = threading.Lock()

    def open_log(self, path: Path) -> None:
        path.parent.mkdir(parents=True, exist_ok=True)
        self.log_file = open(path, "a", encoding="utf-8", buffering=1)

    def _write(self, line: str) -> None:
        with self.lock:
            try:
                sys.stdout.write(line + "\n")
                sys.stdout.flush()
            except (OSError, ValueError):
                pass  # parent closed the pipe; keep training, the log still gets it
            if self.log_file is not None:
                self.log_file.write(line + "\n")

    def text(self, line: str) -> None:
        self._write(line)

    def emit(self, stage: str, status: str, progress: float | None = None, message: str = "", **extra: Any) -> None:
        if progress is None:
            progress = 1.0 if status == "ok" else 0.0
        progress = min(1.0, max(0.0, float(progress)))
        weight = STAGE_WEIGHTS.get(stage, 0.0)
        overall = self.overall_done + weight * (progress if status != "ok" else 1.0)
        payload: dict[str, Any] = {
            "stage": stage,
            "status": status,
            "progress": round(progress, 4),
            "overall": round(min(1.0, overall), 4),
            "message": message,
        }
        payload.update({k: v for k, v in extra.items() if v is not None})
        self._write("QS_TRAIN " + json.dumps(payload, ensure_ascii=True))
        if status == "ok":
            self.overall_done += weight

    def close(self) -> None:
        if self.log_file is not None:
            self.log_file.close()
            self.log_file = None


# ---------------------------------------------------------------- job state


@dataclass
class Device:
    cuda: bool = False
    name: str = "cpu"
    vram_bytes: int = 0
    fp16: bool = False


@dataclass
class Job:
    args: argparse.Namespace
    layout: Layout
    name: str
    wid: str
    rep: Reporter
    device: Device = field(default_factory=Device)
    scan: dataset.ScanResult | None = None
    dataset_seconds: float = 0.0
    sliced_seconds: float = 0.0
    epochs: int = 0
    batch_size: int = 0
    cache_gpu: bool = False
    f0_stats: tuple[float, float, float] = (0.0, 0.0, 0.0)
    consent_time: str = ""
    timings: dict[str, float] = field(default_factory=dict)
    env: dict[str, str] = field(default_factory=dict)

    @property
    def exp_dir(self) -> Path:
        return self.layout.work / self.wid

    @property
    def input_dir(self) -> Path:
        return self.exp_dir / INPUT_DIR

    @property
    def mute_dir(self) -> Path:
        return self.exp_dir / MUTE_DIR

    @property
    def model_dir(self) -> Path:
        return self.layout.models / self.name

    @property
    def weights_file(self) -> Path:
        return self.layout.rvc_weights / f"{self.wid}.pth"


# ---------------------------------------------------------------- process helpers


_JOB_HANDLE = None


def kill_children_on_exit() -> None:
    """Put this process into a Windows job object that kills every child when we exit.

    The caller cancels training by ending our process (tree); this guarantees that the
    RVC subprocesses and their multiprocessing workers never outlive us.
    """
    global _JOB_HANDLE
    if os.name != "nt" or _JOB_HANDLE is not None:
        return
    import ctypes
    from ctypes import wintypes

    class BasicLimits(ctypes.Structure):
        _fields_ = [
            ("PerProcessUserTimeLimit", ctypes.c_int64), ("PerJobUserTimeLimit", ctypes.c_int64),
            ("LimitFlags", wintypes.DWORD), ("MinimumWorkingSetSize", ctypes.c_size_t),
            ("MaximumWorkingSetSize", ctypes.c_size_t), ("ActiveProcessLimit", wintypes.DWORD),
            ("Affinity", ctypes.c_size_t), ("PriorityClass", wintypes.DWORD),
            ("SchedulingClass", wintypes.DWORD),
        ]

    class IoCounters(ctypes.Structure):
        _fields_ = [(n, ctypes.c_uint64) for n in (
            "ReadOperationCount", "WriteOperationCount", "OtherOperationCount",
            "ReadTransferCount", "WriteTransferCount", "OtherTransferCount")]

    class ExtendedLimits(ctypes.Structure):
        _fields_ = [
            ("BasicLimitInformation", BasicLimits), ("IoInfo", IoCounters),
            ("ProcessMemoryLimit", ctypes.c_size_t), ("JobMemoryLimit", ctypes.c_size_t),
            ("PeakProcessMemoryUsed", ctypes.c_size_t), ("PeakJobMemoryUsed", ctypes.c_size_t),
        ]

    k32 = ctypes.WinDLL("kernel32", use_last_error=True)
    k32.CreateJobObjectW.restype = wintypes.HANDLE
    k32.CreateJobObjectW.argtypes = [wintypes.LPVOID, wintypes.LPCWSTR]
    k32.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, wintypes.LPVOID, wintypes.DWORD]
    k32.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    k32.GetCurrentProcess.restype = wintypes.HANDLE
    job = k32.CreateJobObjectW(None, None)
    if not job:
        return
    info = ExtendedLimits()
    info.BasicLimitInformation.LimitFlags = 0x2000  # JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE
    if k32.SetInformationJobObject(job, 9, ctypes.byref(info), ctypes.sizeof(info)) and \
            k32.AssignProcessToJobObject(job, k32.GetCurrentProcess()):
        _JOB_HANDLE = job  # never closed: the job dies with this process


def _pump(index: int, stream: Any, sink: "queue.Queue[tuple[int, str | None]]") -> None:
    try:
        for raw in iter(stream.readline, b""):
            sink.put((index, raw.decode("utf-8", "replace").rstrip("\r\n")))
    finally:
        sink.put((index, None))


def run_rvc(job: Job, stage: str, commands: list[list[str]],
            on_line: Callable[[int, str], None] | None = None, cwd: Path | None = None) -> None:
    """Run vendored RVC modules (python -m ...) in parallel; forward and parse their output."""
    procs: list[subprocess.Popen] = []
    lines: "queue.Queue[tuple[int, str | None]]" = queue.Queue()
    try:
        for i, cmd in enumerate(commands):
            full = [sys.executable, "-m", *cmd]
            job.rep.text("[qs_ai] $ " + subprocess.list2cmdline(full))
            proc = subprocess.Popen(
                full, cwd=str(cwd or job.exp_dir), env=job.env,
                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            )
            procs.append(proc)
            threading.Thread(target=_pump, args=(i, proc.stdout, lines), daemon=True).start()
        open_streams = len(procs)
        while open_streams:
            try:
                index, line = lines.get(timeout=0.5)
            except queue.Empty:
                continue
            if line is None:
                open_streams -= 1
                continue
            if line.startswith("QS_RVC_PROGRESS "):
                job.rep.log_file and job.rep.log_file.write(line + "\n")
            else:
                job.rep.text(line)
            if on_line is not None:
                on_line(index, line)
        codes = [p.wait() for p in procs]
    except BaseException:
        for p in procs:
            if p.poll() is None:
                _kill_tree(p)
        raise
    failed = [c for c in codes if c != 0]
    if failed:
        raise TrainError(stage, "rvc_failed", f"RVC {stage} step failed (exit code {failed[0]}); see the log")


def _kill_tree(proc: subprocess.Popen) -> None:
    if os.name == "nt":
        subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False)
    else:
        proc.kill()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        pass


def rmtree(path: Path) -> None:
    """shutil.rmtree that copes with read-only files and briefly locked files on Windows."""
    if not path.exists():
        return

    def onerror(func: Callable, p: str, _exc: Any) -> None:
        try:
            os.chmod(p, stat.S_IWRITE)
            func(p)
        except OSError:
            pass

    for attempt in range(5):
        shutil.rmtree(path, onerror=onerror)
        if not path.exists():
            return
        time.sleep(0.5 * (attempt + 1))
    if path.exists():
        raise OSError(f"Could not delete {path}")


def progress_parser(pattern: str, count: int) -> tuple[Callable[[int, str], None], Callable[[], float]]:
    """Track 'x/y' progress lines from `count` parallel processes; returns (on_line, fraction)."""
    regex = re.compile(pattern)
    fractions = [0.0] * count

    def on_line(index: int, line: str) -> None:
        m = regex.search(line)
        if m and int(m.group(2)) > 0:
            fractions[index] = max(fractions[index], int(m.group(1)) / int(m.group(2)))

    return on_line, lambda: sum(fractions) / max(1, count)


class Throttle:
    def __init__(self, interval: float = 1.0) -> None:
        self.interval = interval
        self.last = 0.0

    def ready(self) -> bool:
        now = time.monotonic()
        if now - self.last >= self.interval:
            self.last = now
            return True
        return False


# ---------------------------------------------------------------- RVC data layout helpers


def stems(folder: Path) -> set[str]:
    """RVC's name key: the file name up to the first dot (webui.py click_train)."""
    if not folder.is_dir():
        return set()
    return {name.split(".")[0] for name in os.listdir(folder)}


def coarse_f0(f0: np.ndarray) -> np.ndarray:
    """RVC's 256-bin coarse pitch (train/dataset/extract_f0.py FeatureInput.coarse_f0)."""
    f0_bin, f0_max, f0_min = 256, 1100.0, 50.0
    f0_mel_min = 1127 * np.log(1 + f0_min / 700)
    f0_mel_max = 1127 * np.log(1 + f0_max / 700)
    f0_mel = 1127 * np.log(1 + f0 / 700)
    f0_mel[f0_mel > 0] = (f0_mel[f0_mel > 0] - f0_mel_min) * (f0_bin - 2) / (f0_mel_max - f0_mel_min) + 1
    f0_mel[f0_mel <= 1] = 1
    f0_mel[f0_mel > f0_bin - 1] = f0_bin - 1
    return np.rint(f0_mel).astype(int)


def write_mute_sample(mute_dir: Path) -> None:
    """Generate RVC's "mute" training sample (WebUI: logs/mute from mute.zip) locally.

    Silent 48 kHz ground truth, silent 16 kHz audio (HuBERT features are computed
    from it by the regular feature extractor) and zero F0 (coarse bin 1).
    """
    from scipy.io import wavfile

    for sub in ("0_gt_wavs", "1_16k_wavs", "2a_f0", "2b-f0nsf"):
        (mute_dir / sub).mkdir(parents=True, exist_ok=True)
    wavfile.write(str(mute_dir / "0_gt_wavs" / f"mute{SR_TAG}.wav"), SAMPLE_RATE,
                  np.zeros(MUTE_SECONDS * SAMPLE_RATE, dtype=np.float32))
    wavfile.write(str(mute_dir / "1_16k_wavs" / "mute.wav"), 16000,
                  np.zeros(MUTE_SECONDS * 16000, dtype=np.float32))
    frames = MUTE_SECONDS * 16000 // 160 + 1  # RMVPE frames (hop 160, centered)
    f0 = np.zeros(frames, dtype=np.float64)
    np.save(str(mute_dir / "2a_f0" / "mute.wav.npy"), coarse_f0(f0.copy()), allow_pickle=False)
    np.save(str(mute_dir / "2b-f0nsf" / "mute.wav.npy"), f0, allow_pickle=False)


def build_filelist(exp_dir: Path, mute_dir: Path, speaker_id: int = SPEAKER_ID,
                   rng: random.Random | None = None) -> tuple[list[str], list[str]]:
    """Port of RVC webui.py run_train_model() filelist generation (single speaker, F0, v2, 48k).

    Returns (lines in file order, training sample names).
    """
    exp = str(exp_dir)
    gt_wavs_dir = os.path.join(exp, "0_gt_wavs")
    feature_dir = os.path.join(exp, f"3_feature{FEATURE_DIM}")
    f0_dir = os.path.join(exp, "2a_f0")
    f0nsf_dir = os.path.join(exp, "2b-f0nsf")
    names = stems(Path(gt_wavs_dir)) & stems(Path(feature_dir)) & stems(Path(f0_dir)) & stems(Path(f0nsf_dir))
    opt = []
    for name in sorted(names):
        opt.append(
            "%s/%s.wav|%s/%s.npy|%s/%s.wav.npy|%s/%s.wav.npy|%s"
            % (
                gt_wavs_dir.replace("\\", "\\\\"), name,
                feature_dir.replace("\\", "\\\\"), name,
                f0_dir.replace("\\", "\\\\"), name,
                f0nsf_dir.replace("\\", "\\\\"), name,
                speaker_id,
            )
        )
    mute = str(mute_dir)
    for _ in range(2):
        opt.append(
            "%s/0_gt_wavs/mute%s.wav|%s/3_feature%s/mute.npy|%s/2a_f0/mute.wav.npy|%s/2b-f0nsf/mute.wav.npy|%s"
            % (mute, SR_TAG, mute, FEATURE_DIM, mute, mute, speaker_id)
        )
    (rng or random).shuffle(opt)
    return opt, sorted(names)


def write_filelist(exp_dir: Path, lines: list[str]) -> Path:
    path = exp_dir / "filelist.txt"
    with open(path, "w", encoding="utf8") as f:
        f.write("\n".join(lines))
    return path


def write_train_config(exp_dir: Path) -> Path:
    """config.json for train/train.py: RVC's configs/v2/48k.json, written like the WebUI does."""
    path = exp_dir / "config.json"
    if path.exists():
        config_data = json.loads(path.read_text(encoding="utf-8"))
    else:
        config_data = json.loads((RVC_DIR / "configs" / VERSION / f"{SR_TAG}.json").read_text(encoding="utf-8"))
    config_data.pop("speaker_info", None)
    with open(path, "w", encoding="utf8") as f:
        json.dump(config_data, f, ensure_ascii=False, indent=4, sort_keys=True)
        f.write("\n")
    return path


def f0_statistics(f0nsf_files: list[Path]) -> tuple[float, float, float]:
    """(median, p10, p90) in Hz of the extracted continuous F0 (2b-f0nsf), voiced values only."""
    parts = [np.load(str(p)).astype(np.float64).ravel() for p in f0nsf_files]
    values = np.concatenate(parts) if parts else np.zeros(0)
    values = values[np.isfinite(values) & (values > 0)]
    if values.size == 0:
        return 0.0, 0.0, 0.0
    p10, p50, p90 = np.percentile(values, [10, 50, 90])
    return round(float(p50), 1), round(float(p10), 1), round(float(p90), 1)


def estimate_cache_bytes(gt_wav_files: list[Path]) -> int:
    """GPU memory that train.py -c 1 needs to keep every (padded) training batch on the GPU."""
    total = 0
    for p in gt_wav_files:
        samples = max(0, (p.stat().st_size - 58) // 4)  # float32 WAV
        frames = samples // 480
        total += samples * 4 + frames * (1025 * 4 + FEATURE_DIM * 4 + 12)
    return int(total * 1.25)  # bucket padding


def wav_seconds(files: list[Path]) -> float:
    import soundfile as sf

    total = 0.0
    for p in files:
        info = sf.info(str(p))
        total += info.frames / info.samplerate
    return total


def now_iso() -> str:
    return datetime.now().astimezone().isoformat(timespec="seconds")


# ---------------------------------------------------------------- stages


def stage_scan(job: Job) -> None:
    rep, data = job.rep, Path(job.args.data)
    rep.emit("scan", "running", 0.0, "Scanning the training folder")
    if not data.is_dir():
        raise TrainError("scan", "data_not_found", f"Training folder not found: {data}")
    throttle = Throttle(0.5)

    def on_file(i: int, n: int, _p: Path) -> None:
        if throttle.ready():
            rep.emit("scan", "running", i / max(1, n), f"Reading file {i + 1}/{n}")

    job.scan = result = dataset.scan_dataset(data, on_file)
    for path, reason in result.skipped:
        rep.text(f"[qs_ai] skipped {path}: {reason}")
    if not result.files:
        raise TrainError("scan", "no_audio", "No readable audio files (wav/flac/mp3/ogg/m4a/aac/opus/mp4) found")
    total = result.total_seconds
    ok, warning = dataset.check_total(total)
    if not ok:
        raise TrainError("scan", "dataset_too_short",
                         f"Only {total:.0f} s of audio; at least {dataset.MIN_TOTAL_SECONDS:.0f} s are required")
    message = f"{len(result.files)} files, {total / 60:.1f} min"
    if warning:
        message += "; less than 5 minutes of audio, the voice will be less accurate"
    rep.emit("scan", "ok", 1.0, message, files=len(result.files), skipped=len(result.skipped),
             seconds=round(total, 1), warning=warning)


def stage_prepare(job: Job) -> None:
    """Decode every file once (PyAV, like RVC) to 48 kHz mono float WAVs with ASCII names."""
    from scipy.io import wavfile

    rep = job.rep
    assert job.scan is not None
    job.input_dir.mkdir(parents=True, exist_ok=True)
    files = job.scan.files
    total = 0.0
    used = 0
    throttle = Throttle(0.5)
    for i, item in enumerate(files):
        if throttle.ready():
            rep.emit("prepare", "running", i / len(files), f"Decoding file {i + 1}/{len(files)}")
        try:
            audio, _ = dataset.decode_audio(item.path, SAMPLE_RATE)
        except Exception as e:  # noqa: BLE001
            rep.text(f"[qs_ai] skipped {item.path}: cannot decode ({type(e).__name__}: {e})")
            continue
        if not np.all(np.isfinite(audio)):
            rep.text(f"[qs_ai] skipped {item.path}: contains invalid samples")
            continue
        if dataset.peak_dbfs(audio) < -60.0:
            rep.text(f"[qs_ai] skipped {item.path}: silent")
            continue
        wavfile.write(str(job.input_dir / f"{used:05d}.wav"), SAMPLE_RATE, audio)
        used += 1
        total += audio.shape[0] / SAMPLE_RATE
    ok, _ = dataset.check_total(total)
    if not ok:
        raise TrainError("prepare", "dataset_too_short",
                         f"Only {total:.0f} s of usable audio; at least {dataset.MIN_TOTAL_SECONDS:.0f} s are required")
    job.dataset_seconds = total
    rep.emit("prepare", "ok", 1.0, f"{used} files ready, {total / 60:.1f} min", files=used, seconds=round(total, 1))


def stage_preprocess(job: Job) -> None:
    rep = job.rep
    rep.emit("preprocess", "running", 0.0, "Slicing and normalizing audio")
    cpu = os.cpu_count() or 1
    n_p = max(1, min(int(math.ceil(cpu / 1.5)), 16))  # WebUI default ceil(n_cpu / 1.5), capped
    # configs/config.py: 3.7 s slices on fp16 GPUs with more than 4 GB, otherwise 3.0 s
    per = 3.7 if job.device.cuda and job.device.fp16 and int(job.device.vram_bytes / 2**30 + 0.4) > 4 else 3.0
    on_line, frac = progress_parser(r"\[数据切分\] 进度：(\d+)/(\d+)", 1)
    throttle = Throttle(1.0)

    def handle(i: int, line: str) -> None:
        on_line(i, line)
        if throttle.ready():
            rep.emit("preprocess", "running", frac(), "Slicing and normalizing audio")

    run_rvc(job, "preprocess", [["train.preprocess", str(job.input_dir), str(SAMPLE_RATE), str(n_p),
                                 str(job.exp_dir), "False", "%.1f" % per]], handle)
    gt = stems(job.exp_dir / "0_gt_wavs")
    wav16 = stems(job.exp_dir / "1_16k_wavs")
    if not gt or not (gt & wav16):
        raise TrainError("preprocess", "no_slices", "Slicing produced no training audio; check the recordings")
    job.sliced_seconds = wav_seconds(sorted((job.exp_dir / "0_gt_wavs").glob("*.wav")))
    if job.sliced_seconds < dataset.MIN_TOTAL_SECONDS:
        raise TrainError("preprocess", "not_enough_speech",
                         f"Only {job.sliced_seconds:.0f} s of non-silent audio; at least "
                         f"{dataset.MIN_TOTAL_SECONDS:.0f} s are required")
    rep.emit("preprocess", "ok", 1.0, f"{len(gt)} slices, {job.sliced_seconds / 60:.1f} min",
             slices=len(gt), seconds=round(job.sliced_seconds, 1))


def stage_f0(job: Job) -> None:
    rep = job.rep
    rep.emit("f0", "running", 0.0, "Extracting pitch (RMVPE)")
    if job.device.cuda:  # WebUI default for one GPU: two RMVPE processes on GPU 0 ("0-0")
        cmds = [["train.dataset.extract_f0", "cuda", "2", str(i), "0", str(job.exp_dir), str(job.device.fp16)]
                for i in range(2)]
    else:
        n_p = max(1, min(4, os.cpu_count() or 1))
        cmds = [["train.dataset.extract_f0", "cpu", str(job.exp_dir), str(n_p), "rmvpe"]]
    on_line, frac = progress_parser(r"\[F0提取\] 进度：(\d+)/(\d+)", len(cmds))
    throttle = Throttle(1.0)

    def handle(i: int, line: str) -> None:
        on_line(i, line)
        if throttle.ready():
            rep.emit("f0", "running", frac(), "Extracting pitch (RMVPE)")

    run_rvc(job, "f0", cmds, handle)
    gt = stems(job.exp_dir / "0_gt_wavs")
    voiced = gt & stems(job.exp_dir / "2a_f0") & stems(job.exp_dir / "2b-f0nsf")
    if not voiced:
        raise TrainError("f0", "no_pitch", "No pitch found in the recordings")
    rep.emit("f0", "ok", 1.0, f"{len(voiced)} of {len(gt)} slices voiced", slices=len(voiced))


def stage_features(job: Job) -> None:
    rep = job.rep
    rep.emit("features", "running", 0.0, "Extracting HuBERT features")
    write_mute_sample(job.mute_dir)
    half = str(job.device.fp16)
    if job.device.cuda:  # WebUI default for one GPU: two HuBERT processes on GPU 0 ("0-0")
        cmds = [["train.dataset.extract_hubert_feature", "cuda:0", "2", str(i), "0", str(job.exp_dir), VERSION, half]
                for i in range(2)]
        cmds.append(["train.dataset.extract_hubert_feature", "cuda:0", "1", "0", "0", str(job.mute_dir), VERSION, half])
    else:
        cmds = [["train.dataset.extract_hubert_feature", "cpu", "1", "0", str(job.exp_dir), VERSION, "False"],
                ["train.dataset.extract_hubert_feature", "cpu", "1", "0", str(job.mute_dir), VERSION, "False"]]
    on_line, frac = progress_parser(r"\[HuBERT特征\] 进度：(\d+)/(\d+)", len(cmds) - 1)
    throttle = Throttle(1.0)

    def handle(i: int, line: str) -> None:
        if i < len(cmds) - 1:
            on_line(i, line)
        if throttle.ready():
            rep.emit("features", "running", frac(), "Extracting HuBERT features")

    run_rvc(job, "features", cmds, handle)
    feats = stems(job.exp_dir / f"3_feature{FEATURE_DIM}")
    matched = feats & stems(job.exp_dir / "1_16k_wavs")
    mute_feat = job.mute_dir / f"3_feature{FEATURE_DIM}" / "mute.npy"
    if not matched or not mute_feat.is_file():
        raise TrainError("features", "no_features", "HuBERT feature extraction produced no results")
    rep.emit("features", "ok", 1.0, f"{len(matched)} feature files", slices=len(matched))


def stage_filelist(job: Job) -> None:
    rep, args = job.rep, job.args
    rep.emit("filelist", "running", 0.0, "Writing the training file list")
    lines, names = build_filelist(job.exp_dir, job.mute_dir)
    if not names:
        raise TrainError("filelist", "no_samples", "No complete training samples")
    write_filelist(job.exp_dir, lines)
    write_train_config(job.exp_dir)
    job.f0_stats = f0_statistics([job.exp_dir / "2b-f0nsf" / f"{n}.wav.npy" for n in names])

    job.epochs = args.epochs or dataset.default_epochs(job.dataset_seconds)
    job.batch_size = args.batch or dataset.default_batch_size(job.device.vram_bytes if job.device.cuda else None)
    cache_bytes = estimate_cache_bytes([job.exp_dir / "0_gt_wavs" / f"{n}.wav" for n in names])
    if args.cache_gpu == "auto":
        budget = min(0.2 * job.device.vram_bytes, 3 * 2**30)
        job.cache_gpu = job.device.cuda and cache_bytes <= budget
    else:
        job.cache_gpu = job.device.cuda and args.cache_gpu == "on"
    median, p10, p90 = job.f0_stats
    rep.emit("filelist", "ok", 1.0,
             f"{len(names)} samples, {job.epochs} epochs, batch {job.batch_size}, median pitch {median:.0f} Hz",
             samples=len(names), epochs=job.epochs, batch_size=job.batch_size,
             cache_gpu=job.cache_gpu, cache_mb=round(cache_bytes / 2**20), median_f0=median)


class TrainProgress:
    def __init__(self, job: Job) -> None:
        self.job = job
        self.total = job.epochs
        self.started = time.monotonic()
        self.last_done = self.started
        self.done_epochs = 0
        self.epoch_times: list[float] = []

    def eta(self, now: float, fraction_of_epoch: float) -> int | None:
        if self.epoch_times:
            recent = self.epoch_times[1:][-5:] or self.epoch_times[-5:]  # 1st epoch includes start-up
            per_epoch = sum(recent) / len(recent)
            remaining = (self.total - self.done_epochs) * per_epoch - (now - self.last_done)
            return max(0, int(round(remaining)))
        if fraction_of_epoch > 0:
            per_epoch = (now - self.started) / fraction_of_epoch
            return max(0, int(round(per_epoch * (self.total - fraction_of_epoch))))
        return None

    def on_line(self, _index: int, line: str) -> None:
        if not line.startswith("QS_RVC_PROGRESS "):
            return
        try:
            d = json.loads(line[len("QS_RVC_PROGRESS "):])
        except ValueError:
            return
        epoch = int(d.get("epoch", 0))
        batches = max(1, int(d.get("batches", 1)))
        batch = min(batches, int(d.get("batch", 0)))
        now = time.monotonic()
        if d.get("done"):
            self.epoch_times.append(now - self.last_done)
            self.last_done = now
            self.done_epochs = epoch
            fraction = 0.0
            progress = epoch / self.total
            message = f"Epoch {epoch}/{self.total} done"
        else:
            fraction = batch / batches
            progress = (epoch - 1 + fraction) / self.total
            message = f"Epoch {epoch}/{self.total}"
        self.job.rep.emit("train", "running", progress, message, epoch=epoch, total_epochs=self.total,
                          eta_s=self.eta(now, fraction), epoch_s=d.get("epoch_seconds"))


def stage_train(job: Job) -> None:
    rep, layout = job.rep, job.layout
    rep.emit("train", "running", 0.0, "Loading models", epoch=0, total_epochs=job.epochs)
    layout.rvc_weights.mkdir(parents=True, exist_ok=True)
    job.weights_file.unlink(missing_ok=True)
    tracker = TrainProgress(job)
    cmd = ["train.train", "-e", job.wid, "-sr", SR_TAG, "-f0", "1", "-bs", str(job.batch_size), "-g", "0",
           "-te", str(job.epochs), "-se", str(job.epochs), "-pg", str(layout.pretrained_g),
           "-pd", str(layout.pretrained_d), "-l", "1", "-c", "1" if job.cache_gpu else "0", "-sw", "0",
           "-v", VERSION]
    run_rvc(job, "train", [cmd], tracker.on_line)
    if not job.weights_file.is_file():
        raise TrainError("train", "no_model", "Training finished without writing the model; see the log")
    rep.emit("train", "ok", 1.0, f"Trained {job.epochs} epochs", epoch=job.epochs, total_epochs=job.epochs, eta_s=0)


def find_added_index(exp_dir: Path, wid: str) -> Path | None:
    found = [p for p in exp_dir.glob(f"added_IVF*_Flat_nprobe_*_{wid}_{VERSION}.index") if p.is_file()]
    return max(found, key=lambda p: p.stat().st_mtime) if found else None


def stage_index(job: Job) -> None:
    rep = job.rep
    rep.emit("index", "running", 0.0, "Building the feature index")
    marks = [("正在训练索引", 0.3), ("正在写入特征向量", 0.6), ("成功构建索引", 1.0)]
    state = {"p": 0.05}
    write_re = re.compile(r"写入进度：(\d+)/(\d+)")

    def handle(_i: int, line: str) -> None:
        for text, value in marks:
            if text in line:
                state["p"] = max(state["p"], value)
        m = write_re.search(line)
        if m and int(m.group(2)):
            state["p"] = max(state["p"], 0.6 + 0.35 * int(m.group(1)) / int(m.group(2)))
        rep.emit("index", "running", state["p"], "Building the feature index")

    # Outside-index root = the experiment itself, so RVC creates no extra hard link.
    run_rvc(job, "index", [["train.train_index", job.wid, VERSION, str(job.exp_dir), str(os.cpu_count() or 1),
                            "single"]], handle)
    if find_added_index(job.exp_dir, job.wid) is None:
        raise TrainError("index", "no_index", "Index training produced no index file")
    rep.emit("index", "ok", 1.0, "Index ready")


def _fsync(path: Path) -> None:
    with open(path, "r+b") as f:
        os.fsync(f.fileno())


def validate_small_model(path: Path) -> dict[str, Any]:
    import torch

    cpt = torch.load(str(path), map_location="cpu", weights_only=True)
    for key in ("weight", "config", "f0", "version", "sr"):
        if key not in cpt:
            raise ValueError(f"model file lacks '{key}'")
    if cpt["version"] != VERSION or int(cpt["f0"]) != 1 or cpt["sr"] != SR_TAG:
        raise ValueError(f"unexpected model type {cpt['version']}/{cpt['sr']}/f0={cpt['f0']}")
    if int(cpt["config"][-1]) != SAMPLE_RATE:
        raise ValueError("unexpected model sample rate")
    return {"info": cpt.get("info"), "tensors": len(cpt["weight"])}


def model_metadata(job: Job) -> dict[str, Any]:
    median, p10, p90 = job.f0_stats
    return {
        "format": 1,
        "name": job.name,
        "created": now_iso(),
        "sample_rate": SAMPLE_RATE,
        "rvc_version": VERSION,
        "f0": True,
        "dataset_seconds": round(job.dataset_seconds, 1),
        "epochs": job.epochs,
        "batch_size": job.batch_size,
        "median_f0": median,
        "f0_p10": p10,
        "f0_p90": p90,
        "consent": {"attested": True, "text": job.args.consent_text, "time": job.consent_time},
        "source": "trained",
        "qs_ai_version": QS_AI_VERSION,
    }


def install_package(tmp: Path, final: Path, old_holder: Path) -> None:
    """Move a complete package directory into place; an existing model is replaced only now."""
    final.parent.mkdir(parents=True, exist_ok=True)
    if final.exists():
        rmtree(old_holder)
        os.replace(final, old_holder)
        try:
            os.replace(tmp, final)
        except OSError:
            os.replace(old_holder, final)  # put the previous model back
            raise
        rmtree(old_holder)
    else:
        os.replace(tmp, final)


def stage_package(job: Job) -> None:
    rep = job.rep
    rep.emit("package", "running", 0.0, "Writing the model package")
    index = find_added_index(job.exp_dir, job.wid)
    if index is None or not job.weights_file.is_file():
        raise TrainError("package", "missing_outputs", "Model or index file missing")
    try:
        validate_small_model(job.weights_file)
    except Exception as e:  # noqa: BLE001
        raise TrainError("package", "bad_model", f"The trained model cannot be loaded safely: {e}") from e
    tmp = job.exp_dir / PACKAGE_TMP
    rmtree(tmp)
    tmp.mkdir(parents=True)
    os.replace(job.weights_file, tmp / "model.pth")
    shutil.copyfile(index, tmp / "model.index")
    with open(tmp / "qs_model.json", "w", encoding="utf-8") as f:
        json.dump(model_metadata(job), f, ensure_ascii=False, indent=2)
        f.write("\n")
    for name in ("model.pth", "model.index", "qs_model.json"):
        _fsync(tmp / name)
    install_package(tmp, job.model_dir, job.exp_dir / OLD_MODEL)
    try:
        job.layout.rvc_weights.rmdir()  # only if empty
    except OSError:
        pass
    rep.emit("package", "ok", 1.0, f"Model saved: {job.model_dir}", model_dir=str(job.model_dir))


STAGE_FUNCS: dict[str, Callable[[Job], None]] = {
    "scan": stage_scan, "prepare": stage_prepare, "preprocess": stage_preprocess, "f0": stage_f0,
    "features": stage_features, "filelist": stage_filelist, "train": stage_train, "index": stage_index,
    "package": stage_package,
}


# ---------------------------------------------------------------- setup


def probe_device(job: Job) -> Device:
    """CUDA facts via the doctor in a child process (keeps CUDA out of this process)."""
    out = subprocess.run([sys.executable, "-m", "qs_ai.doctor", "--quick", "--root", str(job.layout.root)],
                         capture_output=True, cwd=str(Path(__file__).resolve().parent.parent), check=False,
                         env={**os.environ, "PYTHONIOENCODING": "utf-8"})
    report: dict[str, Any] = {}
    for line in out.stdout.decode("utf-8", "replace").splitlines():
        if line.startswith("QS_DOCTOR "):
            report = json.loads(line[len("QS_DOCTOR "):])
    if not report:
        raise TrainError("scan", "environment_broken",
                         "The AI environment does not start: " + out.stderr.decode("utf-8", "replace")[-300:])
    missing = [w["path"] for w in report.get("weights", []) if not w.get("size_ok")]
    if missing:
        raise TrainError("scan", "weights_missing", "Pretrained files missing or incomplete: " + ", ".join(missing)
                         + "; run the AI environment setup again")
    if report.get("torch") is None:
        raise TrainError("scan", "environment_broken", "PyTorch is not installed in the AI environment")
    usable = bool(report.get("cuda")) and bool(report.get("gpu_usable"))
    return Device(cuda=usable, name=report.get("gpu") or "cpu",
                  vram_bytes=int(report.get("vram_bytes") or 0) if usable else 0,
                  fp16=bool(report.get("fp16")) and usable)


def restore_interrupted_install(job: Job) -> None:
    """A run killed between the two renames of install_package leaves the old model here."""
    old = job.exp_dir / OLD_MODEL
    if old.is_dir() and not job.model_dir.exists():
        job.layout.models.mkdir(parents=True, exist_ok=True)
        os.replace(old, job.model_dir)


def parse_args(argv: list[str] | None) -> argparse.Namespace:
    ap = argparse.ArgumentParser(prog="python -m qs_ai.train", description="Train an RVC v2 48 kHz voice.")
    ap.add_argument("--data", required=True, help="folder with recordings of the target voice (searched recursively)")
    ap.add_argument("--name", required=True, help="voice name; the model is written to AIRoot/models/<name>")
    ap.add_argument("--consent", action="store_true",
                    help="attest that the recordings are your own voice or used with the speaker's permission")
    ap.add_argument("--consent-text", default=CONSENT_TEXT, help="the consent statement shown to the user")
    ap.add_argument("--consent-time", default="", help="ISO 8601 time the user gave consent (default: now)")
    ap.add_argument("--epochs", type=int, default=0, help="training epochs (default: by dataset length)")
    ap.add_argument("--batch", type=int, default=0, help="batch size (default: by GPU memory, 16 GB -> 8)")
    ap.add_argument("--sr", default=SR_TAG, choices=[SR_TAG], help="model sample rate (only 48k)")
    ap.add_argument("--cache-gpu", default="auto", choices=["auto", "on", "off"],
                    help="keep the training set in GPU memory (RVC -c 1); auto when it fits")
    ap.add_argument("--keep-work", action="store_true", help="keep AIRoot/work/<id> after success")
    args = ap.parse_args(argv)
    if args.epochs and not 1 <= args.epochs <= 10000:
        ap.error("--epochs must be between 1 and 10000")
    if args.batch and not 1 <= args.batch <= 64:
        ap.error("--batch must be between 1 and 64")
    return args


def main(argv: list[str] | None = None) -> int:
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace", line_buffering=True)
    except (AttributeError, ValueError):
        pass
    args = parse_args(argv)
    rep = Reporter()
    if not args.consent:
        rep.emit("scan", "error", 0.0, "Training requires the consent confirmation (--consent)",
                 code="consent_required")
        return EXIT_USAGE
    name_error = validate_voice_name(args.name)
    if name_error:
        rep.emit("scan", "error", 0.0, name_error, code="invalid_name")
        return EXIT_USAGE

    root = resolve_ai_root()
    layout = Layout(root)
    job = Job(args=args, layout=layout, name=args.name, wid=work_id(args.name), rep=rep)
    job.consent_time = args.consent_time or now_iso()
    started = time.monotonic()
    stage = "scan"
    try:
        if not is_ascii(root):
            raise TrainError("scan", "ai_root_not_ascii", f"The AI folder path must be ASCII-only: {root}")
        rep.open_log(layout.logs / f"train-{args.name}-{datetime.now():%Y%m%d-%H%M%S}.log")
        kill_children_on_exit()
        rep.text(f"[qs_ai] qs_ai {QS_AI_VERSION} train name={args.name!r} id={job.wid} root={root}")
        rep.text(f"[qs_ai] args: {vars(args)}")
        job.env = rvc_env(layout)
        rep.emit("scan", "running", 0.0, "Checking the AI environment")
        job.device = probe_device(job)
        rep.text(f"[qs_ai] device: {job.device}")
        if not job.device.cuda:
            rep.text("[qs_ai] WARNING: no usable NVIDIA GPU; training runs on the CPU and is very slow")
        restore_interrupted_install(job)
        rmtree(job.exp_dir)  # design: a new run with the same name cleans work/<name>
        job.exp_dir.mkdir(parents=True)
        free = shutil.disk_usage(layout.root).free
        for stage in STAGES:
            t0 = time.monotonic()
            if stage == "filelist":  # disk check once the dataset size is known
                need = 2 * 2**30 + int(job.dataset_seconds * 1.2 * 2**20)
                free = shutil.disk_usage(layout.root).free
                if free < need:
                    raise TrainError(stage, "disk_full", f"Not enough free disk space ({free / 2**30:.1f} GB free, "
                                                         f"about {need / 2**30:.1f} GB needed)")
            STAGE_FUNCS[stage](job)
            job.timings[stage] = round(time.monotonic() - t0, 1)
            rep.text(f"[qs_ai] stage {stage} took {job.timings[stage]} s")
        if not args.keep_work:
            rmtree(job.exp_dir)
        total = round(time.monotonic() - started, 1)
        rep.text("[qs_ai] timings: " + json.dumps(job.timings) + f" total {total} s")
        rep.emit("package", "ok", 1.0, "Training complete", model_dir=str(job.model_dir), timings=job.timings,
                 total_s=total)
        return EXIT_OK
    except TrainError as e:
        rep.emit(e.stage, "error", 0.0, e.message, code=e.code)
        return EXIT_FAILED
    except KeyboardInterrupt:
        rep.emit(stage, "error", 0.0, "Training was interrupted", code="interrupted")
        return EXIT_INTERRUPTED
    except Exception as e:  # noqa: BLE001 - report every failure as a QS_TRAIN error line
        import traceback

        rep.text(traceback.format_exc())
        rep.emit(stage, "error", 0.0, f"{type(e).__name__}: {e}", code="internal_error")
        return EXIT_FAILED
    finally:
        rep.close()


if __name__ == "__main__":
    raise SystemExit(main())
