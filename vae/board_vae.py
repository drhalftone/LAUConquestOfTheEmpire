"""Hierarchical graph VAE for Conquest of the Empire boards.

Design (see the board VAE design notes):
  * Signal per land territory: a 6x6 matrix (rows flag, Caesar, generals, infantry, cavalry,
    catapults; columns = players in turn order, column 0 = current player) plus one city
    value (none / city / fortified). Always 6 players; no roads, no galleys.
  * Sea territories stay in the graph as connectors: zero input, a learned identity
    embedding, no outputs and no loss.
  * CNN-like encoder/decoder over a fixed map hierarchy, with NO skip connections: the
    decoder sees only the latent vector z.
        territories (60) -> regions (~30) -> provinces (~16) -> super-regions (~8) -> z
    Each level pairs neighbouring nodes (Graclus-style matching, as in graph CNN pooling).
  * Probabilistic ("fuzzy") output: for every land territory a distribution over the owner
    (unowned or one of 6 players), over Caesar present (per player), over 0..8 of each
    troop/general type (per player), and over the city state.
  * --structured replaces those independent outputs with a rule-ordered decoder (see
    StructuredHead): Caesars, then owners, then the owner's pieces, then the city, each step
    masked by the ones before it, so a generated board cannot break the game's rules.

Commands:
  python vae/board_vae.py hierarchy [--data board_data]
  python vae/board_vae.py train  [--data board_data] [--epochs 30] [--out board_data/vae_runs/run1] [--structured]
  python vae/board_vae.py eval   --checkpoint board_data/vae_runs/run1/best.pt
  python vae/board_vae.py sample --checkpoint ... --n 16 --out samples.bin [--mode argmax|sample]
  python vae/board_vae.py compare --checkpoints a/best.pt b/best.pt [--n 1000]
"""
from __future__ import annotations

import argparse
import json
import math
import os
import sys
import time
from pathlib import Path

import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

sys.path.insert(0, str(Path(__file__).resolve().parent))
from board_data import COUNT_CAP, N_PLAYERS, MapInfo, flag_owner, load_dataset, load_map, write_records  # noqa: E402

N_COUNT_ROWS = 4                       # generals, infantry, cavalry, catapults
N_COUNT_CLASSES = COUNT_CAP + 1        # 0..8
N_OWNER = N_PLAYERS + 1                # unowned + 6 players
N_CITY = 3
IN_FEATURES = 1 + N_OWNER + N_PLAYERS + 2 * N_COUNT_ROWS * N_PLAYERS + N_CITY   # 65
OUT_FEATURES = N_OWNER + 2 * N_PLAYERS + N_COUNT_ROWS * N_PLAYERS * N_COUNT_CLASSES + N_CITY  # 238
NEG = -1e9                             # logit of a choice the rules forbid


# ---------------------------------------------------------------------------------------------
# Map hierarchy
# ---------------------------------------------------------------------------------------------

def coarsen(num_nodes: int, edges: list[tuple[int, int]]):
    """One Graclus-style pooling step: pairs each node with its unmatched neighbour of highest
    normalized-cut weight (1/deg_i + 1/deg_j). Nodes are visited fewest-neighbours first
    (islands pair with their sea), ties by index, so the result is deterministic.
    Returns (parent[i] for each node, number of coarse nodes, coarse edges)."""
    adj = [set() for _ in range(num_nodes)]
    for a, b in edges:
        adj[a].add(b)
        adj[b].add(a)
    deg = [max(1, len(a)) for a in adj]
    parent = [-1] * num_nodes
    count = 0
    for i in sorted(range(num_nodes), key=lambda i: (deg[i], i)):
        if parent[i] >= 0:
            continue
        best, best_w = None, -1.0
        for j in sorted(adj[i]):
            if parent[j] < 0:
                w = 1.0 / deg[i] + 1.0 / deg[j]
                if w > best_w:
                    best, best_w = j, w
        parent[i] = count
        if best is not None:
            parent[best] = count
        count += 1
    coarse = sorted({(min(parent[a], parent[b]), max(parent[a], parent[b]))
                     for a, b in edges if parent[a] != parent[b]})
    return parent, count, coarse


def build_hierarchy(info: MapInfo, levels: int = 3):
    """Returns a list of levels, finest first: {'n', 'edges', 'parent' (to the next level)}."""
    out = [{"n": info.num_nodes, "edges": list(info.edges)}]
    for _ in range(levels):
        parent, n, edges = coarsen(out[-1]["n"], out[-1]["edges"])
        out[-1]["parent"] = parent
        out.append({"n": n, "edges": edges})
    return out


