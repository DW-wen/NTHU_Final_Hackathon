# AI Search Upgrade — Modification Log

This document records the changes made to strengthen the MiniChess AI by adding
**Alpha-Beta pruning**, **Principal Variation Search (PVS)**, and **Quiescence
search** on top of the existing plain Negamax (`minimax`).

All work stays within the project constraints: standard C++ only (`--std=c++2a`),
no third-party libraries, no inline ASM, no multithreading, no manual
vectorization.

---

## Files changed

| File | Change |
|------|--------|
| `src/policy/minimax.hpp` | New `MMParams` fields + declarations for the new search functions. |
| `src/policy/minimax.cpp` | Move-ordering helpers + implementations of quiescence, alpha-beta, PVS, and the shared root driver. |
| `src/policy/registry.hpp` | Registered `alphabeta` and `pvs`; default algorithm switched to `pvs`. |
| `cli/cli.py` | Added `alphabeta` and `pvs` to the selectable algorithm list. |

The original `eval_ctx()` (plain negamax) and its root `search()` were **left
untouched** so they remain the correctness baseline.

---

## 1. `src/policy/minimax.hpp`

Added two tunable parameters to `MMParams`:

```cpp
bool use_quiescence = true;   // run a capture-only search at the leaves
int  qdepth = 6;              // max plies the quiescence search may extend
```

parsed in `from_map()`:

```cpp
p.use_quiescence = param_bool(m, "UseQuiescence", true);
p.qdepth         = param_int (m, "QDepth", 6);
```

Declared the new static members on `MiniMax`:

- `alphabeta(...)` and root `search_ab(...)`
- `pvs(...)` and root `search_pvs(...)`
- `quiescence(...)`

---

## 2. `src/policy/minimax.cpp`

### 2.1 Move ordering (makes pruning effective)

Pruning only helps if good moves are tried first. Added helpers:

- `is_capture(s, m)` — destination square holds an enemy piece.
- `is_promotion(s, m)` — a pawn reaching the back rank.
- `order_key(s, m)` — **MVV-LVA**: prefer capturing a valuable victim with a
  cheap attacker; promotions get a queen-sized bonus; quiet moves score 0.
- `ordered_indices(s)` — returns legal-move indices sorted by descending key,
  without mutating `state->legal_actions`.

Also added a search sentinel `INF = P_MAX + 1` so the root opens with the
window `(-INF, +INF)`.

### 2.2 Quiescence search

```cpp
int MiniMax::quiescence(State*, alpha, beta, history, ply, qremaining, ctx, p)
```

At a leaf, the static evaluation can be misleading if a capture is hanging
(the *horizon effect*). Quiescence keeps searching **only captures and
promotions** until the position is quiet, so the eval is taken on a stable
position.

- Computes a **stand-pat** score (the value if the side to move stops
  capturing) used as a lower bound, with a fail-soft beta cutoff.
- Bounded by `qdepth` so it always terminates.
- Reuses MVV-LVA ordering and respects the `same_player_as_parent()` convention.

### 2.3 Alpha-Beta pruning

```cpp
int MiniMax::alphabeta(State*, depth, alpha, beta, history, ply, ctx, p)
```

Negamax with an `(alpha, beta)` window:

- `alpha` = the best score the side to move is already guaranteed.
- `beta`  = the best the opponent will allow.
- When `alpha >= beta`, the remaining sibling moves can never be chosen, so they
  are **pruned** (`break`).
- At `depth <= 0` it calls `quiescence()` when `UseQuiescence` is on, otherwise
  `evaluate()`.
- Terminal (`WIN`/`DRAW`), repetition, and history push/pop handling mirror the
  baseline negamax.

### 2.4 Principal Variation Search (PVS)

```cpp
int MiniMax::pvs(State*, depth, alpha, beta, history, ply, ctx, p)
```

An optimization of alpha-beta:

1. Search the first (best-ordered) move with the **full window** — this becomes
   the principal variation.
2. Probe every later move with a **null window** `(alpha, alpha+1)` — a fast
   yes/no test of "can this beat the PV?".
3. Only **re-search** with the full window if a probe unexpectedly beats `alpha`.

With good move ordering most probes fail low and are much cheaper than full
searches.

### 2.5 Shared root driver

`root_search(..., bool use_pvs)` iterates the ordered root moves, maintains the
`alpha` window, reports per-move progress via `on_root_update`, and returns the
best move. Thin wrappers `search_ab()` and `search_pvs()` select the mode.

### 2.6 New engine options

Added to `default_params()` / `param_defs()`:

| Option | Type | Default | Notes |
|--------|------|---------|-------|
| `UseQuiescence` | check | `true` | Toggle quiescence at the leaves. |
| `QDepth` | spin | `6` (0–16) | Max extra plies of capture search. |

---

## 3. `src/policy/registry.hpp`

Registered two new selectable algorithms:

```cpp
{ "alphabeta", ..., MiniMax::search_ab  },
{ "pvs",       ..., MiniMax::search_pvs },
```

and changed the default so the strongest search runs out of the box:

```cpp
inline std::string default_algo_name(){ return "pvs"; }
```

The UBGI layer builds the `Algorithm` combo from this table, so the new names
are advertised to the GUI/CLI automatically.

---

## 4. `cli/cli.py`

```python
ALGO_CHOICES = ["minimax", "alphabeta", "pvs", "random"]
```

so `--white-algo` / `--black-algo` can pick the new algorithms.

---

## Verification

| Check | Result |
|-------|--------|
| Build (`make minichess`, `make state`) | Clean, no errors. |
| Unit tests (`state_test`) | 12 / 12 passed. |
| **Correctness** (quiescence off, startpos) | `minimax`, `alphabeta`, `pvs` all return the same score (cp 35) and move at depth 5 and 7 — pruning is exact. |
| **Efficiency** (depth 5) | Nodes 56,371 (minimax) -> 5,822 (alpha-beta), ~10x fewer. |
| **Quiescence** (depth 5) | seldepth 5 -> 11; eval settles from cp 35 to cp 4 (horizon effect removed). |
| **Strength** (same engine/depth 5, 2 games swapping colors) | Quiescence ON beat quiescence OFF **2–0**, winning as both White and Black. |

### Reproduce

```bash
make minichess
# correctness / node counts (quiescence off so it matches plain minimax):
printf 'ubgi\nisready\nsetoption name Algorithm value alphabeta\nsetoption name UseQuiescence value false\nposition startpos\ngo depth 5\n' | ./build/minichess-ubgi

# strength: quiescence on vs off, both PVS, swap colors:
python -m cli.cli --white build/minichess-ubgi --black build/minichess-ubgi \
  --white-algo pvs --black-algo pvs \
  --white-param UseQuiescence=true --black-param UseQuiescence=false \
  --games 2 --depth 5 --quiet
```

---

## Known limitation / next step

In very quiet opening positions, PVS can search slightly **more** nodes than
plain alpha-beta because there is no transposition table to seed its first-move
ordering, so null-window re-searches cost more than they save. It is still exact
and pulls ahead in tactical positions. Adding a **transposition table** plus
**killer-move / history ordering** would make PVS consistently faster and raise
playing strength further.
