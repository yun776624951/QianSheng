import argparse
import contextlib
import io
import json
import math
import os
import struct
import subprocess
import sys
import tempfile
import time
import types
import unittest
from pathlib import Path
from unittest import mock

from qs_ai import import_model, infer_file, worker
from qs_ai.paths import validate_voice_name, work_id
from qs_ai.worker import (
    DEFAULT_LOAD_TIMEOUT_S,
    INPUT_OFFSET,
    MAGIC,
    MAX_INDEX_BYTES,
    MAX_INDEX_VECTORS,
    MAX_MODEL_BYTES,
    MAX_RMS_GAIN,
    OFF_MAGIC,
    OUTPUT_OFFSET,
    PROTOCOL_VERSION,
    EXIT_LOAD_TIMEOUT,
    FakeEngine,
    LoadWatchdog,
    Params,
    RvcEngine,
    WorkerConfig,
    WorkerError,
    block_candidates,
    check_file_size,
    choose_block,
    inspect_model,
    limit_output_sample,
    p95_index,
    parse_config,
    rms_mix_gain,
)


class PathTests(unittest.TestCase):
    def test_voice_names(self):
        for name in ("voice", "我的声音", "voice-1.2"):
            self.assertIsNone(validate_voice_name(name), name)
        for name in ("", ".hidden", "_voice", "_import-1", "_old-1", "CON", "bad/name", "bad:name", "trailing.", " leading"):
            self.assertIsNotNone(validate_voice_name(name), name)

    def test_work_ids_are_ascii_and_distinct(self):
        first = work_id("我的声音")
        second = work_id("另一个声音")
        self.assertTrue(first.isascii() and second.isascii())
        self.assertNotEqual(first, second)
        self.assertEqual(first, work_id("我的声音"))


class ProtocolTests(unittest.TestCase):
    def config(self):
        return {
            "sample_rate": 48000,
            "block_ms": 100,
            "crossfade_ms": 50,
            "extra_ms": 1000,
            "heartbeat_s": 3,
        }

    def test_config_validation(self):
        cfg = parse_config(self.config(), fake=True)
        self.assertEqual(cfg.block_frame, 4800)
        for change in ({"block_ms": 105}, {"sample_rate": 44100}, {"crossfade_ms": 0}):
            with self.subTest(change=change), self.assertRaises(WorkerError):
                parse_config({**self.config(), **change}, fake=True)

    def test_load_timeout_config_boundaries(self):
        self.assertEqual(parse_config(self.config(), fake=True).load_timeout_s, 180.0)
        self.assertEqual(DEFAULT_LOAD_TIMEOUT_S, 180.0)
        for value in (1, 180, 600):
            with self.subTest(valid=value):
                cfg = parse_config({**self.config(), "load_timeout_s": value}, fake=True)
                self.assertEqual(cfg.load_timeout_s, float(value))
        for value in (0, 0.999, 600.001, -1, True, "180", float("nan"), float("inf"), None):
            with self.subTest(invalid=value), self.assertRaises(WorkerError) as caught:
                parse_config({**self.config(), "load_timeout_s": value}, fake=True)
            self.assertEqual(caught.exception.code, "config_invalid")

    def test_fake_engine_echoes_previous_block(self):
        cfg = parse_config(self.config(), fake=True)
        mm = bytearray(4096 + 2 * 131072 * 4)
        struct.pack_into("<I", mm, OFF_MAGIC, MAGIC)
        self.assertEqual(struct.unpack_from("<I", mm, OFF_MAGIC)[0], MAGIC)
        shm = type("Shm", (), {"mm": mm})()
        engine = FakeEngine(cfg, shm)
        first = struct.pack("<4800f", *([0.25] * 4800))
        second = struct.pack("<4800f", *([-0.5] * 4800))
        mm[INPUT_OFFSET:INPUT_OFFSET + len(first)] = first
        engine.process_block(Params())
        self.assertEqual(mm[OUTPUT_OFFSET:OUTPUT_OFFSET + len(first)], bytes(len(first)))
        mm[INPUT_OFFSET:INPUT_OFFSET + len(second)] = second
        engine.process_block(Params())
        self.assertEqual(mm[OUTPUT_OFFSET:OUTPUT_OFFSET + len(second)], first)
        self.assertEqual(engine.ready_text(), "engine=fake device=cpu delay_ms=100")


