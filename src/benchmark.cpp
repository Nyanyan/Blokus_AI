#include "engine.hpp"
#include <iostream>
#include <iomanip>
#include <string>
#include <vector>
#include <thread>
#include <mutex>
#include <atomic>
#include <cmath>
#include <cstring>

// Frozen original MCTS algorithm (commit 8c48d66) for fair head-to-head comparison.
// Only change: configurable time_limit_ms / num_threads and thread_local RNG to avoid UB crash.
namespace blokus_old_baseline {

inline Move old_random_move(Board& b, int player_id, blokus_fast::FastRng& rng) {
    Player& player = b.players[player_id];
    std::vector<Move> legal_moves = b.generate_legal_moves(player_id, player.is_first_move);
    if (legal_moves.empty()) return {-1, MINO_IDX_PASS, 0.0, 0};
    return legal_moves[rng.next_u32(static_cast<uint32_t>(legal_moves.size()))];
}

inline void old_random_playout(Board& b, int start_player_id, blokus_fast::FastRng& rng) {
    int current_player = start_player_id;
    int consecutive_passes = 0;
    while (consecutive_passes < N_PLAYERS) {
        Move move = old_random_move(b, current_player, rng);
        if (move.mino_index == MINO_IDX_PASS) {
            consecutive_passes++;
        } else {
            b.put_mino(current_player, move);
            consecutive_passes = 0;
        }
        current_player = (current_player + 1) % N_PLAYERS;
    }
}

struct OldNode {
    Board board;
    int current_player_id;
    int target_player_id;
    Move move;
    OldNode* parent;
    std::vector<std::unique_ptr<OldNode>> children;
    std::atomic<int> visit_count;
    std::atomic<double> total_value;
    std::vector<Move> untried_moves;
    std::mutex node_mutex;

    OldNode(const Board& b, int current_pid, int target_pid, OldNode* p = nullptr, Move m = {-1, MINO_IDX_PASS, 0.0, 0})
        : board(b), current_player_id(current_pid), target_player_id(target_pid), move(m),
          parent(p), visit_count(0), total_value(0.0) {
        Player& player = board.players[current_player_id];
        untried_moves = board.generate_legal_moves(current_player_id, player.is_first_move);
        if (untried_moves.empty()) {
            untried_moves.push_back({-1, MINO_IDX_PASS, 0.0, 0});
        }
    }

    double ucb1(double exploration_param = 1.41) const {
        int visits = visit_count.load();
        if (visits == 0) return std::numeric_limits<double>::infinity();
        double total = total_value.load();
        double exploitation = total / visits;
        double exploration = exploration_param * std::sqrt(std::log(std::max(1, parent->visit_count.load())) / visits);
        return exploitation + exploration;
    }

