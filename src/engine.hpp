#pragma once

#include "board.hpp"
#include "fast_board.hpp"
#include "nnue.hpp"
#include <chrono>
#include <cmath>
#include <memory>
#include <thread>
#include <mutex>
#include <atomic>
#include <vector>
#include <algorithm>
#include <limits>
#include <iostream>

inline uint64_t tim() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::high_resolution_clock::now().time_since_epoch()).count());
}

namespace blokus_engine {

struct SearchConfig {
    uint64_t time_limit_ms = 3000;
    int max_playouts = 0;           // 0 = unlimited (use time_limit_ms)
    int num_threads = 0;            // 0 = auto (hardware_concurrency)
    double c_puct = 1.00;
    double fpu_reduction = 0.09;
    float prior_temp = 2.8f;
    bool use_smart_playout = true;
    int playout_horizon = 0;       // 0 or >=200 = full playout; e.g. 16 = truncated + Voronoi eval
    bool use_nnue = true;          // Use NNUE value evaluator when blokus_nnue.bin is loaded
    float nnue_blend = 1.0f;       // 1.0 = pure NNUE leaf eval, (0,1) = blend NNUE + smart_playout
    bool nnue_at_horizon = false;  // When playout_horizon > 0, use NNUE at truncated playout horizon
    int nnue_expand_visits = 3;    // Expansion visit threshold in pure NNUE mode
    const blokus_nnue::Evaluator* nnue_eval_override = nullptr; // Optional custom evaluator for H2H testing
    bool verbose = true;
    uint64_t seed = 0;              // 0 = random seed
    std::atomic<double>* progress_ratio = nullptr;
    std::atomic<bool>* cancel_flag = nullptr;
    std::atomic<double>* live_expected_scores = nullptr; // array of N_PLAYERS doubles
    std::atomic<bool>* live_scores_valid = nullptr;
    std::atomic<int64_t>* live_best_move_packed = nullptr; // (int64_t(pos) << 32) | uint32_t(mino_index); -1 = none
};

struct SearchStats {
    int total_playouts = 0;
    int total_nodes = 0;
    uint64_t elapsed_ms = 0;
    int root_legal_moves = 0;
    int best_visits = 0;
    double best_value = 0.0;
    double expected_final_scores[N_PLAYERS] = {0.0, 0.0, 0.0, 0.0};
};

static constexpr double REWARD_SCALE = 1048576.0;
static constexpr double INV_REWARD_SCALE = 1.0 / REWARD_SCALE;

struct alignas(64) SharedNode {
    uint16_t move_id;
    uint8_t player_to_move;
    uint8_t dead_mask;
    uint8_t is_terminal;
    std::atomic<uint8_t> expand_state; // 0 = unexpanded, 1 = expanding, 2 = expanded, 3 = pool-full leaf
    uint16_t num_children;
    uint32_t first_child;
    float prior;
    std::atomic<uint32_t> visits;
    std::atomic<uint32_t> vloss;
    std::atomic<int64_t> value_sum[N_PLAYERS];
    int8_t terminal_rem[N_PLAYERS];
    uint8_t is_solved_leaf;

    SharedNode() = default;

    inline void init_child(uint16_t mv, uint8_t p, uint8_t dm, float pr) {
        move_id = mv;
        player_to_move = p;
        dead_mask = dm;
        is_terminal = 0;
        is_solved_leaf = 0;
        expand_state.store(0, std::memory_order_relaxed);
        num_children = 0;
        first_child = 0;
        prior = pr;
        visits.store(0, std::memory_order_relaxed);
        vloss.store(0, std::memory_order_relaxed);
        for (int k = 0; k < N_PLAYERS; ++k) {
            value_sum[k].store(0, std::memory_order_relaxed);
            terminal_rem[k] = 0;
        }
    }
};
static_assert(sizeof(SharedNode) == 64, "SharedNode must remain 64 bytes");

inline uint8_t next_alive_player(uint8_t p, uint8_t dead_mask) {
    uint8_t nxt = static_cast<uint8_t>((p + 1) & 3);
    for (int i = 0; i < N_PLAYERS; ++i) {
        if (!(dead_mask & (1u << nxt))) return nxt;
        nxt = static_cast<uint8_t>((nxt + 1) & 3);
    }
    return nxt;
}

inline uint64_t mix64(uint64_t x) {
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}

// Stack-only mini SoloSolver for solving 1-alive-player leaves inside SharedTree (zero heap allocation)
struct MiniSoloSolver {
    static constexpr uint32_t MINI_TT_MASK = 255u;
    int player_id;
    int best_rem;
    int nodes;
    int node_limit;
    uint32_t mono_bit;
    uint64_t visited_tt[MINI_TT_MASK + 1u];

    void init(int p, int init_rem, int limit) {
        player_id = p;
        best_rem = init_rem;
        nodes = 0;
        node_limit = limit;
        mono_bit = (1u << blokus_fast::get_table().piece_order_by_size[20]);
        for (uint32_t i = 0; i <= MINI_TT_MASK; ++i) visited_tt[i] = 0ULL;
    }