def describe_hierarchy(info: MapInfo, hier) -> str:
    members = [[n] for n in info.names]
    lines = []
    for lvl in range(1, len(hier)):
        parent = hier[lvl - 1]["parent"]
        groups = [[] for _ in range(hier[lvl]["n"])]
        for i, p in enumerate(parent):
            groups[p].extend(members[i])
        members = groups
        lines.append(f"level {lvl}: {hier[lvl]['n']} nodes, {len(hier[lvl]['edges'])} edges")
        for k, g in enumerate(groups):
            land = [n for n in g if n in info.land]
            seas = [n for n in g if n not in info.land]
            lines.append(f"  {k:2d}: {', '.join(land) or '-'}" + (f"   [seas: {', '.join(seas)}]" if seas else ""))
    return "\n".join(lines)


def norm_adjacency(n: int, edges) -> torch.Tensor:
    """Row-normalized adjacency (mean over neighbours)."""
    a = torch.zeros(n, n)
    for i, j in edges:
        a[i, j] = a[j, i] = 1.0
    deg = a.sum(1, keepdim=True).clamp(min=1.0)
    return a / deg


def pool_matrices(parent, n_coarse):
    n = len(parent)
    up = torch.zeros(n, n_coarse)              # unpool: child copies its parent
    up[torch.arange(n), torch.tensor(parent)] = 1.0
    down = up.t() / up.t().sum(1, keepdim=True)   # pool: mean of children
    return down, up


# ---------------------------------------------------------------------------------------------
# Model
# ---------------------------------------------------------------------------------------------

class GraphConv(nn.Module):
    """h_i' = W_self h_i + W_nbr mean_{j in N(i)} h_j"""
    def __init__(self, cin, cout):
        super().__init__()
        self.self_lin = nn.Linear(cin, cout)
        self.nbr_lin = nn.Linear(cin, cout, bias=False)

    def forward(self, h, adj):
        return self.self_lin(h) + self.nbr_lin(torch.matmul(adj, h))


class GraphBlock(nn.Module):
    """Two graph convolutions with layer norm and GELU. Residual inside a level only
    (not an encoder-decoder skip)."""
    def __init__(self, cin, cout):
        super().__init__()
        self.conv1, self.norm1 = GraphConv(cin, cout), nn.LayerNorm(cout)
        self.conv2, self.norm2 = GraphConv(cout, cout), nn.LayerNorm(cout)
        self.proj = nn.Linear(cin, cout) if cin != cout else nn.Identity()

    def forward(self, h, adj):
        x = F.gelu(self.norm1(self.conv1(h, adj)))
        x = self.norm2(self.conv2(x, adj))
        return F.gelu(x + self.proj(h))


def choose(logits, mode):
    """Pick a class from the last dimension: most likely, or sampled."""
    if mode == "argmax":
        return logits.argmax(-1)
    return torch.distributions.Categorical(logits=logits).sample()


