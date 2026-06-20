#include <utility>
#include <algorithm>
#include <vector>
#include <cstdint>
#include <cstring>
#include "state.hpp"
#include "minimax.hpp"

/*==============================================================================
 * MiniMax / AlphaBeta / PVS search
 *
 * Three search algorithms share one set of building blocks:
 *   - move ordering (MVV-LVA captures, then killers, then history)
 *   - a transposition table (TT)
 *   - quiescence search at the leaves
 *   - small node helpers (entry checks, TT probe/store, leaf eval)
 *
 * eval_ctx  : plain negamax, no pruning           (the correctness baseline)
 * alphabeta : negamax + alpha-beta + TT + ordering
 * pvs       : alphabeta + null-window scouting + LMR (+ optional null-move)
 *============================================================================*/

static constexpr int INF = P_MAX + 1;   // wider than any real score


/*==============================================================================
 * 1. Move classification + ordering keys
 *============================================================================*/

/* A move is a capture if the destination square holds an enemy piece. */
static inline bool is_capture(const State* s, const Move& m){
    return s->piece_at(1 - s->player, (int)m.second.first, (int)m.second.second) != 0;
}

/* A pawn reaching the back rank promotes (a large material swing). */
static inline bool is_promotion(const State* s, const Move& m){
    if(s->piece_at(s->player, (int)m.first.first, (int)m.first.second) != 1) return false;
    int to_r = (int)m.second.first;
    return (to_r == 0 || to_r == s->board_h() - 1);
}

/* MVV-LVA: value a capture by (victim worth) minus (attacker cost). */
static inline int mvv_lva(const State* s, const Move& m){
    int key = 0;
    int victim = s->piece_at(1 - s->player, (int)m.second.first, (int)m.second.second);
    if(victim){
        int attacker = s->piece_at(s->player, (int)m.first.first, (int)m.first.second);
        key += PIECE_VALUES[victim] * 16 - PIECE_VALUES[attacker];
    }
    if(is_promotion(s, m)) key += PIECE_VALUES[5];   // promotes to a queen
    return key;
}


/*==============================================================================
 * 2. Killer + history tables (move ordering only -- never change the result)
 *
 *   killer  : per-ply, the two quiet moves that last caused a beta cutoff.
 *   history : per-(side, from, to) score, bumped by depth^2 on a quiet cutoff.
 *============================================================================*/

static const int MAX_PLY = 64;
static const int NSQ     = BOARD_H * BOARD_W;

static Move    g_killer[MAX_PLY][2];
static bool    g_killer_set[MAX_PLY][2];
static int32_t g_history[2][NSQ][NSQ];

static inline int sq_of(const Point& pt){ return (int)pt.first * BOARD_W + (int)pt.second; }

static void reset_search_tables(){
    std::memset(g_killer_set, 0, sizeof(g_killer_set));
    std::memset(g_history,    0, sizeof(g_history));
}

static inline bool is_killer(const Move& m, int ply){
    return ply >= 0 && ply < MAX_PLY &&
           ((g_killer_set[ply][0] && g_killer[ply][0] == m) ||
            (g_killer_set[ply][1] && g_killer[ply][1] == m));
}

/* Reward a quiet move that caused a beta cutoff (captures already order well). */
static inline void record_cutoff(const State* s, const Move& m, int ply, int depth){
    if(is_capture(s, m) || is_promotion(s, m)) return;
    if(ply >= 0 && ply < MAX_PLY && !(g_killer_set[ply][0] && g_killer[ply][0] == m)){
        g_killer[ply][1]     = g_killer[ply][0];
        g_killer_set[ply][1] = g_killer_set[ply][0];
        g_killer[ply][0]     = m;
        g_killer_set[ply][0] = true;
    }
    int from = sq_of(m.first), to = sq_of(m.second);
    if(g_history[s->player][from][to] < (1 << 24))
        g_history[s->player][from][to] += depth * depth;
}

/* Order legal-move indices: TT move, then captures/promotions (MVV-LVA), then
 * killers, then quiet moves by history. ply < 0 disables killer/history. */