    void dfs(const blokus_fast::FastBoard& fb, int depth) {
        if (fb.remaining_size[player_id] < best_rem) {
            best_rem = fb.remaining_size[player_id];
            if (best_rem == 0) return;
        }
        nodes++;
        if (nodes >= node_limit) return;

        if (depth > 0) {
            uint64_t h = mix64(static_cast<uint64_t>(fb.usable_pieces[player_id]));
            const uint32_t* pf = fb.forbidden[player_id];
            const uint32_t* pc = fb.corners[player_id];
            for (int r = 0; r < BOARD_SIZE; ++r) {
                h = mix64(h ^ (static_cast<uint64_t>(pf[r]) | (static_cast<uint64_t>(pc[r]) << 32)));
            }
            h |= 1ULL;
            if (visited_tt[h & MINI_TT_MASK] == h) return;
            visited_tt[h & MINI_TT_MASK] = h;
        }

        int avail_cells = 0;
        const uint32_t* p_forb = fb.forbidden[player_id];
        for (int r = 0; r < BOARD_SIZE; ++r) {
            avail_cells += blokus_fast::popcount32((~p_forb[r]) & blokus_fast::ROW_MASK);
        }
        if (fb.remaining_size[player_id] - avail_cells >= best_rem) return;

        uint16_t buf[128];
        int n = fb.generate_legal_placements(player_id, buf, 128);
        if (n == 0) return;

        const auto& tbl = blokus_fast::get_table();
        int cap = std::min(n, 16);
        for (int i = 0; i < cap; ++i) {
            // Simple size-descending pick for fast bound tightening
            int best_j = i;
            uint8_t best_sz = tbl.placements[buf[i]].size;
            for (int j = i + 1; j < n; ++j) {
                if (tbl.placements[buf[j]].size > best_sz) {
                    best_sz = tbl.placements[buf[j]].size;
                    best_j = j;
                }
            }
            if (best_j != i) std::swap(buf[i], buf[best_j]);
            blokus_fast::FastBoard nxt = fb;
            nxt.apply_placement(player_id, buf[i]);
            if (!(nxt.usable_pieces[player_id] & mono_bit)) {
                nxt.absorb_isolated_corners(player_id);
            }
            dfs(nxt, depth + 1);
            if (best_rem == 0 || nodes >= node_limit) return;
        }
    }
};

struct ScoredMove {
    uint16_t pl_id;
    float score;
};

inline uint64_t hash_solo_state(const blokus_fast::FastBoard& fb, int p) {
    uint64_t h = mix64(static_cast<uint64_t>(fb.usable_pieces[p]) | (static_cast<uint64_t>(p) << 32));
    const uint32_t* pf = fb.forbidden[p];
    const uint32_t* pc = fb.corners[p];
    for (int r = 0; r < BOARD_SIZE; ++r) {
        uint64_t v = static_cast<uint64_t>(pf[r]) | (static_cast<uint64_t>(pc[r]) << 32);
        h = mix64(h ^ v);
    }
    return h | 1ULL;
}

inline uint64_t hash_two_player_state(const blokus_fast::FastBoard& fb, int me, int opp, int turn, uint8_t passed_mask) {
    uint64_t h = mix64(
        static_cast<uint64_t>(fb.usable_pieces[me]) |
        (static_cast<uint64_t>(fb.usable_pieces[opp]) << 24) |
        (static_cast<uint64_t>(turn & 3) << 48) |
        (static_cast<uint64_t>(passed_mask & 3) << 52));
    const uint32_t* fm = fb.forbidden[me];
    const uint32_t* cm = fb.corners[me];
    const uint32_t* fo = fb.forbidden[opp];
    const uint32_t* co = fb.corners[opp];
    for (int r = 0; r < BOARD_SIZE; ++r) {
        uint64_t v1 = static_cast<uint64_t>(fm[r]) | (static_cast<uint64_t>(cm[r]) << 32);
        uint64_t v2 = static_cast<uint64_t>(fo[r]) | (static_cast<uint64_t>(co[r]) << 32);
        h = mix64(h ^ v1);
        h = mix64(h ^ v2);
    }
    return h | 1ULL;
}

// Bounded branch-and-bound solver with Zobrist transposition deduplication when only player_id can still move
struct SoloSolver {
    static constexpr uint32_t TT_MASK = 65535u;
    int player_id;
    int best_rem;
    uint16_t best_first_move;
    int nodes;
    int node_limit;
    uint64_t deadline_ms;
    std::atomic<bool>* cancel_flag;
    uint32_t mono_bit;
    std::vector<uint64_t> visited_tt;

    void init_tt() {
        visited_tt.assign(TT_MASK + 1u, 0ULL);
        mono_bit = (1u << blokus_fast::get_table().piece_order_by_size[20]);
    }

    void dfs(const blokus_fast::FastBoard& fb, int depth, uint16_t first_mv) {
        if (fb.remaining_size[player_id] < best_rem) {
            best_rem = fb.remaining_size[player_id];
            best_first_move = first_mv;
            if (best_rem == 0) return;
        }
        nodes++;
        if (nodes >= node_limit) return;
        if ((nodes & 255) == 0) {
            if (cancel_flag && cancel_flag->load(std::memory_order_relaxed)) {
                nodes = node_limit;
                return;
            }
            if (deadline_ms > 0 && tim() >= deadline_ms) {
                nodes = node_limit;
                return;
            }
        }

        if (depth > 0) {
            uint64_t h = hash_solo_state(fb, player_id);
            if (visited_tt[h & TT_MASK] == h) return;
            visited_tt[h & TT_MASK] = h;
        }

        // Exact sound upper bound: cannot place more squares than currently non-forbidden empty cells
        int avail_cells = 0;
        const uint32_t* p_forb = fb.forbidden[player_id];
        for (int r = 0; r < BOARD_SIZE; ++r) {
            avail_cells += blokus_fast::popcount32((~p_forb[r]) & blokus_fast::ROW_MASK);
        }
        if (fb.remaining_size[player_id] - avail_cells >= best_rem) return;

        uint16_t buf[512];
        int n = fb.generate_legal_placements(player_id, buf, 512);
        if (n == 0) return;

        uint8_t solo_dead = static_cast<uint8_t>(0x0F ^ (1u << player_id));
        blokus_fast::FastBoard::ScoreContext sctx;
        fb.build_score_context(player_id, sctx, solo_dead);
        ScoredMove sm[512];
        for (int i = 0; i < n; ++i) {
            sm[i] = {buf[i], fb.score_placement_ctx(player_id, buf[i], sctx)};
        }
        std::sort(sm, sm + n, [](const ScoredMove& a, const ScoredMove& b) {
            return a.score > b.score;
        });

        int branch_cap = (depth == 0) ? n : std::min(n, 20);
        for (int i = 0; i < branch_cap; ++i) {
            blokus_fast::FastBoard nxt = fb;
            nxt.apply_placement(player_id, sm[i].pl_id);
            if (!(nxt.usable_pieces[player_id] & mono_bit)) {
                nxt.absorb_isolated_corners(player_id);
            }
            dfs(nxt, depth + 1, (depth == 0) ? sm[i].pl_id : first_mv);
            if (best_rem == 0 || nodes >= node_limit) return;
        }
    }
};

// Exact alpha-beta solver with Zobrist TT and sound bound pruning when exactly 2 players can still move.
// Falls back cleanly to MCTS if node_limit or deadline is reached (aborted = true).
struct TwoPlayerSolver {
    static constexpr uint32_t TT_MASK = 65535u;
    struct TTEntry {
        uint64_t key = 0;
        int32_t val = 0;
        uint8_t flag = 0; // 1 = exact, 2 = lower, 3 = upper
    };

    int me;
    int opp;
    int best_dead_score;
    uint8_t base_dead_mask;
    uint32_t mono_bit;
    int nodes;
    int node_limit;
    uint64_t deadline_ms;
    std::atomic<bool>* cancel_flag;
    bool aborted;
    uint16_t best_move;
    int best_eval;
    std::vector<TTEntry> tt;

    void init_tt() {
        tt.assign(TT_MASK + 1u, TTEntry{});
        mono_bit = (1u << blokus_fast::get_table().piece_order_by_size[20]);
    }

    inline int eval_scores(int my_sc, int opp_sc) const {
        int other_best = (opp_sc > best_dead_score) ? opp_sc : best_dead_score;
        int win_bonus = (my_sc > other_best) ? 1000 : ((my_sc == other_best) ? 0 : -1000);
        return win_bonus + (my_sc - other_best) * 10 + my_sc;
    }

    inline int eval_terminal(const blokus_fast::FastBoard& fb) const {
        return eval_scores(-static_cast<int>(fb.remaining_size[me]), -static_cast<int>(fb.remaining_size[opp]));
    }

    static inline int count_avail_cells(const blokus_fast::FastBoard& fb, int p) {
        int avail = 0;
        const uint32_t* pf = fb.forbidden[p];
        for (int r = 0; r < BOARD_SIZE; ++r) {
            avail += blokus_fast::popcount32((~pf[r]) & blokus_fast::ROW_MASK);
        }
        return avail;
    }

