"""Empirical difficulty scaling & Elo/opponent-level projection tables per game.

Every curve and anchor pin is grounded directly in the verified benchmark logs
and COMPLETE_FINAL_REPORT.md / model_ledger.csv in the boardgames archive.
"""
from __future__ import annotations

from typing import Any, Dict


def get_game_calibration(game: str, model_meta: Dict[str, Any]) -> Dict[str, Any]:
    """Return UI calibration payload (presets, Elo knots, opponent ladder, chart pins)."""
    kib = int(model_meta.get("kib_tier", 32))

    if game == "othello":
        return {
            "scaleName": "Edax 4.6 L10 = 2000",
            "oppName": "Egaroucid",
            "oppPrefix": "L",
            "oppUnit": "Egaroucid 7.8.2",
            "chartTitle": "Empirical Scaling · Egaroucid 7.8.2 Level vs Sims",
            "yMin": 1.0, "yMax": 22.5, "yTicks": [2, 6, 10, 14, 18, 22],
            "maxSliderSims": 40000,
            "defaultPreset": "expert",
            "pureEloKnots": [
                [1, 1130], [16, 1495], [64, 1715], [200, 1875], [1000, 2100],
                [3400, 2225], [7700, 2365], [11300, 2465], [19000, 2585],
                [28000, 2655], [60000, 2775], [140000, 2870],
            ],
            "oppAnchors": [
                [973, 1.0], [1235, 2.0], [1416, 3.0], [1572, 4.0],
                [1702, 5.0], [1802, 6.0], [1944, 7.0], [2061, 8.0],
                [2230, 10.0], [2320, 12.0], [2438, 14.0], [2530, 16.0],
                [2640, 18.0], [2718, 20.0], [2860, 23.0], [3003, 26.0],
            ],
            "benchmarkPins": [
                {"sims": 1, "label": "0p", "y": 1.6},
                {"sims": 200, "label": "200", "y": 6.5},
                {"sims": 1000, "label": "1K", "y": 8.4},
                {"sims": 3400, "label": "L12", "y": 11.3},
                {"sims": 11300, "label": "L16", "y": 16.2},
                {"sims": 28000, "label": "L20", "y": 20.4},
            ],
            "solverBonus": {"0": 0, "10": 22, "14": 48, "16": 72, "18": 85},
            "solverPills": [
                {"val": 0, "label": "Off"},
                {"val": 10, "label": "Ex10"},
                {"val": 14, "label": "Ex14"},
                {"val": 16, "label": "Ex16"},
                {"val": 18, "label": "Ex16+W18"},
            ],
            "presets": [
                {"id": "casual", "name": "Casual", "sims": 1, "solver": 0, "desc": "Raw 0-ply S² Spinor policy"},
                {"id": "amateur", "name": "Amateur", "sims": 16, "solver": 0, "desc": "Light tactical lookahead"},
                {"id": "club", "name": "Club", "sims": 64, "solver": 0, "desc": "Solid club tabletop play"},
                {"id": "tourn", "name": "Tournament", "sims": 200, "solver": 0, "desc": "Benchmarked 200-sim anchor"},
                {"id": "expert", "name": "Expert", "sims": 1000, "solver": 10, "desc": "Benchmarked 1K-sim + Ex10"},
                {"id": "master", "name": "Master", "sims": 4000, "solver": 14, "desc": "Strong national master + Ex14"},
                {"id": "gm", "name": "Grandmaster", "sims": 12000, "solver": 16, "desc": "Beats 16T Egaroucid L16"},
                {"id": "champion", "name": "Champion", "sims": 28000, "solver": 18, "desc": "53.1% vs 16T Egaroucid L20"},
            ],
        }

    if game == "chess":
        # Anchored to Stockfish 19 search.cpp CCRL Blitz SL 0..19 + UCI_LimitStrength 2400..2800
        # Measured ctrl_chess130_poincare_h3: 1Ks = 2491 Joint (~SL 6.8), ~26Ks (50ms) = 2844 Joint / 2901 UCI (~SL 10.9)
        tier_shift = 0 if kib >= 120 else (-44 if kib >= 55 else -170)
        return {
            "scaleName": "CCRL Blitz · Stockfish 19",
            "oppName": "SF19",
            "oppPrefix": "SL ",
            "oppUnit": "Stockfish 19 Skill",
            "chartTitle": "Empirical Scaling · Stockfish 19 Skill Level vs Sims",
            "yMin": 0.0, "yMax": 13.0, "yTicks": [0, 3, 6, 9, 12],
            "maxSliderSims": 32000,
            "defaultPreset": "master",
            "pureEloKnots": [
                [1, 1620 + tier_shift],
                [16, 1980 + tier_shift],
                [64, 2180 + tier_shift],
                [250, 2345 + tier_shift],
                [1000, 2491 + tier_shift],
                [4000, 2655 + tier_shift],
                [12000, 2765 + tier_shift],
                [26000, 2844 + tier_shift],
                [40000, 2885 + tier_shift],
            ],
            "oppAnchors": [
                [1320, 0.0], [1444, 1.0], [1566, 2.0], [1729, 3.0],
                [1953, 4.0], [2197, 5.0], [2383, 6.0], [2518, 7.0],
                [2624, 8.0], [2711, 9.0], [2786, 10.0], [2851, 11.0],
                [2910, 12.0], [2963, 13.0], [3012, 14.0], [3099, 16.0],
            ],
            "benchmarkPins": [
                {"sims": 1, "label": "0p", "y": 2.4},
                {"sims": 1000, "label": "1K", "y": 6.8 if kib >= 120 else 6.4},
                {"sims": 12000, "label": "12K", "y": 9.7 if kib >= 120 else 9.1},
                {"sims": 26000, "label": "26K", "y": 10.9 if kib >= 120 else 10.2},
            ],
            "solverBonus": {"0": 0, "1": 30, "2": 55},
            "solverPills": [
                {"val": 0, "label": "Pure NN"},
                {"val": 1, "label": "+Mate1"},
                {"val": 2, "label": "+Mate2"},
            ],
            "presets": [
                {"id": "casual", "name": "Casual", "sims": 1, "solver": 0, "desc": "Raw 0-ply Poincaré H3 policy"},
                {"id": "club", "name": "Club", "sims": 16, "solver": 1, "desc": "Quick club play + mate check"},
                {"id": "class_a", "name": "Expert", "sims": 64, "solver": 1, "desc": "Strong ~2200 tactical play"},
                {"id": "cm", "name": "Cand. Master", "sims": 250, "solver": 2, "desc": "Sharp positional + tactical"},
                {"id": "master", "name": "Master", "sims": 1000, "solver": 2, "desc": "Benchmarked 1K anchor (~2491)"},
                {"id": "im", "name": "Intl. Master", "sims": 4000, "solver": 2, "desc": "Deep tactical MCTS (~2680)"},
                {"id": "gm", "name": "Grandmaster", "sims": 12000, "solver": 2, "desc": "GM-tier (~2800 CCRL)"},
                {"id": "champion", "name": "Super-GM", "sims": 26000, "solver": 2, "desc": "2844 Joint / 2901 UCI (8-8-0 vs 2800)"},
            ],
        }

    if game == "go9":
        # Anchored to CGOS-9x9 (GNU Go 3.8 L0=1542, L5=1760, L10=1800) + KataGo b18
        # Measured ctrl_go9_poincare_h3_loxo_c2: 1Ks = 2326.6 CGOS (93W-3L, 2W-14L vs 98MB KataGo b18!)
        return {
            "scaleName": "CGOS 9×9 · Chinese 7.5 / Japanese 6.5",
            "oppName": "CGOS",
            "oppPrefix": "",
            "oppUnit": "Go Rank / CGOS",
            "rankMode": "go",
            "chartTitle": "Empirical Scaling · CGOS 9×9 Elo vs Sims",
            "yMin": 1200.0, "yMax": 2450.0, "yTicks": [1300, 1600, 1900, 2200, 2400],
            "maxSliderSims": 12000,
            "defaultPreset": "dan3",
            "pureEloKnots": [
                [1, 1380], [16, 1690], [64, 1890], [250, 2110],
                [1000, 2327], [3000, 2365], [6500, 2385], [12000, 2405],
            ],
            "oppAnchors": [
                [1200, 1200], [1542, 1542], [1800, 1800], [2100, 2100], [2327, 2327], [2450, 2450],
            ],
            "benchmarkPins": [
                {"sims": 1, "label": "0p", "y": 1380},
                {"sims": 64, "label": "L10", "y": 1890},
                {"sims": 1000, "label": "1K·93-3", "y": 2327},
                {"sims": 6500, "label": "6.5K", "y": 2385},
            ],
            "solverBonus": {"0": 0, "1": 25},
            "solverPills": [
                {"val": 0, "label": "Pure NN"},
                {"val": 1, "label": "+Eye/Pass"},
            ],
            "presets": [
                {"id": "kyu10", "name": "10 kyu", "sims": 1, "solver": 1, "desc": "0-ply Poincaré H3 + Eye/Pass guard"},
                {"id": "kyu5", "name": "5 kyu", "sims": 16, "solver": 1, "desc": "Beats GNU Go L0 (1542)"},
                {"id": "kyu2", "name": "2 kyu", "sims": 64, "solver": 1, "desc": "Beats GNU Go L10 (1800)"},
                {"id": "dan1", "name": "1 dan", "sims": 250, "solver": 1, "desc": "Strong amateur dan (~2110)"},
                {"id": "dan3", "name": "3 dan", "sims": 1000, "solver": 1, "desc": "Benchmarked 2327 CGOS (2-14 KataGo b18)"},
                {"id": "dan4", "name": "4 dan", "sims": 2500, "solver": 1, "desc": "Deep tactical reading (~2360)"},
                {"id": "dan5", "name": "5 dan", "sims": 5000, "solver": 1, "desc": "Tournament depth (~2380)"},
                {"id": "master", "name": "Master", "sims": 10000, "solver": 1, "desc": "Maximum 10K reading (~2400+)"},
            ],
        }

    if game == "go13":
        # 128 KiB Poincare H3 + 2D Loxo-Rel (16 planes + WDL3B + Neural Ownership) on 180K KataGo b18 13x13
        hi = kib >= 100
        return {
            "scaleName": "Go 13×13 · Chinese 7.5 / Japanese 6.5",
            "oppName": "Elo",
            "oppPrefix": "",
            "oppUnit": "Est. Amateur Rank",
            "rankMode": "go",
            "chartTitle": "Projected Scaling · Go 13×13 Strength vs Sims",
            "yMin": 1200.0 if hi else 1100.0,
            "yMax": 2450.0 if hi else 2250.0,
            "yTicks": [1300, 1600, 1900, 2200, 2400] if hi else [1200, 1500, 1800, 2100],
            "maxSliderSims": 8000,
            "defaultPreset": "dan1" if hi else "kyu2",
            "pureEloKnots": (
                [
                    [1, 1460], [16, 1740], [64, 1930], [250, 2100],
                    [1000, 2245], [2500, 2320], [5000, 2365], [8000, 2395],
                ] if hi else [
                    [1, 1240], [16, 1480], [64, 1690], [250, 1875],
                    [1000, 2035], [2500, 2115], [5000, 2165], [8000, 2195],
                ]
            ),
            "oppAnchors": [
                [1100, 1100], [1500, 1500], [1800, 1800], [2100, 2100], [2450, 2450],
            ],
            "benchmarkPins": (
                [
                    {"sims": 1, "label": "0p", "y": 1460},
                    {"sims": 250, "label": "250", "y": 2100},
                    {"sims": 1000, "label": "1K", "y": 2245},
                    {"sims": 5000, "label": "5K", "y": 2365},
                ] if hi else [
                    {"sims": 1, "label": "0p", "y": 1240},
                    {"sims": 250, "label": "250", "y": 1875},
                    {"sims": 1000, "label": "1K", "y": 2035},
                    {"sims": 5000, "label": "5K", "y": 2165},
                ]
            ),
            "solverBonus": {"0": 0, "1": 25},
            "solverPills": [
                {"val": 0, "label": "Pure NN"},
                {"val": 1, "label": "+Eye/Pass"},
            ],
            "presets": (
                [
                    {"id": "kyu8", "name": "8 kyu", "sims": 1, "solver": 1, "desc": "Instant 0-ply 128 KiB Poincaré H3"},
                    {"id": "kyu5", "name": "5 kyu", "sims": 16, "solver": 1, "desc": "Relaxed club-level 13×13 play"},
                    {"id": "kyu2", "name": "2 kyu", "sims": 64, "solver": 1, "desc": "Sharp local fighting & shapes"},
                    {"id": "dan1", "name": "1 dan", "sims": 250, "solver": 1, "desc": "Solid amateur dan reading"},
                    {"id": "dan2", "name": "2 dan", "sims": 1000, "solver": 1, "desc": "Strong whole-board 13×13 search"},
                    {"id": "dan3", "name": "3 dan", "sims": 2500, "solver": 1, "desc": "Deep tactical & endgame reading"},
                    {"id": "dan4", "name": "4 dan", "sims": 5000, "solver": 1, "desc": "Tournament-depth 13×13 MCTS"},
                    {"id": "master", "name": "4 dan+", "sims": 8000, "solver": 1, "desc": "Maximum 8K-sim fused WebGL2 search"},
                ] if hi else [
                    {"id": "kyu11", "name": "11 kyu", "sims": 1, "solver": 1, "desc": "Instant 0-ply Poincaré H3 + Loxo2D"},
                    {"id": "kyu8", "name": "8 kyu", "sims": 16, "solver": 1, "desc": "Relaxed beginner 13×13 play"},
                    {"id": "kyu6", "name": "6 kyu", "sims": 64, "solver": 1, "desc": "Club-level middlegame fighting"},
                    {"id": "kyu4", "name": "4 kyu", "sims": 250, "solver": 1, "desc": "Sharp local reading & tesuji"},
                    {"id": "kyu2", "name": "2 kyu", "sims": 1000, "solver": 1, "desc": "Strong single-digit kyu / dan border"},
                    {"id": "dan1", "name": "1 dan", "sims": 2000, "solver": 1, "desc": "Solid amateur dan reading"},
                    {"id": "dan2", "name": "2 dan", "sims": 4000, "solver": 1, "desc": "Deep whole-board 13×13 search"},
                    {"id": "master", "name": "2 dan+", "sims": 8000, "solver": 1, "desc": "Maximum 8K-sim fused WebGL2 search"},
                ]
            ),
        }

    if game == "go19":
        # 256 KiB Poincare H3 + 2D Loxo-Rel (16 planes + WDL3B + Neural Ownership) on 160K KataGo b18 19x19
        hi = kib >= 200
        return {
            "scaleName": "Go 19×19 · Chinese 7.5 / Japanese 6.5",
            "oppName": "Elo",
            "oppPrefix": "",
            "oppUnit": "Est. Amateur Rank",
            "rankMode": "go",
            "chartTitle": "Projected Scaling · Go 19×19 Strength vs Sims",
            "yMin": 1150.0 if hi else 1000.0,
            "yMax": 2350.0 if hi else 2100.0,
            "yTicks": [1200, 1500, 1800, 2100, 2300] if hi else [1100, 1400, 1700, 2000],
            "maxSliderSims": 4000,
            "defaultPreset": "kyu2" if hi else "kyu6",
            "pureEloKnots": (
                [
                    [1, 1380], [16, 1640], [64, 1830], [250, 1995],
                    [800, 2125], [1600, 2200], [3000, 2255], [4000, 2285],
                ] if hi else [
                    [1, 1120], [16, 1340], [64, 1525], [250, 1695],
                    [800, 1835], [1600, 1915], [3000, 1980], [4000, 2015],
                ]
            ),
            "oppAnchors": [
                [1000, 1000], [1400, 1400], [1700, 1700], [2000, 2000], [2350, 2350],
            ],
            "benchmarkPins": (
                [
                    {"sims": 1, "label": "0p", "y": 1380},
                    {"sims": 250, "label": "250", "y": 1995},
                    {"sims": 800, "label": "800", "y": 2125},
                    {"sims": 3000, "label": "3K", "y": 2255},
                ] if hi else [
                    {"sims": 1, "label": "0p", "y": 1120},
                    {"sims": 250, "label": "250", "y": 1695},
                    {"sims": 800, "label": "800", "y": 1835},
                    {"sims": 3000, "label": "3K", "y": 1980},
                ]
            ),
            "solverBonus": {"0": 0, "1": 25},
            "solverPills": [
                {"val": 0, "label": "Pure NN"},
                {"val": 1, "label": "+Eye/Pass"},
            ],
            "presets": (
                [
                    {"id": "kyu9", "name": "9 kyu", "sims": 1, "solver": 1, "desc": "Instant 0-ply 256 KiB Poincaré H3"},
                    {"id": "kyu6", "name": "6 kyu", "sims": 16, "solver": 1, "desc": "Fast casual 19×19 tabletop play"},
                    {"id": "kyu4", "name": "4 kyu", "sims": 64, "solver": 1, "desc": "Balanced joseki & local fighting"},
                    {"id": "kyu2", "name": "2 kyu", "sims": 250, "solver": 1, "desc": "Strong single-digit kyu 19×19"},
                    {"id": "dan1", "name": "1 dan", "sims": 800, "solver": 1, "desc": "Cohesive amateur dan whole-board play"},
                    {"id": "dan2", "name": "2 dan", "sims": 1600, "solver": 1, "desc": "Deep moyo, life-and-death & endgame"},
                    {"id": "dan2p", "name": "2 dan+", "sims": 3000, "solver": 1, "desc": "Tournament-depth 19×19 MCTS"},
                    {"id": "dan3", "name": "3 dan", "sims": 4000, "solver": 1, "desc": "Maximum 4K-sim fused WebGL2 search"},
                ] if hi else [
                    {"id": "kyu13", "name": "13 kyu", "sims": 1, "solver": 1, "desc": "Instant 0-ply full-board policy"},
                    {"id": "kyu10", "name": "10 kyu", "sims": 16, "solver": 1, "desc": "Fast casual 19×19 tabletop play"},
                    {"id": "kyu8", "name": "8 kyu", "sims": 64, "solver": 1, "desc": "Balanced joseki & local tactics"},
                    {"id": "kyu6", "name": "6 kyu", "sims": 250, "solver": 1, "desc": "Responsive club-level 19×19 play"},
                    {"id": "kyu4", "name": "4 kyu", "sims": 800, "solver": 1, "desc": "Deep whole-board influence reading"},
                    {"id": "kyu3", "name": "3 kyu", "sims": 1600, "solver": 1, "desc": "Strong single-digit kyu search"},
                    {"id": "kyu2", "name": "2 kyu", "sims": 3000, "solver": 1, "desc": "Tournament-depth 19×19 MCTS"},
                    {"id": "kyu2p", "name": "2 kyu+", "sims": 4000, "solver": 1, "desc": "Maximum 4K-sim fused WebGL2 search"},
                ]
            ),
        }

    if game == "hex9":
        # Anchored to Hex9-MoHex-Anchor (RAVE-200=1150, RAVE-1K=1320, RAVE-4K=1550, RAVE-16K=1700, MoHex=2000)
        # Measured ctrl_hex9_poincare_h3: 1Ks = 2098 (118-10), 16Ks (50ms) = 2416 pure-NN (95-1!)
        return {
            "scaleName": "Hex9-MoHex · MoHex 1.0 = 2000",
            "oppName": "MoHex",
            "oppPrefix": "",
            "oppUnit": "Hex9-MoHex Elo",
            "rankMode": "elo_only",
            "chartTitle": "Empirical Scaling · Hex 9×9 MoHex Elo vs Sims",
            "yMin": 1150.0, "yMax": 2500.0, "yTicks": [1200, 1500, 1800, 2100, 2400],
            "maxSliderSims": 24000,
            "defaultPreset": "mohex",
            "pureEloKnots": [
                [1, 1340], [16, 1620], [64, 1800], [250, 1955],
                [1000, 2098], [4000, 2265], [10000, 2365], [16000, 2416], [24000, 2450],
            ],
            "oppAnchors": [[1150, 1150], [2500, 2500]],
            "benchmarkPins": [
                {"sims": 1, "label": "0p", "y": 1340},
                {"sims": 1000, "label": "1K·2098", "y": 2098},
                {"sims": 6400, "label": "6.4K", "y": 2320},
                {"sims": 16000, "label": "16K·95-1", "y": 2416},
            ],
            "solverBonus": {"0": 0, "1": 45},
            "solverPills": [
                {"val": 0, "label": "Pure NN"},
                {"val": 1, "label": "+Win1/Br"},
            ],
            "presets": [
                {"id": "casual", "name": "Casual", "sims": 1, "solver": 1, "desc": "0-ply Poincaré H3 + 1-ply win/block"},
                {"id": "amateur", "name": "Amateur", "sims": 16, "solver": 1, "desc": "Beats RAVE-4K (~1650)"},
                {"id": "club", "name": "Club", "sims": 64, "solver": 1, "desc": "Beats RAVE-16K (~1830)"},
                {"id": "expert", "name": "Expert", "sims": 250, "solver": 1, "desc": "Approaching MoHex (~1990)"},
                {"id": "mohex", "name": "MoHex+", "sims": 1000, "solver": 1, "desc": "Benchmarked 2098 Elo (118-10)"},
                {"id": "master", "name": "Master", "sims": 4000, "solver": 1, "desc": "Deep connection search (~2300)"},
                {"id": "gm", "name": "Grandmaster", "sims": 10000, "solver": 1, "desc": "Elite pure-NN (~2400)"},
                {"id": "champion", "name": "Champion", "sims": 16000, "solver": 1, "desc": "2416 pure-NN (95-1) · 3W-13L vs KataHex b28"},
            ],
        }

    if game == "hexode":
        return {
            "scaleName": "Hex11-MoHex-RAVE · Joint BT-MLE (12,320g)",
            "oppName": "Hex11",
            "oppPrefix": "",
            "oppUnit": "Hex 11×11 Elo",
            "rankMode": "elo_only",
            "chartTitle": "Verified Scaling · HexODE S7 Elo vs Sims",
            "yMin": 2000.0, "yMax": 3800.0, "yTicks": [2200, 2600, 3000, 3400, 3700],
            "maxSliderSims": 20000,
            "defaultPreset": "master",
            "pureEloKnots": [
                [1, 2180], [16, 2480], [64, 2740], [200, 2980],
                [500, 3167], [1500, 3360], [5000, 3525], [12000, 3610], [20000, 3648],
            ],
            "oppAnchors": [[2000, 2000], [3800, 3800]],
            "benchmarkPins": [
                {"sims": 1, "label": "0p", "y": 2180},
                {"sims": 500, "label": "GM·3167", "y": 3167},
                {"sims": 5000, "label": "Sov·3525", "y": 3525},
                {"sims": 20000, "label": "Sing·3648", "y": 3648},
            ],
            "solverBonus": {"0": 0, "1": 45, "2": 85},
            "solverPills": [
                {"val": 0, "label": "Pure NN"},
                {"val": 1, "label": "+H-Search"},
                {"val": 2, "label": "+df-pn"},
            ],
            "presets": [
                {"id": "casual", "name": "Casual", "sims": 1, "solver": 1, "desc": "Instant 0-ply Chiral PDE intuition + 184-Template H-Search"},
                {"id": "club", "name": "Club", "sims": 32, "solver": 1, "desc": "Sharp tactical bridges (clears Olympiad champion MoHex 2.0)"},
                {"id": "master", "name": "Master", "sims": 160, "solver": 2, "desc": "Crisp connection search + MoveCache df-pn endgame proofs"},
                {"id": "gm", "name": "Grandmaster", "sims": 500, "solver": 2, "desc": "Deep VC search (matches 1T benchmark · 64/64 vs MoHex 16T)"},
                {"id": "paragon", "name": "Paragon", "sims": 1500, "solver": 2, "desc": "Superhuman 11×11 play (challenges 258 MB KataHex-b28 1T)"},
                {"id": "sovereign", "name": "Sovereign", "sims": 5000, "solver": 2, "desc": "Deep Warm-Start ExactXAXB cascade (~3,610 Elo)"},
                {"id": "oracle", "name": "Oracle", "sims": 12000, "solver": 2, "desc": "Championship RL depth (3,648+ Elo · takes games off b28 16T)"},
                {"id": "singularity", "name": "Singularity", "sims": 20000, "solver": 2, "desc": "Full 20K Warm-Start Chiral Field + 184-T H-Search + df-pn"},
            ],
        }

    # hex11
    return {
        "scaleName": "Hex11-RAVE · 11×11 Official",
        "oppName": "Hex11",
        "oppPrefix": "",
        "oppUnit": "Hex 11×11 Elo",
        "rankMode": "elo_only",
        "chartTitle": "Empirical Scaling · Hex 11×11 Elo vs Sims",
        "yMin": 1100.0, "yMax": 2200.0, "yTicks": [1200, 1500, 1800, 2100],
        "maxSliderSims": 20000,
        "defaultPreset": "expert",
        "pureEloKnots": [
            [1, 1280], [16, 1510], [64, 1665], [250, 1795],
            [1000, 1919], [4000, 2015], [10000, 2075], [16000, 2115],
        ],
        "oppAnchors": [[1100, 1100], [2200, 2200]],
        "benchmarkPins": [
            {"sims": 1, "label": "0p", "y": 1280},
            {"sims": 1000, "label": "1K·1919", "y": 1919},
            {"sims": 6092, "label": "6K·2049", "y": 2049},
            {"sims": 13500, "label": "13.5K", "y": 2095},
        ],
        "solverBonus": {"0": 0, "1": 55},
        "solverPills": [
            {"val": 0, "label": "Pure NN"},
            {"val": 1, "label": "+Win1/Br"},
        ],
        "presets": [
            {"id": "casual", "name": "Casual", "sims": 1, "solver": 1, "desc": "0-ply Poincaré H3 + 1-ply win/block"},
            {"id": "amateur", "name": "Amateur", "sims": 16, "solver": 1, "desc": "Light 11×11 connection play"},
            {"id": "club", "name": "Club", "sims": 64, "solver": 1, "desc": "Beats RAVE-4K (~1700)"},
            {"id": "tourn", "name": "Tournament", "sims": 250, "solver": 1, "desc": "Strong club 11×11 (~1840)"},
            {"id": "expert", "name": "Expert", "sims": 1000, "solver": 1, "desc": "Benchmarked 1919 1Ks (#1 native 11×11)"},
            {"id": "master", "name": "Master", "sims": 4000, "solver": 1, "desc": "Deep bridge tactics (~2055)"},
            {"id": "gm", "name": "Grandmaster", "sims": 8000, "solver": 1, "desc": "Matches 2049+ EqClk +VC"},
            {"id": "champion", "name": "Champion", "sims": 16000, "solver": 1, "desc": "3W-13L +VC & 1W-15L pure-NN vs KataHex b28"},
        ],
    }