static std::vector<int> ordered_indices(const State* s, const Move* tt_move, int ply){
    int n = (int)s->legal_actions.size();
    std::vector<std::pair<int,int>> scored;
    scored.reserve(n);
    for(int i = 0; i < n; i++){
        const Move& m = s->legal_actions[i];
        int key;
        if(tt_move && m == *tt_move){
            key = 10000000;                                  // hash move first
        }else if(is_capture(s, m) || is_promotion(s, m)){
            key = 1000000 + mvv_lva(s, m);                   // loud moves
        }else if(ply >= 0 && ply < MAX_PLY && g_killer_set[ply][0] && m == g_killer[ply][0]){
            key = 20000;                                     // killer 1
        }else if(ply >= 0 && ply < MAX_PLY && g_killer_set[ply][1] && m == g_killer[ply][1]){
            key = 19000;                                     // killer 2
        }else if(ply >= 0 && ply < MAX_PLY){
            int h = g_history[s->player][sq_of(m.first)][sq_of(m.second)];
            key = (h > 18000) ? 18000 : h;                   // history quiet
        }else{
            key = 0;
        }
        scored.push_back({key, i});
    }
    std::sort(scored.begin(), scored.end(),
              [](const std::pair<int,int>& a, const std::pair<int,int>& b){ return a.first > b.first; });
    std::vector<int> order;
    order.reserve(n);
    for(auto& pr : scored) order.push_back(pr.second);
    return order;
}


/*==============================================================================
 * 3. Transposition table
 *
 * Hash-indexed cache of searched positions (persists across the iterative
 * deepening of one move). Gives move ordering (the stored best move) and score
 * reuse. flag = EXACT / LOWER (beta cutoff) / UPPER (no move beat alpha).
 * Mate scores are stored relative to this node (ply-adjusted).
 *============================================================================*/

enum TTFlag : uint8_t { TT_NONE = 0, TT_EXACT, TT_LOWER, TT_UPPER };

struct TTEntry {
    uint64_t key   = 0;
    int32_t  value = 0;
    int16_t  depth = -1;
    uint8_t  flag  = TT_NONE;
    uint8_t  has_move = 0;
    uint8_t  fr = 0, fc = 0, tr = 0, tc = 0;   // packed best move
};

static const size_t TT_BITS = 21;                  // ~2M entries (~48 MB)
static const size_t TT_SIZE = (size_t)1 << TT_BITS;
static const size_t TT_MASK = TT_SIZE - 1;
static std::vector<TTEntry> g_tt;

static const int MATE_BOUND = P_MAX - 1000;        // scores above this are mates

static inline void tt_ensure(){ if(g_tt.empty()) g_tt.assign(TT_SIZE, TTEntry()); }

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
    return (e.flag != TT_NONE && e.key == key) ? &e : nullptr;
}

static inline Move tt_unpack(const TTEntry& e){
    return Move(Point(e.fr, e.fc), Point(e.tr, e.tc));
}

static inline void tt_store(uint64_t key, int depth, int value,
                            uint8_t flag, const Move& mv, bool has_move){
    if(g_tt.empty()) return;
    TTEntry& e = g_tt[key & TT_MASK];
    if(e.flag != TT_NONE && e.key == key && e.depth > depth && !has_move) return;  // depth-preferred
    e.key = key; e.value = value; e.depth = (int16_t)depth; e.flag = flag;
    if(has_move){
        e.has_move = 1;
        e.fr = (uint8_t)mv.first.first;  e.fc = (uint8_t)mv.first.second;
        e.tr = (uint8_t)mv.second.first; e.tc = (uint8_t)mv.second.second;
    }else{
        e.has_move = 0;
    }
}


/*==============================================================================
 * 4. Shared node helpers (this is what keeps alphabeta / pvs short)
 *============================================================================*/

/* Node entry for AB/PVS: bookkeeping + lazy move-gen + terminal/repetition.
 * Returns true (and sets `out`) when the node resolves without searching. */
static inline bool node_enter(State* state, int ply, GameHistory& history,
                              SearchContext& ctx, int& out){
    ctx.nodes++;
    if(ply > ctx.seldepth) ctx.seldepth = ply;
    if(ctx.stop){ out = 0; return true; }
    if(state->legal_actions.empty() && state->game_state == UNKNOWN)
        state->get_legal_actions();
    if(state->game_state == WIN){ out = P_MAX - ply; return true; }   // king capture available
    if(state->game_state == DRAW){ out = 0; return true; }
    int rep;
    if(state->check_repetition(history, rep)){ out = rep; return true; }
    return false;
}

