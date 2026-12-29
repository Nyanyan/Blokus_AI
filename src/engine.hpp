#pragma once

#include "board.hpp"
#include "fast_board.hpp"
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
    double c_puct = 1.60;
    double fpu_reduction = 0.12;
    float prior_temp = 2.8f;
    bool use_smart_playout = true;
    bool verbose = true;
    uint64_t seed = 0;              // 0 = random seed
    std::atomic<double>* progress_ratio = nullptr;
    std::atomic<bool>* cancel_flag = nullptr;
    std::atomic<double>* live_expected_scores = nullptr; // array of N_PLAYERS doubles
    std::atomic<bool>* live_scores_valid = nullptr;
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

struct MNode {
    uint16_t move_id;
    uint8_t player_to_move;
    uint8_t dead_mask;
    uint32_t visits;
    double value_sum[N_PLAYERS];
    float prior;
    uint32_t first_child;
    uint16_t num_children;
    uint8_t is_terminal;
    uint8_t expanded;
};

struct ScoredMove {
    uint16_t pl_id;
    float score;
};

struct WorkerTree {
    std::vector<MNode> arena;
    blokus_fast::FastRng rng;

    WorkerTree(uint64_t seed) : rng(seed) {
        arena.reserve(65536);
    }

    uint32_t alloc_children(int count) {
        uint32_t start = static_cast<uint32_t>(arena.size());
        arena.resize(start + count);
        return start;
    }

    // Advance cur_player past players who cannot move; returns true if terminal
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

    void expand_node(uint32_t node_idx, blokus_fast::FastBoard& fb, const SearchConfig& cfg) {
        uint16_t move_buf[2048];
        int n_moves = 0;
        uint8_t player = arena[node_idx].player_to_move;
        uint8_t dead = arena[node_idx].dead_mask;

        bool term = advance_to_playable(fb, player, dead, move_buf, n_moves);
        arena[node_idx].player_to_move = player;
        arena[node_idx].dead_mask = dead;
        arena[node_idx].expanded = 1;

        if (term || n_moves == 0) {
            arena[node_idx].is_terminal = 1;
            arena[node_idx].num_children = 0;
            arena[node_idx].first_child = 0;
            return;
        }

        // Score all legal moves and compute softmax priors
        std::vector<ScoredMove> scored(n_moves);
        float max_s = -1e9f;
        for (int i = 0; i < n_moves; ++i) {
            float s = fb.score_placement(player, move_buf[i]);
            scored[i] = {move_buf[i], s};
            if (s > max_s) max_s = s;
        }
        std::sort(scored.begin(), scored.end(), [](const ScoredMove& a, const ScoredMove& b) {
            return a.score > b.score;
        });

        float inv_temp = 1.0f / cfg.prior_temp;
        double sum_exp = 0.0;
        std::vector<float> priors(n_moves);
        for (int i = 0; i < n_moves; ++i) {
            float p = std::exp((scored[i].score - max_s) * inv_temp);
            priors[i] = p;
            sum_exp += p;
        }
        float inv_sum = static_cast<float>(1.0 / sum_exp);

        uint32_t fc = alloc_children(n_moves);
        arena[node_idx].first_child = fc;
        arena[node_idx].num_children = static_cast<uint16_t>(n_moves);

        uint8_t next_p = static_cast<uint8_t>((player + 1) & 3);
        for (int i = 0; i < n_moves; ++i) {
            MNode& ch = arena[fc + i];
            ch.move_id = scored[i].pl_id;
            ch.player_to_move = next_p;
            ch.dead_mask = dead;
            ch.visits = 0;
            for (int k = 0; k < N_PLAYERS; ++k) ch.value_sum[k] = 0.0;
            ch.prior = priors[i] * inv_sum;
            ch.first_child = 0;
            ch.num_children = 0;
            ch.is_terminal = 0;
            ch.expanded = 0;
        }
    }