class StructuredHead(nn.Module):
    """Rule-ordered output: invalid boards cannot be expressed.

    Decodes in four steps, each conditioned on and masked by the ones before it:
      1. Caesars: for each player in turn order, one choice among the land territories or
         "none". Column 0 (the current player) has no "none", and a territory already holding
         an earlier player's Caesar is masked. -> at most one Caesar per player, the current
         player always has one.
      2. Owners: per territory, unowned or a player. Players without a Caesar are masked and
         a Caesar's territory belongs to its player. -> Caesars stand on their own land, and
         every player holding land has a Caesar.
      3. Pieces: counts 0..8 of generals, infantry, cavalry and catapults for the OWNER only;
         unowned territories are forced to 0. -> no pieces on foreign land.
      4. City: none / city / fortified, forced to none on unowned land.
    Training feeds the true earlier steps (teacher forcing); generation picks them in order.
    The output is still a likelihood over whole boards, so its NLL is comparable with the
    independent-output model's."""

    def __init__(self, c, num_land, num_nodes):
        super().__init__()
        self.L, self.N = num_land, num_nodes
        def mlp(o):
            return nn.Sequential(nn.Linear(c, c), nn.GELU(), nn.Linear(c, o))
        self.caesar_cell = mlp(N_PLAYERS)
        self.caesar_none = mlp(N_PLAYERS)
        self.caesar_cond = nn.Linear(2 * N_PLAYERS, c)
        self.caesar_block = GraphBlock(c, c)
        self.owner_head = mlp(N_OWNER)
        self.owner_cond = nn.Linear(N_OWNER, c)
        self.owner_block = GraphBlock(c, c)
        self.count_head = mlp(N_COUNT_ROWS * N_COUNT_CLASSES)
        self.city_head = mlp(N_CITY)

    def _pad(self, x):
        """(B, L, k) land values -> (B, N, k) with zeros on the seas."""
        return F.pad(x, (0, 0, 0, self.N - self.L))

    def forward(self, h, adj, cpos=None, owner=None, mode="argmax"):
        """h: (B, N, C) decoder features. With cpos (B, 6) and owner (B, L) given, those true
        values condition the later steps (training); otherwise every step is picked with
        `mode`. Returns (logits dict, picks dict)."""
        B, L = h.shape[0], self.L
        land = h[:, :L]
        cell = self.caesar_cell(land).transpose(1, 2)                 # (B, 6, L)
        none = self.caesar_none(land.mean(1))                          # (B, 6)
        taken = torch.zeros(B, L + 1, dtype=torch.bool)
        no_none = F.one_hot(torch.tensor(L), L + 1).bool()
        c_logits, c_picks = [], []
        for p in range(N_PLAYERS):
            lg = torch.cat([cell[:, p], none[:, p:p + 1]], 1).masked_fill(taken, NEG)
            if p == 0:
                lg = lg.masked_fill(no_none, NEG)
            c_logits.append(lg)
            pick = cpos[:, p] if cpos is not None else choose(lg, mode)
            c_picks.append(pick)
            taken = (taken | F.one_hot(pick, L + 1).bool()) & ~no_none
        c_logits = torch.stack(c_logits, 1)                            # (B, 6, L+1)
        cp = torch.stack(c_picks, 1)                                   # (B, 6)

        at = F.one_hot(cp, L + 1)[..., :L].transpose(1, 2).float()     # (B, L, 6) whose Caesar is here
        alive = (cp < L).float()                                       # (B, 6)
        cond = torch.cat([at, alive[:, None, :].expand(B, L, N_PLAYERS)], -1)
        h = self.caesar_block(h + self._pad(self.caesar_cond(cond)), adj)

        o_logits = self.owner_head(h[:, :L])                           # (B, L, 7)
        allowed = torch.cat([torch.ones(B, 1), alive], 1).bool()[:, None, :].expand(B, L, N_OWNER)
        here = at.bool().any(-1)
        forced = F.one_hot(at.argmax(-1) + 1, N_OWNER).bool()
        allowed = torch.where(here[..., None], forced, allowed)
        o_logits = o_logits.masked_fill(~allowed, NEG)
        own = owner if owner is not None else choose(o_logits, mode)

        h = self.owner_block(h + self._pad(self.owner_cond(F.one_hot(own, N_OWNER).float())), adj)
        empty = (own == 0)
        k_logits = self.count_head(h[:, :L]).view(B, L, N_COUNT_ROWS, N_COUNT_CLASSES)
        k_logits = k_logits.masked_fill(empty[:, :, None, None] & (torch.arange(N_COUNT_CLASSES) > 0), NEG)
        city_logits = self.city_head(h[:, :L]).masked_fill(empty[..., None] & (torch.arange(N_CITY) > 0), NEG)

        logits = {"caesar": c_logits, "owner": o_logits, "counts": k_logits, "city": city_logits}
        picks = {"cpos": cp, "owner": own, "caesar_at": at.long()}
        if owner is None:
            picks["counts_own"] = choose(k_logits, mode)
            picks["city"] = choose(city_logits, mode)
        return logits, picks


def assemble(owner, caesar_at, counts_own, city):
    """Structured picks -> (matrix (B, L, 6, 6) uint8, city (B, L) uint8)."""
    B, L = owner.shape
    matrix = torch.zeros(B, L, 6, N_PLAYERS, dtype=torch.uint8)
    owned = owner > 0
    matrix[:, :, 0, :] = (F.one_hot(owner, N_OWNER)[..., 1:]).to(torch.uint8)
    matrix[:, :, 1, :] = caesar_at.to(torch.uint8)
    col = (owner - 1).clamp(min=0)[:, :, None, None].expand(B, L, N_COUNT_ROWS, 1)
    counts = torch.zeros(B, L, N_COUNT_ROWS, N_PLAYERS, dtype=torch.long)
    counts.scatter_(-1, col, (counts_own * owned[..., None])[..., None])
    matrix[:, :, 2:6, :] = counts.to(torch.uint8)
    return matrix, city.to(torch.uint8)