    bool is_terminal() {
        for (int i = 0; i < N_PLAYERS; ++i) {
            const Player& player = board.players[i];
            std::vector<Move> legal_moves = board.generate_legal_moves(i, player.is_first_move);
            if (!legal_moves.empty()) return false;
        }
        return true;
    }
};

inline Move get_best_move_old(const Board& board, int player_id, uint64_t time_limit_ms, int num_threads, uint64_t seed, int* out_playouts = nullptr) {
    const double exploration_param = 1.41;
    uint64_t start_time = tim();
    auto root_ptr = std::make_unique<OldNode>(board, player_id, player_id);
    OldNode* root = root_ptr.get();

    if (root->untried_moves.size() == 1 && root->untried_moves[0].mino_index == MINO_IDX_PASS) {
        if (out_playouts) *out_playouts = 0;
        return {-1, MINO_IDX_PASS, 0.0, 0};
    }

    std::atomic<int> total_playouts(0);
    std::atomic<bool> should_stop(false);

    auto search_thread = [&](int tid) {
        blokus_fast::FastRng rng(seed + static_cast<uint64_t>(tid + 1) * 0x9e3779b97f4a7c15ULL);
        while (!should_stop.load()) {
            if (tim() - start_time >= time_limit_ms) {
                should_stop.store(true);
                break;
            }
            OldNode* node = root;
            while (true) {
                if (node->is_terminal()) break;
                std::lock_guard<std::mutex> lock(node->node_mutex);
                if (!node->untried_moves.empty() || node->children.empty()) break;
                OldNode* best_child = nullptr;
                double best_ucb = -std::numeric_limits<double>::infinity();
                for (auto& child : node->children) {
                    double ucb = child->ucb1(exploration_param);
                    if (ucb > best_ucb) {
                        best_ucb = ucb;
                        best_child = child.get();
                    }
                }
                node = best_child;
            }

            OldNode* new_node = nullptr;
            {
                std::lock_guard<std::mutex> lock(node->node_mutex);
                if (!node->untried_moves.empty() && !node->is_terminal()) {
                    Move move = node->untried_moves.back();
                    node->untried_moves.pop_back();
                    Board new_board = node->board;
                    if (move.mino_index != MINO_IDX_PASS) {
                        new_board.put_mino(node->current_player_id, move);
                    }
                    int next_player = (node->current_player_id + 1) % N_PLAYERS;
                    node->children.push_back(std::make_unique<OldNode>(new_board, next_player, player_id, node, move));
                    new_node = node->children.back().get();
                }
            }
            if (new_node != nullptr) node = new_node;

            Board sim_board = node->board;
            old_random_playout(sim_board, node->current_player_id, rng);
            double score = sim_board.calculate_mcts_score(player_id);

            while (node != nullptr) {
                node->visit_count.fetch_add(1);
                double old_val = node->total_value.load();
                while (!node->total_value.compare_exchange_weak(old_val, old_val + score)) {}
                node = node->parent;
            }
            total_playouts.fetch_add(1);
        }
    };

    if (num_threads <= 1) {
        search_thread(0);
    } else {
        std::vector<std::thread> threads;
        for (int t = 0; t < num_threads; ++t) threads.emplace_back(search_thread, t);
        for (auto& th : threads) th.join();
    }

    if (out_playouts) *out_playouts = total_playouts.load();

    OldNode* best_child = nullptr;
    int max_visits = -1;
    for (auto& child : root->children) {
        int visits = child->visit_count.load();
        if (visits > max_visits) {
            max_visits = visits;
            best_child = child.get();
        }
    }
    if (best_child == nullptr) {
        // Fallback if time ran out before expanding any child
        return root->untried_moves[0];
    }
    return best_child->move;
}

} // namespace blokus_old_baseline

enum class AgentType {
    NEW_MCTS,
    NEW_RANDPO,
    OLD_MCTS,
    GREEDY,
    RANDOM
};

std::string agent_name(AgentType t) {
    switch (t) {
        case AgentType::NEW_MCTS: return "new";
        case AgentType::NEW_RANDPO: return "new_randpo";
        case AgentType::OLD_MCTS: return "old";
        case AgentType::GREEDY: return "greedy";
        case AgentType::RANDOM: return "random";
    }
    return "unknown";
}

AgentType parse_agent(const std::string& s) {
    if (s == "new") return AgentType::NEW_MCTS;
    if (s == "new_randpo") return AgentType::NEW_RANDPO;
    if (s == "old") return AgentType::OLD_MCTS;
    if (s == "greedy") return AgentType::GREEDY;
    if (s == "random") return AgentType::RANDOM;
    std::cerr << "Unknown agent type: " << s << "\n";
    std::exit(1);
}

struct AgentStats {
    int games = 0;
    int sole_first = 0;
    int tied_first = 0;
    double win_points = 0.0;
    double win_points_sq = 0.0;
    double rank_sum = 0.0;
    double score_sum = 0.0;
    double score_sq_sum = 0.0;
    double margin_sum = 0.0;
    double margin_sq_sum = 0.0;
    int64_t total_moves = 0;
    int64_t total_playouts = 0;
    int64_t total_time_ms = 0;
};

struct GameResult {
    int scores[N_PLAYERS];
    int64_t moves[N_PLAYERS];
    int64_t playouts[N_PLAYERS];
    int64_t time_ms[N_PLAYERS];
};

