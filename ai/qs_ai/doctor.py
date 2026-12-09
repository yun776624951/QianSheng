"""Environment check: python -m qs_ai.doctor [--quick] [--root DIR]

Prints exactly one line "QS_DOCTOR {json}" on stdout and exits 0 when the AI
environment is usable (CUDA is optional: without it training falls back to CPU).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import platform
import re
import shutil
import sys
import time
from pathlib import Path
from typing import Any

from qs_ai.paths import QS_AI_VERSION, WEIGHTS, Layout, WeightFile, is_ascii, resolve_ai_root

PACKAGES = ("numpy", "scipy", "soundfile", "librosa", "faiss", "transformers", "av", "sklearn")
REQUIRED_PACKAGES = PACKAGES


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(1 << 20), b""):
            h.update(block)
    return h.hexdigest()


def git_blob_sha1(path: Path) -> str:
    data = path.read_bytes()
    return hashlib.sha1(b"blob %d\0" % len(data) + data).hexdigest()


def check_weight(assets: Path, entry: WeightFile, verify_hash: bool) -> dict[str, Any]:
    path = assets.joinpath(*entry.path.split("/"))
    present = path.is_file()
    size_ok = present and path.stat().st_size == entry.size
    hash_ok: bool | None = None
    if verify_hash:
        hash_ok = False
        if size_ok:
            digest = file_sha256(path) if entry.sha256 else git_blob_sha1(path)
            hash_ok = digest == (entry.sha256 or entry.gitsha1)
    return {"path": entry.path, "present": present, "size_ok": size_ok, "hash_ok": hash_ok}


def rvc_device_rule(name: str, major: int, minor: int, total_bytes: int) -> tuple[bool, bool]:
    """RVC 2.3's GPU rule (configs/config.py get_device_dtype_sm): (usable, fp16)."""
    mem_gb = total_bytes / (1024**3) + 0.4
    sm = major + minor / 10.0
    is_16_series = bool(re.search(r"16\d{2}", name)) and sm == 7.5
    if mem_gb < 4 or sm < 5.3:
        return False, False
    if sm == 6.1 or is_16_series:
        return True, False
    if sm > 6.1:
        return True, True
    return False, False


def probe_torch() -> dict[str, Any]:
    out: dict[str, Any] = {"torch": None, "torchaudio": None, "cuda": False}
    try:
        import torch

        out["torch"] = torch.__version__
        out["cuda_version"] = torch.version.cuda
        out["cuda"] = bool(torch.cuda.is_available())
        if out["cuda"]:
            props = torch.cuda.get_device_properties(0)
            out["gpu"] = props.name
            out["gpu_count"] = torch.cuda.device_count()
            out["vram_bytes"] = int(props.total_memory)
            out["vram_gb"] = round(props.total_memory / 2**30, 1)
            out["compute_capability"] = f"{props.major}.{props.minor}"
            usable, fp16 = rvc_device_rule(props.name, props.major, props.minor, props.total_memory)
            out["gpu_usable"] = usable
            out["fp16"] = fp16
    except Exception as e:  # noqa: BLE001 - reported, not raised
        out["torch_error"] = f"{type(e).__name__}: {e}"[:300]
    try:
        import torchaudio

        out["torchaudio"] = torchaudio.__version__
    except Exception as e:  # noqa: BLE001
        out["torchaudio_error"] = f"{type(e).__name__}: {e}"[:300]
    return out


def probe_packages() -> dict[str, str | None]:
    versions: dict[str, str | None] = {}
    for name in PACKAGES:
        try:
            versions[name] = str(__import__(name).__version__)
        except Exception:  # noqa: BLE001
            versions[name] = None
    return versions


def run_doctor(root: Path, verify_hash: bool = True) -> dict[str, Any]:
    t0 = time.perf_counter()
    layout = Layout(root)
    report: dict[str, Any] = {
        "qs_ai_version": QS_AI_VERSION,
        "python": platform.python_version(),
        "executable": sys.executable,
        "ai_root": str(root),
        "ai_root_ascii": is_ascii(root),
    }
    report.update(probe_torch())
    report["packages"] = probe_packages()
    try:
        probe_dir = root if root.exists() else root.anchor or root
        report["free_disk_gb"] = round(shutil.disk_usage(probe_dir).free / 2**30, 1)
    except OSError:
        report["free_disk_gb"] = None
    report["weights"] = [check_weight(layout.assets, w, verify_hash) for w in WEIGHTS]
    report["weights_ok"] = all(
        w["size_ok"] and (w["hash_ok"] is not False) for w in report["weights"]
    )
    report["hash_checked"] = verify_hash

    errors: list[str] = []
    if not report["ai_root_ascii"]:
        errors.append("ai_root_not_ascii")
    if report["torch"] is None:
        errors.append("torch_missing")
    if report["torchaudio"] is None:
        errors.append("torchaudio_missing")
    for name in REQUIRED_PACKAGES:
        if report["packages"].get(name) is None:
            errors.append(f"package_missing:{name}")
    for w in report["weights"]:
        if not w["present"]:
            errors.append(f"weight_missing:{w['path']}")
        elif not w["size_ok"] or w["hash_ok"] is False:
            errors.append(f"weight_corrupt:{w['path']}")
    warnings: list[str] = []
    if not report["cuda"]:
        warnings.append("no_cuda")  # CPU fallback works but is very slow
    elif not report.get("gpu_usable", False):
        warnings.append("gpu_below_rvc_minimum")  # < 4 GB or compute capability < 5.3
    report["errors"] = errors
    report["warnings"] = warnings
    report["ok"] = not errors
    report["elapsed_s"] = round(time.perf_counter() - t0, 2)
    return report


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(prog="python -m qs_ai.doctor", description=__doc__)
    ap.add_argument("--quick", action="store_true", help="check weight sizes only (no hashing)")
    ap.add_argument("--root", help="AI root to check (default: resolved like QianSheng does)")
    args = ap.parse_args(argv)
    root = Path(args.root).resolve() if args.root else resolve_ai_root()
    report = run_doctor(root, verify_hash=not args.quick)
    sys.stdout.write("QS_DOCTOR " + json.dumps(report, ensure_ascii=True) + "\n")
    sys.stdout.flush()
    return 0 if report["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
