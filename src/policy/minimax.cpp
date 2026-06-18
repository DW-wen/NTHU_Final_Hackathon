#include <utility>
#include <algorithm>
#include <vector>
#include <cstdint>
#include <cstring>
#include "state.hpp"
#include "minimax.hpp"


/*============================================================
 * Search bounds & move-ordering helpers (shared by AB / PVS)
 *
 * INF is a sentinel wider than any real score (|score| <= P_MAX),
 * so an aspiration-free root opens with (-INF, +INF).
 *============================================================*/
static constexpr int INF = P_MAX + 1;

/* A move is a capture if the destination square holds an enemy piece. */
static inline bool is_capture(const State* s, const Move& m){
    int opp = 1 - s->player;
    return s->piece_at(opp, (int)m.second.first, (int)m.second.second) != 0;
}

/* A pawn reaching the back rank promotes (a large material swing). */
static inline bool is_promotion(const State* s, const Move& m){
    int mover = s->piece_at(s->player, (int)m.first.first, (int)m.first.second);
    if(mover != 1) return false; // not a pawn
    int to_r = (int)m.second.first;
    return (to_r == 0 || to_r == s->board_h() - 1);
}

/* MVV-LVA capture key: value a capture by victim worth minus attacker cost. */
static inline int mvv_lva(const State* s, const Move& m){
    int key = 0;
    int opp = 1 - s->player;
    int victim = s->piece_at(opp, (int)m.second.first, (int)m.second.second);
    if(victim){
        int attacker = s->piece_at(s->player, (int)m.first.first, (int)m.first.second);
        key += PIECE_VALUES[victim] * 16 - PIECE_VALUES[attacker];
    }
    if(is_promotion(s, m)){
        key += PIECE_VALUES[5]; // promotes to a queen
    }
    return key;
}


/*============================================================
 * Killer + history move-ordering tables
 *
 * These do NOT change the search result -- they only change the ORDER
 * moves are tried, so alpha-beta/PVS cutoffs happen earlier and we get
 * deeper in the same time.
 *   killer : per-ply, the two quiet moves that most recently caused a
 *            beta cutoff. Tried right after captures.
 *   history: a per-(side, from-square, to-square) score bumped on every
 *            quiet-move cutoff (by depth^2). Orders the remaining quiets.
 *============================================================*/
static const int MAX_PLY = 64;
static const int NSQ = BOARD_H * BOARD_W;          // squares on the board

static Move    g_killer[MAX_PLY][2];
static bool    g_killer_set[MAX_PLY][2];
static int32_t g_history[2][NSQ][NSQ];

static inline int sq_of(const Point& pt){
    return (int)pt.first * BOARD_W + (int)pt.second;
}

static void reset_search_tables(){
    std::memset(g_killer_set, 0, sizeof(g_killer_set));
    std::memset(g_history, 0, sizeof(g_history));
}

/* Record a beta-cutoff caused by a *quiet* move: remember it as a killer for
 * this ply and reward it in the history table. (Captures already order well
 * via MVV-LVA, so they are not stored here.) */
static inline void record_cutoff(const State* s, const Move& m, int ply, int depth){
    if(is_capture(s, m) || is_promotion(s, m)) return;
    if(ply >= 0 && ply < MAX_PLY){
        if(!(g_killer_set[ply][0] && g_killer[ply][0] == m)){
            g_killer[ply][1]     = g_killer[ply][0];
            g_killer_set[ply][1] = g_killer_set[ply][0];
            g_killer[ply][0]     = m;
            g_killer_set[ply][0] = true;
        }
    }
    int from = sq_of(m.first), to = sq_of(m.second);
    if(g_history[s->player][from][to] < (1 << 24)){
        g_history[s->player][from][to] += depth * depth;
    }
}


/*============================================================
 * Move ordering
 *
 * Tiers (highest first): TT/hash move, then captures & promotions by
 * MVV-LVA, then killer moves, then quiet moves by history score.
 * `ply` < 0 disables killer/history (used by quiescence).
 *============================================================*/
