#include <random>
#include <algorithm>
#include <unordered_set>
#include "mino.hpp"

struct Player {
    std::vector<Mino> minos;
    int remaining_mino_size;
    bool is_first_move = true;

    Player() {
        minos = all_minos;
        remaining_mino_size = 0;
        for (const auto &mino: unique_minos) {
            remaining_mino_size += mino.size;
        }
        is_first_move = true;
    }
};

constexpr int MINO_IDX_PASS = -1;

struct Move {
    int pos; // 左シフト数
    int mino_index;
    double mcts_score;
    int n_tried;
};

constexpr int CELL_EMPTY = -1;
constexpr int N_PLAYERS = 4;
constexpr double WIN_SCORE_BONUS = 10000.0;

struct Board {
    std::bitset<BOARD_BIT_SIZE> cells[N_PLAYERS];
    std::bitset<BOARD_BIT_SIZE> silhouette; // すべてのプレイヤーの石が置かれている部分のビット集合
    Player players[N_PLAYERS];
    std::vector<std::vector<Move>> history;
    
    Board() {
        for (int i = 0; i < N_PLAYERS; ++i) {
            cells[i].reset();
        }
        history.clear();
        history.resize(N_PLAYERS);
        for (int i = 0; i < N_PLAYERS; ++i) {
            players[i] = Player();
        }
    }

    inline bool puttable_first(const Mino& mino, int pos, int player_id) {
        // 最初のミノを pos に置けるか判定する関数
        // minoのCNRが盤面の隅に来ること、minoのFILがすべて空であることが条件。

        // 各プレイヤーの開始位置（四隅）のインデックス
        static const int corner_indices[4] = {
            0,                                      // プレイヤー0: 左上
            BOARD_SIZE + 1,                         // プレイヤー1: 右上
            (BOARD_SIZE + 1) * BOARD_WITH_WALL_SIZE + BOARD_SIZE + 1,  // プレイヤー2: 右下
            (BOARD_SIZE + 1) * BOARD_WITH_WALL_SIZE  // プレイヤー3: 左下
        };

        // if (player_id != 0) {
        //     std::cerr << corner.to_string() << std::endl;
        // }

        // シフトと範囲チェックを同時に実行（shiftable_leftの内容を統合）
        const std::bitset<BOARD_BIT_SIZE>& fil = mino.mino[FIL_IDX];
        std::bitset<BOARD_BIT_SIZE> shifted_fil = fil << pos;
        
        // 範囲外チェック（shiftable_leftの代替）
        if ((shifted_fil & BOARD_MASK).count() != fil.count()) {
            // if (player_id != 0) {
            //     std::cerr << "not shiftable " << pos << std::endl;
            //     print_mino(mino);
            // }
            return false;
        }
        
        if ((shifted_fil & silhouette).any()) { // 既存の石と被っている
            // if (player_id != 0) {
            //     std::cerr << "overlap with existing stones" << std::endl;
            // }
            return false;
        }
        
        // 盤の隅(壁内)にCNRが来ているかチェック
        if (!(mino.mino[CNR_IDX] << pos)[corner_indices[player_id]]) {
            // if (player_id != 0) {
            //     std::cerr << "corner not covered" << std::endl;
            // }
            return false;
        }
        
        return true;
    }

    inline bool puttable(const Mino& mino, int pos, int player_id) {
        // ミノを pos に置けるか判定する関数
        // minoのCNRに1つ以上自分の色があること、minoのすべてのEDGに自分の色がないこと、minoのFILがすべてCELL_EMPTYであることが条件。
        
        // 全てのシフト演算を先に実行（CPU並列化の可能性）
        const std::bitset<BOARD_BIT_SIZE>& fil = mino.mino[FIL_IDX];
        std::bitset<BOARD_BIT_SIZE> shifted_fil = fil << pos;
        
        // 範囲外チェック（shiftable_leftの代替）- count()は重いが必要
        if ((shifted_fil & BOARD_MASK).count() != fil.count()) {
            return false;
        }
        
        if ((shifted_fil & silhouette).any()) { // 既存の石と被っている
            return false;
        }
        
        // player_cellsを一度だけ参照
        const std::bitset<BOARD_BIT_SIZE>& player_cells = cells[player_id];
        
        // EDGチェック（失敗しやすいので先に）
        if (((mino.mino[EDG_IDX] << pos) & player_cells).any()) {
            return false;
        }
        
        // CNRチェック（最後に）
        if (((mino.mino[CNR_IDX] << pos) & player_cells).none()) {
            return false;
        }
        
        return true;
    }

