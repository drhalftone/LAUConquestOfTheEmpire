"""Loader for the board VAE training data written by BoardGen (headless/boardgen_main.cpp).

BoardGen writes one record per player turn, little-endian:
  int32[10]          header: game, round, current_player, wallet_c0..wallet_c5, inflation
  uint8[42][6][6]    matrix[territory][row][column]
                       rows    = flag, caesar, generals, infantry, cavalry, catapults
                       columns = players in turn order, column 0 = the player whose turn it is
  uint8[42]          city: 0 none, 1 city, 2 fortified (owned by the territory's owner)

load_dataset() cleans the raw files for training:
  * counts are capped at 8 ("8 or more") and Caesar at 1, as in the model's output classes;
  * games that hit the round limit are dropped: they are stalemates that repeat a handful
    of positions for ~100 rounds;
  * duplicate boards are removed within each split (every game starts from the same six
    opening boards, for example);
  * validation boards that also occur in training are removed, so validation measures
    boards the model has not seen.
"""
from __future__ import annotations

import csv
import json
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np

ROWS = ("flag", "caesar", "generals", "infantry", "cavalry", "catapults")
N_PLAYERS = 6
COUNT_CAP = 8          # generals/infantry/cavalry/catapults: classes 0..8, 8 = "8 or more"
HEADER_INTS = 10


@dataclass
class Boards:
    header: np.ndarray   # (B, 10) int32
    matrix: np.ndarray   # (B, L, 6, 6) uint8, capped
    city: np.ndarray     # (B, L) uint8

    def __len__(self) -> int:
        return len(self.city)

    @property
    def game(self) -> np.ndarray:
        return self.header[:, 0]

    @property
    def round(self) -> np.ndarray:
        return self.header[:, 1]

    def subset(self, idx) -> "Boards":
        return Boards(self.header[idx], self.matrix[idx], self.city[idx])

    def keys(self) -> np.ndarray:
        """One row of bytes per board (matrix + city), for finding duplicates."""
        return np.concatenate([self.matrix.reshape(len(self), -1), self.city], axis=1)


@dataclass
class MapInfo:
    """The board graph. Node indices: land territories 0..L-1 (record order), then seas."""
    land: list[str]
    seas: list[str]
    values: list[int]                              # tax value per land territory
    home_provinces: list[str]
    edges: list[tuple[int, int]] = field(default_factory=list)   # undirected, i < j

    @property
    def names(self) -> list[str]:
        return self.land + self.seas

    @property
    def num_land(self) -> int:
        return len(self.land)

    @property
    def num_nodes(self) -> int:
        return len(self.land) + len(self.seas)


def load_map(data_dir: str | Path) -> tuple[MapInfo, dict]:
    meta = json.loads((Path(data_dir) / "meta.json").read_text())
    land = [t["name"] for t in meta["land_territories"]]
    seas = [t["name"] for t in meta["sea_territories"]]
    index = {n: i for i, n in enumerate(land + seas)}
    edges = set()
    for t in meta["land_territories"] + meta["sea_territories"]:
        a = index[t["name"]]
        for n in t["neighbors"]:
            b = index.get(n)
            if b is not None and b != a:
                edges.add((min(a, b), max(a, b)))
    info = MapInfo(land=land, seas=seas, values=[t["value"] for t in meta["land_territories"]],
                   home_provinces=list(meta["home_provinces"]), edges=sorted(edges))
    return info, meta


def read_split(path: str | Path, num_land: int) -> Boards:
    record = 4 * HEADER_INTS + num_land * len(ROWS) * N_PLAYERS + num_land
    raw = np.fromfile(path, dtype=np.uint8)
    if raw.size % record:
        raise ValueError(f"{path}: size {raw.size} is not a multiple of the {record}-byte record")
    raw = raw.reshape(-1, record)
    header = raw[:, :4 * HEADER_INTS].copy().view("<i4")
    end = 4 * HEADER_INTS + num_land * len(ROWS) * N_PLAYERS
    matrix = raw[:, 4 * HEADER_INTS:end].reshape(-1, num_land, len(ROWS), N_PLAYERS).copy()
    city = raw[:, end:].copy()
    np.minimum(matrix, COUNT_CAP, out=matrix)
    np.minimum(matrix[:, :, 1], 1, out=matrix[:, :, 1])       # Caesar: 0/1
    np.minimum(matrix[:, :, 0], 1, out=matrix[:, :, 0])       # flag: 0/1
    return Boards(header, matrix, city)


