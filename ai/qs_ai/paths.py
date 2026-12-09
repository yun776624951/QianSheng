"""AI root resolution and directory layout (docs/ai-voice-design.md section 3)."""

from __future__ import annotations

import hashlib
import os
import re
import sys
from dataclasses import dataclass
from pathlib import Path

QS_AI_VERSION = "1.0"

AI_DIR = Path(__file__).resolve().parent.parent  # the "ai" folder next to QianSheng.exe
RVC_DIR = AI_DIR / "rvc"

ENV_AI_ROOT = "QIANSHENG_AI_ROOT"


@dataclass(frozen=True)
class WeightFile:
    """One pretrained file under AIRoot/assets, as installed by setup_env.ps1."""

    path: str  # relative to assets/, forward slashes
    size: int
    sha256: str = ""
    gitsha1: str = ""  # git blob SHA-1 (used for the small Hugging Face text files)


# Keep in sync with ai/setup_env.ps1.
WEIGHTS: tuple[WeightFile, ...] = (
    WeightFile("hubert_base/config.json", 1492, gitsha1="6f40f9bd2481c05c03d59f2b36f016fedc386187"),
    WeightFile("hubert_base/preprocessor_config.json", 225, gitsha1="3cb012fae1b439d92a815fec1c09fa0ce19fd6bf"),
    WeightFile("hubert_base/pytorch_model.bin", 189206711,
               sha256="cc8c20f4b90a520757260197a3ff2505705a7adbd20ad9eeaa4e1a9b38442ef5"),
    WeightFile("rmvpe/rmvpe.pt", 181184272,
               sha256="6d62215f4306e3ca278246188607209f09af3dc77ed4232efdd069798c4ec193"),
    WeightFile("pretrained_v2/f0G48k.pth", 75465569,
               sha256="b5d51f589cc3632d4eae36a315b4179397695042edc01d15312e1bddc2b764a4"),
    WeightFile("pretrained_v2/f0D48k.pth", 142875703,
               sha256="2269b73c7a4cf34da09aea99274dabf99b2ddb8a42cbfb065fb3c0aa9a2fc748"),
)


def venv_python(root: Path) -> Path:
    if os.name == "nt":
        return root / "env" / "Scripts" / "python.exe"
    return root / "env" / "bin" / "python"


def _interpreter_root() -> Path | None:
    """AIRoot that owns the running interpreter (AIRoot/env is the venv), if any."""
    prefix = Path(sys.prefix)
    if prefix.name.lower() == "env" and sys.prefix != sys.base_prefix:
        return prefix.parent
    return None


def candidate_roots() -> list[Path]:
    """Search order of design section 3.

    QianSheng's own setting "ai.root" is not readable from Python; the C++ side
    passes it as QIANSHENG_AI_ROOT. When it is absent, the AIRoot owning the
    running venv stands in for it (QianSheng always starts AIRoot/env's python).
    """
    out: list[Path] = []
    env = os.environ.get(ENV_AI_ROOT, "").strip()
    if env:
        out.append(Path(env))
    owner = _interpreter_root()
    if owner is not None:
        out.append(owner)
    local = os.environ.get("LOCALAPPDATA", "").strip()
    if local:
        out.append(Path(local) / "QianSheng" / "ai")
    profile = os.environ.get("USERPROFILE", "").strip() or str(Path.home())
    out.append(Path(profile) / "QianSheng-AI")
    return out


def default_install_root() -> Path:
    local = os.environ.get("LOCALAPPDATA", "").strip()
    if local:
        return Path(local) / "QianSheng" / "ai"
    return Path.home() / "QianSheng-AI"


def resolve_ai_root() -> Path:
    """First candidate that contains env/Scripts/python.exe, else the install default."""
    for root in candidate_roots():
        if venv_python(root).is_file():
            return root.resolve()
    return default_install_root()


def is_ascii(path: os.PathLike | str) -> bool:
    return all(0x20 <= ord(ch) < 0x7F for ch in str(path))


@dataclass(frozen=True)
class Layout:
    root: Path

    @property
    def assets(self) -> Path:
        return self.root / "assets"

    @property
    def models(self) -> Path:
        return self.root / "models"

    @property
    def work(self) -> Path:
        return self.root / "work"

    @property
    def logs(self) -> Path:
        return self.root / "logs"

    @property
    def python(self) -> Path:
        return venv_python(self.root)

    def asset(self, rel: str) -> Path:
        return self.assets.joinpath(*rel.split("/"))

    @property
    def pretrained_g(self) -> Path:
        return self.asset("pretrained_v2/f0G48k.pth")

    @property
    def pretrained_d(self) -> Path:
        return self.asset("pretrained_v2/f0D48k.pth")

    @property
    def rvc_weights(self) -> Path:
        """RVC's "assets/weights" folder (train/process_ckpt.py saves small models there)."""
        return self.assets / "weights"


def rvc_env(layout: Layout, base: dict[str, str] | None = None) -> dict[str, str]:
    """Environment for running vendored RVC code (subprocesses or in-process)."""
    env = dict(os.environ if base is None else base)
    # Every torch.load must be weights_only=True (design section 4). torch 2.7 already
    # defaults to it; this also overrides a user-level TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD.
    env.pop("TORCH_FORCE_NO_WEIGHTS_ONLY_LOAD", None)
    env.update(
        {
            "TORCH_FORCE_WEIGHTS_ONLY_LOAD": "1",
            "QS_AI_ASSETS": str(layout.assets),
            "QS_AI_WORK": str(layout.work),
            "PYTHONPATH": str(RVC_DIR),
            "PYTHONIOENCODING": "utf-8",
            "PYTHONUNBUFFERED": "1",
            "PYTHONNOUSERSITE": "1",
            # The RVC WebUI keeps offline work (extraction, training, file inference) eager.
            "RVC_CUDA_GRAPH": "0",
            "rmvpe_root": str(layout.assets / "rmvpe"),
        }
    )
    env.setdefault("OPENBLAS_NUM_THREADS", "1")  # same default as the RVC WebUI
    return env


# ---------------------------------------------------------------- voice names

_RESERVED = {"CON", "PRN", "AUX", "NUL"} | {f"COM{i}" for i in range(1, 10)} | {f"LPT{i}" for i in range(1, 10)}
_BAD_CHARS = set('<>:"/\\|?*')
_PLAIN_ID = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.-]{0,63}")
MAX_NAME_LEN = 64


def validate_voice_name(name: str) -> str | None:
    """Return an error message if `name` cannot be used as models/<name>, else None."""
    if not name:
        return "Name is empty"
    if len(name) > MAX_NAME_LEN:
        return f"Name is longer than {MAX_NAME_LEN} characters"
    if name != name.strip() or name.endswith("."):
        return "Name must not start or end with spaces or end with a dot"
    if name.startswith("."):
        return "Name must not start with a dot"
    if name.startswith("_"):
        return "Name must not start with an underscore"
    for ch in name:
        if ch in _BAD_CHARS or ord(ch) < 0x20 or ord(ch) == 0x7F:
            return f"Name contains a character that is not allowed in folder names: {ch!r}"
    if name.split(".")[0].upper() in _RESERVED:
        return "Name is a reserved Windows device name"
    return None


def work_id(name: str) -> str:
    """ASCII id for work/<id> and the RVC experiment name.

    faiss (index files) cannot open non-ASCII paths on Windows, so names with other
    characters get a stable hash-based id; plain ASCII names are used unchanged.
    """
    if _PLAIN_ID.fullmatch(name) and not name.endswith("."):
        return name
    return "v-" + hashlib.sha1(name.encode("utf-8")).hexdigest()[:12]