static std::vector<int> ordered_indices(const State* s, const Move* tt_move, int ply){
    int n = (int)s->legal_actions.size();
    std::vector<std::pair<int,int>> scored; // (key, index)
    scored.reserve(n);
    for(int i = 0; i < n; i++){
        const Move& m = s->legal_actions[i];
        int key;
        if(tt_move && m == *tt_move){
            key = 10000000;                       // hash move: search first
        }else if(is_capture(s, m) || is_promotion(s, m)){
            key = 1000000 + mvv_lva(s, m);        // loud moves: above all quiets
        }else{
            key = 0;                              // quiet move
            if(ply >= 0 && ply < MAX_PLY){
                if(g_killer_set[ply][0] && m == g_killer[ply][0]){
                    key = 20000;
                }else if(g_killer_set[ply][1] && m == g_killer[ply][1]){
                    key = 19000;
                }else{
                    int h = g_history[s->player][sq_of(m.first)][sq_of(m.second)];
                    if(h > 18000) h = 18000;
                    key = h;
                }
            }
        }
        scored.push_back({key, i});
    }
    std::sort(scored.begin(), scored.end(),
              [](const std::pair<int,int>& a, const std::pair<int,int>& b){
                  return a.first > b.first;
              });
    std::vector<int> order;
    order.reserve(n);
    for(auto& pr : scored) order.push_back(pr.second);
    return order;
}


/*============================================================
 * Transposition table
 *
 * A fixed-size, hash-indexed cache of positions already searched in
 * THIS process. Iterative deepening (depth 1, 2, 3, ...) reuses it so
 * each new depth can (a) try the previously-best move first (ordering)
 * and (b) reuse a stored score searched at least as deep as needed.
 *
 * flag: EXACT (true score), LOWER (a beta cutoff -> lower bound),
 *       UPPER (nothing beat alpha -> upper bound).
 * Mate scores are stored as distance-from-this-node (ply-adjusted) so an
 * entry stays correct at any depth in the tree.
 *============================================================*/
enum TTFlag : uint8_t { TT_NONE = 0, TT_EXACT, TT_LOWER, TT_UPPER };

struct TTEntry {
    uint64_t key   = 0;     // full Zobrist key, to detect index collisions
    int32_t  value = 0;
    int16_t  depth = -1;    // remaining depth this score was searched to
    uint8_t  flag  = TT_NONE;
    uint8_t  has_move = 0;
    uint8_t  fr = 0, fc = 0, tr = 0, tc = 0;  // packed best move
};

static const size_t TT_BITS = 21;              // 2^21 = ~2M entries (~48 MB)
static const size_t TT_SIZE = (size_t)1 << TT_BITS;
static const size_t TT_MASK = TT_SIZE - 1;
static std::vector<TTEntry> g_tt;

static const int MATE_BOUND = P_MAX - 1000;    // scores above this are mates

static inline void tt_ensure(){
    if(g_tt.empty()){
        g_tt.assign(TT_SIZE, TTEntry());
    }
}

static inline int tt_to_store(int v, int ply){
    if(v >=  MATE_BOUND) return v + ply;
    if(v <= -MATE_BOUND) return v - ply;
    return v;
}
static inline int tt_from_store(int v, int ply){
    if(v >=  MATE_BOUND) return v - ply;
    if(v <= -MATE_BOUND) return v + ply;
    return v;
}

static inline TTEntry* tt_probe(uint64_t key){
    if(g_tt.empty()) return nullptr;
    TTEntry& e = g_tt[key & TT_MASK];
    if(e.flag != TT_NONE && e.key == key) return &e;
    return nullptr;
}

static inline Move tt_unpack(const TTEntry& e){
    return Move(Point(e.fr, e.fc), Point(e.tr, e.tc));
}

static inline void tt_store(uint64_t key, int depth, int value,
                            uint8_t flag, const Move& mv, bool has_move){
    if(g_tt.empty()) return;
    TTEntry& e = g_tt[key & TT_MASK];
    /* Depth-preferred replacement: keep the more thoroughly searched entry. */
    if(e.flag != TT_NONE && e.key == key && e.depth > depth && !has_move){
        return;
    }
    e.key = key;
    e.value = value;
    e.depth = (int16_t)depth;
    e.flag = flag;
    if(has_move){
        e.has_move = 1;
        e.fr = (uint8_t)mv.first.first;  e.fc = (uint8_t)mv.first.second;
        e.tr = (uint8_t)mv.second.first; e.tc = (uint8_t)mv.second.second;
    }else{
        e.has_move = 0;
    }
}


/*============================================================
 * MiniMax -- eval_ctx
 *
 * Negamax without pruning. Caller manages memory.
 *============================================================*/