def _dedupe(b: Boards) -> Boards:
    _, first = np.unique(b.keys(), axis=0, return_index=True)
    return b.subset(np.sort(first))


def load_dataset(data_dir: str | Path, drop_round_limit: bool = True, dedupe: bool = True,
                 drop_val_overlap: bool = True, verbose: bool = True):
    """Returns (train, val, map_info, report)."""
    data_dir = Path(data_dir)
    info, meta = load_map(data_dir)
    train = read_split(data_dir / "train.bin", info.num_land)
    val = read_split(data_dir / "val.bin", info.num_land)
    report = {"raw_train": len(train), "raw_val": len(val)}

    if drop_round_limit and (data_dir / "games.csv").exists():
        with open(data_dir / "games.csv", newline="") as f:
            stuck = {int(r["game"]) for r in csv.DictReader(f) if r.get("hit_round_limit") == "1"}
        report["round_limit_games"] = len(stuck)
        if stuck:
            ids = np.fromiter(stuck, dtype=np.int32)
            train = train.subset(~np.isin(train.game, ids))
            val = val.subset(~np.isin(val.game, ids))
        report["after_round_limit"] = (len(train), len(val))

    if dedupe:
        train, val = _dedupe(train), _dedupe(val)
        report["after_dedupe"] = (len(train), len(val))

    if drop_val_overlap:
        seen = {k.tobytes() for k in train.keys()}
        keep = np.array([k.tobytes() not in seen for k in val.keys()], dtype=bool)
        report["val_overlap_removed"] = int((~keep).sum())
        val = val.subset(keep)

    report["train"], report["val"] = len(train), len(val)
    if verbose:
        print(f"[data] {data_dir}: {info.num_land} land + {len(info.seas)} sea territories, "
              f"{len(info.edges)} edges")
        print(f"[data] raw boards: train {report['raw_train']:,} / val {report['raw_val']:,}")
        if "after_round_limit" in report:
            print(f"[data] dropped {report['round_limit_games']} round-limit games -> "
                  f"train {report['after_round_limit'][0]:,} / val {report['after_round_limit'][1]:,}")
        if "after_dedupe" in report:
            print(f"[data] removed duplicates -> train {report['after_dedupe'][0]:,} / "
                  f"val {report['after_dedupe'][1]:,}")
        if "val_overlap_removed" in report:
            print(f"[data] removed {report['val_overlap_removed']:,} val boards also in train")
        print(f"[data] final: train {report['train']:,} / val {report['val']:,}")
    return train, val, info, report


def flag_owner(matrix: np.ndarray) -> np.ndarray:
    """(..., L, 6, 6) -> (..., L) owner class: 0 unowned, 1 + column of the owner."""
    flags = matrix[..., 0, :]
    return np.where(flags.any(-1), flags.argmax(-1) + 1, 0).astype(np.int64)


def write_records(path: str | Path, matrix: np.ndarray, city: np.ndarray, header: np.ndarray | None = None):
    """Writes boards in BoardGen's record format (e.g. VAE samples, for show_boards)."""
    n = len(city)
    if header is None:
        header = np.zeros((n, HEADER_INTS), dtype="<i4")
        header[:, 0] = np.arange(n)       # game id = sample number
        header[:, 9] = 1                  # inflation
    out = np.concatenate([header.astype("<i4").view(np.uint8).reshape(n, -1),
                          matrix.astype(np.uint8).reshape(n, -1),
                          city.astype(np.uint8).reshape(n, -1)], axis=1)
    out.tofile(path)


if __name__ == "__main__":
    import sys
    tr, va, mi, _ = load_dataset(sys.argv[1] if len(sys.argv) > 1 else "board_data")
    print(f"[data] rounds covered: train {tr.round.min()}-{tr.round.max()}, val {va.round.min()}-{va.round.max()}")