    int alphabeta(const blokus_fast::FastBoard& fb, int turn, int alpha, int beta, int depth, uint8_t passed_mask) {
        nodes++;
        if (nodes >= node_limit) { aborted = true; return 0; }
        if ((nodes & 255) == 0) {
            if ((cancel_flag && cancel_flag->load(std::memory_order_relaxed)) ||
                (deadline_ms > 0 && tim() >= deadline_ms)) {
                aborted = true;
                return 0;
            }
        }

        if (passed_mask == 3) return eval_terminal(fb);

        int other = (turn == me) ? opp : me;
        uint8_t my_bit = (turn == me) ? 1u : 2u;
        if (passed_mask & my_bit) {
            return alphabeta(fb, other, alpha, beta, depth + 1, passed_mask);
        }

        // Exact sound upper/lower bound pruning
        if (depth > 0) {
            int max_me_gain = (passed_mask & 1u) ? 0 : std::min<int>(fb.remaining_size[me], count_avail_cells(fb, me));
            int max_opp_gain = (passed_mask & 2u) ? 0 : std::min<int>(fb.remaining_size[opp], count_avail_cells(fb, opp));
            int ub = eval_scores(-static_cast<int>(fb.remaining_size[me]) + max_me_gain, -static_cast<int>(fb.remaining_size[opp]));
            if (ub <= alpha) return ub;
            int lb = eval_scores(-static_cast<int>(fb.remaining_size[me]), -static_cast<int>(fb.remaining_size[opp]) + max_opp_gain);
            if (lb >= beta) return lb;
        }

        int orig_alpha = alpha;
        uint64_t key = 0;
        if (depth > 0) {
            key = hash_two_player_state(fb, me, opp, turn, passed_mask);
            const TTEntry& e = tt[key & TT_MASK];
            if (e.key == key && e.flag != 0) {
                if (e.flag == 1) return e.val;
                if (e.flag == 2 && e.val > alpha) alpha = e.val;
                else if (e.flag == 3 && e.val < beta) beta = e.val;
                if (alpha >= beta) return e.val;
            }
        }

        uint16_t buf[256];
        int n = fb.generate_legal_placements(turn, buf, 256);
        if (n == 0) {
            uint8_t np = static_cast<uint8_t>(passed_mask | my_bit);
            if (np == 3) return eval_terminal(fb);
            return alphabeta(fb, other, alpha, beta, depth + 1, np);
        }

        uint8_t cur_dead = base_dead_mask;
        if (passed_mask & 1u) cur_dead |= static_cast<uint8_t>(1u << me);
        if (passed_mask & 2u) cur_dead |= static_cast<uint8_t>(1u << opp);

        // Order moves by ScoreContext descending for sharp alpha-beta cutoffs
        blokus_fast::FastBoard::ScoreContext sctx;
        fb.build_score_context(turn, sctx, cur_dead);
        ScoredMove sm[256];
        for (int i = 0; i < n; ++i) {
            sm[i] = {buf[i], fb.score_placement_ctx(turn, buf[i], sctx)};
        }
        std::sort(sm, sm + n, [](const ScoredMove& a, const ScoredMove& b) {
            return a.score > b.score;
        });

        int val;
        if (turn == me) {
            val = -1000000;
            for (int i = 0; i < n; ++i) {
                blokus_fast::FastBoard nxt = fb;
                nxt.apply_placement(turn, sm[i].pl_id);
                if (!(nxt.usable_pieces[me] & mono_bit)) nxt.absorb_isolated_corners(me);
                if (!(nxt.usable_pieces[opp] & mono_bit)) nxt.absorb_isolated_corners(opp);
                int sc = alphabeta(nxt, other, alpha, beta, depth + 1, passed_mask);
                if (aborted) return 0;
                if (sc > val) {
                    val = sc;
                    if (depth == 0) best_move = sm[i].pl_id;
                }
                if (val > alpha) alpha = val;
                if (alpha >= beta) break;
            }
        } else {
            val = 1000000;
            for (int i = 0; i < n; ++i) {
                blokus_fast::FastBoard nxt = fb;
                nxt.apply_placement(turn, sm[i].pl_id);
                if (!(nxt.usable_pieces[me] & mono_bit)) nxt.absorb_isolated_corners(me);
                if (!(nxt.usable_pieces[opp] & mono_bit)) nxt.absorb_isolated_corners(opp);
                int sc = alphabeta(nxt, other, alpha, beta, depth + 1, passed_mask);
                if (aborted) return 0;
                if (sc < val) val = sc;
                if (val < beta) beta = val;
                if (alpha >= beta) break;
            }
        }

        if (depth > 0 && !aborted) {
            TTEntry& e = tt[key & TT_MASK];
            e.key = key;
            e.val = val;
            if (val <= orig_alpha) e.flag = 3;
            else if (val >= beta) e.flag = 2;
            else e.flag = 1;
        }
        return val;
    }
};

struct ArenaPool {
    std::mutex mtx;
    std::vector<std::pair<SharedNode*, uint32_t>> free_bufs;

    SharedNode* acquire(uint32_t cap) {
        std::lock_guard<std::mutex> lock(mtx);
        for (size_t i = 0; i < free_bufs.size(); ++i) {
            if (free_bufs[i].second >= cap) {
                SharedNode* ptr = free_bufs[i].first;
                free_bufs[i] = free_bufs.back();
                free_bufs.pop_back();
                return ptr;
            }
        }
        return new SharedNode[cap];
    }

    void release(SharedNode* ptr, uint32_t cap) {
        std::lock_guard<std::mutex> lock(mtx);
        if (free_bufs.size() < 16) {
            free_bufs.push_back({ptr, cap});
        } else {
            delete[] ptr;
        }
    }

    ~ArenaPool() {
        for (auto& kv : free_bufs) delete[] kv.first;
    }
};

inline ArenaPool& get_arena_pool() {
    static ArenaPool pool;
    return pool;
}

struct SharedTree {
    SharedNode* arena;
    uint32_t capacity;
    std::atomic<uint32_t> next_free;

    SharedTree(uint32_t cap) : arena(get_arena_pool().acquire(cap)), capacity(cap), next_free(0) {}
    ~SharedTree() { get_arena_pool().release(arena, capacity); }
    SharedTree(const SharedTree&) = delete;
    SharedTree& operator=(const SharedTree&) = delete;

    inline uint32_t active_children_count(uint32_t node_idx, uint32_t visits) const {
        uint32_t n = arena[node_idx].num_children;
        double sv = std::sqrt(static_cast<double>(visits + 1));
        uint32_t k = (node_idx == 0)
            ? (12u + static_cast<uint32_t>(2.2 * sv))
            : (4u + static_cast<uint32_t>(1.4 * sv));
        return (k < n) ? k : n;
    }