int MiniMax::eval_ctx(
    State *state,
    int depth,
    GameHistory& history,
    int ply,
    SearchContext& ctx,
    const MMParams& p
){
    ctx.nodes++;
    if(ply > ctx.seldepth){
        ctx.seldepth = ply;
    }
    if(ctx.stop){
        return 0;
    }

    /* === Lazy move generation (sets game_state) === */
    if(state->legal_actions.empty() && state->game_state == UNKNOWN){
        state->get_legal_actions();
    }

    /* === Terminal / leaf checks === */
    if (state->game_state == WIN) {
        return P_MAX - ply;
    }

    if(state->game_state == DRAW){
        return 0;
    }

    /* === Repetition check (game-specific) === */
    int rep_score;
    if(state->check_repetition(history, rep_score)){
        return rep_score;
    }
    history.push(state->hash());

    if(depth <= 0){
        int score = state->evaluate(
            p.use_kp_eval, p.use_eval_mobility, &history
        );
        history.pop(state->hash());
        return score;
    }

    /* === Negamax loop === */
    int best_score = M_MAX;

    for(auto& action : state->legal_actions){
        State *next = static_cast<State *>(state->next_state(action));

        bool same = next->same_player_as_parent();

        int raw = eval_ctx(next, depth-1, history, ply+1, ctx, p);

        int score = same ? raw : -raw;

        delete next;

        if(score > best_score) best_score = score;

    }

    history.pop(state->hash());
    return best_score;
}


/*============================================================
 * MiniMax -- search
 *
 * Iterate legal moves, call eval_ctx, return SearchResult.
 *============================================================*/
SearchResult MiniMax::search(
    State *state,
    int depth,
    GameHistory& history,
    SearchContext& ctx
){
    ctx.reset();
    MMParams p = MMParams::from_map(ctx.params);
    SearchResult result;
    result.depth = depth;

    if(!state->legal_actions.size()){
        state->get_legal_actions();
    }


    int best_score = M_MAX - 10;
    int move_index = 0;
    int total_moves = (int)state->legal_actions.size();

    for(auto& action : state->legal_actions){
            State* next = static_cast<State*>(state->next_state(action));
            bool same = next->same_player_as_parent();
            int raw = eval_ctx(next, depth-1, history, 1, ctx, p);
            int score = same ? raw : -raw;
            delete next;
            if(score > best_score){
                best_score = score;
                result.best_move = action;
                if(p.report_partial && ctx.on_root_update){
                   ctx.on_root_update({result.best_move, best_score, depth, move_index + 1, total_moves});
                }
            }
        move_index++;
    }

    result.score = best_score;
    result.nodes = ctx.nodes;
    return result;
}


/*============================================================
 * MiniMax -- quiescence
 *
 * At a leaf, plain evaluation can be wrong if a capture is hanging
 * ("horizon effect"). Quiescence keeps searching only "loud" moves
 * (captures / promotions) until the position is quiet.
 *
 * Special case -- "in check" in the king-capture model = the opponent
 * could capture our king if it were their turn. Then we may NOT stand
 * pat and must consider every evasion (quiet moves included), or a quiet
 * escape from a king threat is invisible and the leaf score is wrong.
 *============================================================*/