    int run_iteration(const blokus_fast::FastBoard& root_fb, const SearchConfig& cfg, double out_final_scores[N_PLAYERS]) {
        blokus_fast::FastBoard fb = root_fb;
        uint32_t path[128];
        int path_len = 0;

        uint32_t cur = 0;
        path[path_len++] = cur;

        // 1. Selection
        while (arena[cur].expanded && !arena[cur].is_terminal && arena[cur].num_children > 0) {
            const MNode& node = arena[cur];
            uint8_t p = node.player_to_move;
            double sqrt_parent = std::sqrt(static_cast<double>(node.visits) + 1.0);
            double parent_q = (node.visits > 0) ? (node.value_sum[p] / static_cast<double>(node.visits)) : 0.25;
            double fpu = std::max(0.0, parent_q - cfg.fpu_reduction);

            uint32_t best_child = node.first_child;
            double best_score = -1e18;
            uint32_t end = node.first_child + node.num_children;

            for (uint32_t ci = node.first_child; ci < end; ++ci) {
                const MNode& ch = arena[ci];
                double q = (ch.visits > 0) ? (ch.value_sum[p] / static_cast<double>(ch.visits)) : fpu;
                double u = cfg.c_puct * static_cast<double>(ch.prior) * sqrt_parent / (1.0 + static_cast<double>(ch.visits));
                double sc = q + u;
                if (sc > best_score) {
                    best_score = sc;
                    best_child = ci;
                }
            }

            fb.apply_placement(p, arena[best_child].move_id);
            cur = best_child;
            if (path_len < 128) path[path_len++] = cur;
        }

        // 2. Expansion (expand leaf if visited at least once and not terminal)
        if (!arena[cur].expanded && !arena[cur].is_terminal && arena[cur].visits >= 4 && arena.size() < 2000000) {
            expand_node(cur, fb, cfg);
            if (!arena[cur].is_terminal && arena[cur].num_children > 0) {
                // Step into the highest-prior child immediately
                uint32_t best_child = arena[cur].first_child;
                fb.apply_placement(arena[cur].player_to_move, arena[best_child].move_id);
                cur = best_child;
                if (path_len < 128) path[path_len++] = cur;
            }
        }

        // 3. Simulation
        double rewards[N_PLAYERS];
        if (arena[cur].is_terminal) {
            fb.compute_rewards(rewards);
        } else {
            if (cfg.use_smart_playout) {
                fb.smart_playout(arena[cur].player_to_move, rng);
            } else {
                fb.random_playout(arena[cur].player_to_move, rng);
            }
            fb.compute_rewards(rewards);
        }

        for (int p = 0; p < N_PLAYERS; ++p) {
            out_final_scores[p] = -static_cast<double>(fb.remaining_size[p]);
        }

        // 4. Backpropagation (4-player Max^n: update all 4 players' value sums)
        for (int i = 0; i < path_len; ++i) {
            MNode& nd = arena[path[i]];
            nd.visits++;
            for (int p = 0; p < N_PLAYERS; ++p) {
                nd.value_sum[p] += rewards[p];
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
        if (n_root == 0) return {-1, MINO_IDX_PASS, 0.0, 0};
        const auto& pl = tbl.placements[root_buf[0]];
        return {pl.pos, pl.mino_index, 1.0, 1};
    }

    // Pre-sort root moves and compute root priors identically across threads
    std::vector<ScoredMove> root_scored(n_root);
    float max_s = -1e9f;
    for (int i = 0; i < n_root; ++i) {
        float s = root_fb.score_placement(player_id, root_buf[i]);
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

    uint64_t base_seed = cfg.seed ? cfg.seed : (start_time ^ 0x517cc1b727220a95ULL);
    std::vector<std::vector<uint32_t>> thread_visits(n_threads, std::vector<uint32_t>(n_root, 0));
    std::vector<std::vector<double>> thread_values(n_threads, std::vector<double>(n_root, 0.0));
    std::vector<std::vector<std::array<double, N_PLAYERS>>> thread_scores(
        n_threads, std::vector<std::array<double, N_PLAYERS>>(n_root, {0.0, 0.0, 0.0, 0.0}));
    std::vector<int> thread_playouts(n_threads, 0);
    std::vector<int> thread_nodes(n_threads, 0);

    int per_thread_limit = (cfg.max_playouts > 0) ? ((cfg.max_playouts + n_threads - 1) / n_threads) : 0;

    auto worker_fn = [&](int tid) {
        WorkerTree tree(base_seed + static_cast<uint64_t>(tid + 1) * 0x9e3779b97f4a7c15ULL);
        // Initialize root + root children identically
        tree.arena.resize(1 + n_root);
        MNode& root = tree.arena[0];
        root.move_id = blokus_fast::PLACEMENT_PASS;
        root.player_to_move = static_cast<uint8_t>(player_id);
        root.dead_mask = 0;
        root.visits = 0;
        for (int k = 0; k < N_PLAYERS; ++k) root.value_sum[k] = 0.0;
        root.prior = 1.0f;
        root.first_child = 1;
        root.num_children = static_cast<uint16_t>(n_root);
        root.is_terminal = 0;
        root.expanded = 1;

        uint8_t next_p = static_cast<uint8_t>((player_id + 1) & 3);
        for (int i = 0; i < n_root; ++i) {
            MNode& ch = tree.arena[1 + i];
            ch.move_id = root_scored[i].pl_id;
            ch.player_to_move = next_p;
            ch.dead_mask = 0;
            ch.visits = 0;
            for (int k = 0; k < N_PLAYERS; ++k) ch.value_sum[k] = 0.0;
            ch.prior = root_priors[i];
            ch.first_child = 0;
            ch.num_children = 0;
            ch.is_terminal = 0;
            ch.expanded = 0;
        }

        auto& local_scores = thread_scores[tid];
        int playouts = 0;
        while (true) {
            if (per_thread_limit > 0 && playouts >= per_thread_limit) break;
            if ((playouts & 15) == 0) {
                if (cfg.cancel_flag && cfg.cancel_flag->load(std::memory_order_relaxed)) break;
                if (tid == 0 && cfg.live_expected_scores && playouts > 0 && (playouts & 63) == 0) {
                    int best_ci = 0;
                    for (int i = 1; i < n_root; ++i) {
                        if (tree.arena[1 + i].visits > tree.arena[1 + best_ci].visits) best_ci = i;
                    }
                    uint32_t bv = tree.arena[1 + best_ci].visits;
                    if (bv > 0) {
                        for (int p = 0; p < N_PLAYERS; ++p) {
                            cfg.live_expected_scores[p].store(local_scores[best_ci][p] / static_cast<double>(bv), std::memory_order_relaxed);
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
            int root_ci = tree.run_iteration(root_fb, cfg, fscores);
            if (root_ci >= 0 && root_ci < n_root) {
                for (int p = 0; p < N_PLAYERS; ++p) local_scores[root_ci][p] += fscores[p];
            }
            playouts++;
        }

        for (int i = 0; i < n_root; ++i) {
            thread_visits[tid][i] = tree.arena[1 + i].visits;
            thread_values[tid][i] = tree.arena[1 + i].value_sum[player_id];
        }
        thread_playouts[tid] = playouts;
        thread_nodes[tid] = static_cast<int>(tree.arena.size());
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

    // Aggregate across all threads
    std::vector<uint32_t> agg_visits(n_root, 0);
    std::vector<double> agg_values(n_root, 0.0);
    std::vector<std::array<double, N_PLAYERS>> agg_scores(n_root, {0.0, 0.0, 0.0, 0.0});
    int total_playouts = 0;
    int total_nodes = 0;
    for (int t = 0; t < n_threads; ++t) {
        total_playouts += thread_playouts[t];
        total_nodes += thread_nodes[t];
        for (int i = 0; i < n_root; ++i) {
            agg_visits[i] += thread_visits[t][i];
            agg_values[i] += thread_values[t][i];
            for (int p = 0; p < N_PLAYERS; ++p) agg_scores[i][p] += thread_scores[t][i][p];
        }
    }

    int best_idx = 0;
    for (int i = 1; i < n_root; ++i) {
        if (agg_visits[i] > agg_visits[best_idx]) {
            best_idx = i;
        } else if (agg_visits[i] == agg_visits[best_idx] && agg_visits[i] > 0) {
            double q_i = agg_values[i] / agg_visits[i];
            double q_b = agg_values[best_idx] / agg_visits[best_idx];
            if (q_i > q_b) best_idx = i;
        }
    }

    uint64_t elapsed = tim() - start_time;
    const auto& best_pl = tbl.placements[root_scored[best_idx].pl_id];
    double best_q = agg_visits[best_idx] > 0 ? (agg_values[best_idx] / agg_visits[best_idx]) : 0.0;

    double best_exp_scores[N_PLAYERS] = {0.0, 0.0, 0.0, 0.0};
    if (agg_visits[best_idx] > 0) {
        for (int p = 0; p < N_PLAYERS; ++p) {
            best_exp_scores[p] = agg_scores[best_idx][p] / static_cast<double>(agg_visits[best_idx]);
            if (cfg.live_expected_scores) cfg.live_expected_scores[p].store(best_exp_scores[p], std::memory_order_relaxed);
        }
        if (cfg.live_scores_valid) cfg.live_scores_valid->store(true, std::memory_order_relaxed);
    }

    if (out_stats) {
        out_stats->total_playouts = total_playouts;
        out_stats->total_nodes = total_nodes;
        out_stats->elapsed_ms = elapsed;
        out_stats->root_legal_moves = n_root;
        out_stats->best_visits = static_cast<int>(agg_visits[best_idx]);
        out_stats->best_value = best_q;
        for (int p = 0; p < N_PLAYERS; ++p) out_stats->expected_final_scores[p] = best_exp_scores[p];
    }

    if (cfg.verbose) {
        double pps = elapsed > 0 ? (static_cast<double>(total_playouts) * 1000.0 / static_cast<double>(elapsed)) : 0.0;
        std::cerr << "Player " << player_id << " best: mino=" << best_pl.mino_index
                  << " pos=" << best_pl.pos << " size=" << static_cast<int>(best_pl.size)
                  << " visits=" << agg_visits[best_idx] << "/" << total_playouts
                  << " value=" << best_q
                  << " legal=" << n_root
                  << " nodes=" << total_nodes
                  << " elapsed=" << elapsed << " ms (" << static_cast<int>(pps) << " playouts/s, " << n_threads << "T)\n";
    }

    if (cfg.progress_ratio) cfg.progress_ratio->store(1.0, std::memory_order_relaxed);
    return {best_pl.pos, best_pl.mino_index, best_q, static_cast<int>(agg_visits[best_idx])};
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