class BoardVAE(nn.Module):
    def __init__(self, info: MapInfo, hier, channels=(64, 96, 128, 128), latent=32, structured=False):
        super().__init__()
        self.structured = structured
        assert len(channels) == len(hier)
        self.num_land, self.num_nodes, self.latent = info.num_land, info.num_nodes, latent
        self.sizes = [lvl["n"] for lvl in hier]
        for k, lvl in enumerate(hier):
            self.register_buffer(f"adj{k}", norm_adjacency(lvl["n"], lvl["edges"]))
            if "parent" in lvl:
                down, up = pool_matrices(lvl["parent"], hier[k + 1]["n"])
                self.register_buffer(f"down{k}", down)
                self.register_buffer(f"up{k}", up)
        L = len(hier)
        # Learned identity embeddings per node and level: the map is fixed, and seas have no
        # other input. Separate sets for encoder and decoder (no sharing = no hidden skip).
        self.enc_emb = nn.ParameterList([nn.Parameter(0.02 * torch.randn(n, c)) for n, c in zip(self.sizes, channels)])
        self.dec_emb = nn.ParameterList([nn.Parameter(0.02 * torch.randn(n, c)) for n, c in zip(self.sizes, channels)])

        self.inp = nn.Linear(IN_FEATURES, channels[0])
        self.enc = nn.ModuleList([GraphBlock(channels[k], channels[k]) for k in range(L)])
        self.enc_down = nn.ModuleList([nn.Linear(channels[k], channels[k + 1]) for k in range(L - 1)])
        flat = self.sizes[-1] * channels[-1]
        self.to_stats = nn.Sequential(nn.Linear(flat, 256), nn.GELU(), nn.Linear(256, 2 * latent))

        self.from_z = nn.Sequential(nn.Linear(latent, 256), nn.GELU(), nn.Linear(256, flat))
        self.dec = nn.ModuleList([GraphBlock(channels[k], channels[k]) for k in range(L)])
        self.dec_up = nn.ModuleList([nn.Linear(channels[k + 1], channels[k]) for k in range(L - 1)])
        if structured:
            self.shead = StructuredHead(channels[0], self.num_land, self.num_nodes)
        else:
            self.head = nn.Sequential(nn.Linear(channels[0], channels[0]), nn.GELU(),
                                      nn.Linear(channels[0], OUT_FEATURES))
        self.channels = channels

    # -- input encoding --------------------------------------------------------------------
    def features(self, matrix, city):
        """matrix (B, L, 6, 6) uint8, city (B, L) uint8 -> (B, N, IN_FEATURES) float"""
        B = matrix.shape[0]
        m = matrix.long()
        flags = m[:, :, 0, :]
        owner = torch.where(flags.any(-1), flags.argmax(-1) + 1, torch.zeros_like(flags[..., 0]))
        counts = m[:, :, 2:6, :].float().reshape(B, self.num_land, -1)
        land = torch.cat([
            torch.ones(B, self.num_land, 1),
            F.one_hot(owner, N_OWNER).float(),
            m[:, :, 1, :].float(),
            counts / COUNT_CAP,
            (counts > 0).float(),
            F.one_hot(city.long(), N_CITY).float(),
        ], dim=-1)
        seas = torch.zeros(B, self.num_nodes - self.num_land, IN_FEATURES)
        return torch.cat([land, seas], dim=1)

    # -- encoder / decoder -----------------------------------------------------------------
    def encode(self, matrix, city):
        h = self.inp(self.features(matrix, city)) + self.enc_emb[0]
        L = len(self.sizes)
        for k in range(L):
            h = self.enc[k](h, getattr(self, f"adj{k}"))
            if k < L - 1:
                h = self.enc_down[k](torch.matmul(getattr(self, f"down{k}"), h)) + self.enc_emb[k + 1]
        stats = self.to_stats(h.flatten(1))
        return stats[:, :self.latent], stats[:, self.latent:]

    def decode_hidden(self, z):
        """z -> (B, N, channels[0]) features of the finest level."""
        L = len(self.sizes)
        h = self.from_z(z).view(-1, self.sizes[-1], self.channels[-1]) + self.dec_emb[-1]
        for k in range(L - 1, -1, -1):
            h = self.dec[k](h, getattr(self, f"adj{k}"))
            if k > 0:
                h = self.dec_up[k - 1](torch.matmul(getattr(self, f"up{k - 1}"), h)) + self.dec_emb[k - 1]
        return h

    def decode(self, z):
        """Independent-output model only: z -> logits dict."""
        return split_logits(self.head(self.decode_hidden(z)[:, :self.num_land]))

    def posterior(self, matrix, city, sample=True):
        mu, logvar = self.encode(matrix, city)
        z = mu + torch.randn_like(mu) * torch.exp(0.5 * logvar) if sample else mu
        return z, mu, logvar

    def loss(self, z, matrix, city):
        """Reconstruction NLL of the given boards from z: (total, parts)."""
        tgt = targets(matrix, city)
        h = self.decode_hidden(z)
        if not self.structured:
            return recon_loss(split_logits(self.head(h[:, :self.num_land])), tgt)
        logits, _ = self.shead(h, self.adj0, cpos=tgt["cpos"], owner=tgt["owner"])
        return recon_loss(logits, {"caesar": tgt["cpos"], "owner": tgt["owner"],
                                   "counts": tgt["counts_own"], "city": tgt["city"]})

    def generate(self, z, mode="argmax"):
        """z -> (matrix (B, L, 6, 6) uint8, city (B, L) uint8, probabilities dict)."""
        h = self.decode_hidden(z)
        if self.structured:
            logits, pick = self.shead(h, self.adj0, mode=mode)
            probs = {k: F.softmax(v, dim=-1) for k, v in logits.items()}
            matrix, city = assemble(pick["owner"], pick["caesar_at"], pick["counts_own"], pick["city"])
            return matrix, city, probs
        logits = split_logits(self.head(h[:, :self.num_land]))
        probs = {k: F.softmax(v, dim=-1) for k, v in logits.items()}
        pick = {k: choose(v, mode) for k, v in logits.items()}
        B, L = pick["owner"].shape
        matrix = torch.zeros(B, L, 6, N_PLAYERS, dtype=torch.uint8)
        matrix[:, :, 0, :] = F.one_hot(pick["owner"], N_OWNER)[..., 1:].to(torch.uint8)
        matrix[:, :, 1, :] = pick["caesar"].to(torch.uint8)
        matrix[:, :, 2:6, :] = pick["counts"].to(torch.uint8)
        return matrix, pick["city"].to(torch.uint8), probs