    inline bool advance_to_playable(blokus_fast::FastBoard& fb, uint8_t& player, uint8_t& dead_mask,
                                    uint16_t* move_buf, int& out_n_moves) const {
        for (int tries = 0; tries < N_PLAYERS; ++tries) {
            if (!(dead_mask & (1u << player))) {
                int n = fb.generate_legal_placements(player, move_buf, 2048);
                if (n > 0) {
                    out_n_moves = n;
                    return false;
                }
                dead_mask |= (1u << player);
            }
            player = static_cast<uint8_t>((player + 1) & 3);
        }
        out_n_moves = 0;
        return true;
    }

    bool try_expand_node(uint32_t node_idx, blokus_fast::FastBoard& fb, const SearchConfig& cfg, int depth) {
        SharedNode& node = arena[node_idx];
        if (next_free.load(std::memory_order_relaxed) >= capacity) {
            uint8_t exp0 = 0;
            node.expand_state.compare_exchange_strong(exp0, 3, std::memory_order_release);
            return false;
        }
        uint8_t expected = 0;
        if (!node.expand_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
            return false;
        }

        uint16_t move_buf[2048];
        int n_moves = 0;
        uint8_t player = node.player_to_move;
        uint8_t dead = node.dead_mask;

        fb.prune_all_dead_corners(dead);
        bool term = advance_to_playable(fb, player, dead, move_buf, n_moves);
        node.player_to_move = player;
        node.dead_mask = dead;

        if (term || n_moves == 0) {
            for (int k = 0; k < N_PLAYERS; ++k) node.terminal_rem[k] = fb.remaining_size[k];
            node.is_solved_leaf = 1;
            node.is_terminal = 1;
            node.num_children = 0;
            node.first_child = 0;
            node.expand_state.store(2, std::memory_order_release);
            return true;
        }

        // Exact solo-leaf solver when only 1 player remains alive and branching is small
        if (((dead | (1u << player)) == 0x0F) && n_moves <= 16) {
            MiniSoloSolver ms;
            ms.init(player, fb.remaining_size[player], 512);
            ms.dfs(fb, 0);
            if (ms.nodes < ms.node_limit || ms.best_rem == 0) {
                for (int k = 0; k < N_PLAYERS; ++k) {
                    node.terminal_rem[k] = (k == player) ? static_cast<int8_t>(ms.best_rem) : fb.remaining_size[k];
                }
                node.is_solved_leaf = 1;
                node.is_terminal = 1;
                node.num_children = 0;
                node.first_child = 0;
                node.expand_state.store(2, std::memory_order_release);
                return true;
            }
        }

        // Depth-aware child cap to avoid pool exhaustion at long time controls
        int max_keep = (depth <= 1) ? 48 : ((depth <= 3) ? 32 : 20);
        int keep = std::min(n_moves, max_keep);
        blokus_fast::FastBoard::ScoreContext sctx;
        fb.build_score_context(player, sctx, dead);
        ScoredMove scored[2048];
        float max_s = -1e9f;
        for (int i = 0; i < n_moves; ++i) {
            float s = fb.score_placement_ctx(player, move_buf[i], sctx);
            scored[i] = {move_buf[i], s};
            if (s > max_s) max_s = s;
        }
        if (keep < n_moves) {
            std::partial_sort(scored, scored + keep, scored + n_moves, [](const ScoredMove& a, const ScoredMove& b) {
                return a.score > b.score;
            });
        } else {
            std::sort(scored, scored + n_moves, [](const ScoredMove& a, const ScoredMove& b) {
                return a.score > b.score;
            });
        }

        uint32_t fc = next_free.load(std::memory_order_relaxed);
        while (true) {
            if (fc + static_cast<uint32_t>(keep) > capacity) {
                // Pool exhausted: permanently mark as leaf (state 3) to prevent spin re-expansion
                node.expand_state.store(3, std::memory_order_release);
                return false;
            }
            if (next_free.compare_exchange_weak(fc, fc + static_cast<uint32_t>(keep), std::memory_order_relaxed)) {
                break;
            }
        }

        float inv_temp = 1.0f / cfg.prior_temp;
        double sum_exp = 0.0;
        float priors[48];
        for (int i = 0; i < keep; ++i) {
            float p = std::exp((scored[i].score - max_s) * inv_temp);
            priors[i] = p;
            sum_exp += p;
        }
        float inv_sum = static_cast<float>(1.0 / sum_exp);

        uint8_t next_p = next_alive_player(player, dead);
        for (int i = 0; i < keep; ++i) {
            arena[fc + i].init_child(scored[i].pl_id, next_p, dead, priors[i] * inv_sum);
        }

        node.first_child = fc;
        node.num_children = static_cast<uint16_t>(keep);
        node.is_terminal = 0;
        node.expand_state.store(2, std::memory_order_release);
        return true;
    }