    std::vector<Move> generate_legal_moves(int player_id, bool is_first_move) {
        std::vector<Move> legal_moves;
        legal_moves.reserve(500); // 事前にメモリ確保
        Player& player = players[player_id];

        std::vector<int> player_bits;
        if (!is_first_move) {
            player_bits.reserve(100); // 事前にメモリ確保
            const std::bitset<BOARD_BIT_SIZE>& player_cells = cells[player_id];
            // ビット演算で高速化
            for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
                if (player_cells[bit_pos]) {
                    player_bits.push_back(bit_pos);
                }
            }
        }
        // std::cerr << "player bits" << std::endl;
        // for (int bit : player_bits) {
        //     std::cerr << bit << " ";
        // }
        // std::cerr << "\n";
        
        const std::vector<Mino>& minos = player.minos;
        const size_t minos_size = minos.size();
        
        for (size_t mino_index = 0; mino_index < minos_size; ++mino_index) {
            const Mino& mino = minos[mino_index];
            if (!mino.usable) {
                continue;
            }
            
            if (is_first_move) {
                // 初手の場合は全位置をチェック（shiftable_leftチェックはputtable_first内で実施）
                for (int pos = 0; pos < BOARD_BIT_SIZE; ++pos) {
                    if (puttable_first(mino, pos, player_id)) {
                        legal_moves.push_back({pos, static_cast<int>(mino_index), 0.0, 0});
                    }
                }
            } else {
                const std::vector<int>& corner_bits = all_minos_corner_bits[mino_index];
                const size_t player_bits_size = player_bits.size();
                const size_t corner_bits_size = corner_bits.size();
                
                // for (int bit : corner_bits) {
                //     std::cerr << bit << " ";
                // }
                // std::cerr << "\n";
                
                // 重複を避けるためのvectorとソート（unordered_setより高速）
                std::vector<int> possible_positions;
                possible_positions.reserve(player_bits_size * corner_bits_size);
                
                // すべてのiとjに対してplayer_bits[i] - corner_bits[j]が0以上であるときpossible_positionsに追加
                for (size_t i = 0; i < player_bits_size; ++i) {
                    const int player_bit = player_bits[i];
                    for (size_t j = 0; j < corner_bits_size; ++j) {
                        int pos = player_bit - corner_bits[j];
                        if (pos >= 0) {
                            possible_positions.push_back(pos);
                        }
                    }
                }
                // std::cerr << possible_positions.size() << std::endl;
                
                // ソートして重複除去
                std::sort(possible_positions.begin(), possible_positions.end());
                auto last = std::unique(possible_positions.begin(), possible_positions.end());
                possible_positions.erase(last, possible_positions.end());
                
                // 各候補位置をチェック
                for (int pos : possible_positions) {
                    if (puttable(mino, pos, player_id)) {
                        legal_moves.push_back({pos, static_cast<int>(mino_index), 0.0, 0});
                    }
                }
            }

            // debugging...　DO NOT REMOVE
            // for (int pos = 0; pos <= BOARD_BIT_SIZE; ++pos) {
            //     if (is_first_move) {
            //         if (puttable_first(mino, pos, player_id)) {
            //             // legal_movesにposが入っているかチェック。入ってなかったらエラーの表示をする
            //             bool found = false;
            //             for (const auto& move : legal_moves) {
            //                 if (move.pos == pos && move.mino_index == static_cast<int>(mino_index)) {
            //                     found = true;
            //                     break;
            //                 }
            //             }
            //             if (!found) {
            //                 std::cerr << "ERROR: pos " << pos << " with mino " << mino_index << " is puttable but not in legal_moves (first_move)\n";
            //             }
            //         }
            //     } else {
            //         if (puttable(mino, pos, player_id)) {
            //             // legal_movesにposが入っているかチェック。入ってなかったらエラーの表示をする
            //             bool found = false;
            //             for (const auto& move : legal_moves) {
            //                 if (move.pos == pos && move.mino_index == static_cast<int>(mino_index)) {
            //                     found = true;
            //                     break;
            //                 }
            //             }
            //             if (!found) {
            //                 std::cerr << "ERROR: pos " << pos << " with mino " << mino_index << " is puttable but not in legal_moves\n";
            //             }
            //         }
            //     }
            // }
        }
        // std::cerr << legal_moves.size() << " legal moves generated for Player " << player_id << (is_first_move ? " (first move)" : "") << ".\n";
        return legal_moves;
    }

    void put_mino(int player_id, const Move& move) {
        Player& player = players[player_id];
        Mino& mino = player.minos[move.mino_index];
        
        // ミノを盤面に配置（一時変数を削減）
        const std::bitset<BOARD_BIT_SIZE> shifted_mino = mino.mino[FIL_IDX] << move.pos;
        cells[player_id] |= shifted_mino;
        silhouette |= shifted_mino;

        // 使用したミノとそのfamilyの全てを使用不可にする
        const std::vector<int>& families = mino.families;
        std::vector<Mino>& minos = player.minos;
        for (size_t i = 0, n = families.size(); i < n; ++i) {
            minos[families[i]].usable = false;
        }
        
        // remaining_mino_sizeを更新
        player.remaining_mino_size -= mino.size;
        
        // 履歴に追加
        history[player_id].push_back(move);
        
        // 初手フラグを更新
        player.is_first_move = false;
    }

    void print_board() {
        for (int i = 0; i < BOARD_SIZE + 2; ++i) {
            std::cerr << "_";
        }
        std::cout << "\n";
        for (int i = 1; i < BOARD_SIZE + 1; ++i) {
            std::cerr << "|";
            for (int j = 1; j < BOARD_SIZE + 1; ++j) {
                int pos = i * BOARD_WITH_WALL_SIZE + j;
                int player_at_pos = -1;
                
                for (int p = 0; p < N_PLAYERS; ++p) {
                    if (cells[p][pos]) {
                        player_at_pos = p;
                        break;
                    }
                }
                
                if (player_at_pos == -1) {
                    std::cout << " ";
                } else {
                    std::cout << player_at_pos;
                }
            }
            std::cerr << "|";
            std::cout << "\n";
        }
        for (int i = 0; i < BOARD_SIZE + 2; ++i) {
            std::cerr << "`";
        }
        std::cout << "\n";
    }

    void print_move(int player_id, const Move& move) {
        std::cout << "Player " << player_id << " places mino " << move.mino_index << " at " << move.pos << "\n";
        print_mino(players[player_id].minos[move.mino_index]);
    }

    int calculate_score(int player_id) {
        Player& player = players[player_id];
        return -player.remaining_mino_size;
    }

    double calculate_mcts_score(int player_id) {
        std::vector<int> scores_sorted;
        int player_score;
        for (int i = 0; i < N_PLAYERS; ++i) {
            int score = calculate_score(i);
            scores_sorted.push_back(score);
            if (i == player_id) {
                player_score = score;
            }
        }
        std::sort(scores_sorted.begin(), scores_sorted.end(), std::greater<int>());
        double score;
        if (player_score == scores_sorted[0]) {
            int second_diff = scores_sorted[0] - scores_sorted[1];
            score = static_cast<double>(player_score) + second_diff; // スコア+2位との差分
        } else {
            int diff = scores_sorted[0] - player_score; // 1位との差分
            score = static_cast<double>(player_score) - diff; // スコア-1位との差分
        }
        // if (player_score == scores_sorted[0] && player_score > scores_sorted[1]) { // 単独1位
        //     int second_diff = scores_sorted[0] - scores_sorted[1];
        //     score = static_cast<double>(player_score) + WIN_SCORE_BONUS - second_diff; // スコア+ボーナス-2位との差分
        // } else if (player_score == scores_sorted[0] && player_score == scores_sorted[1]) { // 1位タイ
        //     int tie_count = std::count(scores_sorted.begin(), scores_sorted.end(), player_score);
        //     score = static_cast<double>(player_score) + WIN_SCORE_BONUS / tie_count; // スコア+ボーナス/タイ人数
        // } else { // 2位以降
        //     int diff = scores_sorted[0] - player_score; // 1位との差分
        //     score = static_cast<double>(player_score) - diff; // スコア-1位との差分
        // }
        return score;
    }

    void print_scores() {
        for (int i = 0; i < N_PLAYERS; ++i) {
            int score = calculate_score(i);
            std::cout << "Player " << i << " score: " << score << "\n";
        }
    }

    Move get_random_move(int player_id) {
        // staticで乱数生成器を再利用（大幅な高速化）
        thread_local std::mt19937 gen(std::random_device{}());
        
        Player& player = players[player_id];
        std::vector<Move> legal_moves = generate_legal_moves(player_id, player.is_first_move);
        
        if (legal_moves.empty()) {
            return {-1, -1, MINO_IDX_PASS}; // パス
        }
        
        std::uniform_int_distribution<> dis(0, legal_moves.size() - 1);
        int move_idx = dis(gen);
        
        return legal_moves[move_idx];
    }

    void random_playout(int start_player_id) {
        // start_player_idからランダムにゲームを進行させる関数
        int current_player = start_player_id;
        int consecutive_passes = 0;
        
        while (consecutive_passes < N_PLAYERS) {
            // print_board();
            
            // ランダムな手を取得
            Move move = get_random_move(current_player);
            
            if (move.mino_index == MINO_IDX_PASS) {
                // パス（history追加を省略して高速化）
                // history[current_player].push_back(move);
                // std::cerr << "Player " << current_player << " passes.\n";
                consecutive_passes++;
            } else {
                // 手を実行
                // std::cerr << "Player " << current_player << " places mino " << move.mino_index << " at " << move.pos << "\n";
                put_mino(current_player, move);
                consecutive_passes = 0;
            }

            // std::cerr << "\n";
            
            // 次のプレイヤーへ
            current_player = (current_player + 1) % N_PLAYERS;
        }

        // print_scores();
    }
};