def split_logits(out):
    """(B, L, 238) -> dict of logits with class dimension last."""
    B, L, _ = out.shape
    i = 0
    owner = out[..., i:i + N_OWNER]; i += N_OWNER
    caesar = out[..., i:i + 2 * N_PLAYERS].reshape(B, L, N_PLAYERS, 2); i += 2 * N_PLAYERS
    n = N_COUNT_ROWS * N_PLAYERS * N_COUNT_CLASSES
    counts = out[..., i:i + n].reshape(B, L, N_COUNT_ROWS, N_PLAYERS, N_COUNT_CLASSES); i += n
    city = out[..., i:i + N_CITY]
    return {"owner": owner, "caesar": caesar, "counts": counts, "city": city}


def targets(matrix, city):
    m = matrix.long()
    flags = m[:, :, 0, :]
    owner = torch.where(flags.any(-1), flags.argmax(-1) + 1, torch.zeros_like(flags[..., 0]))
    B, L = owner.shape
    caesar = m[:, :, 1, :]
    cpos = torch.where(caesar.any(1), caesar.argmax(1), torch.full((B, N_PLAYERS), L))   # (B, 6), L = none
    counts = m[:, :, 2:6, :]
    col = (owner - 1).clamp(min=0)[:, :, None, None].expand(B, L, N_COUNT_ROWS, 1)
    counts_own = counts.gather(-1, col).squeeze(-1) * (owner > 0)[..., None]             # (B, L, 4)
    return {"owner": owner, "caesar": caesar, "counts": counts, "city": city.long(),
            "cpos": cpos, "counts_own": counts_own}


def recon_loss(logits, tgt):
    """Negative log-likelihood summed over every output of a board, averaged over the batch."""
    B = tgt["city"].shape[0]
    total = 0.0
    parts = {}
    for k in ("owner", "caesar", "counts", "city"):
        lg = logits[k]
        nll = F.cross_entropy(lg.reshape(-1, lg.shape[-1]), tgt[k].reshape(-1), reduction="sum") / B
        parts[k] = nll.item()
        total = total + nll
    return total, parts


def kl_divergence(mu, logvar):
    return (-0.5 * (1 + logvar - mu.pow(2) - logvar.exp()).sum(1)).mean()


# ---------------------------------------------------------------------------------------------
# Metrics
# ---------------------------------------------------------------------------------------------

@torch.no_grad()
def evaluate(model, matrix, city, batch=1024):
    """Reconstruction from the posterior mean, most likely choice everywhere (for the
    structured model each step follows its own earlier picks, as in generation)."""
    model.eval()
    sums = {"nll": 0.0, "kl": 0.0}
    hit = {"owner": 0, "city": 0, "caesar_found": 0, "caesar_total": 0,
           "piece_nz_exact": 0, "piece_nz_total": 0, "piece_all": 0, "piece_cells": 0,
           "piece_nz_abs": 0.0, "piece_false_pos": 0, "piece_zero_total": 0, "land": 0}
    for s in range(0, len(city), batch):
        m, c = matrix[s:s + batch], city[s:s + batch]
        mu, logvar = model.encode(m, c)
        nll, _ = model.loss(mu, m, c)
        pm, pc, _ = model.generate(mu, "argmax")
        tgt, got = targets(m, c), targets(pm, pc)
        n = len(c)
        sums["nll"] += nll.item() * n
        sums["kl"] += kl_divergence(mu, logvar).item() * n
        hit["owner"] += (got["owner"] == tgt["owner"]).sum().item()
        hit["city"] += (got["city"] == tgt["city"]).sum().item()
        hit["land"] += tgt["city"].numel()
        cz = tgt["caesar"] == 1
        hit["caesar_found"] += ((got["caesar"] == 1) & cz).sum().item()
        hit["caesar_total"] += cz.sum().item()
        pred = got["counts"]
        t = tgt["counts"]
        nz = t > 0
        hit["piece_nz_exact"] += ((pred == t) & nz).sum().item()
        hit["piece_nz_total"] += nz.sum().item()
        hit["piece_nz_abs"] += (pred - t).abs()[nz].sum().item()
        hit["piece_false_pos"] += ((pred > 0) & ~nz).sum().item()
        hit["piece_zero_total"] += (~nz).sum().item()
        hit["piece_all"] += (pred == t).sum().item()
        hit["piece_cells"] += t.numel()
    N = len(city)
    return {
        "nll": sums["nll"] / N,
        "kl": sums["kl"] / N,
        "owner_acc": hit["owner"] / hit["land"],
        "city_acc": hit["city"] / hit["land"],
        "caesar_recall": hit["caesar_found"] / max(1, hit["caesar_total"]),
        "pieces_exact_where_present": hit["piece_nz_exact"] / max(1, hit["piece_nz_total"]),
        "pieces_mae_where_present": hit["piece_nz_abs"] / max(1, hit["piece_nz_total"]),
        "pieces_false_positive_rate": hit["piece_false_pos"] / max(1, hit["piece_zero_total"]),
        "pieces_acc_all_cells": hit["piece_all"] / hit["piece_cells"],
    }


