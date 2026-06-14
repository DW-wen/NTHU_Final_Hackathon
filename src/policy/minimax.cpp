#include <utility>
#include <algorithm>
#include <vector>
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

/* MVV-LVA ordering key: prefer capturing a valuable victim with a cheap
 * attacker. Promotions get a flat tactical bonus, quiet moves score 0. */
static inline int order_key(const State* s, const Move& m){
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

/* Return legal-move indices sorted by descending ordering key. Working with
 * indices keeps state->legal_actions untouched for the caller. */
static std::vector<int> ordered_indices(const State* s){
    int n = (int)s->legal_actions.size();
    std::vector<std::pair<int,int>> scored; // (key, index)
    scored.reserve(n);
    for(int i = 0; i < n; i++){
        scored.push_back({order_key(s, s->legal_actions[i]), i});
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
 * (captures / promotions) until the position is quiet, so the static
 * eval is taken on a stable position.
 *
 * "stand-pat" = the side to move may choose NOT to capture and accept
 * the static score, which gives a lower bound on this node's value.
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

    /* Stand-pat: the static value if we stop capturing here. */
    int stand_pat = state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
    if(stand_pat >= beta){
        return stand_pat;            // fail-soft beta cutoff
    }
    if(stand_pat > alpha){
        alpha = stand_pat;
    }
    if(qremaining <= 0){
        return alpha;                // depth cap reached, stay quiet
    }

    int best = stand_pat;
    std::vector<int> order = ordered_indices(state);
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
 * Negamax with alpha-beta pruning. alpha = best score the side to
 * move is already guaranteed; beta = best the opponent will allow.
 * Once alpha >= beta the remaining siblings can never be chosen, so
 * we prune them. Move ordering (captures first) makes cutoffs happen
 * early, which is where the speedup comes from.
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
    history.push(state->hash());

    if(depth <= 0){
        int score = p.use_quiescence
            ? quiescence(state, alpha, beta, history, ply, p.qdepth, ctx, p)
            : state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
        history.pop(state->hash());
        return score;
    }

    int best = M_MAX;
    std::vector<int> order = ordered_indices(state);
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
        }
        if(best > alpha){
            alpha = best;
        }
        if(alpha >= beta){
            break;                   // beta cutoff: prune the rest
        }
    }

    history.pop(state->hash());
    return best;
}


/*============================================================
 * MiniMax -- pvs (Principal Variation Search)
 *
 * Builds on alpha-beta. After the first ("principal") move sets a
 * candidate, every later move is first tested with a null window
 * (alpha, alpha+1): a fast yes/no probe of "can this beat the PV?".
 * If it surprisingly can (score inside the window), we re-search it
 * with the full window. With good ordering most probes fail low and
 * are far cheaper than full searches.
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
    history.push(state->hash());

    if(depth <= 0){
        int score = p.use_quiescence
            ? quiescence(state, alpha, beta, history, ply, p.qdepth, ctx, p)
            : state->evaluate(p.use_kp_eval, p.use_eval_mobility, &history);
        history.pop(state->hash());
        return score;
    }

    int best = M_MAX;
    bool first = true;
    std::vector<int> order = ordered_indices(state);
    for(int idx : order){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(first){
            /* Principal variation: search with the full window. */
            if(same){
                score = pvs(next, depth-1, alpha, beta, history, ply+1, ctx, p);
            }else{
                score = -pvs(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
            }
        }else{
            /* Scout with a null window around alpha. */
            if(same){
                score = pvs(next, depth-1, alpha, alpha+1, history, ply+1, ctx, p);
                if(score > alpha && score < beta){
                    score = pvs(next, depth-1, alpha, beta, history, ply+1, ctx, p);
                }
            }else{
                score = -pvs(next, depth-1, -alpha-1, -alpha, history, ply+1, ctx, p);
                if(score > alpha && score < beta){
                    score = -pvs(next, depth-1, -beta, -alpha, history, ply+1, ctx, p);
                }
            }
        }
        delete next;

        if(score > best){
            best = score;
        }
        if(best > alpha){
            alpha = best;
        }
        if(alpha >= beta){
            break;                   // cutoff
        }
        first = false;
    }

    history.pop(state->hash());
    return best;
}


/*============================================================
 * Shared root driver for alpha-beta / PVS
 *
 * Iterates root moves in ordered fashion, maintains the alpha
 * window, reports partial progress, and returns the best move.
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

    int alpha = -INF;
    int beta  =  INF;
    int best_score = M_MAX;
    int move_index = 0;
    int total_moves = (int)state->legal_actions.size();

    std::vector<int> order = ordered_indices(state);
    bool first = true;
    for(int idx : order){
        const Move& action = state->legal_actions[idx];
        State* next = static_cast<State*>(state->next_state(action));
        bool same = next->same_player_as_parent();

        int score;
        if(use_pvs && !first){
            /* Null-window scout at the root, then re-search if it beats alpha. */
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
                alpha = score;       // tighten the root window
            }
            if(p.report_partial && ctx.on_root_update){
                ctx.on_root_update({result.best_move, best_score, depth,
                                    move_index + 1, total_moves});
            }
        }
        first = false;
        move_index++;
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
        {"QDepth", "6"},
    };
}

std::vector<ParamDef> MiniMax::param_defs(){
    return {
        {"UseKPEval", ParamDef::CHECK, "true"},
        {"UseEvalMobility", ParamDef::CHECK, "true"},
        {"ReportPartial", ParamDef::CHECK, "true"},
        {"UseQuiescence", ParamDef::CHECK, "true"},
        {"QDepth", ParamDef::SPIN, "6", 0, 16},
    };
}