GameResult play_single_game(const AgentType seats[N_PLAYERS], uint64_t time_limit_ms, int threads_per_ai, uint64_t game_seed) {
    Board board;
    blokus_fast::FastRng rng(game_seed);
    GameResult res{};
    int cur = 0;
    int consec_pass = 0;
    int ply = 0;

    while (consec_pass < N_PLAYERS) {
        Move mv{-1, MINO_IDX_PASS, 0.0, 0};
        uint64_t t0 = tim();
        int playouts = 0;
        uint64_t move_seed = game_seed ^ (static_cast<uint64_t>(ply + 1) * 0x9e3779b97f4a7c15ULL);

        switch (seats[cur]) {
            case AgentType::NEW_MCTS: {
                blokus_engine::SearchConfig cfg;
                cfg.time_limit_ms = time_limit_ms;
                cfg.num_threads = threads_per_ai;
                cfg.use_smart_playout = true;
                cfg.verbose = false;
                cfg.seed = move_seed;
                blokus_engine::SearchStats st;
                mv = blokus_engine::search_best_move(board, cur, cfg, &st);
                playouts = st.total_playouts;
                break;
            }
            case AgentType::NEW_RANDPO: {
                blokus_engine::SearchConfig cfg;
                cfg.time_limit_ms = time_limit_ms;
                cfg.num_threads = threads_per_ai;
                cfg.use_smart_playout = false;
                cfg.verbose = false;
                cfg.seed = move_seed;
                blokus_engine::SearchStats st;
                mv = blokus_engine::search_best_move(board, cur, cfg, &st);
                playouts = st.total_playouts;
                break;
            }
            case AgentType::OLD_MCTS: {
                mv = blokus_old_baseline::get_best_move_old(board, cur, time_limit_ms, threads_per_ai, move_seed, &playouts);
                break;
            }
            case AgentType::GREEDY: {
                mv = blokus_engine::greedy_best_move(board, cur);
                break;
            }
            case AgentType::RANDOM: {
                blokus_fast::FastBoard fb = blokus_fast::FastBoard::from_board(board);
                uint16_t buf[2048];
                int n = fb.generate_legal_placements(cur, buf, 2048);
                if (n > 0) {
                    const auto& pl = blokus_fast::get_table().placements[buf[rng.next_u32(static_cast<uint32_t>(n))]];
                    mv = {pl.pos, pl.mino_index, 0.0, 0};
                }
                break;
            }
        }
        uint64_t dt = tim() - t0;

        if (mv.mino_index == MINO_IDX_PASS) {
            consec_pass++;
        } else {
            board.put_mino(cur, mv);
            res.moves[cur]++;
            res.playouts[cur] += playouts;
            res.time_ms[cur] += static_cast<int64_t>(dt);
            consec_pass = 0;
        }
        cur = (cur + 1) % N_PLAYERS;
        ply++;
    }

    for (int p = 0; p < N_PLAYERS; ++p) {
        res.scores[p] = board.calculate_score(p);
    }
    return res;
}

void record_seat_stats(AgentStats& st, const GameResult& gr, int seat) {
    int my_score = gr.scores[seat];
    int max_score = -1000;
    int best_other = -1000;
    int higher = 0;
    int equal = 0;
    for (int p = 0; p < N_PLAYERS; ++p) {
        if (gr.scores[p] > max_score) max_score = gr.scores[p];
        if (p != seat && gr.scores[p] > best_other) best_other = gr.scores[p];
        if (gr.scores[p] > my_score) higher++;
        else if (gr.scores[p] == my_score) equal++;
    }
    double rank = 1.0 + higher + 0.5 * (equal - 1);
    double wp = 0.0;
    if (my_score == max_score) {
        if (equal == 1) st.sole_first++;
        else st.tied_first++;
        wp = 1.0 / static_cast<double>(equal);
    }
    double margin = static_cast<double>(my_score - best_other);

    st.games++;
    st.win_points += wp;
    st.win_points_sq += wp * wp;
    st.rank_sum += rank;
    st.score_sum += my_score;
    st.score_sq_sum += static_cast<double>(my_score) * my_score;
    st.margin_sum += margin;
    st.margin_sq_sum += margin * margin;
    st.total_moves += gr.moves[seat];
    st.total_playouts += gr.playouts[seat];
    st.total_time_ms += gr.time_ms[seat];
}