def format_metrics(m):
    return (f"nll {m['nll']:.1f}  kl {m['kl']:.1f} | owner {100*m['owner_acc']:.1f}%  "
            f"city {100*m['city_acc']:.1f}%  caesar {100*m['caesar_recall']:.1f}% | "
            f"pieces exact {100*m['pieces_exact_where_present']:.1f}% "
            f"(mae {m['pieces_mae_where_present']:.2f}, false+ {100*m['pieces_false_positive_rate']:.2f}%)")


# ---------------------------------------------------------------------------------------------
# Commands
# ---------------------------------------------------------------------------------------------

def to_tensors(boards):
    return torch.from_numpy(boards.matrix), torch.from_numpy(boards.city)


def build_model(info, cfg):
    hier = build_hierarchy(info, levels=len(cfg["channels"]) - 1)
    return BoardVAE(info, hier, channels=tuple(cfg["channels"]), latent=cfg["latent"],
                    structured=cfg.get("structured", False)), hier


def cmd_hierarchy(args):
    info, _ = load_map(args.data)
    print(describe_hierarchy(info, build_hierarchy(info, levels=args.levels)))


def cmd_train(args):
    torch.manual_seed(args.seed)
    np.random.seed(args.seed)
    torch.set_num_threads(args.threads or os.cpu_count())
    train, val, info, report = load_dataset(args.data)
    cfg = {"channels": [int(c) for c in args.channels.split(",")], "latent": args.latent,
           "structured": args.structured}
    model, hier = build_model(info, cfg)
    params = sum(p.numel() for p in model.parameters())
    print(f"[model] hierarchy {' -> '.join(str(l['n']) for l in hier)} -> z({args.latent}), "
          f"channels {cfg['channels']}, {'structured' if args.structured else 'independent'} outputs, "
          f"{params:,} parameters")

    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    tm, tc = to_tensors(train)
    vm, vc = to_tensors(val)
    opt = torch.optim.AdamW(model.parameters(), lr=args.lr, weight_decay=1e-4)
    steps_per_epoch = math.ceil(len(tc) / args.batch)
    sched = torch.optim.lr_scheduler.OneCycleLR(opt, max_lr=args.lr, total_steps=args.epochs * steps_per_epoch,
                                                pct_start=0.1)
    best = float("inf")
    history = []
    for epoch in range(1, args.epochs + 1):
        model.train()
        beta = args.beta * min(1.0, epoch / max(1, args.beta_warmup))
        perm = torch.randperm(len(tc))
        t0 = time.time()
        run = {"loss": 0.0, "nll": 0.0, "kl": 0.0}
        for step in range(steps_per_epoch):
            idx = perm[step * args.batch:(step + 1) * args.batch]
            m, c = tm[idx], tc[idx]
            z, mu, logvar = model.posterior(m, c)
            nll, _ = model.loss(z, m, c)
            kl = kl_divergence(mu, logvar)
            loss = nll + beta * kl
            opt.zero_grad(set_to_none=True)
            loss.backward()
            torch.nn.utils.clip_grad_norm_(model.parameters(), 5.0)
            opt.step()
            sched.step()
            for k, v in (("loss", loss), ("nll", nll), ("kl", kl)):
                run[k] += v.item()
            if step % 20 == 0 or step == steps_per_epoch - 1:
                done = step + 1
                print(f"\r[train] epoch {epoch}/{args.epochs} step {done}/{steps_per_epoch} | "
                      f"nll {run['nll']/done:.1f} kl {run['kl']/done:.1f} beta {beta:.2f} | "
                      f"{time.time()-t0:.0f}s", end="", flush=True)
        metrics = evaluate(model, vm, vc)
        metrics.update(epoch=epoch, beta=beta, train_nll=run["nll"] / steps_per_epoch,
                       train_kl=run["kl"] / steps_per_epoch, seconds=time.time() - t0)
        history.append(metrics)
        val_loss = metrics["nll"] + args.beta * metrics["kl"]     # full-beta ELBO, comparable across epochs
        tag = ""
        if val_loss < best:
            best = val_loss
            torch.save({"model": model.state_dict(), "cfg": cfg, "data": str(args.data), "epoch": epoch,
                        "metrics": metrics}, out / "best.pt")
            tag = "  *best"
        print(f"\r[val]   epoch {epoch}/{args.epochs} | {format_metrics(metrics)} | "
              f"{metrics['seconds']:.0f}s{tag}" + " " * 10)
        (out / "history.json").write_text(json.dumps(history, indent=1))
    torch.save({"model": model.state_dict(), "cfg": cfg, "data": str(args.data), "epoch": args.epochs}, out / "last.pt")
    print(f"[done] checkpoints in {out} (best val ELBO {best:.1f})")


