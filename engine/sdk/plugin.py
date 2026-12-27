"""BoardPack SDK :: Pluggable Game & Neural Backend Registry."""
from __future__ import annotations

import dataclasses
import json
from pathlib import Path
from typing import Any, Callable, Dict, List, Optional, Tuple


@dataclasses.dataclass
class GamePlugin:
    """Declarative descriptor for ANY pluggable board game (built-in or third-party)."""

    name: str
    display_name: str
    rows: int
    cols: int
    c_in: int
    wasm_source: Path
    board_js: Path
    extra_css: Optional[Path] = None
    wasm_defines: List[str] = dataclasses.field(default_factory=list)
    mcts_max_legal: int = 128
    unsigned_moves: bool = False
    p1_label: str = "Player 1"
    p2_label: str = "Player 2"
    p1_color: str = "red"
    p2_color: str = "blue"
    p1_role: str = "First"
    p2_role: str = "Second"
    eval_bar_class: str = ""
    brand_mark_class: str = ""
    brand_glyph: str = "✦"
    solver_label: str = "Tactical Solver"
    margin_stat_label: str = "Est. Margin"
    gpu_batch: int = 64
    default_speed: int = 20000
    c_puct: float = 1.5
    fpu_red: float = 0.25
    calibration: Optional[Dict[str, Any]] = None
    about_paragraphs: Optional[List[str]] = None
    how_to_play: Optional[Dict[str, Any]] = None
    default_checkpoint: Optional[Path] = None
    default_model_name: Optional[str] = None

    def to_profile(self) -> Dict[str, Any]:
        return {
            "gameDisplay": self.display_name,
            "boardJs": str(self.board_js),
            "extraCss": str(self.extra_css) if self.extra_css else None,
            "wasmSrc": str(self.wasm_source),
            "wasmDefines": list(self.wasm_defines),
            "mctsMaxLegal": self.mcts_max_legal,
            "unsignedMoves": self.unsigned_moves,
            "brandMarkClass": self.brand_mark_class,
            "brandGlyph": self.brand_glyph,
            "p1Color": self.p1_color,
            "p2Color": self.p2_color,
            "p1Label": self.p1_label,
            "p2Label": self.p2_label,
            "p1Role": self.p1_role,
            "p2Role": self.p2_role,
            "evalBarClass": self.eval_bar_class,
            "solverLabel": self.solver_label,
            "marginStatLabel": self.margin_stat_label,
            "gpuBatch": self.gpu_batch,
            "defaultSpeed": self.default_speed,
            "cPuct": self.c_puct,
            "fpuRed": self.fpu_red,
            "calibration": self.calibration,
            "aboutParagraphs": self.about_paragraphs,
            "howToPlay": self.how_to_play,
        }

    @classmethod
    def from_dir(cls, plugin_dir: str | Path) -> "GamePlugin":
        """Load a drop-in SDK plugin folder containing `plugin.json` + `game.c` + `board.js`."""
        root = Path(plugin_dir).resolve()
        manifest_path = root / "plugin.json"
        if not manifest_path.exists():
            raise FileNotFoundError(f"Missing plugin.json in {root}")
        d = json.loads(manifest_path.read_text(encoding="utf-8"))

        def res_opt(key: str) -> Optional[Path]:
            v = d.get(key)
            return (root / v).resolve() if v else None

        htp_raw = d.get("how_to_play")
        if isinstance(htp_raw, str):
            htp_data = json.loads((root / htp_raw).resolve().read_text(encoding="utf-8"))
        else:
            htp_data = htp_raw

        return cls(
            name=d["name"],
            display_name=d.get("display_name", d["name"].title()),
            rows=int(d["rows"]),
            cols=int(d["cols"]),
            c_in=int(d["c_in"]),
            wasm_source=(root / d.get("wasm_source", "game.c")).resolve(),
            board_js=(root / d.get("board_js", "board.js")).resolve(),
            extra_css=res_opt("extra_css"),
            wasm_defines=list(d.get("wasm_defines", [])),
            mcts_max_legal=int(d.get("mcts_max_legal", int(d["rows"]) * int(d["cols"]) + 2)),
            unsigned_moves=bool(d.get("unsigned_moves", False)),
            p1_label=d.get("p1_label", "Player 1"),
            p2_label=d.get("p2_label", "Player 2"),
            p1_color=d.get("p1_color", "red"),
            p2_color=d.get("p2_color", "blue"),
            p1_role=d.get("p1_role", "First"),
            p2_role=d.get("p2_role", "Second"),
            eval_bar_class=d.get("eval_bar_class", ""),
            brand_mark_class=d.get("brand_mark_class", ""),
            brand_glyph=d.get("brand_glyph", "✦"),
            solver_label=d.get("solver_label", "Tactical Solver"),
            margin_stat_label=d.get("margin_stat_label", "Win Split"),
            gpu_batch=int(d.get("gpu_batch", 64)),
            default_speed=int(d.get("default_speed", 25000)),
            c_puct=float(d.get("c_puct", 1.5)),
            fpu_red=float(d.get("fpu_red", 0.25)),
            calibration=d.get("calibration"),
            about_paragraphs=d.get("about_paragraphs"),
            how_to_play=htp_data,
            default_checkpoint=res_opt("default_checkpoint"),
            default_model_name=d.get("default_model_name"),
        )