/* Leaf value: quiescence when enabled, else a static evaluation. */
static inline int leaf_value(State* state, int alpha, int beta, GameHistory& history,
                             int ply, SearchContext& ctx, const MMParams& p){
    return p.use_quiescence
        ? MiniMax::quiescence(state, alpha, beta, history, ply, p.qdepth, ctx, p)
        : state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
}

/* TT probe shared by AB/PVS. Always yields a move hint for ordering; returns
 * true (with `cut`) when the stored entry is deep enough to settle the node.
 * May tighten alpha/beta. */
static inline bool tt_lookup(uint64_t key, int depth, int ply, int& alpha, int& beta,
                             Move& tt_move, bool& have_move, int& cut, const MMParams& p){
    have_move = false;
    if(!p.use_tt) return false;
    TTEntry* e = tt_probe(key);
    if(!e) return false;
    if(e->has_move){ tt_move = tt_unpack(*e); have_move = true; }
    if(e->depth >= depth){
        int v = tt_from_store(e->value, ply);
        if(e->flag == TT_EXACT){ cut = v; return true; }
        if(e->flag == TT_LOWER){ if(v > alpha) alpha = v; }
        else if(e->flag == TT_UPPER){ if(v < beta) beta = v; }
        if(alpha >= beta){ cut = v; return true; }
    }
    return false;
}

/* TT store shared by AB/PVS: classify best vs the original window and save. */
static inline void tt_save(uint64_t key, int depth, int ply, int best, int alpha_orig,
                           int beta, const Move& best_move, bool best_valid,
                           SearchContext& ctx, const MMParams& p){
    if(!p.use_tt || ctx.stop) return;
    uint8_t flag = (best <= alpha_orig) ? TT_UPPER
                 : (best >= beta)       ? TT_LOWER
                                        : TT_EXACT;
    tt_store(key, depth, tt_to_store(best, ply), flag, best_move, best_valid);
}


/* Is the side-to-move's king attacked? (Cheap replacement for generating all
 * opponent moves just to detect "check" in the king-capture model.) We scan
 * outward from our king for an enemy piece that attacks the square. This must
 * match the move generator's WIN detection exactly. */
static bool king_attacked(const State* s){
    int me = s->player, opp = 1 - me;
    int kr = -1, kc = -1;
    for(int r = 0; r < BOARD_H && kr < 0; r++)
        for(int c = 0; c < BOARD_W; c++)
            if(s->piece_at(me, r, c) == 6){ kr = r; kc = c; break; }
    if(kr < 0) return false;   // no king on board

    auto opp_at = [&](int r, int c) -> int {
        if(r < 0 || r >= BOARD_H || c < 0 || c >= BOARD_W) return -1;
        return s->piece_at(opp, r, c);
    };

    /* Pawn: opp pawns capture toward their promotion direction. */
    if(opp == 0){ if(opp_at(kr+1, kc-1) == 1 || opp_at(kr+1, kc+1) == 1) return true; }
    else        { if(opp_at(kr-1, kc-1) == 1 || opp_at(kr-1, kc+1) == 1) return true; }

    /* Knight */
    static const int kn[8][2] = {{1,2},{1,-2},{-1,2},{-1,-2},{2,1},{2,-1},{-2,1},{-2,-1}};
    for(auto& d : kn) if(opp_at(kr+d[0], kc+d[1]) == 3) return true;

    /* Enemy king adjacency */
    for(int dr = -1; dr <= 1; dr++)
        for(int dc = -1; dc <= 1; dc++)
            if((dr || dc) && opp_at(kr+dr, kc+dc) == 6) return true;

    /* Sliders: rook/queen orthogonally, bishop/queen diagonally. */
    static const int orth[4][2] = {{0,1},{0,-1},{1,0},{-1,0}};
    for(auto& d : orth){
        int r = kr+d[0], c = kc+d[1];
        while(r >= 0 && r < BOARD_H && c >= 0 && c < BOARD_W){
            int op = s->piece_at(opp, r, c), mp = s->piece_at(me, r, c);
            if(op){ if(op == 2 || op == 5) return true; break; }
            if(mp) break;
            r += d[0]; c += d[1];
        }
    }
    static const int diag[4][2] = {{1,1},{1,-1},{-1,1},{-1,-1}};
    for(auto& d : diag){
        int r = kr+d[0], c = kc+d[1];
        while(r >= 0 && r < BOARD_H && c >= 0 && c < BOARD_W){
            int op = s->piece_at(opp, r, c), mp = s->piece_at(me, r, c);
            if(op){ if(op == 4 || op == 5) return true; break; }
            if(mp) break;
            r += d[0]; c += d[1];
        }
    }
    return false;
}