def load_checkpoint(path, data=None):
    ck = torch.load(path, map_location="cpu", weights_only=False)
    info, _ = load_map(data or ck["data"])
    model, _ = build_model(info, ck["cfg"])
    model.load_state_dict(ck["model"])
    model.eval()
    return model, info, ck


def cmd_eval(args):
    model, info, ck = load_checkpoint(args.checkpoint, args.data)
    _, val, _, _ = load_dataset(args.data or ck["data"], verbose=False)
    vm, vc = to_tensors(val)
    print(f"[eval] {args.checkpoint} (epoch {ck.get('epoch')}) on {len(vc):,} val boards")
    print("[eval] " + format_metrics(evaluate(model, vm, vc)))


@torch.no_grad()
def cmd_sample(args):
    torch.manual_seed(args.seed)
    model, info, _ = load_checkpoint(args.checkpoint, args.data)
    z = torch.randn(args.n, model.latent) * args.temperature
    matrix, city, probs = model.generate(z, args.mode)
    matrix, city = matrix.numpy(), city.numpy()
    out = Path(args.out)
    write_records(out, matrix, city)
    np.savez_compressed(out.with_suffix(".probs.npz"), z=z.numpy(), territories=np.array(info.land),
                        **{k: v.numpy() for k, v in probs.items()})
    st = board_stats(matrix, city, info)
    print(f"[sample] {args.n} boards ({args.mode}) -> {out}  (probabilities -> {out.with_suffix('.probs.npz')})")
    print(f"[sample] valid boards {st['valid boards %']:.1f}%; Caesars per board {st['Caesars per board']:.2f}; "
          f"owned territories per board {st['owned territories per board']:.1f}")


# ---------------------------------------------------------------------------------------------
# Validity and realism of generated boards
# ---------------------------------------------------------------------------------------------

RULES = ["one owner per territory", "at most 1 Caesar per player", "Caesar on its own land",
         "no pieces on foreign land", "every player with land or pieces has a Caesar",
         "current player has a Caesar", "no city on unowned land"]


def board_stats(matrix, city, info):
    """matrix (B, L, 6, 6), city (B, L) numpy -> dict of validity (rule violations) and realism
    (summary statistics to compare with real boards)."""
    from scipy.sparse import csr_matrix
    from scipy.sparse.csgraph import connected_components
    m = matrix.astype(np.int64)
    flags, caesar, pieces = m[:, :, 0], m[:, :, 1], m[:, :, 2:6].sum(2)      # (B, L, 6)
    B, L = city.shape
    owner = np.where(flags.any(-1), flags.argmax(-1) + 1, 0)
    mine = owner[:, :, None] == np.arange(1, N_PLAYERS + 1)                  # (B, L, 6)
    has_caesar = caesar.sum(1) > 0                                           # (B, 6)
    active = mine.any(1) | (pieces.sum(1) > 0) | has_caesar
    broken = {
        RULES[0]: (flags.sum(-1) > 1).any(1),
        RULES[1]: (caesar.sum(1) > 1).any(1),
        RULES[2]: ((caesar > 0) & ~mine).any((1, 2)),
        RULES[3]: ((pieces > 0) & ~mine).any((1, 2)),
        RULES[4]: (active & ~has_caesar).any(1),
        RULES[5]: ~has_caesar[:, 0],
        RULES[6]: ((city > 0) & (owner == 0)).any(1),
    }
    out = {f"broken: {k} %": 100 * v.mean() for k, v in broken.items()}
    out["valid boards %"] = 100 * (~np.any(np.stack(list(broken.values())), 0)).mean()

    # Realism: land-only adjacency, then how many separate pieces each player's land is in.
    land_edges = [(a, b) for a, b in info.edges if a < L and b < L]
    adj = np.zeros((L, L), bool)
    for a, b in land_edges:
        adj[a, b] = adj[b, a] = True
    groups, n_players = 0, 0
    for b in range(B):
        for p in range(N_PLAYERS):
            idx = np.flatnonzero(mine[b, :, p])
            if len(idx):
                groups += connected_components(csr_matrix(adj[np.ix_(idx, idx)]), directed=False)[0]
                n_players += 1
    out.update({
        "players on the board": active.sum(1).mean(),
        "Caesars per board": caesar.sum((1, 2)).mean(),
        "owned territories per board": (owner > 0).sum(1).mean(),
        "cities per board": (city > 0).sum(1).mean(),
        "fortified cities per board": (city == 2).sum(1).mean(),
        "pieces per board": m[:, :, 2:6].sum((1, 2, 3)).mean(),
        "  generals": m[:, :, 2].sum((1, 2)).mean(),
        "  infantry": m[:, :, 3].sum((1, 2)).mean(),
        "  cavalry": m[:, :, 4].sum((1, 2)).mean(),
        "  catapults": m[:, :, 5].sum((1, 2)).mean(),
        "separate land groups per player": groups / max(1, n_players),
    })
    return out