@dataclasses.dataclass
class ModelBackend:
    """Custom neural format + WebGL2 accelerator registration."""
    name: str
    magic: bytes
    parse_fn: Callable[[bytes], Tuple[Dict[str, Any], Any]]
    pack_weights_fn: Callable[[Dict[str, Any], Any], bytes]
    webgl_js_path: Path
    size_desc_fn: Callable[[Dict[str, Any]], str]


# Global SDK registries
_PLUGIN_REGISTRY: Dict[str, GamePlugin] = {}
_BACKEND_REGISTRY: Dict[str, ModelBackend] = {}


def register_game(plugin: GamePlugin) -> GamePlugin:
    """Register a custom `GamePlugin` so `pack_game(ckpt, out, game=plugin.name)` works seamlessly."""
    _PLUGIN_REGISTRY[plugin.name.lower()] = plugin
    return plugin


def get_registered_game(name: str) -> Optional[GamePlugin]:
    return _PLUGIN_REGISTRY.get(name.lower())


def list_registered_games() -> List[str]:
    return sorted(_PLUGIN_REGISTRY.keys())


def register_backend(backend: ModelBackend) -> ModelBackend:
    """Register a custom neural model format + WebGL2 runtime."""
    _BACKEND_REGISTRY[backend.name.lower()] = backend
    return backend


def get_registered_backends() -> Dict[str, ModelBackend]:
    return dict(_BACKEND_REGISTRY)


def default_calibration(display_name: str, solver_label: str = "Tactical") -> Dict[str, Any]:
    """Sensible out-of-the-box scaling curve & 8 presets for new custom SDK games."""
    return {
        "scaleName": f"{display_name} Self-Play Ladder",
        "oppName": "Elo",
        "oppPrefix": "",
        "oppUnit": f"{display_name} Rating",
        "rankMode": "elo_only",
        "chartTitle": f"Estimated Scaling · {display_name} Rating vs Sims",
        "yMin": 1000.0, "yMax": 2400.0, "yTicks": [1100, 1400, 1700, 2000, 2300],
        "maxSliderSims": 16000,
        "defaultPreset": "expert",
        "pureEloKnots": [
            [1, 1150], [16, 1450], [64, 1650], [250, 1850],
            [1000, 2050], [4000, 2210], [16000, 2340],
        ],
        "oppAnchors": [[1000, 1000], [2400, 2400]],
        "benchmarkPins": [
            {"sims": 1, "label": "0p", "y": 1150},
            {"sims": 250, "label": "250", "y": 1850},
            {"sims": 1000, "label": "1K", "y": 2050},
            {"sims": 4000, "label": "4K", "y": 2210},
        ],
        "solverBonus": {"0": 0, "1": 60},
        "solverPills": [
            {"val": 0, "label": "Pure NN"},
            {"val": 1, "label": f"+{solver_label}"},
        ],
        "presets": [
            {"id": "casual", "name": "Casual", "sims": 1, "solver": 0, "desc": "Raw 0-ply neural policy"},
            {"id": "novice", "name": "Novice", "sims": 16, "solver": 1, "desc": "Quick 16-sim lookahead"},
            {"id": "club", "name": "Club", "sims": 64, "solver": 1, "desc": "Solid tabletop play"},
            {"id": "tourn", "name": "Tournament", "sims": 250, "solver": 1, "desc": "Sharp 250-sim search"},
            {"id": "expert", "name": "Expert", "sims": 1000, "solver": 1, "desc": "Strong 1K-sim WebGL2 MCTS"},
            {"id": "master", "name": "Master", "sims": 2500, "solver": 1, "desc": "Deep tactical MCTS"},
            {"id": "gm", "name": "Grandmaster", "sims": 6000, "solver": 1, "desc": "Extended tree search"},
            {"id": "champion", "name": "Champion", "sims": 16000, "solver": 1, "desc": "Maximum 16K-sim depth"},
        ],
    }