    int run_iteration(const blokus_fast::FastBoard& root_fb, const SearchConfig& cfg,
                      blokus_fast::FastRng& rng, double out_final_scores[N_PLAYERS]) {
        blokus_fast::FastBoard fb = root_fb;
        uint32_t path[128];
        int path_len = 0;

        uint32_t cur = 0;
        arena[0].vloss.fetch_add(1, std::memory_order_relaxed);
        path[path_len++] = cur;

        // 1. Selection with Virtual Loss + Progressive Widening
        while (arena[cur].expand_state.load(std::memory_order_acquire) == 2 &&
               !arena[cur].is_terminal && arena[cur].num_children > 0) {
            const SharedNode& node = arena[cur];
            uint8_t p = node.player_to_move;
            uint32_t nv = node.visits.load(std::memory_order_relaxed);
            uint32_t nvl = node.vloss.load(std::memory_order_relaxed);
            uint32_t eff_nv = nv + nvl;
            double sqrt_parent = std::sqrt(static_cast<double>(eff_nv) + 1.0);
            double c_puct_eff = cfg.c_puct + 0.22 * std::log((static_cast<double>(eff_nv) + 500.0) / 500.0);
            double parent_q = (nv > 0)
                ? (static_cast<double>(node.value_sum[p].load(std::memory_order_relaxed)) * INV_REWARD_SCALE / static_cast<double>(nv))
                : 0.25;
            double fpu = std::max(0.0, parent_q - cfg.fpu_reduction);

            uint32_t active_k = active_children_count(cur, eff_nv);
            uint32_t end = node.first_child + active_k;
            uint32_t best_child = node.first_child;
            double best_score = -1e18;

            for (uint32_t ci = node.first_child; ci < end; ++ci) {
                const SharedNode& ch = arena[ci];
                uint32_t cv = ch.visits.load(std::memory_order_relaxed);
                uint32_t cvl = ch.vloss.load(std::memory_order_relaxed);
                uint32_t eff_cv = cv + cvl;
                double q = (eff_cv > 0)
                    ? (static_cast<double>(ch.value_sum[p].load(std::memory_order_relaxed)) * INV_REWARD_SCALE / static_cast<double>(eff_cv))
                    : fpu;
                double u = c_puct_eff * static_cast<double>(ch.prior) * sqrt_parent / (1.0 + static_cast<double>(eff_cv));
                double sc = q + u;
                if (sc > best_score) {
                    best_score = sc;
                    best_child = ci;
                }
            }

            arena[best_child].vloss.fetch_add(1, std::memory_order_relaxed);
            fb.apply_placement(p, arena[best_child].move_id);
            cur = best_child;
            if (path_len < 128) path[path_len++] = cur;
        }

        // 2. Expansion
        const auto& nnue_ev = cfg.nnue_eval_override ? *cfg.nnue_eval_override : blokus_nnue::get_evaluator();
        int cur_ply = static_cast<int>(fb.move_count[0]) + static_cast<int>(fb.move_count[1])
                    + static_cast<int>(fb.move_count[2]) + static_cast<int>(fb.move_count[3]);
        const bool nnue_leaf = cfg.use_nnue && nnue_ev.loaded && (cfg.nnue_blend > 0.0f) && (cur_ply < 56);
        const bool nnue_hor = cfg.use_nnue && nnue_ev.loaded && cfg.nnue_at_horizon && (cfg.playout_horizon > 0);
        const int expand_thresh = (nnue_leaf && cfg.nnue_blend >= 0.999f) ? cfg.nnue_expand_visits : 3;
        if (arena[cur].expand_state.load(std::memory_order_acquire) == 0 &&
            arena[cur].visits.load(std::memory_order_relaxed) >= expand_thresh) {
            if (try_expand_node(cur, fb, cfg, path_len - 1)) {
                if (!arena[cur].is_terminal && arena[cur].num_children > 0) {
                    uint32_t best_child = arena[cur].first_child;
                    arena[best_child].vloss.fetch_add(1, std::memory_order_relaxed);
                    fb.apply_placement(arena[cur].player_to_move, arena[best_child].move_id);
                    cur = best_child;
                    if (path_len < 128) path[path_len++] = cur;
                }
            }
        }

        // 3. Leaf evaluation (exact terminal / NNUE / smart playout / hybrid)
        auto eval_nnue_rewards = [&](const blokus_fast::FastBoard& b, int turn_p, uint8_t dmask,
                                     double r_out[N_PLAYERS], double sc_out[N_PLAYERS]) {
            blokus_fast::FastBoard clean_b = b;
            clean_b.prune_all_dead_corners(dmask);
            double nn_ws[N_PLAYERS];
            nnue_ev.evaluate(clean_b, turn_p, dmask, nn_ws, sc_out);
            double sum_sc = sc_out[0] + sc_out[1] + sc_out[2] + sc_out[3];
            for (int p = 0; p < N_PLAYERS; ++p) {
                double avg_other = (sum_sc - sc_out[p]) * (1.0 / 3.0);
                double sc_norm = (sc_out[p] - avg_other) / 30.0 + 0.5;
                if (sc_norm < 0.0) sc_norm = 0.0;
                else if (sc_norm > 1.0) sc_norm = 1.0;
                r_out[p] = 0.72 * nn_ws[p] + 0.28 * sc_norm;
            }
        };

        double rewards[N_PLAYERS];
        bool reached_terminal = true;
        if (arena[cur].expand_state.load(std::memory_order_acquire) == 2 && arena[cur].is_terminal) {
            if (arena[cur].is_solved_leaf) {
                for (int p = 0; p < N_PLAYERS; ++p) fb.remaining_size[p] = arena[cur].terminal_rem[p];
            }
            fb.compute_rewards(rewards);
        } else if (nnue_leaf) {
            double nn_scores[N_PLAYERS], nn_rewards[N_PLAYERS];
            eval_nnue_rewards(fb, arena[cur].player_to_move, arena[cur].dead_mask, nn_rewards, nn_scores);
            if (cfg.nnue_blend >= 0.999f) {
                for (int p = 0; p < N_PLAYERS; ++p) {
                    rewards[p] = nn_rewards[p];
                    out_final_scores[p] = nn_scores[p];
                }
                reached_terminal = false;
            } else {
                int h = (cfg.playout_horizon > 0) ? cfg.playout_horizon : 200;
                bool po_term = fb.smart_playout(arena[cur].player_to_move, rng, h, arena[cur].dead_mask);
                double po_rewards[N_PLAYERS];
                double po_scores[N_PLAYERS];
                if (po_term) {
                    fb.compute_rewards(po_rewards);
                    for (int p = 0; p < N_PLAYERS; ++p) po_scores[p] = -static_cast<double>(fb.remaining_size[p]);
                } else if (nnue_hor) {
                    int end_turn = (arena[cur].player_to_move + h) & 3;
                    eval_nnue_rewards(fb, end_turn, arena[cur].dead_mask, po_rewards, po_scores);
                } else {
                    fb.evaluate_heuristic_scores(po_scores);
                    blokus_fast::FastBoard::compute_rewards_from_scores(po_scores, po_rewards);
                }
                double w = static_cast<double>(cfg.nnue_blend);
                double iw = 1.0 - w;
                for (int p = 0; p < N_PLAYERS; ++p) {
                    rewards[p] = w * nn_rewards[p] + iw * po_rewards[p];
                    out_final_scores[p] = w * nn_scores[p] + iw * po_scores[p];
                }
                reached_terminal = false;
            }
        } else {
            int h = (cfg.playout_horizon > 0) ? cfg.playout_horizon : 200;
            if (cfg.use_smart_playout) {
                reached_terminal = fb.smart_playout(arena[cur].player_to_move, rng, h, arena[cur].dead_mask);
            } else {
                fb.random_playout(arena[cur].player_to_move, rng);
            }
            if (reached_terminal) {
                fb.compute_rewards(rewards);
            } else if (nnue_hor) {
                int end_turn = (arena[cur].player_to_move + h) & 3;
                eval_nnue_rewards(fb, end_turn, arena[cur].dead_mask, rewards, out_final_scores);
            } else {
                double est_scores[N_PLAYERS];
                fb.evaluate_heuristic_scores(est_scores);
                blokus_fast::FastBoard::compute_rewards_from_scores(est_scores, rewards);
                for (int p = 0; p < N_PLAYERS; ++p) out_final_scores[p] = est_scores[p];
            }
        }

        int64_t scaled[N_PLAYERS];
        for (int p = 0; p < N_PLAYERS; ++p) {
            scaled[p] = static_cast<int64_t>(rewards[p] * REWARD_SCALE);
            if (reached_terminal) out_final_scores[p] = -static_cast<double>(fb.remaining_size[p]);
        }

        // 4. Backpropagation (remove virtual loss + add real visit/value)
        for (int i = 0; i < path_len; ++i) {
            SharedNode& nd = arena[path[i]];
            nd.vloss.fetch_sub(1, std::memory_order_relaxed);
            nd.visits.fetch_add(1, std::memory_order_relaxed);
            for (int p = 0; p < N_PLAYERS; ++p) {
                nd.value_sum[p].fetch_add(scaled[p], std::memory_order_relaxed);
            }
        }
        return (path_len >= 2) ? static_cast<int>(path[1] - 1) : -1;
    }
};

inline Move search_best_move(const Board& board, int player_id, const SearchConfig& cfg, SearchStats* out_stats = nullptr) {
    const auto& tbl = blokus_fast::get_table();
    blokus_fast::FastBoard root_fb = blokus_fast::FastBoard::from_board(board);
    uint64_t start_time = tim();
    if (cfg.progress_ratio) cfg.progress_ratio->store(0.0, std::memory_order_relaxed);

    // Generate root legal moves once
    uint16_t root_buf[2048];
    int n_root = root_fb.generate_legal_placements(player_id, root_buf, 2048);
    if (n_root == 0 || n_root == 1) {
        double est_scores[N_PLAYERS] = {0.0, 0.0, 0.0, 0.0};
        blokus_fast::FastRng erng((cfg.seed ? cfg.seed : start_time) ^ 0x123456789abcdefULL);
        blokus_fast::FastBoard after_fb = root_fb;
        if (n_root == 1) after_fb.apply_placement(player_id, root_buf[0]);
        const int n_est = 32;
        for (int k = 0; k < n_est; ++k) {
            blokus_fast::FastBoard sim = after_fb;
            sim.smart_playout((player_id + 1) & 3, erng);
            for (int p = 0; p < N_PLAYERS; ++p) est_scores[p] -= static_cast<double>(sim.remaining_size[p]);
        }
        for (int p = 0; p < N_PLAYERS; ++p) {
            est_scores[p] /= static_cast<double>(n_est);
            if (cfg.live_expected_scores) cfg.live_expected_scores[p].store(est_scores[p], std::memory_order_relaxed);
        }
        if (cfg.live_scores_valid) cfg.live_scores_valid->store(true, std::memory_order_relaxed);
        if (cfg.progress_ratio) cfg.progress_ratio->store(1.0, std::memory_order_relaxed);
        if (out_stats) {
            *out_stats = SearchStats{};
            out_stats->root_legal_moves = n_root;
            out_stats->elapsed_ms = tim() - start_time;
            for (int p = 0; p < N_PLAYERS; ++p) out_stats->expected_final_scores[p] = est_scores[p];
        }
        if (n_root == 0) {
            if (cfg.live_best_move_packed) cfg.live_best_move_packed->store(-1, std::memory_order_relaxed);
            return {-1, MINO_IDX_PASS, 0.0, 0};
        }
        const auto& pl = tbl.placements[root_buf[0]];
        if (cfg.live_best_move_packed) {
            int64_t packed = (static_cast<int64_t>(pl.pos) << 32) | static_cast<uint32_t>(pl.mino_index);
            cfg.live_best_move_packed->store(packed, std::memory_order_relaxed);
        }
        return {pl.pos, pl.mino_index, 1.0, 1};
    }

    // Exact monotonic dead-corner absorption for all 4 players at root + alive opponent check
    uint8_t root_dead_mask = 0;
    root_fb.prune_all_dead_corners(root_dead_mask);
    int alive_opps = 0;
    int single_opp = -1;
    for (int k = 0; k < N_PLAYERS; ++k) {
        if (k != player_id && !(root_dead_mask & (1u << k))) {
            alive_opps++;
            single_opp = k;
        }
    }
    if (alive_opps == 0) {
        SoloSolver solver;
        solver.player_id = player_id;
        solver.best_rem = root_fb.remaining_size[player_id];
        solver.best_first_move = root_buf[0];
        solver.nodes = 0;
        solver.node_limit = 160000;
        solver.deadline_ms = (cfg.time_limit_ms > 0) ? (start_time + std::min<uint64_t>(cfg.time_limit_ms, 600)) : 0;
        solver.cancel_flag = cfg.cancel_flag;
        solver.init_tt();
        solver.dfs(root_fb, 0, blokus_fast::PLACEMENT_PASS);

        double fsc[N_PLAYERS];
        for (int p = 0; p < N_PLAYERS; ++p) {
            fsc[p] = (p == player_id) ? -static_cast<double>(solver.best_rem)
                                      : -static_cast<double>(root_fb.remaining_size[p]);
            if (cfg.live_expected_scores) cfg.live_expected_scores[p].store(fsc[p], std::memory_order_relaxed);
        }
        if (cfg.live_scores_valid) cfg.live_scores_valid->store(true, std::memory_order_relaxed);
        if (cfg.progress_ratio) cfg.progress_ratio->store(1.0, std::memory_order_relaxed);
        if (out_stats) {
            *out_stats = SearchStats{};
            out_stats->total_playouts = solver.nodes;
            out_stats->total_nodes = solver.nodes;
            out_stats->elapsed_ms = tim() - start_time;
            out_stats->root_legal_moves = n_root;
            out_stats->best_visits = solver.nodes;
            out_stats->best_value = 1.0;
            for (int p = 0; p < N_PLAYERS; ++p) out_stats->expected_final_scores[p] = fsc[p];
        }
        const auto& pl = tbl.placements[solver.best_first_move];
        if (cfg.live_best_move_packed && !(cfg.cancel_flag && cfg.cancel_flag->load(std::memory_order_relaxed))) {
            int64_t packed = (static_cast<int64_t>(pl.pos) << 32) | static_cast<uint32_t>(pl.mino_index);
            cfg.live_best_move_packed->store(packed, std::memory_order_relaxed);
        }
        return {pl.pos, pl.mino_index, 1.0, solver.nodes};
    } else if (alive_opps == 1 && n_root <= 40) {
        uint16_t opp_buf[44];
        int n_opp = root_fb.generate_legal_placements(single_opp, opp_buf, 44);
        if (n_opp <= 40) {
            TwoPlayerSolver tp;
            tp.me = player_id;
            tp.opp = single_opp;
            tp.best_dead_score = -1000;
            for (int k = 0; k < N_PLAYERS; ++k) {
                if (k != player_id && k != single_opp) {
                    int sc = -static_cast<int>(root_fb.remaining_size[k]);
                    if (sc > tp.best_dead_score) tp.best_dead_score = sc;
                }
            }
            tp.base_dead_mask = root_dead_mask;
            tp.nodes = 0;
            tp.node_limit = 100000;
            uint64_t tp_budget = (cfg.time_limit_ms > 0) ? std::min<uint64_t>(cfg.time_limit_ms / 4, 300) : 300;
            if (tp_budget < 15) tp_budget = 15;
            tp.deadline_ms = start_time + tp_budget;
            tp.cancel_flag = cfg.cancel_flag;
            tp.aborted = false;
            tp.best_move = root_buf[0];
            tp.init_tt();
            tp.best_eval = tp.alphabeta(root_fb, player_id, -1000000, 1000000, 0, 0);
            if (!tp.aborted) {
                double fsc[N_PLAYERS];
                blokus_fast::FastRng erng((cfg.seed ? cfg.seed : start_time) ^ 0xabcdef123456ULL);
                blokus_fast::FastBoard after_fb = root_fb;
                after_fb.apply_placement(player_id, tp.best_move);
                for (int p = 0; p < N_PLAYERS; ++p) fsc[p] = 0.0;
                for (int k = 0; k < 16; ++k) {
                    blokus_fast::FastBoard sim = after_fb;
                    sim.smart_playout(single_opp, erng, 200, root_dead_mask);
                    for (int p = 0; p < N_PLAYERS; ++p) fsc[p] -= static_cast<double>(sim.remaining_size[p]);
                }
                for (int p = 0; p < N_PLAYERS; ++p) {
                    fsc[p] /= 16.0;
                    if (cfg.live_expected_scores) cfg.live_expected_scores[p].store(fsc[p], std::memory_order_relaxed);
                }
                if (cfg.live_scores_valid) cfg.live_scores_valid->store(true, std::memory_order_relaxed);
                if (cfg.progress_ratio) cfg.progress_ratio->store(1.0, std::memory_order_relaxed);
                if (out_stats) {
                    *out_stats = SearchStats{};
                    out_stats->total_playouts = tp.nodes;
                    out_stats->total_nodes = tp.nodes;
                    out_stats->elapsed_ms = tim() - start_time;
                    out_stats->root_legal_moves = n_root;
                    out_stats->best_visits = tp.nodes;
                    out_stats->best_value = (tp.best_eval >= 500) ? 1.0 : ((tp.best_eval <= -500) ? 0.0 : 0.5);
                    for (int p = 0; p < N_PLAYERS; ++p) out_stats->expected_final_scores[p] = fsc[p];
                }
                const auto& pl = tbl.placements[tp.best_move];
                if (cfg.live_best_move_packed && !(cfg.cancel_flag && cfg.cancel_flag->load(std::memory_order_relaxed))) {
                    int64_t packed = (static_cast<int64_t>(pl.pos) << 32) | static_cast<uint32_t>(pl.mino_index);
                    cfg.live_best_move_packed->store(packed, std::memory_order_relaxed);
                }
                return {pl.pos, pl.mino_index, (tp.best_eval >= 500) ? 1.0 : 0.5, tp.nodes};
            }
        }
    }

    // Pre-sort root moves and compute root priors
    blokus_fast::FastBoard::ScoreContext root_sctx;
    root_fb.build_score_context(player_id, root_sctx, root_dead_mask);
    std::vector<ScoredMove> root_scored(n_root);
    float max_s = -1e9f;
    for (int i = 0; i < n_root; ++i) {
        float s = root_fb.score_placement_ctx(player_id, root_buf[i], root_sctx);
        root_scored[i] = {root_buf[i], s};
        if (s > max_s) max_s = s;
    }
    std::sort(root_scored.begin(), root_scored.end(), [](const ScoredMove& a, const ScoredMove& b) {
        return a.score > b.score;
    });
    float inv_temp = 1.0f / cfg.prior_temp;
    double sum_exp = 0.0;
    std::vector<float> root_priors(n_root);
    for (int i = 0; i < n_root; ++i) {
        float p = std::exp((root_scored[i].score - max_s) * inv_temp);
        root_priors[i] = p;
        sum_exp += p;
    }
    float inv_sum = static_cast<float>(1.0 / sum_exp);
    for (int i = 0; i < n_root; ++i) root_priors[i] *= inv_sum;

    int n_threads = cfg.num_threads > 0 ? cfg.num_threads : static_cast<int>(std::thread::hardware_concurrency());
    if (n_threads < 1) n_threads = 1;

    // Shared tree capacity sized cleanly to time/threads (ArenaPool reuses buffers)
    uint32_t pool_cap = (cfg.time_limit_ms >= 1000) ? 2500000u : 1000000u;
    if (pool_cap < static_cast<uint32_t>(n_root + 10000)) pool_cap = static_cast<uint32_t>(n_root + 10000);
    SharedTree tree(pool_cap);

    // Initialize root + root children
    SharedNode& root = tree.arena[0];
    root.init_child(blokus_fast::PLACEMENT_PASS, static_cast<uint8_t>(player_id), root_dead_mask, 1.0f);
    root.first_child = 1;
    root.num_children = static_cast<uint16_t>(n_root);
    root.expand_state.store(2, std::memory_order_release);

    uint8_t next_p = next_alive_player(static_cast<uint8_t>(player_id), root_dead_mask);
    for (int i = 0; i < n_root; ++i) {
        tree.arena[1 + i].init_child(root_scored[i].pl_id, next_p, root_dead_mask, root_priors[i]);
    }
    tree.next_free.store(static_cast<uint32_t>(1 + n_root), std::memory_order_release);

    uint64_t base_seed = cfg.seed ? cfg.seed : (start_time ^ 0x517cc1b727220a95ULL);
    std::vector<std::vector<std::array<double, N_PLAYERS>>> thread_scores(
        n_threads, std::vector<std::array<double, N_PLAYERS>>(n_root, {0.0, 0.0, 0.0, 0.0}));
    std::vector<int> thread_playouts(n_threads, 0);
    int per_thread_limit = (cfg.max_playouts > 0) ? ((cfg.max_playouts + n_threads - 1) / n_threads) : 0;

    auto worker_fn = [&](int tid) {
        blokus_fast::FastRng rng(base_seed + static_cast<uint64_t>(tid + 1) * 0x9e3779b97f4a7c15ULL);
        auto& local_scores = thread_scores[tid];
        std::vector<uint32_t> local_visits(n_root, 0);
        int playouts = 0;
        while (true) {
            if (per_thread_limit > 0 && playouts >= per_thread_limit) break;
            if ((playouts & 15) == 0) {
                if (cfg.cancel_flag && cfg.cancel_flag->load(std::memory_order_relaxed)) break;
                if (tid == 0 && (cfg.live_expected_scores || cfg.live_best_move_packed) && playouts > 0 && (playouts & 63) == 0) {
                    int best_ci = 0;
                    uint32_t best_v = tree.arena[1].visits.load(std::memory_order_relaxed);
                    for (int i = 1; i < n_root; ++i) {
                        uint32_t vi = tree.arena[1 + i].visits.load(std::memory_order_relaxed);
                        if (vi > best_v) { best_v = vi; best_ci = i; }
                    }
                    if (cfg.live_best_move_packed && best_v > 0) {
                        const auto& pl = blokus_fast::get_table().placements[tree.arena[1 + best_ci].move_id];
                        int64_t packed = (static_cast<int64_t>(pl.pos) << 32) | static_cast<uint32_t>(pl.mino_index);
                        cfg.live_best_move_packed->store(packed, std::memory_order_relaxed);
                    }
                    uint32_t lv = local_visits[best_ci];
                    if (cfg.live_expected_scores && lv > 0) {
                        for (int p = 0; p < N_PLAYERS; ++p) {
                            cfg.live_expected_scores[p].store(local_scores[best_ci][p] / static_cast<double>(lv), std::memory_order_relaxed);
                        }
                        if (cfg.live_scores_valid) cfg.live_scores_valid->store(true, std::memory_order_relaxed);
                    }
                }
                if (cfg.time_limit_ms > 0) {
                    uint64_t el = tim() - start_time;
                    if (tid == 0 && cfg.progress_ratio) {
                        double p = static_cast<double>(el) / static_cast<double>(cfg.time_limit_ms);
                        if (per_thread_limit > 0) {
                            double pp = static_cast<double>(playouts) / static_cast<double>(per_thread_limit);
                            if (pp > p) p = pp;
                        }
                        if (p > 1.0) p = 1.0;
                        cfg.progress_ratio->store(p, std::memory_order_relaxed);
                    }
                    if (el >= cfg.time_limit_ms) break;
                } else if (tid == 0 && cfg.progress_ratio && per_thread_limit > 0) {
                    double pp = static_cast<double>(playouts) / static_cast<double>(per_thread_limit);
                    if (pp > 1.0) pp = 1.0;
                    cfg.progress_ratio->store(pp, std::memory_order_relaxed);
                }
            }
            double fscores[N_PLAYERS];
            int root_ci = tree.run_iteration(root_fb, cfg, rng, fscores);
            if (root_ci >= 0 && root_ci < n_root) {
                local_visits[root_ci]++;
                for (int p = 0; p < N_PLAYERS; ++p) local_scores[root_ci][p] += fscores[p];
            }
            playouts++;
        }
        thread_playouts[tid] = playouts;
    };

    if (n_threads == 1) {
        worker_fn(0);
    } else {
        std::vector<std::thread> threads;
        threads.reserve(n_threads);
        for (int t = 0; t < n_threads; ++t) {
            threads.emplace_back(worker_fn, t);
        }
        for (auto& th : threads) th.join();
    }

    int total_playouts = 0;
    for (int t = 0; t < n_threads; ++t) total_playouts += thread_playouts[t];
    int total_nodes = static_cast<int>(std::min<uint32_t>(tree.next_free.load(std::memory_order_relaxed), tree.capacity));

    int best_idx = 0;
    uint32_t max_visits = 0;
    for (int i = 0; i < n_root; ++i) {
        uint32_t vi = tree.arena[1 + i].visits.load(std::memory_order_relaxed);
        if (vi > max_visits) {
            max_visits = vi;
            best_idx = i;
        }
    }
    // Lower-confidence-bound root selection among well-explored moves (prevents picking an over-prioritized move with lower win rate)
    uint32_t min_v_thresh = std::max<uint32_t>(12u, max_visits / 4u);
    double best_lcb = -1e18;
    for (int i = 0; i < n_root; ++i) {
        uint32_t vi = tree.arena[1 + i].visits.load(std::memory_order_relaxed);
        if (vi < min_v_thresh) continue;
        double qi = static_cast<double>(tree.arena[1 + i].value_sum[player_id].load(std::memory_order_relaxed)) * INV_REWARD_SCALE / static_cast<double>(vi);
        double lcb = qi - 0.14 / std::sqrt(static_cast<double>(vi));
        if (lcb > best_lcb) {
            best_lcb = lcb;
            best_idx = i;
        }
    }
    uint32_t best_visits = tree.arena[1 + best_idx].visits.load(std::memory_order_relaxed);
    double best_val = static_cast<double>(tree.arena[1 + best_idx].value_sum[player_id].load(std::memory_order_relaxed)) * INV_REWARD_SCALE;

    uint64_t elapsed = tim() - start_time;
    const auto& best_pl = tbl.placements[root_scored[best_idx].pl_id];
    double best_q = (best_visits > 0) ? (best_val / static_cast<double>(best_visits)) : 0.0;

    double best_exp_scores[N_PLAYERS] = {0.0, 0.0, 0.0, 0.0};
    if (best_visits > 0) {
        for (int t = 0; t < n_threads; ++t) {
            for (int p = 0; p < N_PLAYERS; ++p) best_exp_scores[p] += thread_scores[t][best_idx][p];
        }
        for (int p = 0; p < N_PLAYERS; ++p) {
            best_exp_scores[p] /= static_cast<double>(best_visits);
            if (cfg.live_expected_scores) cfg.live_expected_scores[p].store(best_exp_scores[p], std::memory_order_relaxed);
        }
        if (cfg.live_scores_valid) cfg.live_scores_valid->store(true, std::memory_order_relaxed);
    }

    if (out_stats) {
        out_stats->total_playouts = total_playouts;
        out_stats->total_nodes = total_nodes;
        out_stats->elapsed_ms = elapsed;
        out_stats->root_legal_moves = n_root;
        out_stats->best_visits = static_cast<int>(best_visits);
        out_stats->best_value = best_q;
        for (int p = 0; p < N_PLAYERS; ++p) out_stats->expected_final_scores[p] = best_exp_scores[p];
    }

    if (cfg.verbose) {
        double pps = elapsed > 0 ? (static_cast<double>(total_playouts) * 1000.0 / static_cast<double>(elapsed)) : 0.0;
        std::cerr << "Player " << player_id << " best: mino=" << best_pl.mino_index
                  << " pos=" << best_pl.pos << " size=" << static_cast<int>(best_pl.size)
                  << " visits=" << best_visits << "/" << total_playouts
                  << " value=" << best_q
                  << " legal=" << n_root
                  << " nodes=" << total_nodes
                  << " elapsed=" << elapsed << " ms (" << static_cast<int>(pps) << " playouts/s, " << n_threads << "T)\n";
    }

    if (cfg.live_best_move_packed && !(cfg.cancel_flag && cfg.cancel_flag->load(std::memory_order_relaxed))) {
        int64_t packed = (static_cast<int64_t>(best_pl.pos) << 32) | static_cast<uint32_t>(best_pl.mino_index);
        cfg.live_best_move_packed->store(packed, std::memory_order_relaxed);
    }

    if (cfg.progress_ratio) cfg.progress_ratio->store(1.0, std::memory_order_relaxed);
    return {best_pl.pos, best_pl.mino_index, best_q, static_cast<int>(best_visits)};
}

// Fast 1-ply greedy heuristic player (for reference benchmarking)
inline Move greedy_best_move(const Board& board, int player_id) {
    const auto& tbl = blokus_fast::get_table();
    blokus_fast::FastBoard fb = blokus_fast::FastBoard::from_board(board);
    uint16_t buf[2048];
    int n = fb.generate_legal_placements(player_id, buf, 2048);
    if (n == 0) return {-1, MINO_IDX_PASS, 0.0, 0};
    int best_i = 0;
    float best_s = fb.score_placement(player_id, buf[0]);
    for (int i = 1; i < n; ++i) {
        float s = fb.score_placement(player_id, buf[i]);
        if (s > best_s) {
            best_s = s;
            best_i = i;
        }
    }
    const auto& pl = tbl.placements[buf[best_i]];
    return {pl.pos, pl.mino_index, static_cast<double>(best_s), 1};
}

} // namespace blokus_engine

inline Move get_best_move(Board& board, int player_id, uint64_t time_limit_ms = 3000) {
    blokus_engine::SearchConfig cfg;
    cfg.time_limit_ms = time_limit_ms;
    cfg.num_threads = 0; // use all available hardware threads
    cfg.verbose = true;
    return blokus_engine::search_best_move(board, player_id, cfg);
}