/*==============================================================================
 * 5. Quiescence search (captures / promotions, plus check evasions)
 *
 * Avoids the "horizon effect": never evaluate a position in the middle of a
 * trade or a king attack. When in check (the opponent could capture our king),
 * we must answer -- search ALL evasions, no stand-pat.
 *============================================================================*/
int MiniMax::quiescence(State *state, int alpha, int beta, GameHistory& history,
                        int ply, int qremaining, SearchContext& ctx, const MMParams& p){
    ctx.nodes++;
    if(ply > ctx.seldepth) ctx.seldepth = ply;
    if(ctx.stop) return 0;

    if(state->legal_actions.empty() && state->game_state == UNKNOWN)
        state->get_legal_actions();
    if(state->game_state == WIN)  return P_MAX - ply;
    if(state->game_state == DRAW) return 0;

    if(qremaining <= 0)                                    // depth cap: static eval
        return state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);

    /* "In check" = an opponent piece attacks our king square (cheap test). */
    bool in_check = king_attacked(state);

    int best;
    if(in_check){
        best = M_MAX;                                      // must respond: every evasion
    }else{
        best = state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);  // stand-pat
        if(best >= beta) return best;
        if(best > alpha) alpha = best;
    }

    for(int idx : ordered_indices(state, nullptr, -1)){
        const Move& action = state->legal_actions[idx];
        if(!in_check && !is_capture(state, action) && !is_promotion(state, action))
            continue;                                      // quiet move: skip unless in check

        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();
        int score = same ?  quiescence(next, alpha, beta,  history, ply+1, qremaining-1, ctx, p)
                         : -quiescence(next, -beta, -alpha, history, ply+1, qremaining-1, ctx, p);
        delete next;

        if(score > best) best = score;
        if(best > alpha) alpha = best;
        if(alpha >= beta) break;
    }
    return best;
}


/*==============================================================================
 * 6. eval_ctx -- plain negamax, no pruning (correctness baseline)
 *============================================================================*/
int MiniMax::eval_ctx(State *state, int depth, GameHistory& history, int ply,
                      SearchContext& ctx, const MMParams& p){
    int term;
    if(node_enter(state, ply, history, ctx, term)) return term;

    history.push(state->hash());
    if(depth <= 0){
        int v = state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
        history.pop(state->hash());
        return v;
    }

    int best = M_MAX;
    for(auto& action : state->legal_actions){
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();
        int raw = eval_ctx(next, depth-1, history, ply+1, ctx, p);
        int score = same ? raw : -raw;
        delete next;
        if(score > best) best = score;
    }
    history.pop(state->hash());
    return best;
}

SearchResult MiniMax::search(State *state, int depth, GameHistory& history, SearchContext& ctx){
    ctx.reset();
    MMParams p = MMParams::from_map(ctx.params);
    SearchResult result;
    result.depth = depth;
    if(!state->legal_actions.size()) state->get_legal_actions();

    int best_score = M_MAX - 10, move_index = 0;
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
            if(p.report_partial && ctx.on_root_update)
                ctx.on_root_update({result.best_move, best_score, depth, move_index + 1, total_moves});
        }
        move_index++;
    }
    result.score = best_score;
    result.nodes = ctx.nodes;
    return result;
}


/*==============================================================================
 * 7. alphabeta -- negamax + alpha-beta + TT + ordering
 *============================================================================*/