int MiniMax::quiescence(
    State *state,
    int alpha,
    int beta,
    GameHistory& history,
    int ply,
    int qremaining,
    SearchContext& ctx,
    const MMParams& p
){
    ctx.nodes++;
    if(ply > ctx.seldepth){
        ctx.seldepth = ply;
    }
    if(ctx.stop){
        return 0;
    }

    if(state->legal_actions.empty() && state->game_state == UNKNOWN){
        state->get_legal_actions();
    }

    /* A capture of the king is available -> winning terminal. */
    if(state->game_state == WIN){
        return P_MAX - ply;
    }
    if(state->game_state == DRAW){
        return 0;
    }

    /* Depth cap: take a static evaluation and stop extending. */
    if(qremaining <= 0){
        return state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
    }

    /* "In check": flip the side to move and see if they could capture our king. */
    bool in_check = false;
    {
        State* probe = static_cast<State*>(state->create_null_state());
        if(probe){
            in_check = (probe->game_state == WIN);
            delete probe;
        }
    }

    /* === In check: no stand-pat; search EVERY evasion. === */
    if(in_check){
        int best = M_MAX;
        std::vector<int> order = ordered_indices(state, nullptr, -1);
        for(int idx : order){
            const Move& action = state->legal_actions[idx];
            State* next = static_cast<State*>(state->next_state(action));
            bool same = next->same_player_as_parent();

            int score;
            if(same){
                score = quiescence(next, alpha, beta, history, ply+1, qremaining-1, ctx, p);
            }else{
                score = -quiescence(next, -beta, -alpha, history, ply+1, qremaining-1, ctx, p);
            }
            delete next;

            if(score > best){
                best = score;
            }
            if(best > alpha){
                alpha = best;
            }
            if(alpha >= beta){
                break;
            }
        }
        return best;
    }

    /* === Not in check: stand-pat + only loud moves. === */
    int stand_pat = state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
    if(stand_pat >= beta){
        return stand_pat;            // fail-soft beta cutoff
    }
    if(stand_pat > alpha){
        alpha = stand_pat;
    }

    int best = stand_pat;
    std::vector<int> order = ordered_indices(state, nullptr, -1);
    for(int idx : order){
        const Move& action = state->legal_actions[idx];
        if(!is_capture(state, action) && !is_promotion(state, action)){
            continue;                // quiet move: skip in quiescence
        }

        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(same){
            score = quiescence(next, alpha, beta, history, ply+1, qremaining-1, ctx, p);
        }else{
            score = -quiescence(next, -beta, -alpha, history, ply+1, qremaining-1, ctx, p);
        }
        delete next;

        if(score > best){
            best = score;
        }
        if(best > alpha){
            alpha = best;
        }
        if(alpha >= beta){
            break;                   // pruned
        }
    }
    return best;
}


/*============================================================
 * MiniMax -- alphabeta
 *
 * Negamax + alpha-beta + transposition table + killer/history ordering.
 *============================================================*/
