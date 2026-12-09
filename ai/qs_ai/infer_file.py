"""Offline RVC conversion for previews and objective tests."""

from __future__ import annotations

import argparse
import math
import os
import sys
from pathlib import Path

import numpy as np

from qs_ai.paths import Layout, resolve_ai_root
from qs_ai.worker import read_index_bytes, validate_index_metadata


class ConversionError(Exception):
    pass


def load_index(path: Path | None, version: str, rate: float):
    if path is None or rate == 0:
        return None, None
    if not path.is_file():
        raise ConversionError(f"Index file not found: {path}")
    import faiss

    try:
        # Same bounds as the realtime worker: an oversized file is rejected before it is read and an
        # oversized index before reconstruct_n() can allocate its vectors.
        index = faiss.deserialize_index(read_index_bytes(np, path))
        validate_index_metadata(index, 768 if version == "v2" else 256)
        return index, index.reconstruct_n(0, index.ntotal)
    except Exception as exc:
        raise ConversionError(f"Cannot load the retrieval index: {exc}") from exc


def configure_rvc(root: Path):
    from qs_ai.paths import RVC_DIR, rvc_env

    os.environ.update(rvc_env(Layout(root)))
    os.chdir(RVC_DIR)
    sys.argv = sys.argv[:1]
    if str(RVC_DIR) not in sys.path:
        sys.path.insert(0, str(RVC_DIR))


def convert(args: argparse.Namespace) -> tuple[int, float]:
    import soundfile as sf
    import torch

    from qs_ai.worker import create_rvc, inspect_model, install_import_shims, install_weights_only_guard

    source = Path(args.input).expanduser().resolve()
    output = Path(args.output).expanduser().resolve()
    model_path = Path(args.model).expanduser().resolve()
    if source == output:
        raise ConversionError("Input and output must be different files")
    if not source.is_file():
        raise ConversionError(f"Input audio not found: {source}")
    if not model_path.is_file():
        raise ConversionError(f"Model file not found: {model_path}")
    root = resolve_ai_root()
    configure_rvc(root)

    torch.set_grad_enabled(False)
    install_weights_only_guard(torch)
    install_import_shims()
    from configs.config import Config
    from infer.audio import load_audio
    from infer import rtrvc
    from infer.vc.pipeline import Pipeline

    if args.device == "cpu":
        config = Config()
        config.device = torch.device("cpu")
        config.is_half = False
    else:
        config = Config()
    info = inspect_model(torch, model_path)
    index_path = Path(args.index).expanduser().resolve() if args.index else None
    rvc = create_rvc(rtrvc, model_path, config)
    rvc.change_key(args.pitch)
    rvc.index, rvc.big_npy = load_index(index_path, info.version, args.index_rate)
    rvc.index_rate = args.index_rate if rvc.index is not None else 0.0
    if rvc.index is not None:
        rvc.index_path = str(index_path)
    audio = load_audio(str(source), 16000)
    if audio.size < 1600:
        raise ConversionError("Input audio is shorter than 0.1 seconds")
    audio = np.nan_to_num(audio.astype(np.float32), nan=0.0, posinf=0.0, neginf=0.0)
    pipeline = Pipeline(int(rvc.tgt_sr), config)
    if int(rvc.if_f0) == 1 and args.f0_method == "rmvpe" and hasattr(rvc, "model_rmvpe"):
        pipeline.model_rmvpe = rvc.model_rmvpe
    times = [0.0, 0.0, 0.0]
    converted = pipeline.pipeline(
        rvc.model, rvc.net_g, 0, audio, times, args.pitch, args.f0_method,
        str(index_path) if index_path and rvc.index_rate > 0 else "", float(rvc.index_rate),
        int(rvc.if_f0), int(rvc.tgt_sr), args.sample_rate, args.rms_mix,
        info.version, 0.5, preloaded_index=(rvc.index, rvc.big_npy),
    )
    samples = converted.astype(np.float32) / 32768.0
    if not np.isfinite(samples).all():
        raise ConversionError("The model produced non-finite audio")
    expected = int(round(audio.size * args.sample_rate / 16000))
    tolerance = max(2048, int(args.sample_rate * 0.02))
    if abs(samples.size - expected) > tolerance:
        raise ConversionError(f"Output duration mismatch: got {samples.size}, expected about {expected}")
    samples = np.pad(samples, (0, max(0, expected - samples.size)))[:expected]
    peak = float(np.max(np.abs(samples))) if samples.size else 0.0
    if peak > 0.99:
        samples *= 0.99 / peak
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_name(output.name + ".part.wav")
    try:
        sf.write(str(temporary), samples, args.sample_rate, subtype="PCM_16")
        os.replace(temporary, output)
    finally:
        temporary.unlink(missing_ok=True)
    return args.sample_rate, audio.size / 16000.0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m qs_ai.infer_file", description=__doc__)
    parser.add_argument("--model", required=True, help="model directory or model.pth")
    parser.add_argument("--input", required=True)
    parser.add_argument("--output", required=True)
    parser.add_argument("--index", help="defaults to model.index next to model.pth")
    parser.add_argument("--pitch", type=float, default=0.0)
    parser.add_argument("--index-rate", type=float, default=0.3)
    parser.add_argument("--rms-mix", type=float, default=0.5)
    parser.add_argument("--f0-method", choices=("rmvpe", "fcpe", "pm"), default="rmvpe")
    parser.add_argument("--sample-rate", type=int, default=48000)
    parser.add_argument("--device", choices=("auto", "cpu"), default="auto")
    args = parser.parse_args(argv)
    model = Path(args.model).expanduser()
    if model.is_dir():
        args.model = str(model / "model.pth")
        if not args.index and (model / "model.index").is_file():
            args.index = str(model / "model.index")
    if not math.isfinite(args.pitch) or not -36 <= args.pitch <= 36:
        parser.error("--pitch must be between -36 and 36 semitones")
    if not 0 <= args.index_rate <= 1 or not math.isfinite(args.index_rate):
        parser.error("--index-rate must be between 0 and 1")
    if not 0 <= args.rms_mix <= 1 or not math.isfinite(args.rms_mix):
        parser.error("--rms-mix must be between 0 and 1")
    if not 16000 <= args.sample_rate <= 192000:
        parser.error("--sample-rate must be between 16000 and 192000")
    try:
        rate, seconds = convert(args)
        print(f"QS_INFER {__import__('json').dumps({'ok': True, 'output': str(Path(args.output).resolve()), 'sample_rate': rate, 'seconds': round(seconds, 3)})}")
        return 0
    except Exception as exc:
        print(f"QS_INFER {__import__('json').dumps({'ok': False, 'error': f'{type(exc).__name__}: {exc}'})}")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