class ImportTests(unittest.TestCase):
    def run_main(self, *args):
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            code = import_model.main(list(args))
        lines = output.getvalue().splitlines()
        self.assertTrue(lines and lines[-1].startswith("QS_IMPORT "))
        return code, json.loads(lines[-1][len("QS_IMPORT "):])

    def test_consent_is_mandatory(self):
        code, payload = self.run_main("--pth", "unused.pth", "--name", "voice")
        self.assertEqual(code, 1)
        self.assertEqual(payload["code"], "consent_required")

    def test_invalid_name_is_rejected_before_loading_torch(self):
        code, payload = self.run_main("--pth", "unused.pth", "--name", "../voice", "--consent")
        self.assertEqual(code, 1)
        self.assertEqual(payload["code"], "invalid_name")

    def test_underscore_name_is_rejected_before_loading_torch(self):
        with mock.patch.object(import_model, "inspect_checkpoint") as inspect:
            code, payload = self.run_main("--pth", "unused.pth", "--name", "_voice", "--consent")
        self.assertEqual(code, 1)
        self.assertEqual(payload["code"], "invalid_name")
        inspect.assert_not_called()

    @staticmethod
    def import_args(source: Path, index: Path | None = None, name: str = "voice"):
        return argparse.Namespace(
            consent=True,
            consent_text="test consent",
            pth=str(source),
            index=str(index) if index is not None else None,
            name=name,
        )

    @staticmethod
    def model_info():
        return {"version": "v2", "f0": True, "sample_rate": 48000, "speakers": 1}

    def assert_no_import_temps(self, models: Path):
        self.assertEqual(
            [path.name for path in models.iterdir() if path.name.startswith(("_import-", "_old-"))],
            [],
        )

    def test_validation_uses_private_staging_copy(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source.pth"
            source.write_bytes(b"new-model")
            index = root / "source.index"
            index.write_bytes(b"new-index")
            seen = {}

            def fake_checkpoint(path):
                seen["checkpoint"] = path
                self.assertNotEqual(path, source)
                self.assertEqual(path.name, "model.pth")
                self.assertEqual(path.parent.parent, root / "models")
                self.assertTrue(path.parent.name.startswith("_import-"))
                self.assertNotEqual(path.parent.name, f"_import-{os.getpid()}")
                self.assertEqual(path.read_bytes(), b"new-model")
                source.write_bytes(b"tampered-source")
                index.write_bytes(b"tampered-index")
                return self.model_info()

            def fake_index(path, version):
                seen["index"] = path
                self.assertEqual(version, "v2")
                self.assertIsNotNone(path)
                self.assertEqual(path.name, "model.index")
                self.assertEqual(path.parent, seen["checkpoint"].parent)
                self.assertEqual(path.read_bytes(), b"new-index")

            with (
                mock.patch.object(import_model, "resolve_ai_root", return_value=root),
                mock.patch.object(import_model, "inspect_checkpoint", side_effect=fake_checkpoint),
                mock.patch.object(import_model, "inspect_index", side_effect=fake_index),
            ):
                name, final, info = import_model.import_model(self.import_args(source, index))

            self.assertEqual(name, "voice")
            self.assertEqual(final, root / "models" / "voice")
            self.assertEqual(info, self.model_info())
            self.assertEqual((final / "model.pth").read_bytes(), b"new-model")
            self.assertEqual((final / "model.index").read_bytes(), b"new-index")
            self.assertTrue((final / "qs_model.json").is_file())
            self.assertFalse(seen["checkpoint"].parent.exists())
            self.assertEqual({path.name for path in (root / "models").iterdir()}, {"voice"})

    def test_second_replace_failure_restores_previous_model(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source.pth"
            source.write_bytes(b"new-model")
            final = root / "models" / "voice"
            final.mkdir(parents=True)
            (final / "model.pth").write_bytes(b"old-model")
            real_replace = os.replace
            replacements = []

            def flaky_replace(src, dst):
                src = Path(src)
                dst = Path(dst)
                replacements.append((src, dst))
                if src == final and dst.name.startswith("_old-"):
                    return real_replace(src, dst)
                if src.name.startswith("_import-") and dst == final:
                    raise OSError("simulated commit failure")
                if src.name.startswith("_old-") and dst == final:
                    return real_replace(src, dst)
                return real_replace(src, dst)

            with (
                mock.patch.object(import_model, "resolve_ai_root", return_value=root),
                mock.patch.object(import_model, "inspect_checkpoint", return_value=self.model_info()),
                mock.patch.object(import_model, "inspect_index"),
                mock.patch.object(import_model.os, "replace", side_effect=flaky_replace),
            ):
                with self.assertRaisesRegex(OSError, "simulated commit failure"):
                    import_model.import_model(self.import_args(source))

            self.assertEqual((final / "model.pth").read_bytes(), b"old-model")
            self.assertEqual(len(replacements), 3)
            self.assert_no_import_temps(root / "models")

    def test_failed_rollback_preserves_old_model_and_reports_path(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source.pth"
            source.write_bytes(b"new-model")
            final = root / "models" / "voice"
            final.mkdir(parents=True)
            (final / "model.pth").write_bytes(b"old-model")
            real_replace = os.replace
            old_paths = []

            def flaky_replace(src, dst):
                src = Path(src)
                dst = Path(dst)
                if src == final and dst.name.startswith("_old-"):
                    old_paths.append(dst)
                    return real_replace(src, dst)
                if src.name.startswith("_import-") and dst == final:
                    raise OSError("simulated commit failure")
                if src.name.startswith("_old-") and dst == final:
                    raise OSError("simulated rollback failure")
                return real_replace(src, dst)

            with (
                mock.patch.object(import_model, "resolve_ai_root", return_value=root),
                mock.patch.object(import_model, "inspect_checkpoint", return_value=self.model_info()),
                mock.patch.object(import_model, "inspect_index"),
                mock.patch.object(import_model.os, "replace", side_effect=flaky_replace),
            ):
                with self.assertRaises(import_model.ImportErrorQs) as caught:
                    import_model.import_model(self.import_args(source))

            self.assertEqual(caught.exception.code, "rollback_failed")
            self.assertEqual(len(old_paths), 1)
            old_path = old_paths[0]
            self.assertIn(str(old_path), str(caught.exception))
            self.assertFalse(final.exists())
            self.assertEqual((old_path / "model.pth").read_bytes(), b"old-model")
            self.assertFalse(any(path.name.startswith("_import-") for path in (root / "models").iterdir()))

    def test_validation_failure_leaves_existing_model_untouched(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source.pth"
            source.write_bytes(b"new-model")
            final = root / "models" / "voice"
            final.mkdir(parents=True)
            (final / "model.pth").write_bytes(b"old-model")
            inspect_index = mock.Mock()

            with (
                mock.patch.object(import_model, "resolve_ai_root", return_value=root),
                mock.patch.object(
                    import_model,
                    "inspect_checkpoint",
                    side_effect=import_model.ImportErrorQs("model_invalid", "simulated validation failure"),
                ),
                mock.patch.object(import_model, "inspect_index", inspect_index),
            ):
                with self.assertRaisesRegex(import_model.ImportErrorQs, "simulated validation failure"):
                    import_model.import_model(self.import_args(source))

            inspect_index.assert_not_called()
            self.assertEqual((final / "model.pth").read_bytes(), b"old-model")
            self.assert_no_import_temps(root / "models")

    def test_copy_failures_leave_existing_model_untouched(self):
        for failing_file in ("model", "index"):
            with self.subTest(failing_file=failing_file), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                source = root / "source.pth"
                source.write_bytes(b"new-model")
                index = root / "source.index"
                index.write_bytes(b"new-index")
                final = root / "models" / "voice"
                final.mkdir(parents=True)
                (final / "model.pth").write_bytes(b"old-model")
                real_copyfile = import_model.shutil.copyfile

                def failing_copyfile(src, dst):
                    src = Path(src)
                    # import_model resolves its arguments, so compare the resolved paths: on a
                    # runner whose temp directory is an 8.3 short name (RUNNER~1) the raw path
                    # never matches and the simulated failure is skipped.
                    if (failing_file == "model" and src == source.resolve()) or (
                        failing_file == "index" and src == index.resolve()
                    ):
                        raise OSError("simulated copy failure")
                    return real_copyfile(src, dst)

                inspect = mock.Mock(return_value=self.model_info())
                inspect_index = mock.Mock()
                with (
                    mock.patch.object(import_model, "resolve_ai_root", return_value=root),
                    mock.patch.object(import_model, "inspect_checkpoint", inspect),
                    mock.patch.object(import_model, "inspect_index", inspect_index),
                    mock.patch.object(import_model.shutil, "copyfile", side_effect=failing_copyfile),
                ):
                    with self.assertRaisesRegex(OSError, "simulated copy failure"):
                        import_model.import_model(self.import_args(source, index))

                inspect.assert_not_called()
                inspect_index.assert_not_called()
                self.assertEqual((final / "model.pth").read_bytes(), b"old-model")
                self.assert_no_import_temps(root / "models")


class ResourceLimitTests(unittest.TestCase):
    @staticmethod
    def fake_path(size: int, name: str = "model.pth"):
        path = mock.Mock(spec=Path)
        path.name = name
        path.stat.return_value = types.SimpleNamespace(st_size=size)
        return path

    def test_file_size_boundaries(self):
        for kind, limit in (("model", MAX_MODEL_BYTES), ("index", MAX_INDEX_BYTES)):
            with self.subTest(kind=kind, size=limit):
                check_file_size(self.fake_path(limit), limit, kind)
            with self.subTest(kind=kind, size=limit + 1), self.assertRaisesRegex(ValueError, "512 MiB"):
                check_file_size(self.fake_path(limit + 1), limit, kind)

    def test_inspect_model_rejects_oversized_file_before_torch_load(self):
        torch = types.SimpleNamespace(load=mock.Mock())
        with self.assertRaisesRegex(WorkerError, "512 MiB"):
            inspect_model(torch, self.fake_path(MAX_MODEL_BYTES + 1))
        torch.load.assert_not_called()

    def test_import_checkpoint_rejects_staging_copy_before_torch_import(self):
        with mock.patch.dict(sys.modules, {"torch": None}):
            with self.assertRaisesRegex(import_model.ImportErrorQs, "512 MiB") as caught:
                import_model.inspect_checkpoint(self.fake_path(MAX_MODEL_BYTES + 1))
        self.assertEqual(caught.exception.code, "model_invalid")

    def test_oversized_sources_are_rejected_before_copy(self):
        for failing_kind in ("model", "index"):
            with self.subTest(kind=failing_kind), tempfile.TemporaryDirectory() as tmp:
                root = Path(tmp)
                source = root / "source.pth"
                source.write_bytes(b"model")
                index = root / "source.index"
                index.write_bytes(b"index")

                def limited_size(path, limit, kind):
                    if kind == failing_kind:
                        raise ValueError(f"{kind} file exceeds {limit} bytes")

                with (
                    mock.patch.object(import_model, "resolve_ai_root", return_value=root),
                    mock.patch.object(import_model, "check_file_size", side_effect=limited_size),
                    mock.patch.object(import_model.shutil, "copyfile") as copy,
                    mock.patch.object(import_model, "inspect_checkpoint") as inspect,
                ):
                    with self.assertRaises(import_model.ImportErrorQs) as caught:
                        import_model.import_model(ImportTests.import_args(source, index))
                self.assertEqual(caught.exception.code, f"{failing_kind}_invalid")
                copy.assert_not_called()
                inspect.assert_not_called()
                self.assertFalse((root / "models").exists())

    @staticmethod
    def index_engine(index):
        engine = RvcEngine.__new__(RvcEngine)
        engine.model = types.SimpleNamespace(version="v2")
        engine.rvc = types.SimpleNamespace()
        engine.np = types.SimpleNamespace(
            uint8="uint8",
            fromfile=mock.Mock(return_value=types.SimpleNamespace(size=1)),
        )
        return engine

    def test_worker_index_file_limit_disables_without_reading_or_installing(self):
        engine = self.index_engine(None)
        faiss = types.SimpleNamespace(deserialize_index=mock.Mock())
        with (
            mock.patch.dict(sys.modules, {"faiss": faiss}),
            self.assertLogs("qs_ai.worker", level="WARNING") as logs,
        ):
            state = engine._load_index(self.fake_path(MAX_INDEX_BYTES + 1, "model.index"))
        self.assertEqual(state, "error")
        self.assertIn("512 MiB", "\n".join(logs.output))
        engine.np.fromfile.assert_not_called()
        faiss.deserialize_index.assert_not_called()
        self.assertFalse(hasattr(engine.rvc, "index"))

    def test_index_vector_count_and_dimension_reject_before_reconstruction(self):
        for dimension, vectors, reason in (
            (768, MAX_INDEX_VECTORS + 1, f"limit is {MAX_INDEX_VECTORS}"),
            (256, 1, "model features have 768"),
            (768, 0, "no vectors"),
        ):
            with self.subTest(d=dimension, n=vectors):
                index = types.SimpleNamespace(
                    d=dimension,
                    ntotal=vectors,
                    reconstruct_n=mock.Mock(return_value="vectors"),
                )
                engine = self.index_engine(index)
                faiss = types.SimpleNamespace(deserialize_index=mock.Mock(return_value=index))
                with mock.patch.dict(sys.modules, {"faiss": faiss}), self.assertLogs("qs_ai.worker", level="WARNING") as logs:
                    state = engine._load_index(self.fake_path(16, "model.index"))
                self.assertEqual(state, "error")
                self.assertIn(reason, "\n".join(logs.output))
                index.reconstruct_n.assert_not_called()
                self.assertFalse(hasattr(engine.rvc, "index"))
                self.assertFalse(hasattr(engine.rvc, "big_npy"))

    def test_index_at_vector_limit_is_installed(self):
        index = types.SimpleNamespace(d=768, ntotal=MAX_INDEX_VECTORS, reconstruct_n=mock.Mock(return_value="vectors"))
        engine = self.index_engine(index)
        faiss = types.SimpleNamespace(deserialize_index=mock.Mock(return_value=index))
        with mock.patch.dict(sys.modules, {"faiss": faiss}):
            state = engine._load_index(self.fake_path(16, "model.index"))
        self.assertEqual(state, "1")
        index.reconstruct_n.assert_called_once_with(0, MAX_INDEX_VECTORS)
        self.assertIs(engine.rvc.index, index)
        self.assertEqual(engine.rvc.big_npy, "vectors")

    def test_missing_faiss_keeps_index_disabled_without_reading(self):
        engine = self.index_engine(None)
        with mock.patch.dict(sys.modules, {"faiss": None}), self.assertLogs("qs_ai.worker", level="WARNING"):
            state = engine._load_index(self.fake_path(16, "model.index"))
        self.assertEqual(state, "error")
        engine.np.fromfile.assert_not_called()
        self.assertFalse(hasattr(engine.rvc, "index"))

    def test_index_read_is_bounded_and_rechecks_growth(self):
        path = self.fake_path(1, "model.index")
        np = types.SimpleNamespace(
            uint8="uint8",
            fromfile=mock.Mock(return_value=types.SimpleNamespace(size=MAX_INDEX_BYTES + 1)),
        )
        with self.assertRaisesRegex(ValueError, "512 MiB"):
            worker.read_index_bytes(np, path)
        np.fromfile.assert_called_once_with(str(path), dtype="uint8", count=MAX_INDEX_BYTES + 1)

    def test_offline_index_file_limit_rejects_before_reading(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "model.index"
            path.write_bytes(b"x" * 9)
            np = types.SimpleNamespace(fromfile=mock.Mock())
            faiss = types.SimpleNamespace(deserialize_index=mock.Mock())
            with (
                mock.patch.object(worker, "MAX_INDEX_BYTES", 8),
                mock.patch.object(infer_file, "np", np),
                mock.patch.dict(sys.modules, {"faiss": faiss}),
            ):
                with self.assertRaises(infer_file.ConversionError) as caught:
                    infer_file.load_index(path, "v2", 0.3)
        self.assertIn("limit is 8 bytes", str(caught.exception))
        np.fromfile.assert_not_called()
        faiss.deserialize_index.assert_not_called()

    def test_offline_index_metadata_limits_reject_before_reconstruction(self):
        for dimension, vectors, reason in (
            (256, 1, "model features have 768"),
            (768, MAX_INDEX_VECTORS + 1, f"limit is {MAX_INDEX_VECTORS}"),
            (768, 0, "no vectors"),
        ):
            with self.subTest(d=dimension, n=vectors), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "model.index"
                path.write_bytes(b"index")
                index = types.SimpleNamespace(d=dimension, ntotal=vectors, reconstruct_n=mock.Mock())
                faiss = types.SimpleNamespace(deserialize_index=mock.Mock(return_value=index))
                with mock.patch.dict(sys.modules, {"faiss": faiss}):
                    with self.assertRaises(infer_file.ConversionError) as caught:
                        infer_file.load_index(path, "v2", 0.3)
                self.assertIn(reason, str(caught.exception))
                index.reconstruct_n.assert_not_called()

    def test_offline_index_within_the_limits_is_loaded(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "model.index"
            path.write_bytes(b"index")
            index = types.SimpleNamespace(d=768, ntotal=MAX_INDEX_VECTORS, reconstruct_n=mock.Mock(return_value="vectors"))
            faiss = types.SimpleNamespace(deserialize_index=mock.Mock(return_value=index))
            with mock.patch.dict(sys.modules, {"faiss": faiss}):
                loaded, vectors = infer_file.load_index(path, "v2", 0.3)
        self.assertIs(loaded, index)
        self.assertEqual(vectors, "vectors")
        index.reconstruct_n.assert_called_once_with(0, MAX_INDEX_VECTORS)

    def test_import_index_enforces_same_metadata_limits(self):
        for dimension, vectors in ((256, 1), (768, MAX_INDEX_VECTORS + 1)):
            with self.subTest(d=dimension, n=vectors), tempfile.TemporaryDirectory() as tmp:
                path = Path(tmp) / "model.index"
                path.write_bytes(b"index")
                index = types.SimpleNamespace(d=dimension, ntotal=vectors, reconstruct_n=mock.Mock())
                np = types.SimpleNamespace(fromfile=mock.Mock(return_value=b"data"))
                faiss = types.SimpleNamespace(deserialize_index=mock.Mock(return_value=index))
                with mock.patch.dict(sys.modules, {"numpy": np, "faiss": faiss}):
                    with self.assertRaises(import_model.ImportErrorQs) as caught:
                        import_model.inspect_index(path, "v2")
                self.assertEqual(caught.exception.code, "index_invalid")
                index.reconstruct_n.assert_not_called()


class IndexRetrievalTests(unittest.TestCase):
    """ai/rvc/infer/rtrvc.py: faiss pads a short neighbour list with -1."""

    def rtrvc(self):
        rvc_dir = str(Path(__file__).resolve().parents[1] / "rvc")
        if rvc_dir not in sys.path:
            sys.path.insert(0, rvc_dir)
        try:
            from infer import rtrvc
        except ImportError as exc:
            self.skipTest(f"RVC inference dependencies unavailable: {exc}")
        return rtrvc

    def blend(self):
        return self.rtrvc().blend_index_features

    @staticmethod
    def synthetic(rows=12, dim=16, vectors=40, seed=7):
        import numpy as np

        rng = np.random.default_rng(seed)
        npy = rng.standard_normal((rows, dim)).astype("float32")
        big_npy = rng.standard_normal((vectors, dim)).astype("float32")
        ix = rng.integers(0, vectors, size=(rows, 8)).astype("int64")
        score = (np.abs(rng.standard_normal((rows, 8))) + 1e-3).astype("float32")
        return np, npy, score, ix, big_npy

    @staticmethod
    def previous_formula(np, npy, score, ix, big_npy, rate):
        weight = np.square(1.0 / np.maximum(score, 1e-8))
        weight /= weight.sum(axis=1, keepdims=True)
        retrieved = np.sum(big_npy[ix] * np.expand_dims(weight, axis=2), axis=1)
        return retrieved * rate + (1 - rate) * npy

    def test_all_valid_neighbours_match_the_previous_formula(self):
        np, npy, score, ix, big_npy = self.synthetic()
        blend = self.blend()
        for rate in (0.0, 0.3, 1.0):
            with self.subTest(rate=rate):
                np.testing.assert_array_equal(
                    blend(npy, score, ix, big_npy, rate),
                    self.previous_formula(np, npy, score, ix, big_npy, rate),
                )

    def test_half_precision_blend_matches_the_previous_torch_formula(self):
        try:
            import torch
        except ImportError as exc:
            self.skipTest(f"torch unavailable: {exc}")
        np, npy, score, ix, big_npy = self.synthetic()
        blend = self.blend()
        weight = np.square(1.0 / np.maximum(score, 1e-8))
        weight /= weight.sum(axis=1, keepdims=True)
        retrieved = np.sum(big_npy[ix] * np.expand_dims(weight, axis=2), axis=1).astype("float16")
        for rate in (0.3, 0.75):
            with self.subTest(rate=rate):
                expected = (
                    torch.from_numpy(retrieved).unsqueeze(0) * rate
                    + (1 - rate) * torch.from_numpy(npy).half()
                ).squeeze(0).numpy()
                np.testing.assert_array_equal(blend(npy, score, ix, big_npy, rate, True), expected)

    def test_rows_with_missing_neighbours_still_blend_by_the_valid_ones(self):
        np, npy, score, ix, big_npy = self.synthetic()
        blend = self.blend()
        rate = 0.3
        reference = self.previous_formula(np, npy, score, ix, big_npy, rate)
        padded, padded_score = ix.copy(), score.copy()
        padded[3, [1, 4, 6]] = -1
        padded_score[3, [1, 4, 6]] = 3.4e38  # what faiss returns for a padded slot
        blended = blend(npy, padded_score, padded, big_npy, rate)
        valid = padded[3] >= 0
        weight = np.square(1.0 / np.maximum(padded_score[3][valid], 1e-8))
        weight /= weight.sum()
        expected = np.sum(big_npy[padded[3][valid]] * weight[:, None], axis=0) * rate + (1 - rate) * npy[3]
        np.testing.assert_allclose(blended[3], expected, rtol=1e-6, atol=0.0)
        self.assertFalse(np.array_equal(blended[3], npy[3]))
        for row in (0, 1, 2, 4):
            with self.subTest(row=row):
                np.testing.assert_array_equal(blended[row], reference[row])

    def test_row_without_any_neighbour_keeps_its_own_features(self):
        np, npy, score, ix, big_npy = self.synthetic()
        blend = self.blend()
        reference = self.previous_formula(np, npy, score, ix, big_npy, 0.3)
        padded, padded_score = ix.copy(), score.copy()
        padded[5, :] = -1
        padded_score[5, :] = 3.4e38
        blended = blend(npy, padded_score, padded, big_npy, 0.3)
        np.testing.assert_array_equal(blended[5], npy[5])
        np.testing.assert_array_equal(blended[6], reference[6])

    def test_missing_and_unusable_neighbours_never_produce_nan(self):
        np, npy, score, ix, big_npy = self.synthetic()
        blend = self.blend()
        padded, padded_score = ix.copy(), score.copy()
        padded[2, :] = -1
        padded_score[2, :] = np.inf
        padded[7, [0, 1]] = -1
        padded_score[7, 2:] = 3.4e38  # every remaining weight underflows to zero
        padded_score[9, 0] = np.nan
        blended = blend(npy, padded_score, padded, big_npy, 0.3)
        self.assertTrue(bool(np.isfinite(blended).all()))
        for row in (2, 7, 9):
            with self.subTest(row=row):
                np.testing.assert_array_equal(blended[row], npy[row])

    def test_rvc_counts_miss_rows_instead_of_printing(self):
        import inspect

        module = self.rtrvc()
        self.assertIn("self.index_miss_rows = 0", inspect.getsource(module.RVC.__init__))
        self.assertIn("self.index_miss_rows +=", inspect.getsource(module.RVC.infer))
        self.assertNotIn("索引无效", inspect.getsource(module))


class RmsSafetyTests(unittest.TestCase):
    def audio_deps(self):
        try:
            import librosa
            import numpy as np
            import torch
            import torch.nn.functional as F
        except ImportError as exc:
            self.skipTest(f"audio dependencies unavailable: {exc}")
        return np, torch, F, librosa

    def test_production_rms_mix_caps_low_level_gain(self):
        _, torch, F, librosa = self.audio_deps()
        engine = RvcEngine.__new__(RvcEngine)
        engine.torch, engine.F, engine.librosa = torch, F, librosa
        engine.device, engine.zc, engine.extra_frame = torch.device("cpu"), 256, 0
        engine.input_wav = torch.full((2048,), 1e-6)
        output = engine._mix_rms(torch.full((2048,), 1e-15), 0.0)
        peak = float(output.abs().max())
        self.assertLessEqual(peak, 1e-15 * MAX_RMS_GAIN * 1.01)
        self.assertGreater(peak, 3e-15)

    def test_production_rms_mix_disables_non_finite_envelopes(self):
        _, torch, F, librosa = self.audio_deps()
        engine = RvcEngine.__new__(RvcEngine)
        engine.torch, engine.F, engine.librosa = torch, F, librosa
        engine.device, engine.zc, engine.extra_frame = torch.device("cpu"), 256, 0
        engine.input_wav = torch.full((2048,), float("nan"))
        output = engine._mix_rms(torch.full((2048,), 0.25), 0.5)
        self.assertEqual(int(torch.count_nonzero(output)), 0)
        self.assertTrue(bool(torch.isfinite(output).all()))

    def test_production_process_cleans_crossfade_and_limits_output(self):
        np, torch, F, _ = self.audio_deps()
        engine = RvcEngine.__new__(RvcEngine)
        engine.np, engine.torch, engine.F = np, torch, F
        engine.device = torch.device("cpu")
        engine.block_frame, engine.block_frame_16k, engine.zc, engine.extra_frame = 4800, 1600, 480, 0
        engine.skip_head, engine.return_length = 0, 15
        engine.input_wav = torch.zeros(7200)
        engine.input_wav_res = torch.zeros(2400)
        engine.rms_buffer = np.zeros(1920, dtype=np.float32)
        engine.sola_buffer_frame, engine.sola_search_frame = 1920, 480
        engine.sola_buffer = torch.zeros(1920)
        engine.sola_buffer[:3] = torch.tensor([float("nan"), float("inf"), float("-inf")])
        engine.sola_den_kernel = torch.ones(1, 1, 1920)
        ramp = torch.linspace(0.0, 1.0, steps=1920)
        engine.fade_in_window = torch.sin(0.5 * np.pi * ramp) ** 2
        engine.fade_out_window = 1.0 - engine.fade_in_window
        engine.resampler = lambda audio: audio[::3]
        engine.resampler2 = None
        engine.run_cuda_graph = lambda graph, name, fn, audio: fn(audio)
        engine._apply_params = lambda params: None
        engine._f0_method = lambda code: "rmvpe"
        pattern = torch.tensor([2.0, -2.0, 0.5, float("nan"), float("inf"), float("-inf"), -0.25, 0.75])
        engine.rvc = types.SimpleNamespace(infer=mock.Mock(return_value=pattern.repeat(900)))
        output = engine.process(np.zeros(4800, dtype=np.float32), Params())
        self.assertEqual(output.shape, (4800,))
        self.assertTrue(bool(np.isfinite(output).all()))
        self.assertLessEqual(float(np.max(np.abs(output))), 1.0)
        self.assertEqual(float(np.max(np.abs(output))), 1.0)

    def test_production_process_runs_rms_mix(self):
        np, torch, F, librosa = self.audio_deps()
        engine = RvcEngine.__new__(RvcEngine)
        engine.np, engine.torch, engine.F, engine.librosa = np, torch, F, librosa
        engine.device = torch.device("cpu")
        engine.block_frame, engine.block_frame_16k, engine.zc, engine.extra_frame = 4800, 1600, 480, 0
        engine.skip_head, engine.return_length = 0, 15
        engine.input_wav = torch.full((7200,), 0.1)
        engine.input_wav_res = torch.zeros(2400)
        engine.rms_buffer = np.zeros(1920, dtype=np.float32)
        engine.sola_buffer_frame, engine.sola_search_frame = 1920, 480
        engine.sola_buffer = torch.zeros(1920)
        engine.sola_den_kernel = torch.ones(1, 1, 1920)
        ramp = torch.linspace(0.0, 1.0, steps=1920)
        engine.fade_in_window = torch.sin(0.5 * np.pi * ramp) ** 2
        engine.fade_out_window = 1.0 - engine.fade_in_window
        engine.resampler = lambda audio: audio[::3]
        engine.resampler2 = None
        engine.run_cuda_graph = lambda graph, name, fn, audio: fn(audio)
        engine._apply_params = lambda params: None
        engine._f0_method = lambda code: "rmvpe"
        engine.rvc = types.SimpleNamespace(infer=mock.Mock(return_value=torch.full((7200,), 0.01)))
        output = engine.process(np.full(4800, 0.1, dtype=np.float32), Params(rms_mix=0.5))
        peak = float(np.max(np.abs(output)))
        self.assertGreater(peak, 0.02)
        self.assertLess(peak, 0.05)
        self.assertTrue(bool(np.isfinite(output).all()))

    def test_extremely_low_levels_have_bounded_gain(self):
        self.assertEqual(rms_mix_gain(1e-6, 1e-12, 0.0), MAX_RMS_GAIN)
        self.assertLessEqual(rms_mix_gain(1e-3, 1e-9, 0.5), MAX_RMS_GAIN)
        self.assertGreater(rms_mix_gain(1e-3, 1e-9, 0.5), 1.0)

    def test_normal_gain_is_not_simply_clipped(self):
        self.assertAlmostEqual(rms_mix_gain(0.1, 0.2, 0.5), math.sqrt(0.5))
        self.assertEqual(rms_mix_gain(0.2, 0.1, 0.5), math.sqrt(2.0))

    def test_silence_stays_silent(self):
        for rate in (0.0, 0.5):  # rate == 1 bypasses RMS mixing entirely
            with self.subTest(rate=rate):
                gain = rms_mix_gain(0.0, 0.0, rate)
                self.assertEqual(gain, 0.0)
                self.assertEqual(limit_output_sample(0.25 * gain), 0.0)
        self.assertEqual(rms_mix_gain(0.0, 0.0, 1.0), 1.0)

    def test_non_finite_rms_and_output_are_safe(self):
        for value in (float("nan"), float("inf"), float("-inf")):
            with self.subTest(value=value):
                self.assertEqual(rms_mix_gain(value, 0.1, 0.5), 0.0)
                self.assertEqual(rms_mix_gain(0.1, value, 0.5), 0.0)
                self.assertEqual(limit_output_sample(value), 0.0)

    def test_final_limiter_preserves_normal_samples(self):
        for value in (-1.0, -0.5, 0.0, 0.25, 1.0):
            with self.subTest(value=value):
                self.assertEqual(limit_output_sample(value), value)
        self.assertEqual(limit_output_sample(2.0), 1.0)
        self.assertEqual(limit_output_sample(-2.0), -1.0)

    def test_low_level_and_non_finite_mix_never_escapes_output_range(self):
        samples = (1e-20, 1e-12, 1e-6, 0.25, 2.0, float("nan"), float("inf"), float("-inf"))
        for source, target in ((1e-6, 1e-12), (0.0, 0.0), (0.1, float("nan"))):
            gain = rms_mix_gain(source, target, 0.5)
            for sample in samples:
                with self.subTest(source=source, target=target, sample=sample):
                    output = limit_output_sample(sample * gain)
                    self.assertTrue(math.isfinite(output))
                    self.assertLessEqual(abs(output), 1.0)


class LoadWatchdogTests(unittest.TestCase):
    def test_real_watchdog_hard_exits_blocked_process(self):
        script = (
            "import time; from qs_ai.worker import LoadWatchdog; "
            "w = LoadWatchdog(1.0); w.start(); time.sleep(10)"
        )
        started = time.monotonic()
        result = subprocess.run(
            [sys.executable, "-c", script],
            cwd=Path(__file__).resolve().parents[1],
            capture_output=True,
            text=True,
            timeout=5,
        )
        self.assertEqual(result.returncode, EXIT_LOAD_TIMEOUT)
        self.assertLess(time.monotonic() - started, 5.0)

    def test_timeout_publishes_reason_and_hard_exits(self):
        shm = mock.Mock()
        watchdog = LoadWatchdog(1.0, shm)
        watchdog.finished.wait = mock.Mock(return_value=False)
        with mock.patch.object(worker.os, "_exit") as hard_exit, mock.patch.object(worker, "hard_exit") as logged_exit:
            watchdog.run()
        shm.transition.assert_called_once_with(
            worker.STATE_ERROR, "load_timeout", "engine loading exceeded 1 s")
        hard_exit.assert_called_once_with(EXIT_LOAD_TIMEOUT)
        logged_exit.assert_not_called()

    def test_timeout_during_stop_exits_cleanly(self):
        shm = mock.Mock()
        shm.transition.side_effect = worker.StopRequested("stop requested")
        watchdog = LoadWatchdog(1.0, shm)
        watchdog.finished.wait = mock.Mock(return_value=False)
        with mock.patch.object(worker.os, "_exit", side_effect=SystemExit) as hard_exit, self.assertRaises(SystemExit):
            watchdog.run()
        hard_exit.assert_called_once_with(worker.EXIT_OK)

    def test_completed_load_does_not_exit(self):
        watchdog = LoadWatchdog(1.0)
        watchdog.complete()
        with mock.patch.object(worker.os, "_exit") as hard_exit:
            watchdog.run()
        hard_exit.assert_not_called()

    def test_completion_racing_deadline_does_not_exit(self):
        watchdog = LoadWatchdog(1.0)
        watchdog.finished.wait = mock.Mock(side_effect=lambda _: watchdog.complete() or False)
        with mock.patch.object(worker.os, "_exit") as hard_exit:
            watchdog.run()
        hard_exit.assert_not_called()


class AuditRegressionTests(unittest.TestCase):
    def test_preprocess_writes_all_short_slices(self):
        import importlib
        import numpy as np
        rvc_dir = str(Path(__file__).resolve().parents[1] / "rvc")
        if rvc_dir not in sys.path:
            sys.path.insert(0, rvc_dir)
        with tempfile.TemporaryDirectory() as tmp:
            fake_argv = ["preprocess.py", tmp, "48000", "1", tmp, "False", "3.0"]
            mod = None
            try:
                with mock.patch.object(sys, "argv", fake_argv):
                    try:
                        mod = importlib.import_module("train.preprocess")
                    except ImportError as exc:
                        self.skipTest(f"RVC training dependencies unavailable: {exc}")
                PreProcess = mod.PreProcess
                pp = PreProcess.__new__(PreProcess)
                pp.sr = 48000
                pp.per = 3.0
                pp.overlap = 0.3
                pp.tail = 4.0
                pp.bh = np.array([1.0])
                pp.ah = np.array([1.0])
                slices = [np.full(48000, 0.1 * (i + 1), dtype=np.float32) for i in range(5)]
                pp.slicer = types.SimpleNamespace(slice=lambda _: slices)
                written = []
                pp.norm_write = lambda audio, key, idx: written.append((key, idx, len(audio))) or True
                with mock.patch.object(mod, "load_audio", return_value=np.zeros(48000, dtype=np.float32)):
                    ok = pp.pipeline("dummy.wav", 0, 0, 1)
                self.assertTrue(ok)
                self.assertEqual(len(written), 5)
                self.assertEqual([idx for _, idx, _ in written], [0, 1, 2, 3, 4])
            finally:
                if mod is not None and getattr(mod, "f", None) is not None:
                    mod.f.close()

    def test_gpu_rms_envelope_matches_librosa(self):
        try:
            import librosa
            import numpy as np
            import torch
            import torch.nn.functional as F
        except ImportError as exc:
            self.skipTest(f"audio dependencies unavailable: {exc}")
        rng = np.random.default_rng(42)
        wav = rng.standard_normal(14400).astype(np.float32) * 0.25
        engine = RvcEngine.__new__(RvcEngine)
        engine.torch, engine.F, engine.zc = torch, F, 480
        got = engine._rms_envelope_gpu(torch.from_numpy(wav))[0, 0].numpy()
        ref = librosa.feature.rms(y=wav, frame_length=4 * 480, hop_length=480)[0]
        self.assertEqual(got.shape, ref.shape)
        self.assertLess(float(np.max(np.abs(got - ref))), 1e-4)

    def test_rmvpe_vectorized_decode_matches_reference(self):
        import numpy as np
        rvc_dir = str(Path(__file__).resolve().parents[1] / "rvc")
        if rvc_dir not in sys.path:
            sys.path.insert(0, rvc_dir)
        try:
            from infer.rmvpe import RMVPE
        except ImportError as exc:
            self.skipTest(f"RVC inference dependencies unavailable: {exc}")

        rmvpe = RMVPE.__new__(RMVPE)
        cents_mapping = 20 * np.arange(360) + 1997.3794084376191
        rmvpe.cents_mapping = np.pad(cents_mapping, (4, 4))
        rng = np.random.default_rng(7)
        sal = rng.random((40, 360), dtype=np.float32) * 0.01
        sal[5, 100] = 0.9
        sal[5, 101] = 0.3
        sal[12, :] = 0.0  # all-zero row must not divide by zero
        out = rmvpe.to_local_average_cents(sal, thred=0.05)
        self.assertEqual(out.shape, (40,))
        self.assertTrue(bool(np.isfinite(out).all()))
        self.assertEqual(out[12], 0.0)
        expected = (0.9 * cents_mapping[100] + 0.3 * cents_mapping[101] + sum(sal[5, 96:105] * cents_mapping[96:105]) - (0.9 * cents_mapping[100] + 0.3 * cents_mapping[101])) / np.sum(sal[5, 96:105])
        self.assertAlmostEqual(float(out[5]), float(expected), places=4)


class BlockSelectionTests(unittest.TestCase):
    """qs_ai.worker: automatic block-size selection (pure functions, config, ready text)."""

    def config(self):
        return {"sample_rate": 48000, "block_ms": 300, "crossfade_ms": 50, "extra_ms": 1000}

    def test_block_candidates(self):
        for requested, expected in (
            (300, [300, 200, 130, 80, 60]),
            (100, [100, 80, 60]),
            (60, [60]),
            (500, [500, 300, 200, 130, 100]),
            (150, [150, 130, 100, 80, 60]),
        ):
            with self.subTest(requested=requested):
                self.assertEqual(block_candidates(requested), expected)

    def test_block_candidates_stay_below_the_request(self):
        for requested in (40, 60, 70, 100, 130, 160, 200, 300, 500, 1000):
            with self.subTest(requested=requested):
                candidates = block_candidates(requested)
                self.assertEqual(candidates[0], requested)
                self.assertEqual(candidates, sorted(candidates, reverse=True))
                self.assertLessEqual(len(candidates), 5)
                self.assertEqual(len(set(candidates)), len(candidates))
                for candidate in candidates[1:]:
                    self.assertGreaterEqual(candidate, 40)
                    self.assertLess(candidate, requested)

    def test_p95_index_matches_the_cpp_rounding(self):
        for count, index in ((1, 0), (2, 1), (3, 2), (4, 3), (5, 4), (10, 9), (20, 18), (100, 94), (1000, 949)):
            with self.subTest(count=count):
                self.assertEqual(p95_index(count), index)

    def test_choose_block_takes_the_smallest_passing_block(self):
        samples = [(300, 32.5, 40.0), (200, 17.0, 20.0), (130, 16.5, 18.0), (80, 16.0, 17.0), (60, 16.5, 17.0)]
        self.assertEqual(choose_block(300, samples), 80)
        self.assertEqual(choose_block(300, list(reversed(samples))), 80)  # measurement order is irrelevant

    def test_choose_block_keeps_the_request_when_nothing_passes(self):
        samples = [(300, 90.0, 120.0), (200, 60.0, 80.0), (130, 40.0, 50.0)]
        self.assertEqual(choose_block(300, samples), 300)
        self.assertEqual(choose_block(300, []), 300)
        self.assertEqual(choose_block(300, [(200, 10.0, 12.0)]), 200)  # a smaller passing block still wins

    def test_choose_block_discards_unusable_samples(self):
        passing = (200, 20.0, 25.0)
        unusable = (
            (60, float("nan"), 6.0),
            (60, 5.0, float("inf")),
            (60, 5.0, float("nan")),
            (float("nan"), 5.0, 6.0),
            (60, -5.0, 6.0),
            (60, 5.0, -6.0),
            (75, 5.0, 6.0),  # not a multiple of 10 ms
            (30, 5.0, 6.0),  # below 40 ms
            (400, 5.0, 6.0),  # above the requested block
            (60, 5.0, 16.0),  # max > 3 * p95
        )
        for sample in unusable:
            with self.subTest(sample=sample):
                self.assertEqual(choose_block(300, [passing, sample]), 200)
                self.assertEqual(choose_block(300, [sample]), 300)

    def test_choose_block_accepts_exact_boundaries(self):
        passing = (300, 75.0, 150.0)  # p95 == 0.25 * block and max == 0.5 * block
        self.assertEqual(choose_block(300, [passing, (100, 25.0, 50.0)]), 100)
        self.assertEqual(choose_block(300, [passing, (100, 25.0001, 50.0)]), 300)
        self.assertEqual(choose_block(300, [passing, (100, 25.0, 50.0001)]), 300)
        self.assertEqual(choose_block(300, [passing, (100, 10.0, 30.0)]), 100)  # max == 3 * p95 is usable
        self.assertEqual(choose_block(300, [passing, (100, 10.0, 30.0001)]), 300)  # max > 3 * p95 is not

    def test_choose_block_never_returns_more_than_the_request(self):
        for requested in (30, 50, 60, 300):
            for samples in ([], [(400, 10.0, 12.0), (500, 10.0, 12.0)], [(60, 1.0, 1.0)], [(300, 1.0, 1.0)]):
                with self.subTest(requested=requested, samples=samples):
                    self.assertLessEqual(choose_block(requested, samples), requested)

    def test_auto_block_config(self):
        self.assertFalse(parse_config(self.config(), fake=True).auto_block)
        self.assertTrue(parse_config({**self.config(), "auto_block": True}, fake=True).auto_block)
        self.assertFalse(parse_config({**self.config(), "auto_block": False}, fake=True).auto_block)
        for value in (1, 0, "true", None, [], {}):
            with self.subTest(value=value), self.assertRaises(WorkerError) as caught:
                parse_config({**self.config(), "auto_block": value}, fake=True)
            self.assertEqual(caught.exception.code, "config_invalid")

    def test_fake_block_ms_config(self):
        self.assertEqual(parse_config(self.config(), fake=True).fake_block_ms, 0.0)
        for value in (40, 100, 120.0, 500):
            with self.subTest(valid=value):
                cfg = parse_config({**self.config(), "fake_block_ms": value}, fake=True)
                self.assertEqual(cfg.fake_block_ms, float(value))
        for value in (30, 45, 510, -10, True, "100", float("nan"), None):
            with self.subTest(invalid=value), self.assertRaises(WorkerError) as caught:
                parse_config({**self.config(), "fake_block_ms": value}, fake=True)
            self.assertEqual(caught.exception.code, "config_invalid")

    def test_fake_engine_uses_and_reports_fake_block_ms(self):
        mm = bytearray(4096 + 2 * 131072 * 4)
        shm = type("Shm", (), {"mm": mm})()
        default = FakeEngine(parse_config(self.config(), fake=True), shm)
        self.assertEqual(default.block_ms, 300.0)
        self.assertEqual(default.ready_text(), "engine=fake device=cpu delay_ms=300")
        engine = FakeEngine(parse_config({**self.config(), "fake_block_ms": 120}, fake=True), shm)
        self.assertEqual(engine.block_ms, 120.0)
        self.assertEqual(engine.block_frame, 5760)
        self.assertEqual(engine.ready_text(), "engine=fake device=cpu delay_ms=120 block_ms=120")
        first = struct.pack("<5760f", *([0.25] * 5760))
        second = struct.pack("<5760f", *([-0.5] * 5760))
        mm[INPUT_OFFSET:INPUT_OFFSET + len(first)] = first
        engine.process_block(Params())
        self.assertEqual(mm[OUTPUT_OFFSET:OUTPUT_OFFSET + len(first)], bytes(len(first)))
        mm[INPUT_OFFSET:INPUT_OFFSET + len(second)] = second
        engine.process_block(Params())
        self.assertEqual(mm[OUTPUT_OFFSET:OUTPUT_OFFSET + len(second)], first)

    def test_ready_text_reports_the_running_block(self):
        engine = RvcEngine.__new__(RvcEngine)
        engine.device, engine.is_half, engine.index_state = "cuda:0", True, "1"
        engine.model = types.SimpleNamespace(version="v2", sample_rate=48000, f0=1)
        engine.sample_rate = 48000
        engine.sola_buffer_frame, engine.crossfade_frame, engine.sola_search_frame = 1920, 2400, 480
        engine.block_ms = 80.0
        text = engine.ready_text()
        self.assertTrue(text.endswith("crossfade_ms=40 delay_ms=60 block_ms=80"), text)


class BlockBenchmarkTests(unittest.TestCase):
    """RvcEngine.benchmark_blocks on a stubbed engine; the fake clock only advances inside process()."""

    def stub_engine(self, script, index_state="1"):
        """script: {block_ms: (warmup_s, timed_s_or_list, raise_at_call_or_None)}."""
        try:
            import numpy as np
        except ImportError as exc:
            self.skipTest(f"numpy unavailable: {exc}")
        clock = types.SimpleNamespace(now=0.0)
        engine = RvcEngine.__new__(RvcEngine)
        engine.np, engine.sample_rate, engine.index_state = np, 48000, index_state
        engine.inits, engine.calls, engine.probes = [], {}, []
        engine.reset = mock.Mock()

        def init_stream(cfg, tat):
            engine.inits.append((cfg.block_ms, tat))
            engine.block_ms, engine.block_frame = cfg.block_ms, cfg.block_frame

        def process(probe, params):
            engine.calls[engine.block_ms] = engine.calls.get(engine.block_ms, 0) + 1
            engine.probes.append((probe, params))
            call = engine.calls[engine.block_ms]
            warmup, timed, raise_at = script[engine.block_ms]
            clock.now += warmup if call == 1 else timed[call - 2] if isinstance(timed, (list, tuple)) else timed
            if raise_at == call:
                raise RuntimeError("simulated process failure")
            return probe

        engine._init_stream, engine.process = init_stream, process
        return engine, clock

    def run_benchmark(self, engine, clock, candidates, **kwargs):
        cfg = parse_config({"sample_rate": 48000, "block_ms": 300, "crossfade_ms": 50, "extra_ms": 1000},
                           fake=True)
        with mock.patch.object(worker.time, "perf_counter", lambda: clock.now):
            return RvcEngine.benchmark_blocks(engine, cfg, "tat", candidates, **kwargs)

    def test_first_block_of_each_shape_is_not_timed(self):
        engine, clock = self.stub_engine({300: (1.0, 0.0625, None)})
        results = self.run_benchmark(engine, clock, [300], timed=4)
        self.assertEqual(results, [(300.0, 62.5, 62.5)])  # the 1 s graph capture is not part of the sample
        self.assertEqual(engine.calls, {300.0: 5})  # one warm-up block plus four timed blocks
        self.assertEqual(engine.inits, [(300.0, "tat")])
        self.assertEqual(engine.reset.call_count, 1)
        np = engine.np
        probe, params = engine.probes[0]
        self.assertEqual(probe.dtype, np.float32)
        self.assertEqual(probe.shape, (14400,))
        expected = (0.05 * np.sin(2 * np.pi * 220.0 * np.arange(14400, dtype=np.float32) / 48000)).astype(np.float32)
        np.testing.assert_array_equal(probe, expected)  # exactly the prewarm probe
        self.assertEqual(params, Params(gate_db=-60.0, rms_mix=0.5, index_rate=0.5))

    def test_index_rate_follows_the_index_state(self):
        engine, clock = self.stub_engine({300: (1.0, 0.0625, None)}, index_state="0")
        self.run_benchmark(engine, clock, [300], timed=4)
        self.assertEqual(engine.probes[0][1], Params(gate_db=-60.0, rms_mix=0.5, index_rate=0.0))

    def test_stops_at_the_first_candidate_that_misses_the_budget(self):
        engine, clock = self.stub_engine({
            300: (0.25, 0.0625, None),
            200: (0.25, 0.03125, None),
            130: (0.25, 0.0625, None),  # 62.5 ms > 0.25 * 130 ms
            80: (0.25, 0.0625, None),
        })
        results = self.run_benchmark(engine, clock, [300, 200, 130, 80], timed=4)
        self.assertEqual(results, [(300.0, 62.5, 62.5), (200.0, 31.25, 31.25), (130.0, 62.5, 62.5)])
        self.assertEqual([block for block, _ in engine.inits], [300.0, 200.0, 130.0])
        self.assertEqual(sorted(engine.calls), [130.0, 200.0, 300.0])
        self.assertEqual(choose_block(300, results), 200)

    def test_p95_and_max_come_from_the_timed_blocks(self):
        engine, clock = self.stub_engine({100: (0.25, [0.0078125] * 19 + [0.015625], None)})
        results = self.run_benchmark(engine, clock, [100], timed=20)
        self.assertEqual(results, [(100.0, 7.8125, 15.625)])  # p95 rank 18 of 20, max keeps the spike
        self.assertEqual(choose_block(300, results), 100.0)

    def test_exception_returns_what_was_collected(self):
        engine, clock = self.stub_engine({300: (0.25, 0.0625, None), 200: (0.25, 0.03125, 2)})
        with self.assertLogs("qs_ai.worker", level="WARNING"):
            results = self.run_benchmark(engine, clock, [300, 200, 130], timed=4)
        self.assertEqual(results, [(300.0, 62.5, 62.5)])
        self.assertEqual([block for block, _ in engine.inits], [300.0, 200.0])

    def test_slow_candidate_without_four_samples_is_dropped(self):
        engine, clock = self.stub_engine({300: (0.25, 0.0625, None), 200: (0.5, 0.75, None)})
        with self.assertLogs("qs_ai.worker", level="WARNING"):
            results = self.run_benchmark(engine, clock, [300, 200], timed=4)
        self.assertEqual(results, [(300.0, 62.5, 62.5)])
        self.assertEqual(engine.calls[200.0], 4)  # warm-up plus three timed blocks, then stop

    def test_total_budget_stops_and_drops_a_half_measured_candidate(self):
        engine, clock = self.stub_engine({300: (0.25, 0.0625, None), 200: (0.25, 0.03125, None)})
        results = self.run_benchmark(engine, clock, [300, 200], timed=4, total_budget_s=0.45)
        self.assertEqual(results, [])
        self.assertEqual(list(engine.calls), [300.0])
        self.assertEqual(choose_block(300, results), 300)


class OfflineRetrievalTests(unittest.TestCase):
    """ai/rvc/infer/vc/pipeline.py: offline conversion shares the realtime retrieval blend."""

    def pipeline(self):
        rvc_dir = str(Path(__file__).resolve().parents[1] / "rvc")
        if rvc_dir not in sys.path:
            sys.path.insert(0, rvc_dir)
        try:
            from infer.vc import pipeline
        except ImportError as exc:
            self.skipTest(f"RVC inference dependencies unavailable: {exc}")
        return pipeline

    def test_vc_uses_the_shared_blend(self):
        import inspect

        source = inspect.getsource(self.pipeline().Pipeline.vc)
        self.assertIn("blend_index_features(", source)
        self.assertNotIn("weight.sum(axis=1", source)

    def test_non_finite_output_is_rejected_before_int16(self):
        import inspect

        source = inspect.getsource(self.pipeline().Pipeline.pipeline)
        self.assertLess(source.index("np.isfinite(audio_opt)"), source.index("astype(np.int16)"))


if __name__ == "__main__":
    unittest.main()