void print_stats_row(const std::string& label, const AgentStats& st) {
    double n = static_cast<double>(st.games);
    double wr = st.win_points / n;
    double wr_var = std::max(0.0, (st.win_points_sq / n) - wr * wr);
    double wr_ci95 = 1.96 * std::sqrt(wr_var / n);

    double avg_rank = st.rank_sum / n;
    double avg_score = st.score_sum / n;
    double avg_margin = st.margin_sum / n;
    double m_var = std::max(0.0, (st.margin_sq_sum / n) - avg_margin * avg_margin);
    double m_ci95 = 1.96 * std::sqrt(m_var / n);

    double avg_po = st.total_moves > 0 ? static_cast<double>(st.total_playouts) / st.total_moves : 0.0;
    double pps = st.total_time_ms > 0 ? static_cast<double>(st.total_playouts) * 1000.0 / st.total_time_ms : 0.0;

    std::cout << std::left << std::setw(14) << label
              << " | N=" << std::setw(3) << st.games
              << " | 1st=" << std::fixed << std::setprecision(1) << std::setw(5) << (wr * 100.0) << "% +/-" << std::setw(4) << (wr_ci95 * 100.0) << "%"
              << " (sole=" << st.sole_first << ",tie=" << st.tied_first << ")"
              << " | rank=" << std::setprecision(2) << avg_rank
              << " | score=" << std::setprecision(2) << std::setw(6) << avg_score
              << " | margin=" << std::showpos << std::setprecision(2) << std::setw(6) << avg_margin << std::noshowpos << " +/-" << std::setw(4) << m_ci95
              << " | po/mv=" << std::setprecision(0) << std::setw(6) << avg_po
              << " (" << std::setw(6) << pps << " po/s)\n";
}

int main(int argc, char** argv) {
    // Usage: benchmark <agentA> <agentB> <mode: 1v3|2v2> <sets> <time_ms> <threads_per_ai> <parallel_games>
    std::string a_str = (argc > 1) ? argv[1] : "new";
    std::string b_str = (argc > 2) ? argv[2] : "old";
    std::string mode = (argc > 3) ? argv[3] : "1v3";
    int sets = (argc > 4) ? std::atoi(argv[4]) : 8; // 1 set = 4 seat-rotated games
    uint64_t time_ms = (argc > 5) ? static_cast<uint64_t>(std::atoll(argv[5])) : 200;
    int threads_per_ai = (argc > 6) ? std::atoi(argv[6]) : 1;
    int parallel_games = (argc > 7) ? std::atoi(argv[7]) : 8;

    init_unique_minos();
    init_all_minos();
    blokus_fast::get_table();

    AgentType agentA = parse_agent(a_str);
    AgentType agentB = parse_agent(b_str);
    int total_games = sets * 4;

    std::cout << "=== Blokus AI Quantitative Benchmark ===\n";
    std::cout << "Matchup: " << a_str << " vs " << b_str << " (" << mode << "), "
              << sets << " sets x 4 seats = " << total_games << " games, "
              << time_ms << " ms/move, " << threads_per_ai << "T/AI, "
              << parallel_games << " concurrent games\n";

    std::atomic<int> next_game(0);
    std::mutex stats_mutex;
    AgentStats statsA, statsB;
    uint64_t t_all = tim();

    auto worker = [&]() {
        while (true) {
            int g = next_game.fetch_add(1);
            if (g >= total_games) break;
            int rot = g % 4;
            AgentType seats[N_PLAYERS];
            if (mode == "1v3") {
                for (int p = 0; p < N_PLAYERS; ++p) seats[p] = (p == rot) ? agentA : agentB;
            } else {
                // 2v2 alternating seats: (0,2) vs (1,3), rotated by rot
                for (int p = 0; p < N_PLAYERS; ++p) seats[p] = (((p + rot) & 1) == 0) ? agentA : agentB;
            }
            uint64_t seed = 20261229000ULL + static_cast<uint64_t>(g + 1) * 1000003ULL;
            GameResult gr = play_single_game(seats, time_ms, threads_per_ai, seed);

            std::lock_guard<std::mutex> lock(stats_mutex);
            for (int p = 0; p < N_PLAYERS; ++p) {
                if (seats[p] == agentA) record_seat_stats(statsA, gr, p);
                else record_seat_stats(statsB, gr, p);
            }
        }
    };

    std::vector<std::thread> workers;
    int nw = std::max(1, std::min(parallel_games, total_games));
    for (int i = 0; i < nw; ++i) workers.emplace_back(worker);
    for (auto& w : workers) w.join();

    uint64_t elapsed_all = tim() - t_all;
    print_stats_row(a_str + " (target)", statsA);
    print_stats_row(b_str + " (opp)", statsB);
    std::cout << "Total wall time: " << (elapsed_all / 1000.0) << " s\n\n";
    return 0;
}