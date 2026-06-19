#pragma once
#include "search_types.hpp"
#include "game_history.hpp"

struct MMParams {
    bool use_kp_eval = true;
    bool use_eval_mobility = true;
    bool report_partial = true;
    bool use_quiescence = true;   // run a capture-only search at the leaves
    int  qdepth = 10;             // max plies the quiescence search may extend
    bool use_tt = true;           // use the transposition table (AB / PVS only)
    bool use_lmr = true;          // late move reductions (PVS only)
    bool use_nmp = false;         // null-move pruning (PVS only) -- off: hurts in this tactical game

    static MMParams from_map(const ParamMap& m){
        MMParams p;
        p.use_kp_eval       = param_bool(m, "UseKPEval", true);
        p.use_eval_mobility = param_bool(m, "UseEvalMobility", true);
        p.report_partial    = param_bool(m, "ReportPartial", true);
        p.use_quiescence    = param_bool(m, "UseQuiescence", true);
        p.qdepth            = param_int (m, "QDepth", 10);
        p.use_tt            = param_bool(m, "UseTT", true);
        p.use_lmr           = param_bool(m, "UseLMR", true);
        p.use_nmp           = param_bool(m, "UseNMP", false);
        return p;
    }
};

class MiniMax{
public:
    /* === Plain negamax (no pruning) -- correctness baseline === */
    static int eval_ctx(
        State *state,
        int depth,
        GameHistory& history,
        int ply,
        SearchContext& ctx,
        const MMParams& p
    );
    static SearchResult search(
        State *state,
        int depth,
        GameHistory& history,
        SearchContext& ctx
    );

    /* === Alpha-Beta negamax === */
    static int alphabeta(
        State *state,
        int depth,
        int alpha,
        int beta,
        GameHistory& history,
        int ply,
        SearchContext& ctx,
        const MMParams& p
    );
    static SearchResult search_ab(
        State *state,
        int depth,
        GameHistory& history,
        SearchContext& ctx
    );

    /* === Principal Variation Search === */
    static int pvs(
        State *state,
        int depth,
        int alpha,
        int beta,
        GameHistory& history,
        int ply,
        SearchContext& ctx,
        const MMParams& p
    );
    static SearchResult search_pvs(
        State *state,
        int depth,
        GameHistory& history,
        SearchContext& ctx
    );

    /* === Quiescence search (captures / promotions only) === */
    static int quiescence(
        State *state,
        int alpha,
        int beta,
        GameHistory& history,
        int ply,
        int qremaining,
        SearchContext& ctx,
        const MMParams& p
    );

    static ParamMap default_params();
    static std::vector<ParamDef> param_defs();
};