int MiniMax::alphabeta(
    State *state,
    int depth,
    int alpha,
    int beta,
    GameHistory& history,
    int ply,
    SearchContext& ctx,
    const MMParams& p
){
    ctx.nodes++;
    if(ply > ctx.seldepth){
        ctx.seldepth = ply;
    }
    if(ctx.stop){
        return 0;
    }

    if(state->legal_actions.empty() && state->game_state == UNKNOWN){
        state->get_legal_actions();
    }

    if(state->game_state == WIN){
        return P_MAX - ply;
    }
    if(state->game_state == DRAW){
        return 0;
    }

    int rep_score;
    if(state->check_repetition(history, rep_score)){
        return rep_score;
    }

    int alpha_orig = alpha;
    uint64_t key = state->hash();

    /* === TT probe === */
    Move tt_move;
    bool have_tt_move = false;
    if(p.use_tt){
        TTEntry* e = tt_probe(key);
        if(e){
            if(e->has_move){ tt_move = tt_unpack(*e); have_tt_move = true; }
            if(e->depth >= depth){
                int v = tt_from_store(e->value, ply);
                if(e->flag == TT_EXACT){
                    return v;
                }else if(e->flag == TT_LOWER){
                    if(v > alpha) alpha = v;
                }else if(e->flag == TT_UPPER){
                    if(v < beta) beta = v;
                }
                if(alpha >= beta){
                    return v;
                }
            }
        }
    }

    history.push(key);

    if(depth <= 0){
        int score = p.use_quiescence
            ? quiescence(state, alpha, beta, history, ply, p.qdepth, ctx, p)
            : state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
        history.pop(key);
        return score;
    }

    int best = M_MAX;
    Move best_move;
    bool best_valid = false;
    std::vector<int> order = ordered_indices(state, have_tt_move ? &tt_move : nullptr, ply);
    for(int idx : order){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(same){
            score = alphabeta(next, depth-1, alpha, beta, history, ply+1, ctx, p);
        }else{
            score = -alphabeta(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
        }
        delete next;

        if(score > best){
            best = score;
            best_move = action;
            best_valid = true;
        }
        if(best > alpha){
            alpha = best;
        }
        if(alpha >= beta){
            record_cutoff(state, action, ply, depth);   // killer / history
            break;
        }
    }

    history.pop(key);

    if(p.use_tt && !ctx.stop){
        uint8_t flag = (best <= alpha_orig) ? TT_UPPER
                     : (best >= beta)       ? TT_LOWER
                                            : TT_EXACT;
        tt_store(key, depth, tt_to_store(best, ply), flag, best_move, best_valid);
    }
    return best;
}


/*============================================================
 * MiniMax -- pvs (Principal Variation Search)
 *
 * alpha-beta + TT + killer/history, plus null-window scouting of every
 * move after the first. The TT/killer move is searched first so the PV
 * is usually right on the first try.
 *============================================================*/
int MiniMax::pvs(
    State *state,
    int depth,
    int alpha,
    int beta,
    GameHistory& history,
    int ply,
    SearchContext& ctx,
    const MMParams& p
){
    ctx.nodes++;
    if(ply > ctx.seldepth){
        ctx.seldepth = ply;
    }
    if(ctx.stop){
        return 0;
    }

    if(state->legal_actions.empty() && state->game_state == UNKNOWN){
        state->get_legal_actions();
    }

    if(state->game_state == WIN){
        return P_MAX - ply;
    }
    if(state->game_state == DRAW){
        return 0;
    }

    int rep_score;
    if(state->check_repetition(history, rep_score)){
        return rep_score;
    }

    int alpha_orig = alpha;
    uint64_t key = state->hash();

    /* === TT probe === */
    Move tt_move;
    bool have_tt_move = false;
    if(p.use_tt){
        TTEntry* e = tt_probe(key);
        if(e){
            if(e->has_move){ tt_move = tt_unpack(*e); have_tt_move = true; }
            if(e->depth >= depth){
                int v = tt_from_store(e->value, ply);
                if(e->flag == TT_EXACT){
                    return v;
                }else if(e->flag == TT_LOWER){
                    if(v > alpha) alpha = v;
                }else if(e->flag == TT_UPPER){
                    if(v < beta) beta = v;
                }
                if(alpha >= beta){
                    return v;
                }
            }
        }
    }

    history.push(key);

    if(depth <= 0){
        int score = p.use_quiescence
            ? quiescence(state, alpha, beta, history, ply, p.qdepth, ctx, p)
            : state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
        history.pop(key);
        return score;
    }

    int best = M_MAX;
    Move best_move;
    bool best_valid = false;
    bool first = true;
    int move_count = 0;
    std::vector<int> order = ordered_indices(state, have_tt_move ? &tt_move : nullptr, ply);
    for(int idx : order){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(first){
            if(same){
                score = pvs(next, depth-1, alpha, beta, history, ply+1, ctx, p);
            }else{
                score = -pvs(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
            }
        }else{
            /* Late Move Reductions: quiet, late, non-killer moves at sufficient
             * depth are scouted SHALLOWER first; if one unexpectedly beats alpha
             * it is re-searched at full depth. Good move ordering (TT/killers/
             * history first) is what makes this safe. */
            int R = 0;
            if(p.use_lmr && !same && depth >= 3 && move_count >= 3){
                bool quiet = !is_capture(state, action) && !is_promotion(state, action);
                bool killer = (ply >= 0 && ply < MAX_PLY) &&
                    ((g_killer_set[ply][0] && action == g_killer[ply][0]) ||
                     (g_killer_set[ply][1] && action == g_killer[ply][1]));
                if(quiet && !killer){
                    R = (move_count >= 6) ? 2 : 1;
                    if(R > depth - 2) R = depth - 2;
                    if(R < 0) R = 0;
                }
            }

            if(same){
                score = pvs(next, depth-1, alpha, alpha+1, history, ply+1, ctx, p);
                if(score > alpha && score < beta){
                    score = pvs(next, depth-1, alpha, beta, history, ply+1, ctx, p);
                }
            }else{
                score = -pvs(next, depth-1-R, -alpha-1, -alpha, history, ply+1, ctx, p);
                if(R > 0 && score > alpha){
                    score = -pvs(next, depth-1, -alpha-1, -alpha, history, ply+1, ctx, p);
                }
                if(score > alpha && score < beta){
                    score = -pvs(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
                }
            }
        }
        delete next;

        if(score > best){
            best = score;
            best_move = action;
            best_valid = true;
        }
        if(best > alpha){
            alpha = best;
        }
        if(alpha >= beta){
            record_cutoff(state, action, ply, depth);   // killer / history
            break;
        }
        first = false;
        move_count++;
    }

    history.pop(key);

    if(p.use_tt && !ctx.stop){
        uint8_t flag = (best <= alpha_orig) ? TT_UPPER
                     : (best >= beta)       ? TT_LOWER
                                            : TT_EXACT;
        tt_store(key, depth, tt_to_store(best, ply), flag, best_move, best_valid);
    }
    return best;
}


/*============================================================
 * Shared root driver for alpha-beta / PVS
 *============================================================*/
static SearchResult root_search(
    State *state,
    int depth,
    GameHistory& history,
    SearchContext& ctx,
    bool use_pvs
){
    ctx.reset();
    MMParams p = MMParams::from_map(ctx.params);
    SearchResult result;
    result.depth = depth;

    if(!state->legal_actions.size()){
        state->get_legal_actions();
    }

    /* Fresh killer/history at the start of each new search (depth-1 iteration
     * of iterative deepening); they then accumulate across deeper iterations. */
    if(depth <= 1){
        reset_search_tables();
    }

    Move tt_move;
    bool have_tt_move = false;
    if(p.use_tt){
        tt_ensure();
        TTEntry* e = tt_probe(state->hash());
        if(e && e->has_move){ tt_move = tt_unpack(*e); have_tt_move = true; }
    }

    int alpha = -INF;
    int beta  =  INF;
    int best_score = M_MAX;
    int move_index = 0;
    int total_moves = (int)state->legal_actions.size();

    std::vector<int> order = ordered_indices(state, have_tt_move ? &tt_move : nullptr, 0);
    bool first = true;
    for(int idx : order){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(use_pvs && !first){
            if(same){
                score = MiniMax::pvs(next, depth-1, alpha, alpha+1, history, 1, ctx, p);
                if(score > alpha){
                    score = MiniMax::pvs(next, depth-1, alpha, beta, history, 1, ctx, p);
                }
            }else{
                score = -MiniMax::pvs(next, depth-1, -alpha-1, -alpha, history, 1, ctx, p);
                if(score > alpha){
                    score = -MiniMax::pvs(next, depth-1, -beta, -alpha, history, 1, ctx, p);
                }
            }
        }else if(use_pvs){
            if(same){
                score = MiniMax::pvs(next, depth-1, alpha, beta, history, 1, ctx, p);
            }else{
                score = -MiniMax::pvs(next, depth-1, -beta, -alpha, history, 1, ctx, p);
            }
        }else{
            if(same){
                score = MiniMax::alphabeta(next, depth-1, alpha, beta, history, 1, ctx, p);
            }else{
                score = -MiniMax::alphabeta(next, depth-1, -beta, -alpha, history, 1, ctx, p);
            }
        }
        delete next;

        if(score > best_score){
            best_score = score;
            result.best_move = action;
            if(score > alpha){
                alpha = score;
            }
            if(p.report_partial && ctx.on_root_update){
                ctx.on_root_update({result.best_move, best_score, depth,
                                    move_index + 1, total_moves});
            }
        }
        first = false;
        move_index++;
    }

    if(p.use_tt && !ctx.stop && best_score > M_MAX){
        tt_store(state->hash(), depth, tt_to_store(best_score, 0),
                 TT_EXACT, result.best_move, true);
    }

    result.score = best_score;
    result.nodes = ctx.nodes;
    result.seldepth = ctx.seldepth;
    return result;
}

SearchResult MiniMax::search_ab(
    State *state, int depth, GameHistory& history, SearchContext& ctx
){
    return root_search(state, depth, history, ctx, /*use_pvs=*/false);
}

SearchResult MiniMax::search_pvs(
    State *state, int depth, GameHistory& history, SearchContext& ctx
){
    return root_search(state, depth, history, ctx, /*use_pvs=*/true);
}


/*============================================================
 * MiniMax -- default_params / param_defs
 *============================================================*/
ParamMap MiniMax::default_params(){
    return {
        {"UseKPEval", "true"},
        {"UseEvalMobility", "true"},
        {"ReportPartial", "true"},
        {"UseQuiescence", "true"},
        {"QDepth", "10"},
        {"UseTT", "true"},
        {"UseLMR", "true"},
    };
}

std::vector<ParamDef> MiniMax::param_defs(){
    return {
        {"UseKPEval", ParamDef::CHECK, "true"},
        {"UseEvalMobility", ParamDef::CHECK, "true"},
        {"ReportPartial", ParamDef::CHECK, "true"},
        {"UseQuiescence", ParamDef::CHECK, "true"},
        {"QDepth", ParamDef::SPIN, "10", 0, 16},
        {"UseTT", ParamDef::CHECK, "true"},
        {"UseLMR", ParamDef::CHECK, "true"},
    };
}
