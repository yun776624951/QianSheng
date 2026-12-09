"""Safely import an RVC checkpoint into QianSheng's local voice library."""

from __future__ import annotations

import argparse
import json
import os
import shutil
import sys
import tempfile
from datetime import datetime
from pathlib import Path
from typing import Any

from qs_ai.paths import QS_AI_VERSION, Layout, is_ascii, resolve_ai_root, validate_voice_name
from qs_ai.worker import (
    MAX_INDEX_BYTES,
    MAX_MODEL_BYTES,
    check_file_size,
    install_weights_only_guard,
    read_index_bytes,
    validate_index_metadata,
)


class ImportErrorQs(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message)
        self.code = code


def emit(status: str, message: str = "", **extra: Any) -> None:
    payload = {"stage": "import", "status": status, "message": message}
    payload.update(extra)
    print("QS_IMPORT " + json.dumps(payload, ensure_ascii=True), flush=True)


def remove_tree(path: Path) -> None:
    if path.is_symlink() or path.is_file():
        path.unlink(missing_ok=True)
    elif path.exists():
        shutil.rmtree(path)


def inspect_checkpoint(path: Path) -> dict[str, Any]:
    try:
        check_file_size(path, MAX_MODEL_BYTES, "model")
    except (OSError, ValueError) as exc:
        raise ImportErrorQs("model_invalid", str(exc)) from exc

    import torch

    install_weights_only_guard(torch)
    try:
        checkpoint = torch.load(str(path), map_location="cpu", weights_only=True)
    except Exception as exc:
        raise ImportErrorQs("model_invalid", f"Cannot load checkpoint safely: {type(exc).__name__}: {exc}") from exc
    try:
        weights = checkpoint["weight"]
        config = list(checkpoint["config"])
        speakers = weights["emb_g.weight"].shape[0]
        version = str(checkpoint.get("version", "v1"))
        f0 = int(checkpoint.get("f0", 1))
        sample_rate = int(config[-1])
    except Exception as exc:
        raise ImportErrorQs("model_invalid", "This is not an RVC inference model") from exc
    if version not in ("v1", "v2") or f0 not in (0, 1) or sample_rate < 16000:
        raise ImportErrorQs("model_invalid", f"Unsupported model: version={version}, f0={f0}, sample_rate={sample_rate}")
    return {"version": version, "f0": bool(f0), "sample_rate": sample_rate, "speakers": speakers}


def inspect_index(path: Path | None, version: str) -> None:
    if path is None:
        return
    if not path.is_file():
        raise ImportErrorQs("index_invalid", f"Index file not found: {path}")
    try:
        import faiss
        import numpy as np

        data = read_index_bytes(np, path)
        index = faiss.deserialize_index(data)
        expected = 768 if version == "v2" else 256
        validate_index_metadata(index, expected)
    except ImportErrorQs:
        raise
    except Exception as exc:
        raise ImportErrorQs("index_invalid", f"Cannot read the retrieval index: {exc}") from exc


def import_model(args: argparse.Namespace) -> tuple[str, Path, dict[str, Any]]:
    if not args.consent:
        raise ImportErrorQs("consent_required", "Import requires the authorization confirmation")
    name_error = validate_voice_name(args.name)
    if name_error:
        raise ImportErrorQs("invalid_name", name_error)
    root = resolve_ai_root()
    if not is_ascii(root):
        raise ImportErrorQs("ai_root_not_ascii", f"The AI folder path must be ASCII-only: {root}")
    layout = Layout(root)
    source = Path(args.pth).expanduser().resolve()
    if not source.is_file():
        raise ImportErrorQs("model_missing", f"Model file not found: {source}")
    final = layout.models / args.name
    if source == final / "model.pth":
        raise ImportErrorQs("same_destination", "Choose a different voice name or source model")
    emit("running", "Checking the model")
    index = Path(args.index).expanduser().resolve() if args.index else None
    try:
        check_file_size(source, MAX_MODEL_BYTES, "model")
    except (OSError, ValueError) as exc:
        raise ImportErrorQs("model_invalid", str(exc)) from exc
    if index is not None:
        try:
            check_file_size(index, MAX_INDEX_BYTES, "index")
        except (OSError, ValueError) as exc:
            raise ImportErrorQs("index_invalid", str(exc)) from exc

    layout.models.mkdir(parents=True, exist_ok=True)
    staging = Path(tempfile.mkdtemp(prefix="_import-", dir=layout.models))
    old: Path | None = None
    moved_old = False
    try:
        staged_model = staging / "model.pth"
        staged_index = staging / "model.index" if index is not None else None
        shutil.copyfile(source, staged_model)
        if index is not None:
            shutil.copyfile(index, staged_index)
        info = inspect_checkpoint(staged_model)
        inspect_index(staged_index, info["version"])
        metadata = {
            "format": 1,
            "name": args.name,
            "created": datetime.now().astimezone().isoformat(timespec="seconds"),
            "sample_rate": info["sample_rate"],
            "rvc_version": info["version"],
            "f0": info["f0"],
            "dataset_seconds": 0.0,
            "epochs": 0,
            "batch_size": 0,
            "median_f0": 0.0,
            "f0_p10": 0.0,
            "f0_p90": 0.0,
            "consent": {"attested": True, "text": args.consent_text, "time": datetime.now().astimezone().isoformat(timespec="seconds")},
            "source": "imported",
            "qs_ai_version": QS_AI_VERSION,
        }
        with open(staging / "qs_model.json", "w", encoding="utf-8") as handle:
            json.dump(metadata, handle, ensure_ascii=False, indent=2)
            handle.write("\n")
            handle.flush()
            os.fsync(handle.fileno())
        if final.exists():
            old = Path(tempfile.mkdtemp(prefix="_old-", dir=layout.models))
            # os.replace cannot portably replace an existing directory on Windows.
            # Keep the unpredictable reserved path, but let the rename create it.
            old.rmdir()
            os.replace(final, old)
            moved_old = True
        try:
            os.replace(staging, final)
        except OSError as exc:
            if moved_old:
                if final.exists():
                    raise ImportErrorQs(
                        "rollback_failed",
                        f"Cannot restore the previous model because the destination exists; old model preserved at: {old}",
                    ) from exc
                try:
                    os.replace(old, final)
                except OSError as restore_exc:
                    raise ImportErrorQs(
                        "rollback_failed",
                        f"Cannot restore the previous model; old model preserved at: {old}: {restore_exc}",
                    ) from restore_exc
            raise
        if old is not None:
            remove_tree(old)
    finally:
        remove_tree(staging)
    return args.name, final, info


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m qs_ai.import_model", description=__doc__)
    parser.add_argument("--pth", required=True, help="RVC inference checkpoint")
    parser.add_argument("--index", help="optional added_*.index retrieval index")
    parser.add_argument("--name", required=True, help="name in QianSheng's voice library")
    parser.add_argument("--consent", action="store_true")
    parser.add_argument("--consent-text", default="I confirm I have permission to use this voice model.")
    args = parser.parse_args(argv)
    try:
        name, path, info = import_model(args)
        emit("ok", f"Imported voice: {name}", name=name, path=str(path), info=info)
        return 0
    except ImportErrorQs as exc:
        emit("error", str(exc), code=exc.code)
        return 1
    except Exception as exc:
        emit("error", f"{type(exc).__name__}: {exc}", code="internal_error")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