int MiniMax::alphabeta(State *state, int depth, int alpha, int beta,
                       GameHistory& history, int ply, SearchContext& ctx, const MMParams& p){
    int term;
    if(node_enter(state, ply, history, ctx, term)) return term;

    int alpha_orig = alpha;
    uint64_t key = state->hash();
    Move tt_move; bool have_move; int cut;
    if(tt_lookup(key, depth, ply, alpha, beta, tt_move, have_move, cut, p)) return cut;

    history.push(key);
    if(depth <= 0){
        int v = leaf_value(state, alpha, beta, history, ply, ctx, p);
        history.pop(key);
        return v;
    }

    int best = M_MAX; Move best_move; bool best_valid = false;
    for(int idx : ordered_indices(state, have_move ? &tt_move : nullptr, ply)){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();
        int score = same ?  alphabeta(next, depth-1, alpha, beta,  history, ply+1, ctx, p)
                         : -alphabeta(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
        delete next;
        if(score > best){ best = score; best_move = action; best_valid = true; }
        if(best > alpha) alpha = best;
        if(alpha >= beta){ record_cutoff(state, action, ply, depth); break; }   // beta cutoff
    }

    history.pop(key);
    tt_save(key, depth, ply, best, alpha_orig, beta, best_move, best_valid, ctx, p);
    return best;
}


/*==============================================================================
 * 8. pvs -- Principal Variation Search (+ null-move + LMR)
 *
 * Search the first (best-ordered) move with the full window; scout the rest
 * with a null window and re-search only if one beats alpha. Late quiet moves
 * are reduced (LMR); optionally a null-move probe prunes "too good" nodes.
 *============================================================================*/
int MiniMax::pvs(State *state, int depth, int alpha, int beta,
                 GameHistory& history, int ply, SearchContext& ctx, const MMParams& p){
    int term;
    if(node_enter(state, ply, history, ctx, term)) return term;

    int alpha_orig = alpha;
    uint64_t key = state->hash();
    Move tt_move; bool have_move; int cut;
    if(tt_lookup(key, depth, ply, alpha, beta, tt_move, have_move, cut, p)) return cut;

    history.push(key);
    if(depth <= 0){
        int v = leaf_value(state, alpha, beta, history, ply, ctx, p);
        history.pop(key);
        return v;
    }

    /* Null-move pruning: give the opponent a free move; if we still exceed beta,
     * prune. Skipped in check or with no heavy piece (zugzwang). */
    if(p.use_nmp && depth >= 3 && beta < MATE_BOUND){
        State* nullst = static_cast<State*>(state->create_null_state());
        if(nullst){
            bool in_check = (nullst->game_state == WIN);
            bool has_big = false;
            for(int r = 0; r < BOARD_H; r++)
                for(int c = 0; c < BOARD_W; c++){
                    int pc = state->piece_at(state->player, r, c);
                    if(pc >= 2 && pc <= 5) has_big = true;
                }
            if(!in_check && has_big){
                int R = (depth >= 6) ? 3 : 2;
                int nd = depth - 1 - R; if(nd < 0) nd = 0;
                int null_score = -pvs(nullst, nd, -beta, -beta + 1, history, ply+1, ctx, p);
                delete nullst;
                if(!ctx.stop && null_score >= beta){
                    history.pop(key);
                    if(p.use_tt) tt_store(key, depth, tt_to_store(null_score, ply), TT_LOWER, Move(), false);
                    return null_score;
                }
            }else{
                delete nullst;
            }
        }
    }

    int best = M_MAX; Move best_move; bool best_valid = false;
    bool first = true; int move_count = 0;
    for(int idx : ordered_indices(state, have_move ? &tt_move : nullptr, ply)){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(first){
            score = same ?  pvs(next, depth-1, alpha, beta,  history, ply+1, ctx, p)
                         : -pvs(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
        }else{
            /* Late Move Reductions: scout late quiet non-killers shallower. */
            int R = 0;
            if(p.use_lmr && !same && depth >= 3 && move_count >= 3 &&
               !is_capture(state, action) && !is_promotion(state, action) && !is_killer(action, ply)){
                R = (move_count >= 6) ? 2 : 1;
                if(R > depth - 2) R = depth - 2;
                if(R < 0) R = 0;
            }
            if(same){
                score = pvs(next, depth-1, alpha, alpha+1, history, ply+1, ctx, p);
                if(score > alpha && score < beta)
                    score = pvs(next, depth-1, alpha, beta, history, ply+1, ctx, p);
            }else{
                score = -pvs(next, depth-1-R, -alpha-1, -alpha, history, ply+1, ctx, p);
                if(R > 0 && score > alpha)
                    score = -pvs(next, depth-1, -alpha-1, -alpha, history, ply+1, ctx, p);
                if(score > alpha && score < beta)
                    score = -pvs(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
            }
        }
        delete next;

        if(score > best){ best = score; best_move = action; best_valid = true; }
        if(best > alpha) alpha = best;
        if(alpha >= beta){ record_cutoff(state, action, ply, depth); break; }
        first = false; move_count++;
    }

    history.pop(key);
    tt_save(key, depth, ply, best, alpha_orig, beta, best_move, best_valid, ctx, p);
    return best;
}


/*==============================================================================
 * 9. Root driver for alphabeta / pvs
 *============================================================================*/
static SearchResult root_search(State *state, int depth, GameHistory& history,
                                SearchContext& ctx, bool use_pvs){
    ctx.reset();
    MMParams p = MMParams::from_map(ctx.params);
    /* Per-color quiescence tuning (tuned vs the boss): White = 12, Black = 10.
     * White has the tempo and benefits from deeper tactical quiescence; Black
     * defends best at 10. (Comment out these two lines to use the QDepth option.) */
    p.qdepth = (state->player == 0) ? 12 : 10;       // 0 = White, 1 = Black
    SearchResult result;
    result.depth = depth;
    if(!state->legal_actions.size()) state->get_legal_actions();

    if(depth <= 1) reset_search_tables();   // fresh killers/history per new search

    Move tt_move; bool have_move = false;
    if(p.use_tt){
        tt_ensure();
        if(TTEntry* e = tt_probe(state->hash()))
            if(e->has_move){ tt_move = tt_unpack(*e); have_move = true; }
    }

    int alpha = -INF, beta = INF, best_score = M_MAX;
    int move_index = 0, total_moves = (int)state->legal_actions.size();
    bool first = true;

    for(int idx : ordered_indices(state, have_move ? &tt_move : nullptr, 0)){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(use_pvs && !first){                     // scout, then re-search if it beats alpha
            if(same){
                score = MiniMax::pvs(next, depth-1, alpha, alpha+1, history, 1, ctx, p);
                if(score > alpha) score = MiniMax::pvs(next, depth-1, alpha, beta, history, 1, ctx, p);
            }else{
                score = -MiniMax::pvs(next, depth-1, -alpha-1, -alpha, history, 1, ctx, p);
                if(score > alpha) score = -MiniMax::pvs(next, depth-1, -beta, -alpha, history, 1, ctx, p);
            }
        }else if(use_pvs){
            score = same ?  MiniMax::pvs(next, depth-1, alpha, beta,  history, 1, ctx, p)
                         : -MiniMax::pvs(next, depth-1, -beta, -alpha, history, 1, ctx, p);
        }else{
            score = same ?  MiniMax::alphabeta(next, depth-1, alpha, beta,  history, 1, ctx, p)
                         : -MiniMax::alphabeta(next, depth-1, -beta, -alpha, history, 1, ctx, p);
        }
        delete next;

        if(score > best_score){
            best_score = score;
            result.best_move = action;
            if(score > alpha) alpha = score;
            if(p.report_partial && ctx.on_root_update)
                ctx.on_root_update({result.best_move, best_score, depth, move_index + 1, total_moves});
        }
        first = false; move_index++;
    }

    if(p.use_tt && !ctx.stop && best_score > M_MAX)
        tt_store(state->hash(), depth, tt_to_store(best_score, 0), TT_EXACT, result.best_move, true);

    result.score = best_score;
    result.nodes = ctx.nodes;
    result.seldepth = ctx.seldepth;
    return result;
}

SearchResult MiniMax::search_ab(State *state, int depth, GameHistory& history, SearchContext& ctx){
    return root_search(state, depth, history, ctx, /*use_pvs=*/false);
}
SearchResult MiniMax::search_pvs(State *state, int depth, GameHistory& history, SearchContext& ctx){
    return root_search(state, depth, history, ctx, /*use_pvs=*/true);
}


/*==============================================================================
 * 10. Parameters
 *============================================================================*/
ParamMap MiniMax::default_params(){
    return {
        {"UseKPEval", "true"}, {"UseEvalMobility", "true"}, {"ReportPartial", "true"},
        {"UseQuiescence", "true"}, {"QDepth", "10"},
        {"UseTT", "true"}, {"UseLMR", "true"}, {"UseNMP", "false"},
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
        {"UseNMP", ParamDef::CHECK, "false"},
    };
}