def novelty(matrix, city, train):
    """Share of boards copied exactly from training, and the mean number of territories whose
    owner differs from the closest training board's."""
    keys = set(map(bytes, np.concatenate([train.matrix.reshape(len(train.city), -1), train.city], 1)))
    mine = np.concatenate([matrix.reshape(len(city), -1), city], 1)
    copies = np.mean([bytes(r) in keys for r in mine])
    def owners(mat):
        f = mat[:, :, 0]
        return np.where(f.any(-1), f.argmax(-1) + 1, 0).astype(np.uint8)
    tr, me = owners(train.matrix), owners(matrix)
    best = np.full(len(me), 10 ** 9)
    for s in range(0, len(tr), 4000):
        d = (me[:, None, :] != tr[None, s:s + 4000, :]).sum(-1)
        best = np.minimum(best, d.min(1))
    return {"copies of a training board %": 100 * copies,
            "owners differing from nearest training board": best.mean()}


@torch.no_grad()
def cmd_compare(args):
    train, val, info, _ = load_dataset(args.data, verbose=False)
    rng = np.random.default_rng(args.seed)
    idx = rng.choice(len(val.city), args.n, replace=False)
    cols = {"real (val)": {**board_stats(val.matrix[idx], val.city[idx], info),
                           **novelty(val.matrix[idx], val.city[idx], train)}}
    for path in args.checkpoints:
        model, _, ck = load_checkpoint(path, args.data)
        torch.manual_seed(args.seed)
        mat, cit, _ = model.generate(torch.randn(args.n, model.latent), args.mode)
        mat, cit = mat.numpy(), cit.numpy()
        name = Path(path).parent.name
        cols[name] = {**board_stats(mat, cit, info), **novelty(mat, cit, train)}
    keys = list(cols["real (val)"])
    width = max(len(k) for k in keys) + 2
    print(f"[compare] {args.n} boards each, {args.mode} from the prior (seed {args.seed})")
    print(" " * width + "".join(f"{n[:20]:>22s}" for n in cols))
    for k in keys:
        print(f"{k:{width}s}" + "".join(f"{cols[n][k]:>22.2f}" for n in cols))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    h = sub.add_parser("hierarchy", help="print the map hierarchy used for pooling")
    h.add_argument("--data", default="board_data")
    h.add_argument("--levels", type=int, default=3)

    t = sub.add_parser("train", help="train the VAE")
    t.add_argument("--data", default="board_data")
    t.add_argument("--out", default="board_data/vae_runs/run1")
    t.add_argument("--epochs", type=int, default=30)
    t.add_argument("--batch", type=int, default=256)
    t.add_argument("--lr", type=float, default=2e-3)
    t.add_argument("--latent", type=int, default=32)
    t.add_argument("--channels", default="64,96,128,128", help="per level, finest first; levels = count - 1")
    t.add_argument("--beta", type=float, default=1.0, help="KL weight")
    t.add_argument("--beta-warmup", type=int, default=5, help="epochs to ramp beta from 0")
    t.add_argument("--structured", action="store_true",
                   help="rule-ordered decoder (Caesars -> owners -> owner's pieces -> city)")
    t.add_argument("--threads", type=int, default=0)
    t.add_argument("--seed", type=int, default=1)

    e = sub.add_parser("eval", help="reconstruction metrics on the validation boards")
    e.add_argument("--checkpoint", required=True)
    e.add_argument("--data", default=None)

    s = sub.add_parser("sample", help="generate new boards from the prior")
    s.add_argument("--checkpoint", required=True)
    s.add_argument("--data", default=None)
    s.add_argument("--n", type=int, default=16)
    s.add_argument("--out", default="samples.bin")
    s.add_argument("--mode", choices=["argmax", "sample"], default="argmax")
    s.add_argument("--temperature", type=float, default=1.0)
    s.add_argument("--seed", type=int, default=1)

    c = sub.add_parser("compare", help="validity and realism of generated boards vs real ones")
    c.add_argument("--checkpoints", nargs="+", required=True)
    c.add_argument("--data", default="board_data")
    c.add_argument("--n", type=int, default=1000)
    c.add_argument("--mode", choices=["argmax", "sample"], default="argmax")
    c.add_argument("--seed", type=int, default=0)

    args = ap.parse_args()
    {"hierarchy": cmd_hierarchy, "train": cmd_train, "eval": cmd_eval, "sample": cmd_sample,
     "compare": cmd_compare}[args.cmd](args)


if __name__ == "__main__":
    main()
