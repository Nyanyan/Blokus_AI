# include <Siv3D.hpp> // Siv3D v0.6.15
#include "engine.hpp"
#include <thread>
#include <atomic>
#include <mutex>

// プレイヤーの色プリセットを定義
struct ColorPreset {
    Color color;
    const char32_t* name;
};

constexpr ColorPreset ColorPalette[] = {
    { Color(220, 50, 50),   U"赤" },
    { Color(235, 195, 30),  U"黄" },
    { Color(60, 185, 75),   U"緑" },
    { Color(50, 100, 220),  U"青" },
    { Color(235, 125, 30),  U"橙" },
    { Color(150, 70, 210),  U"紫" },
    { Color(40, 185, 215),  U"水" },
    { Color(230, 100, 165), U"桃" }
};
constexpr int N_COLOR_PALETTE = static_cast<int>(sizeof(ColorPalette) / sizeof(ColorPalette[0]));

// 各プレイヤーの現在の表示色
Color PlayerColors[N_PLAYERS] = {
    ColorPalette[0].color, // プレイヤー0: 赤
    ColorPalette[1].color, // プレイヤー1: 黄
    ColorPalette[2].color, // プレイヤー2: 緑
    ColorPalette[3].color  // プレイヤー3: 青
};

// ミノの範囲・重心情報を格納する構造体
struct MinoBounds {
    int minRow, minCol;
    int width, height;
    double centroidCol; // グリッド座標系（0始まり、セル中心基準）での重心X
    double centroidRow; // グリッド座標系（0始まり、セル中心基準）での重心Y
};

// 各ミノの範囲情報をキャッシュ
std::vector<MinoBounds> all_minos_bounds;

// ミノをグリッドに描画する関数
void DrawMinoOnGrid(const Mino& mino, int pos, const Color& color, double gridX, double gridY, double cellSize, double alpha = 1.0) {
    if (pos < 0 || pos >= BOARD_BIT_SIZE) return;
    auto shifted_mino = mino << pos;
    for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
        if (shifted_mino.mino[FIL_IDX][bit_pos]) {
            int row = bit_pos / BOARD_WITH_WALL_SIZE;
            int col = bit_pos % BOARD_WITH_WALL_SIZE;
            if (row >= 1 && row <= BOARD_SIZE && col >= 1 && col <= BOARD_SIZE) {
                RectF cell(gridX + (col - 1) * cellSize, gridY + (row - 1) * cellSize, cellSize, cellSize);
                cell.draw(ColorF(color, alpha));
                cell.drawFrame(1, 0, ColorF(0, 0, 0, alpha * 0.5));
            }
        }
    }
}

// 最後に置いたミノの外周枠線をハイライト描画する関数
void DrawMinoOutlineOnGrid(const Mino& mino, int pos, double gridX, double gridY, double cellSize) {
    if (pos < 0 || pos >= BOARD_BIT_SIZE) return;
    const std::bitset<BOARD_BIT_SIZE> shifted = mino.mino[FIL_IDX] << pos;

    auto drawPass = [&](double thickness, const Color& color) {
        const double ext = thickness * 0.5;
        for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
            if (!shifted[bit_pos]) continue;
            int row = bit_pos / BOARD_WITH_WALL_SIZE;
            int col = bit_pos % BOARD_WITH_WALL_SIZE;
            if (row < 1 || row > BOARD_SIZE || col < 1 || col > BOARD_SIZE) continue;

            double x0 = gridX + (col - 1) * cellSize;
            double y0 = gridY + (row - 1) * cellSize;
            double x1 = x0 + cellSize;
            double y1 = y0 + cellSize;

            if (!shifted[(row - 1) * BOARD_WITH_WALL_SIZE + col]) {
                Line(x0 - ext, y0, x1 + ext, y0).draw(thickness, color);
            }
            if (!shifted[(row + 1) * BOARD_WITH_WALL_SIZE + col]) {
                Line(x0 - ext, y1, x1 + ext, y1).draw(thickness, color);
            }
            if (!shifted[row * BOARD_WITH_WALL_SIZE + (col - 1)]) {
                Line(x0, y0 - ext, x0, y1 + ext).draw(thickness, color);
            }
            if (!shifted[row * BOARD_WITH_WALL_SIZE + (col + 1)]) {
                Line(x1, y0 - ext, x1, y1 + ext).draw(thickness, color);
            }
        }
    };

    // どのプレイヤー色の上でも視認しやすい黒＋白の二重外周枠線
    drawPass(4.5, Color(20, 20, 20));
    drawPass(2.0, Color(255, 255, 255));
}

// 指定プレイヤーに合法手が1つ以上存在するかを早期終了で判定する関数
bool HasAnyLegalMove(Board& board, int player_id) {
    const Player& player = board.players[player_id];
    const bool is_first = player.is_first_move;

    if (is_first) {
        for (size_t mino_index = 0; mino_index < player.minos.size(); ++mino_index) {
            const Mino& mino = player.minos[mino_index];
            if (!mino.usable) continue;
            for (int pos = 0; pos < BOARD_BIT_SIZE; ++pos) {
                if (board.puttable_first(mino, pos, player_id)) {
                    return true;
                }
            }
        }
        return false;
    }

    std::vector<int> player_bits;
    player_bits.reserve(100);
    const std::bitset<BOARD_BIT_SIZE>& player_cells = board.cells[player_id];
    for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
        if (player_cells[bit_pos]) {
            player_bits.push_back(bit_pos);
        }
    }

    for (size_t mino_index = 0; mino_index < player.minos.size(); ++mino_index) {
        const Mino& mino = player.minos[mino_index];
        if (!mino.usable) continue;
        const std::vector<int>& corner_bits = all_minos_corner_bits[mino_index];
        for (int player_bit : player_bits) {
            for (int cb : corner_bits) {
                int pos = player_bit - cb;
                if (pos >= 0 && board.puttable(mino, pos, player_id)) {
                    return true;
                }
            }
        }
    }
    return false;
}

// すべてのミノの範囲・重心情報を事前計算する関数
void init_minos_bounds() {
    all_minos_bounds.resize(all_minos.size());
    for (size_t i = 0; i < all_minos.size(); ++i) {
        const Mino& mino = all_minos[i];
        int minRow = BOARD_SIZE + 1, maxRow = 0, minCol = BOARD_SIZE + 1, maxCol = 0;
        double sumRow = 0.0, sumCol = 0.0;
        int cellCount = 0;
        for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
            if (mino.mino[FIL_IDX][bit_pos]) {
                int row = bit_pos / BOARD_WITH_WALL_SIZE;
                int col = bit_pos % BOARD_WITH_WALL_SIZE;
                minRow = std::min(minRow, row);
                maxRow = std::max(maxRow, row);
                minCol = std::min(minCol, col);
                maxCol = std::max(maxCol, col);
                // 盤面内セル (row=1..BOARD_SIZE, col=1..BOARD_SIZE) の中心はグリッド座標 (col - 0.5, row - 0.5)
                sumRow += static_cast<double>(row) - 0.5;
                sumCol += static_cast<double>(col) - 0.5;
                cellCount++;
            }
        }
        all_minos_bounds[i].minRow = minRow;
        all_minos_bounds[i].minCol = minCol;
        all_minos_bounds[i].width = maxCol - minCol + 1;
        all_minos_bounds[i].height = maxRow - minRow + 1;
        all_minos_bounds[i].centroidCol = (cellCount > 0) ? (sumCol / cellCount) : 0.5;
        all_minos_bounds[i].centroidRow = (cellCount > 0) ? (sumRow / cellCount) : 0.5;
    }
}

// ミノの重心位置（グリッド座標系・セル中心基準）を取得する関数
Vec2 GetMinoCenterFloat(int mino_index) {
    const MinoBounds& bounds = all_minos_bounds[mino_index];
    return Vec2(bounds.centroidCol, bounds.centroidRow);
}

// マウスカーソル位置がミノの重心に来るように配置シフト位置 (bit_pos) を計算する関数
int ComputeMinoBitPosFromCursor(int mino_index, const Vec2& mousePos, double gridX, double gridY, double cellSize) {
    const MinoBounds& b = all_minos_bounds[mino_index];
    double mouseCellX = (mousePos.x - gridX) / cellSize;
    double mouseCellY = (mousePos.y - gridY) / cellSize;

    int dc = static_cast<int>(Math::Round(mouseCellX - b.centroidCol));
    int dr = static_cast<int>(Math::Round(mouseCellY - b.centroidRow));

    int min_dc = 1 - b.minCol;
    int max_dc = BOARD_SIZE - (b.minCol + b.width - 1);
    int min_dr = 1 - b.minRow;
    int max_dr = BOARD_SIZE - (b.minRow + b.height - 1);
    dc = std::clamp(dc, min_dc, max_dc);
    dr = std::clamp(dr, min_dr, max_dr);

    int bit_pos = dr * BOARD_WITH_WALL_SIZE + dc;
    return (bit_pos >= 0 && bit_pos < BOARD_BIT_SIZE) ? bit_pos : -1;
}

// ミノを小さく描画する関数（残りミノ・使用済みミノ表示用）
void DrawMinoSmall(int mino_index, const Vec2& pos, double cellSize, const Color& color, double alpha = 1.0) {
    const Mino& mino = all_minos[mino_index];
    const MinoBounds& bounds = all_minos_bounds[mino_index];
    const ColorF fillColor(color, alpha);
    const ColorF frameColor(0, 0, 0, 0.5 * alpha);
    
    // ミノを描画
    for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
        if (mino.mino[FIL_IDX][bit_pos]) {
            int row = bit_pos / BOARD_WITH_WALL_SIZE;
            int col = bit_pos % BOARD_WITH_WALL_SIZE;
            RectF cell(pos.x + (col - bounds.minCol) * cellSize, pos.y + (row - bounds.minRow) * cellSize, cellSize, cellSize);
            cell.draw(fillColor);
            cell.drawFrame(1, 0, frameColor);
        }
    }
}

// 盤面をテキスト形式に変換する関数
String BoardToText(const Board& board, int current_player) {
    String result;
    
    // 盤面の状態を出力
    result += U"# Board State\n";
    for (int i = 0; i < BOARD_SIZE; ++i) {
        for (int j = 0; j < BOARD_SIZE; ++j) {
            int bit_pos = (i + 1) * BOARD_WITH_WALL_SIZE + (j + 1);
            int player_at_pos = -1;
            for (int p = 0; p < N_PLAYERS; ++p) {
                if (board.cells[p][bit_pos]) {
                    player_at_pos = p;
                    break;
                }
            }
            if (player_at_pos == -1) {
                result += U".";
            } else {
                result += Format(player_at_pos);
            }
        }
        result += U"\n";
    }
    
    // 現在の手番
    result += U"# Current Player\n";
    result += Format(current_player) + U"\n";
    
    // 各プレイヤーの残りミノ
    result += U"# Remaining Minos\n";
    for (int p = 0; p < N_PLAYERS; ++p) {
        result += Format(U"Player{}: ", p);
        std::vector<int> usable_minos;
        for (size_t i = 0; i < board.players[p].minos.size(); ++i) {
            if (board.players[p].minos[i].usable) {
                int min_family_idx = board.players[p].minos[i].families[0];
                for (int fam_idx : board.players[p].minos[i].families) {
                    if (fam_idx < min_family_idx) {
                        min_family_idx = fam_idx;
                    }
                }
                if (static_cast<int>(i) == min_family_idx) {
                    usable_minos.push_back(i);
                }
            }
        }
        for (size_t i = 0; i < usable_minos.size(); ++i) {
            if (i > 0) result += U",";
            result += Format(usable_minos[i]);
        }
        result += U"\n";
    }
    
    return result;
}

// テキストから盤面を復元する関数
bool TextToBoard(const String& text, Board& board, int& current_player) {
    try {
        auto lines = text.split(U'\n');
        size_t line_idx = 0;
        
        // 新しいボードを作成
        Board new_board;
        
        // Board State セクションを探す
        while (line_idx < lines.size() && !lines[line_idx].starts_with(U"# Board State")) {
            line_idx++;
        }
        if (line_idx >= lines.size()) return false;
        line_idx++;
        
        // 盤面を読み込む
        for (int i = 0; i < BOARD_SIZE && line_idx < lines.size(); ++i, ++line_idx) {
            const String& line = lines[line_idx];
            if (line.size() < BOARD_SIZE) continue;
            
            for (int j = 0; j < BOARD_SIZE; ++j) {
                if (line[j] >= U'0' && line[j] <= U'3') {
                    int player_id = line[j] - U'0';
                    int bit_pos = (i + 1) * BOARD_WITH_WALL_SIZE + (j + 1);
                    new_board.cells[player_id].set(bit_pos);
                    new_board.silhouette.set(bit_pos);
                }
            }
        }
        
        // Current Player セクションを探す
        while (line_idx < lines.size() && !lines[line_idx].starts_with(U"# Current Player")) {
            line_idx++;
        }
        if (line_idx >= lines.size()) return false;
        line_idx++;
        
        if (line_idx < lines.size()) {
            current_player = ParseInt<int>(lines[line_idx]);
        }
        line_idx++;
        
        // Remaining Minos セクションを探す
        while (line_idx < lines.size() && !lines[line_idx].starts_with(U"# Remaining Minos")) {
            line_idx++;
        }
        if (line_idx >= lines.size()) return false;
        line_idx++;
        
        // 各プレイヤーの残りミノを読み込む
        for (int p = 0; p < N_PLAYERS && line_idx < lines.size(); ++p, ++line_idx) {
            const String& line = lines[line_idx];
            auto parts = line.split(U':');
            if (parts.size() < 2) continue;
            
            String trimmed_part = parts[1];
            trimmed_part.trim();
            auto mino_strs = trimmed_part.split(U',');
            std::set<int> usable_mino_indices;
            for (const auto& mino_str_ref : mino_strs) {
                String mino_str = mino_str_ref;
                mino_str.trim();
                if (!mino_str.isEmpty()) {
                    int mino_idx = ParseInt<int>(mino_str);
                    usable_mino_indices.insert(mino_idx);
                }
            }
            
            // 全てのミノをusable=falseにしてから、指定されたものだけtrueに
            for (size_t i = 0; i < new_board.players[p].minos.size(); ++i) {
                new_board.players[p].minos[i].usable = false;
            }
            
            for (int idx : usable_mino_indices) {
                if (idx >= 0 && idx < static_cast<int>(new_board.players[p].minos.size())) {
                    // このミノのfamily全体をusable=trueに
                    for (int fam_idx : new_board.players[p].minos[idx].families) {
                        new_board.players[p].minos[fam_idx].usable = true;
                    }
                }
            }
            
            // remaining_mino_sizeを再計算
            new_board.players[p].remaining_mino_size = 0;
            std::set<int> counted_families;
            for (size_t i = 0; i < new_board.players[p].minos.size(); ++i) {
                if (new_board.players[p].minos[i].usable) {
                    int min_family_idx = new_board.players[p].minos[i].families[0];
                    for (int fam_idx : new_board.players[p].minos[i].families) {
                        if (fam_idx < min_family_idx) {
                            min_family_idx = fam_idx;
                        }
                    }
                    if (counted_families.find(min_family_idx) == counted_families.end()) {
                        counted_families.insert(min_family_idx);
                        new_board.players[p].remaining_mino_size += new_board.players[p].minos[i].size;
                    }
                }
            }
            
            // is_first_moveの判定（盤面に石がない場合はtrue）
            new_board.players[p].is_first_move = (new_board.cells[p].none());
        }
        
        board = new_board;
        return true;
        
    } catch (...) {
        return false;
    }
}

void Main() {
	Console.open();
    init_unique_minos();
    init_all_minos();

	init_minos_bounds();  // ミノの範囲情報を事前計算

    // ウィンドウサイズを設定
    Window::Resize(1600, 900);
    Scene::SetBackground(ColorF(0.95, 0.95, 0.95));

    // フォント
    Font font(24, Typeface::Bold);
    Font smallFont(18);
    Font tinyFont(13);

    // ゲーム状態
    struct EvalPoint {
        int ply;
        double scores[N_PLAYERS];
    };
    struct UndoState {
        Board board;
        int current_player;
        int consecutive_passes;
        bool game_over;
        int ply_count;
        size_t eval_history_size;
    };
    Board board;
    int current_player = 0;
    bool is_ai[N_PLAYERS] = { false, true, true, true }; // プレイヤー0は人間、他はAI
    bool game_over = false;
    int consecutive_passes = 0;
    int ply_count = 0;
    std::vector<UndoState> history;
    size_t history_idx = 0;
    std::vector<EvalPoint> eval_history;
    history.push_back({ board, current_player, consecutive_passes, game_over, ply_count, 0 });

    // UI状態
    int selected_mino_index = -1;
    int selected_unique_mino_idx = -1;
    int rotation = 0;
    
    // グリッド設定
    const double cellSize = 30.0;
    const double gridX = 400 - (BOARD_SIZE * cellSize) / 2;
    const double gridY = 450 - (BOARD_SIZE * cellSize) / 2;

    // AI思考中フラグ・進捗・設定
    std::atomic<bool> ai_thinking(false);
    std::atomic<bool> ai_move_ready(false);
    std::atomic<double> ai_progress(0.0);
    std::atomic<bool> ai_cancel(false);
    std::atomic<double> ai_live_scores[N_PLAYERS];
    for (int i = 0; i < N_PLAYERS; ++i) ai_live_scores[i].store(0.0, std::memory_order_relaxed);
    std::atomic<bool> ai_live_scores_valid(false);
    std::atomic<int64_t> ai_live_best_move_packed(-1);
    bool show_human_best_move = false;
    double max_think_sec = 3.0; // デフォルト最大思考時間: 3.0秒 (3000ミリ秒)
    int player_color_idx[N_PLAYERS] = { 0, 1, 2, 3 };
    int open_color_picker_player = -1;
    std::mutex ai_mutex;
    Move ai_move = {-1, -1, 0.0, 0};
    int ai_move_player = -1;
    std::thread ai_thread;

    // 人間手番時のバックグラウンド評価スレッド状態
    std::atomic<bool> bg_eval_running(false);
    std::atomic<bool> bg_eval_cancel(false);
    std::atomic<bool> bg_eval_done(false);
    int bg_eval_started_ply = -1;
    int bg_eval_done_ply = -1;
    double bg_eval_done_scores[N_PLAYERS] = { 0.0, 0.0, 0.0, 0.0 };
    std::mutex bg_eval_mutex;
    std::thread bg_eval_thread;

    auto stop_bg_eval = [&]() {
        bg_eval_cancel.store(true, std::memory_order_relaxed);
        if (bg_eval_thread.joinable()) {
            bg_eval_thread.join();
        }
        bg_eval_running.store(false, std::memory_order_relaxed);
        bg_eval_done.store(false, std::memory_order_relaxed);
        bg_eval_cancel.store(false, std::memory_order_relaxed);
        ai_live_best_move_packed.store(-1, std::memory_order_relaxed);
    };

    auto record_eval_point = [&](int ply, const double scores[N_PLAYERS]) {
        for (auto& ep : eval_history) {
            if (ep.ply == ply) {
                for (int p = 0; p < N_PLAYERS; ++p) ep.scores[p] = scores[p];
                return;
            }
        }
        EvalPoint ep;
        ep.ply = ply;
        for (int p = 0; p < N_PLAYERS; ++p) ep.scores[p] = scores[p];
        eval_history.push_back(ep);
        std::sort(eval_history.begin(), eval_history.end(), [](const EvalPoint& a, const EvalPoint& b) {
            return a.ply < b.ply;
        });
    };

    auto stop_all_thinking = [&]() {
        stop_bg_eval();
        bg_eval_started_ply = -1;
        ai_cancel.store(true, std::memory_order_relaxed);
        if (ai_thread.joinable()) {
            ai_thread.join();
        }
        ai_cancel.store(false, std::memory_order_relaxed);
        ai_thinking.store(false);
        ai_move_ready.store(false);
        ai_progress.store(0.0, std::memory_order_relaxed);
        ai_live_best_move_packed.store(-1, std::memory_order_relaxed);
    };

    auto truncate_future_from_current = [&]() {
        if (history_idx + 1 < history.size()) {
            history.resize(history_idx + 1);
            while (!eval_history.empty() && eval_history.back().ply > ply_count) {
                eval_history.pop_back();
            }
        }
    };

    auto jump_to_history = [&](size_t target_idx) {
        if (target_idx >= history.size()) return;
        stop_all_thinking();
        history_idx = target_idx;
        const UndoState& st = history[history_idx];
        board = st.board;
        current_player = st.current_player;
        consecutive_passes = st.consecutive_passes;
        game_over = st.game_over;
        ply_count = st.ply_count;

        bool found_eval = false;
        for (const auto& ep : eval_history) {
            if (ep.ply == ply_count) {
                for (int p = 0; p < N_PLAYERS; ++p) {
                    ai_live_scores[p].store(ep.scores[p], std::memory_order_relaxed);
                }
                ai_live_scores_valid.store(true, std::memory_order_relaxed);
                found_eval = true;
                break;
            }
        }
        if (!found_eval) {
            ai_live_scores_valid.store(false, std::memory_order_relaxed);
        }
        selected_mino_index = -1;
        selected_unique_mino_idx = -1;
        open_color_picker_player = -1;
    };
    
    // 盤面入出力用のUI状態
    TextAreaEditState textAreaState;
    bool show_io_panel = false;

    // 人間手番の合法手有無キャッシュ
    int legal_check_ply = -1;
    int legal_check_player = -1;
    size_t legal_check_hist_idx = static_cast<size_t>(-1);
    size_t legal_check_hist_size = 0;
    bool human_has_legal_move = true;

    // 評価値グラフの縦線ドラッグ状態
    bool dragging_graph_cursor = false;

    while (System::Update()) {
        // ゲーム終了チェック
        if (consecutive_passes >= N_PLAYERS && !game_over) {
            game_over = true;
        }

        // AIの手が準備できたら先に適用（次ターン開始判定より前に必ず実行）
        if (ai_move_ready.load()) {
            Move ready_move;
            int ready_player = -1;
            {
                std::lock_guard<std::mutex> lock(ai_mutex);
                ready_move = ai_move;
                ready_player = ai_move_player;
                ai_move_ready.store(false);
            }
            if (ai_thread.joinable()) {
                ai_thread.join();
            }
            if (!game_over && ready_player == current_player) {
                truncate_future_from_current();
                if (ready_move.mino_index == MINO_IDX_PASS) {
                    board.history[current_player].push_back(ready_move);
                    consecutive_passes++;
                } else {
                    board.put_mino(current_player, ready_move);
                    consecutive_passes = 0;
                }
                if (ai_live_scores_valid.load(std::memory_order_relaxed)) {
                    double lsc[N_PLAYERS];
                    for (int p = 0; p < N_PLAYERS; ++p) lsc[p] = ai_live_scores[p].load(std::memory_order_relaxed);
                    record_eval_point(ply_count, lsc);
                }
                ply_count++;
                current_player = (current_player + 1) % N_PLAYERS;
                if (consecutive_passes >= N_PLAYERS) {
                    game_over = true;
                    double fsc[N_PLAYERS];
                    for (int p = 0; p < N_PLAYERS; ++p) fsc[p] = static_cast<double>(board.calculate_score(p));
                    record_eval_point(ply_count, fsc);
                }
                history.push_back({ board, current_player, consecutive_passes, game_over, ply_count, eval_history.size() });
                history_idx = history.size() - 1;
            }
        }

        // バックグラウンド評価の完了結果を履歴へ反映
        if (bg_eval_done.load()) {
            double sc[N_PLAYERS];
            int done_ply = -1;
            {
                std::lock_guard<std::mutex> lock(bg_eval_mutex);
                for (int p = 0; p < N_PLAYERS; ++p) sc[p] = bg_eval_done_scores[p];
                done_ply = bg_eval_done_ply;
                bg_eval_done.store(false);
            }
            if (bg_eval_thread.joinable()) {
                bg_eval_thread.join();
            }
            if (!game_over && done_ply == ply_count) {
                record_eval_point(done_ply, sc);
            }
        }

        const bool viewing_past = (history_idx + 1 < history.size()) || dragging_graph_cursor;

        // 人間手番時はバックグラウンドで局面評価を1回実行（グラフ・予想最終スコア更新用）
        if (!game_over && !viewing_past && !is_ai[current_player] && !ai_thinking.load() && !ai_move_ready.load()) {
            if (!bg_eval_running.load() && bg_eval_started_ply != ply_count) {
                if (bg_eval_thread.joinable()) {
                    bg_eval_thread.join();
                }
                bg_eval_running.store(true);
                bg_eval_cancel.store(false, std::memory_order_relaxed);
                bg_eval_done.store(false, std::memory_order_relaxed);
                ai_live_best_move_packed.store(-1, std::memory_order_relaxed);
                bg_eval_started_ply = ply_count;

                Board board_copy = board;
                int player_copy = current_player;
                int ply_copy = ply_count;
                uint64_t limit_ms = static_cast<uint64_t>(Math::Round(std::min(max_think_sec, 3.0) * 1000.0));
                if (limit_ms < 200) limit_ms = 200;
                int hw = static_cast<int>(std::thread::hardware_concurrency());
                int bg_threads = std::max(1, hw / 2);

                bg_eval_thread = std::thread([&, board_copy, player_copy, ply_copy, limit_ms, bg_threads]() mutable {
                    blokus_engine::SearchConfig cfg;
                    cfg.time_limit_ms = limit_ms;
                    cfg.num_threads = bg_threads;
                    cfg.verbose = false;
                    cfg.cancel_flag = &bg_eval_cancel;
                    cfg.live_expected_scores = ai_live_scores;
                    cfg.live_scores_valid = &ai_live_scores_valid;
                    cfg.live_best_move_packed = &ai_live_best_move_packed;
                    blokus_engine::SearchStats st;
                    blokus_engine::search_best_move(board_copy, player_copy, cfg, &st);
                    if (!bg_eval_cancel.load(std::memory_order_relaxed)) {
                        std::lock_guard<std::mutex> lock(bg_eval_mutex);
                        for (int p = 0; p < N_PLAYERS; ++p) bg_eval_done_scores[p] = st.expected_final_scores[p];
                        bg_eval_done_ply = ply_copy;
                        bg_eval_done.store(true);
                    }
                    bg_eval_running.store(false);
                });
            }
        }

        // AIの手番処理（過去局面の閲覧中は自動着手しない）
        if (!game_over && !viewing_past && is_ai[current_player] && !ai_thinking.load() && !ai_move_ready.load()) {
            // バックグラウンド評価が動いていれば先に停止
            stop_bg_eval();
            bg_eval_started_ply = -1;

            // 前のスレッドが残っていたらjoin
            if (ai_thread.joinable()) {
                ai_thread.join();
            }

            // AIの思考を別スレッドで開始
            ai_thinking.store(true);
            ai_progress.store(0.0, std::memory_order_relaxed);
            ai_cancel.store(false, std::memory_order_relaxed);
            ai_live_best_move_packed.store(-1, std::memory_order_relaxed);

            // 盤面のコピーを作成して別スレッドで実行
            Board board_copy = board;
            int player_copy = current_player;
            uint64_t limit_ms = static_cast<uint64_t>(Math::Round(max_think_sec * 1000.0));
            if (limit_ms < 100) limit_ms = 100;

            ai_thread = std::thread([&, board_copy, player_copy, limit_ms]() mutable {
                blokus_engine::SearchConfig cfg;
                cfg.time_limit_ms = limit_ms;
                cfg.num_threads = 0;
                cfg.verbose = true;
                cfg.progress_ratio = &ai_progress;
                cfg.cancel_flag = &ai_cancel;
                cfg.live_expected_scores = ai_live_scores;
                cfg.live_scores_valid = &ai_live_scores_valid;
                cfg.live_best_move_packed = &ai_live_best_move_packed;
                Move move = blokus_engine::search_best_move(board_copy, player_copy, cfg);
                {
                    std::lock_guard<std::mutex> lock(ai_mutex);
                    if (!ai_cancel.load(std::memory_order_relaxed)) {
                        ai_move = move;
                        ai_move_player = player_copy;
                        ai_move_ready.store(true);
                    }
                }
                ai_live_best_move_packed.store(-1, std::memory_order_relaxed);
                ai_thinking.store(false);
            });
        }

        // ======== 描画 ========
        bool clicked_ui_this_frame = false;
        const RectF boardRect(gridX, gridY, BOARD_SIZE * cellSize, BOARD_SIZE * cellSize);

        // 手番表示
        String turnText = U"プレイヤー {} の手番"_fmt(current_player);
        double current_progress = Math::Clamp(ai_progress.load(std::memory_order_relaxed), 0.0, 1.0);
        int progress_pct = static_cast<int>(Math::Round(current_progress * 100.0));
        if (game_over) {
            turnText = U"ゲーム終了";
        } else if (is_ai[current_player]) {
            if (ai_thinking.load()) {
                turnText += U" (AI思考中... {}%)"_fmt(progress_pct);
            } else {
                turnText += U" (AI)";
            }
        }
        font(turnText).draw(50, 45, PlayerColors[current_player]);

        // AI計算進捗バー表示
        if (!game_over && is_ai[current_player] && ai_thinking.load()) {
            const RectF barBg(50, 86, 320, 14);
            barBg.draw(Color(220, 220, 220));
            RectF(50, 86, 320.0 * current_progress, 14).draw(PlayerColors[current_player]);
            barBg.drawFrame(1, 0, Color(120, 120, 120));
            smallFont(U"{}%"_fmt(progress_pct)).draw(380, 79, Color(50, 50, 50));
        }

        // 最大思考時間設定UI（右上）
        {
            double slider_val = max_think_sec;
            if (SimpleGUI::Slider(U"最大思考時間: {:.1f}秒"_fmt(max_think_sec), slider_val, 0.2, 30.0, Vec2(750, 45), 195, 200)) {
                max_think_sec = Math::Round(slider_val * 10.0) / 10.0;
            }
            constexpr double presets[] = { 1.0, 3.0, 5.0, 10.0, 20.0 };
            for (int pi = 0; pi < 5; ++pi) {
                if (SimpleGUI::Button(U"{}秒"_fmt(static_cast<int>(presets[pi])), Vec2(1160 + pi * 66, 45), 60)) {
                    max_think_sec = presets[pi];
                }
            }
        }
        
        // パスボタン（プレイヤー表示の右側）
        if (!game_over && !is_ai[current_player] && !ai_thinking.load()) {
            if (legal_check_ply != ply_count || legal_check_player != current_player ||
                legal_check_hist_idx != history_idx || legal_check_hist_size != history.size()) {
                human_has_legal_move = HasAnyLegalMove(board, current_player);
                legal_check_ply = ply_count;
                legal_check_player = current_player;
                legal_check_hist_idx = history_idx;
                legal_check_hist_size = history.size();
            }

            bool pass_clicked = false;
            if (!human_has_legal_move) {
                const RectF passRect = SimpleGUI::ButtonRegion(U"パス", Vec2(400, 45), 100);
                const RoundRect passRound(passRect, 4.8);
                const double pulse = 0.5 + 0.5 * Math::Sin(Scene::Time() * 6.0);
                const bool hovered = passRect.mouseOver() && !show_io_panel && open_color_picker_player < 0;
                passRound.stretched(3.0 + pulse * 2.5).drawFrame(2.5, 0.0, ColorF(1.0, 0.45, 0.0, 0.45 + 0.45 * pulse));
                passRound.draw(hovered ? Color(255, 165, 20) : Color(245, 130, 0));
                passRound.drawFrame(2.0, 0.0, Color(190, 70, 0));
                smallFont(U"パス").drawAt(passRect.center(), Color(255, 255, 255));
                if (hovered) {
                    Cursor::RequestStyle(CursorStyle::Hand);
                }
                if (hovered && passRect.leftClicked()) {
                    pass_clicked = true;
                }
            } else {
                if (SimpleGUI::Button(U"パス", Vec2(400, 45), 100)) {
                    pass_clicked = true;
                }
            }

            if (pass_clicked) {
                clicked_ui_this_frame = true;
                stop_bg_eval();
                bg_eval_started_ply = -1;
                truncate_future_from_current();
                if (ai_live_scores_valid.load(std::memory_order_relaxed)) {
                    double lsc[N_PLAYERS];
                    for (int p = 0; p < N_PLAYERS; ++p) lsc[p] = ai_live_scores[p].load(std::memory_order_relaxed);
                    record_eval_point(ply_count, lsc);
                }
                Move pass_move = {-1, MINO_IDX_PASS, 0.0, 0};
                board.history[current_player].push_back(pass_move);
                consecutive_passes++;
                ply_count++;
                current_player = (current_player + 1) % N_PLAYERS;
                if (consecutive_passes >= N_PLAYERS) {
                    game_over = true;
                    double fsc[N_PLAYERS];
                    for (int p = 0; p < N_PLAYERS; ++p) fsc[p] = static_cast<double>(board.calculate_score(p));
                    record_eval_point(ply_count, fsc);
                }
                history.push_back({ board, current_player, consecutive_passes, game_over, ply_count, eval_history.size() });
                history_idx = history.size() - 1;
                selected_mino_index = -1;
                selected_unique_mino_idx = -1;
            }
        }
        
        // 盤面入出力ボタン
        if (SimpleGUI::Button(U"盤面I/O", Vec2(520, 45), 100)) {
            show_io_panel = !show_io_panel;
        }

        // 待ったボタン（人間手番がある場合は直前の人間手番まで戻し、以降の履歴を削除）
        if (SimpleGUI::Button(U"待った", Vec2(630, 45), 100, history_idx > 0)) {
            clicked_ui_this_frame = true;
            size_t target_idx = history_idx - 1;
            bool has_human_before = false;
            for (size_t i = 0; i < history_idx; ++i) {
                if (!is_ai[history[i].current_player]) {
                    has_human_before = true;
                    break;
                }
            }
            if (has_human_before) {
                while (target_idx > 0 && is_ai[history[target_idx].current_player]) {
                    target_idx--;
                }
            }
            jump_to_history(target_idx);
            truncate_future_from_current();
        }

        // 人間手番時の最善手ヒント表示オプション
        if (SimpleGUI::CheckBox(show_human_best_move, U"最善手ヒント表示", Vec2(520, 95), 210)) {
            clicked_ui_this_frame = true;
        }

        // 盤面履歴移動ボタン・キーボード矢印キー（盤面下に配置）
        {
            const bool can_back = (history_idx > 0);
            const bool can_fwd = (history_idx + 1 < history.size());
            if (SimpleGUI::Button(U"|<", Vec2(200, 768), 52, can_back)) {
                clicked_ui_this_frame = true;
                jump_to_history(0);
            }
            if (SimpleGUI::Button(U"◀", Vec2(260, 768), 64, can_back)) {
                clicked_ui_this_frame = true;
                jump_to_history(history_idx - 1);
            }
            smallFont(U"{} / {} 手"_fmt(history_idx, history.size() - 1)).drawAt(400, 786, Color(50, 50, 50));
            if (SimpleGUI::Button(U"▶", Vec2(476, 768), 64, can_fwd)) {
                clicked_ui_this_frame = true;
                jump_to_history(history_idx + 1);
            }
            if (SimpleGUI::Button(U">|", Vec2(548, 768), 52, can_fwd)) {
                clicked_ui_this_frame = true;
                jump_to_history(history.size() - 1);
            }

            if (!show_io_panel) {
                if (KeyLeft.down() && history_idx > 0) {
                    jump_to_history(history_idx - 1);
                } else if (KeyRight.down() && history_idx + 1 < history.size()) {
                    jump_to_history(history_idx + 1);
                } else if (KeyHome.down() && history_idx > 0) {
                    jump_to_history(0);
                } else if (KeyEnd.down() && history_idx + 1 < history.size()) {
                    jump_to_history(history.size() - 1);
                }
            }
        }

        // グリッドの枠を描画
        RectF(gridX - 2, gridY - 2, BOARD_SIZE * cellSize + 4, BOARD_SIZE * cellSize + 4).drawFrame(2, 0, Color(50, 50, 50));

        // グリッドを描画
        for (int i = 0; i < BOARD_SIZE; ++i) {
            for (int j = 0; j < BOARD_SIZE; ++j) {
                RectF cell(gridX + j * cellSize, gridY + i * cellSize, cellSize, cellSize);
                cell.draw(ColorF(1, 1, 1));
                cell.drawFrame(0.5, 0, ColorF(0.7, 0.7, 0.7));
            }
        }

        // 盤面の状態を描画
        for (int player_id = 0; player_id < N_PLAYERS; ++player_id) {
            for (int bit_pos = 0; bit_pos < BOARD_BIT_SIZE; ++bit_pos) {
                if (board.cells[player_id][bit_pos]) {
                    int row = bit_pos / BOARD_WITH_WALL_SIZE;
                    int col = bit_pos % BOARD_WITH_WALL_SIZE;
                    if (row >= 1 && row <= BOARD_SIZE && col >= 1 && col <= BOARD_SIZE) {
                        RectF cell(gridX + (col - 1) * cellSize, gridY + (row - 1) * cellSize, cellSize, cellSize);
                        cell.draw(PlayerColors[player_id]);
                        cell.drawFrame(1, 0, ColorF(0, 0, 0, 0.5));
                    }
                }
            }
        }

        // 各プレイヤーの最後に置いた手を外周枠線でハイライト
        for (int player_id = 0; player_id < N_PLAYERS; ++player_id) {
            const auto& hist = board.history[player_id];
            for (auto it = hist.rbegin(); it != hist.rend(); ++it) {
                if (it->mino_index >= 0 && it->mino_index < static_cast<int>(all_minos.size()) && it->pos >= 0) {
                    DrawMinoOutlineOnGrid(all_minos[it->mino_index], it->pos, gridX, gridY, cellSize);
                    break;
                }
            }
        }

        // AI思考中または人間手番オプションON時、現時点での最善手を盤面にうっすら表示
        {
            const bool show_ai_hint = is_ai[current_player] && ai_thinking.load();
            const bool show_human_hint = !is_ai[current_player] && show_human_best_move && !ai_thinking.load();
            if (!game_over && !viewing_past && (show_ai_hint || show_human_hint)) {
                int64_t packed = ai_live_best_move_packed.load(std::memory_order_relaxed);
                if (packed >= 0) {
                    int best_pos = static_cast<int>(packed >> 32);
                    int best_mino_idx = static_cast<int>(static_cast<uint32_t>(packed & 0xFFFFFFFFLL));
                    if (best_pos >= 0 && best_mino_idx >= 0 && best_mino_idx < static_cast<int>(all_minos.size())) {
                        DrawMinoOnGrid(all_minos[best_mino_idx], best_pos, PlayerColors[current_player], gridX, gridY, cellSize, 0.32);
                    }
                }
            }
        }

        // マウスホバー時のミノプレビュー（人間プレイヤーの手番・盤面内のみ）
        if (!game_over && !is_ai[current_player] && selected_mino_index >= 0 && !ai_thinking.load() &&
            !show_io_panel && open_color_picker_player < 0 && boardRect.contains(Cursor::Pos())) {
            Vec2 mousePos = Cursor::Pos();
            const Mino& mino = board.players[current_player].minos[selected_mino_index];
            int bit_pos = ComputeMinoBitPosFromCursor(selected_mino_index, mousePos, gridX, gridY, cellSize);
            
            bool can_place = false;
            if (bit_pos >= 0) {
                if (board.players[current_player].is_first_move) {
                    can_place = board.puttable_first(mino, bit_pos, current_player);
                } else {
                    can_place = board.puttable(mino, bit_pos, current_player);
                }
            }
            
            Color previewColor = can_place ? PlayerColors[current_player] : Color(150, 150, 150);
            DrawMinoOnGrid(mino, bit_pos, previewColor, gridX, gridY, cellSize, 0.5);
        }

        // 右側に各プレイヤーの情報を表示
        double infoX = gridX + BOARD_SIZE * cellSize + 50;
        double infoY = 100;

        int final_scores[N_PLAYERS] = { 0, 0, 0, 0 };
        int final_ranks[N_PLAYERS] = { 1, 1, 1, 1 };
        if (game_over) {
            for (int p = 0; p < N_PLAYERS; ++p) {
                final_scores[p] = board.calculate_score(p);
            }
            for (int p = 0; p < N_PLAYERS; ++p) {
                int rank = 1;
                for (int q = 0; q < N_PLAYERS; ++q) {
                    if (final_scores[q] > final_scores[p]) {
                        rank++;
                    }
                }
                final_ranks[p] = rank;
            }
        }
        
        for (int player_id = 0; player_id < N_PLAYERS; ++player_id) {
            // 終局後はプレイヤー名の左側に順位 (#1, #2, ...) を表示
            if (game_over) {
                const int r = final_ranks[player_id];
                Color rankColor = Color(130, 130, 130);
                if (r == 1) rankColor = Color(200, 140, 0);
                else if (r == 2) rankColor = Color(95, 105, 120);
                else if (r == 3) rankColor = Color(165, 98, 48);
                font(U"#{}"_fmt(r)).draw(Arg::topRight(infoX - 10, infoY), rankColor);
            }

            // プレイヤー情報
            String playerText = U"プレイヤー {}"_fmt(player_id);
            font(playerText).draw(infoX, infoY, PlayerColors[player_id]);
            
            // AIチェックボックス
            SimpleGUI::CheckBox(is_ai[player_id], U"AI", Vec2(infoX + 150, infoY), 80);

            // プレイヤー色変更（クリックで色選択リストを開閉）
            RectF colorSwatch(infoX + 245, infoY + 4, 28, 28);
            colorSwatch.draw(PlayerColors[player_id]);
            colorSwatch.drawFrame(1.5, 0, colorSwatch.mouseOver() ? Color(0, 0, 0) : Color(90, 90, 90));
            String colorBtnLabel = U"色: {} {}"_fmt(ColorPalette[player_color_idx[player_id]].name, (open_color_picker_player == player_id) ? U"▲" : U"▼");
            if (colorSwatch.leftClicked() || SimpleGUI::Button(colorBtnLabel, Vec2(infoX + 280, infoY), 115)) {
                open_color_picker_player = (open_color_picker_player == player_id) ? -1 : player_id;
            }
            
            // 現在スコア・予想最終スコア（評価値）
            int score = board.calculate_score(player_id);
            smallFont(U"現在スコア: {}"_fmt(score)).draw(infoX, infoY + 30, Color(50, 50, 50));
            if (game_over) {
                smallFont(U"予想最終: {:.1f}"_fmt(static_cast<double>(score))).draw(infoX + 160, infoY + 30, Color(30, 90, 150));
            } else if (ai_live_scores_valid.load(std::memory_order_relaxed)) {
                double est = ai_live_scores[player_id].load(std::memory_order_relaxed);
                smallFont(U"予想最終: {:.1f}"_fmt(est)).draw(infoX + 160, infoY + 30, Color(30, 90, 150));
            } else {
                smallFont(U"予想最終: --").draw(infoX + 160, infoY + 30, Color(130, 130, 130));
            }
            
            // ミノをマスの数ごと（左から1,2,3,4,5マス）に縦線で区切って描画（使用済みも薄く表示）
            double minoX = infoX;
            double minoY = infoY + 60;

            std::array<std::vector<int>, 6> minos_by_size;
            for (size_t i = 0; i < board.players[player_id].minos.size(); ++i) {
                const auto& m = board.players[player_id].minos[i];
                if (m.families.empty()) continue;
                int min_family_idx = m.families[0];
                for (int fam_idx : m.families) {
                    if (fam_idx < min_family_idx) {
                        min_family_idx = fam_idx;
                    }
                }
                if (static_cast<int>(i) == min_family_idx && m.size >= 1 && m.size <= 5) {
                    minos_by_size[m.size].push_back(static_cast<int>(i));
                }
            }

            const double slotW = 40.0;
            const double slotH = 38.0;
            const double divPad = 14.0;
            double groupX = minoX;
            bool is_current_player = (player_id == current_player && !is_ai[current_player] && !ai_thinking && !game_over);
            int global_idx = 0;

            for (int sz = 1; sz <= 5; ++sz) {
                if (sz > 1) {
                    const double divX = groupX - divPad * 0.5;
                    Line(divX, minoY - 2, divX, minoY + slotH * 2.0 - 4).draw(1.5, Color(195, 195, 200));
                }

                const auto& grp = minos_by_size[sz];
                const int cols = std::max(1, static_cast<int>((grp.size() + 1) / 2));

                for (size_t k = 0; k < grp.size(); ++k) {
                    const int mino_idx = grp[k];
                    const bool is_usable = board.players[player_id].minos[mino_idx].usable;
                    const double x = groupX + static_cast<double>(k % cols) * slotW;
                    const double y = minoY + static_cast<double>(k / cols) * slotH;

                    RectF minoArea(x - 2, y - 2, 38, 38);
                    bool is_hovered = minoArea.mouseOver();

                    if (is_usable && is_current_player && is_hovered) {
                        minoArea.draw(ColorF(0.9, 0.9, 0.9, 0.5));
                    }

                    DrawMinoSmall(mino_idx, Vec2(x, y), 7, PlayerColors[player_id], is_usable ? 1.0 : 0.18);

                    if (is_usable && is_current_player && !show_io_panel && open_color_picker_player < 0 && minoArea.leftClicked()) {
                        selected_mino_index = mino_idx;
                        selected_unique_mino_idx = global_idx;
                        rotation = 0;
                        clicked_ui_this_frame = true;
                    }
                    global_idx++;
                }

                groupX += static_cast<double>(cols) * slotW + divPad;
            }
            
            infoY += 140;
        }

        // 左側に現在のプレイヤーの残りミノを表示
        if (!game_over && !ai_thinking.load()) {
            double minoListX = 50;
            double minoListY = 150;
            smallFont(U"残りのミノ (クリックで選択)").draw(minoListX, minoListY - 30, Color(50, 50, 50));
            
            int displayed_count = 0;
            for (size_t unique_idx = 0; unique_idx < unique_minos.size(); ++unique_idx) {
                // このunique_minoに対応する最初のusableなミノを探す
                int mino_idx = -1;
                for (size_t i = 0; i < board.players[current_player].minos.size(); ++i) {
                    if (board.players[current_player].minos[i].usable && 
                        board.players[current_player].minos[i].families == unique_minos[unique_idx].families) {
                        mino_idx = static_cast<int>(i);
                        break;
                    }
                }
                
                if (mino_idx >= 0) {
                    double x = minoListX + (displayed_count % 2) * 240;
                    double y = minoListY + (displayed_count / 2) * 240;
                    
                    RectF minoBox(x, y, 220, 220);
                    bool is_hovered = minoBox.mouseOver();
                    bool is_selected = (selected_unique_mino_idx == static_cast<int>(unique_idx));
                    
                    if (is_selected) {
                        minoBox.draw(ColorF(PlayerColors[current_player], 0.3));
                    } else if (is_hovered) {
                        minoBox.draw(ColorF(0.9, 0.9, 0.9));
                    } else {
                        minoBox.draw(ColorF(1, 1, 1));
                    }
                    minoBox.drawFrame(2, 0, is_selected ? PlayerColors[current_player] : Color(200, 200, 200));
                    
                    DrawMinoSmall(mino_idx, Vec2(x + 20, y + 20), 35, PlayerColors[current_player]);
                    
                    if (!is_ai[current_player] && !show_io_panel && open_color_picker_player < 0 && minoBox.leftClicked()) {
                        selected_mino_index = mino_idx;
                        selected_unique_mino_idx = static_cast<int>(unique_idx);
                        rotation = 0;
                        clicked_ui_this_frame = true;
                    }
                    
                    displayed_count++;
                }
            }
            
            // 右クリックでfamily内の次のミノに切り替え
            if (!is_ai[current_player] && selected_mino_index >= 0 && MouseR.down()) {
                const auto& families = board.players[current_player].minos[selected_mino_index].families;
                // 現在のミノのfamilies内での位置を探す
                for (size_t i = 0; i < families.size(); ++i) {
                    if (families[i] == selected_mino_index) {
                        // 次のミノに切り替え（循環）
                        selected_mino_index = families[(i + 1) % families.size()];
                        break;
                    }
                }
            }
            
            // マウス左クリックで配置（盤面内クリックかつUI未クリック時のみ）
            if (!is_ai[current_player] && selected_mino_index >= 0 && MouseL.down() &&
                !clicked_ui_this_frame && !show_io_panel && open_color_picker_player < 0 &&
                boardRect.contains(Cursor::Pos())) {
                Vec2 mousePos = Cursor::Pos();
                const Mino& mino = board.players[current_player].minos[selected_mino_index];
                int bit_pos = ComputeMinoBitPosFromCursor(selected_mino_index, mousePos, gridX, gridY, cellSize);
                
                bool can_place = false;
                if (bit_pos >= 0) {
                    if (board.players[current_player].is_first_move) {
                        can_place = board.puttable_first(mino, bit_pos, current_player);
                    } else {
                        can_place = board.puttable(mino, bit_pos, current_player);
                    }
                }
                
                if (can_place) {
                    stop_bg_eval();
                    bg_eval_started_ply = -1;
                    truncate_future_from_current();
                    if (ai_live_scores_valid.load(std::memory_order_relaxed)) {
                        double lsc[N_PLAYERS];
                        for (int p = 0; p < N_PLAYERS; ++p) lsc[p] = ai_live_scores[p].load(std::memory_order_relaxed);
                        record_eval_point(ply_count, lsc);
                    }
                    Move move = {bit_pos, selected_mino_index, 0.0, 0};
                    board.put_mino(current_player, move);
                    consecutive_passes = 0;
                    ply_count++;
                    current_player = (current_player + 1) % N_PLAYERS;
                    history.push_back({ board, current_player, consecutive_passes, game_over, ply_count, eval_history.size() });
                    history_idx = history.size() - 1;
                    selected_mino_index = -1;
                    selected_unique_mino_idx = -1;
                }
            }
        }
        
        // 盤面入出力パネル
        if (show_io_panel) {
            RectF panel(50, 100, 700, 650);
            panel.draw(ColorF(0.98, 0.98, 0.98));
            panel.drawFrame(2, 0, Color(100, 100, 100));
            
            smallFont(U"盤面の入出力").draw(60, 110, Color(50, 50, 50));
            
            // 出力ボタン
            if (SimpleGUI::Button(U"盤面をコピー", Vec2(60, 140), 150)) {
                String text = BoardToText(board, current_player);
                Clipboard::SetText(text);
            }
            
            // テキストエリア
            SimpleGUI::TextArea(textAreaState, Vec2(60, 180), SizeF(680, 500));
            
            // 入力ボタン
            if (SimpleGUI::Button(U"盤面を復元", Vec2(60, 690), 150)) {
                if (TextToBoard(textAreaState.text, board, current_player)) {
                    // 復元成功（思考中・バックグラウンド評価中なら中断して待機）
                    stop_bg_eval();
                    bg_eval_started_ply = -1;
                    ai_cancel.store(true, std::memory_order_relaxed);
                    if (ai_thread.joinable()) {
                        ai_thread.join();
                    }
                    ai_cancel.store(false, std::memory_order_relaxed);
                    ai_progress.store(0.0, std::memory_order_relaxed);
                    ai_live_scores_valid.store(false, std::memory_order_relaxed);
                    ai_live_best_move_packed.store(-1, std::memory_order_relaxed);
                    eval_history.clear();
                    ply_count = 0;
                    consecutive_passes = 0;
                    game_over = false;
                    history.clear();
                    history.push_back({ board, current_player, consecutive_passes, game_over, ply_count, 0 });
                    history_idx = 0;
                    legal_check_ply = -1;
                    ai_thinking.store(false);
                    ai_move_ready.store(false);
                    selected_mino_index = -1;
                    selected_unique_mino_idx = -1;
                } else {
                    // 復元失敗
                    Print << U"盤面の復元に失敗しました";
                }
            }
            
            // 閉じるボタン
            if (SimpleGUI::Button(U"閉じる", Vec2(220, 690), 100)) {
                show_io_panel = false;
            }
        }

        // 評価値推移グラフ（右下空きスペース: x=750..1565, y=675..880）
        {
            const RectF graphBox(750, 675, 815, 205);
            graphBox.draw(Color(255, 255, 255));
            graphBox.drawFrame(1.5, 0, Color(160, 160, 160));

            tinyFont(U"評価値推移（予想最終スコア: -残りマス数）").draw(762, 681, Color(50, 50, 50));

            // 凡例（右上）
            for (int p = 0; p < N_PLAYERS; ++p) {
                double lx = 1230 + p * 82;
                RectF(lx, 685, 14, 10).draw(PlayerColors[p]);
                tinyFont(U"P{}"_fmt(p)).draw(lx + 18, 681, Color(50, 50, 50));
            }

            const double plotX = 796.0;
            const double plotY = 706.0;
            const double plotW = 752.0;
            const double plotH = 150.0;
            RectF(plotX, plotY, plotW, plotH).draw(Color(250, 250, 252));
            RectF(plotX, plotY, plotW, plotH).drawFrame(1.0, 0, Color(200, 200, 205));

            // グラフ用データ点（確定履歴 + 現在手番のAI思考/人間手番バックグラウンド評価のリアルタイム点）
            std::vector<EvalPoint> pts = eval_history;
            if (!game_over && ai_live_scores_valid.load(std::memory_order_relaxed) &&
                (ai_thinking.load() || bg_eval_running.load() || bg_eval_started_ply == ply_count)) {
                if (!pts.empty() && pts.back().ply == ply_count) {
                    for (int p = 0; p < N_PLAYERS; ++p) pts.back().scores[p] = ai_live_scores[p].load(std::memory_order_relaxed);
                } else {
                    EvalPoint livePt;
                    livePt.ply = ply_count;
                    for (int p = 0; p < N_PLAYERS; ++p) livePt.scores[p] = ai_live_scores[p].load(std::memory_order_relaxed);
                    pts.push_back(livePt);
                }
            }

            // Y軸範囲決定（全データ点が収まりつつ可能な限り拡大するよう上下限と目盛幅を動的調整）
            double yMax = 0.0;
            double yMin = -30.0;
            int yStep = 10;
            if (!pts.empty()) {
                double dataMin = pts[0].scores[0];
                double dataMax = pts[0].scores[0];
                for (const auto& ep : pts) {
                    for (int p = 0; p < N_PLAYERS; ++p) {
                        if (ep.scores[p] < dataMin) dataMin = ep.scores[p];
                        if (ep.scores[p] > dataMax) dataMax = ep.scores[p];
                    }
                }
                const double span = dataMax - dataMin;
                const double pad = std::max(0.8, span * 0.12);
                const double rawMin = dataMin - pad;
                const double rawMax = (dataMax <= 0.0) ? std::min(0.0, dataMax + pad) : (dataMax + pad);

                constexpr int candidateSteps[] = { 1, 2, 5, 10, 20 };
                yStep = 20;
                for (int st : candidateSteps) {
                    const double lo = std::floor(rawMin / st) * st;
                    const double hi = std::ceil(rawMax / st) * st;
                    const int nDiv = static_cast<int>(Math::Round((hi - lo) / st));
                    if (nDiv <= 7) {
                        yStep = st;
                        break;
                    }
                }
                yMin = std::floor(rawMin / yStep) * yStep;
                yMax = std::ceil(rawMax / yStep) * yStep;
                if (dataMax <= 0.0 && yMax > 0.0) {
                    yMax = 0.0;
                }
                if (yMax - yMin < static_cast<double>(yStep) * 2.0) {
                    yMin = yMax - static_cast<double>(yStep) * 2.0;
                }
            }

            // 横グリッド線
            for (int yv = static_cast<int>(Math::Round(yMax)); yv >= static_cast<int>(Math::Round(yMin)); yv -= yStep) {
                double ratio = (yMax - static_cast<double>(yv)) / (yMax - yMin);
                double py = plotY + ratio * plotH;
                Line(plotX, py, plotX + plotW, py).draw(1.0, Color(225, 225, 230));
                tinyFont(U"{}"_fmt(yv)).draw(Arg::rightCenter(plotX - 5, py), Color(90, 90, 90));
            }

            int histMaxPly = history.empty() ? 0 : history.back().ply_count;
            int maxPly = std::max(10, histMaxPly);
            int minPly = 0;
            if (!pts.empty()) {
                maxPly = std::max(maxPly, pts.back().ply);
                minPly = std::min(minPly, pts.front().ply);
            }

            // グラフ縦線のマウスドラッグ操作で盤面履歴を移動
            const RectF plotRect(plotX, plotY, plotW, plotH);
            const double curXrInit = static_cast<double>(std::clamp(ply_count, minPly, maxPly) - minPly) / static_cast<double>(std::max(1, maxPly - minPly));
            const double curPxInit = plotX + curXrInit * plotW;
            const RectF cursorHitRect(curPxInit - 10.0, plotY - 8.0, 20.0, plotH + 16.0);
            const bool can_scrub = (!show_io_panel && open_color_picker_player < 0 && history.size() > 1);
            if (can_scrub) {
                if (!dragging_graph_cursor && (cursorHitRect.mouseOver() || plotRect.mouseOver())) {
                    Cursor::RequestStyle(CursorStyle::ResizeLeftRight);
                    if (MouseL.down()) {
                        dragging_graph_cursor = true;
                        clicked_ui_this_frame = true;
                    }
                }
                if (dragging_graph_cursor) {
                    Cursor::RequestStyle(CursorStyle::ResizeLeftRight);
                    if (!MouseL.pressed()) {
                        dragging_graph_cursor = false;
                    } else {
                        double dragRatio = Math::Clamp((Cursor::PosF().x - plotX) / plotW, 0.0, 1.0);
                        int targetPly = static_cast<int>(Math::Round(minPly + dragRatio * (maxPly - minPly)));
                        size_t bestIdx = history_idx;
                        int bestDist = 1 << 30;
                        for (size_t hi = 0; hi < history.size(); ++hi) {
                            int d = std::abs(history[hi].ply_count - targetPly);
                            if (d < bestDist) {
                                bestDist = d;
                                bestIdx = hi;
                            }
                        }
                        if (bestIdx != history_idx) {
                            jump_to_history(bestIdx);
                        }
                    }
                }
            } else {
                dragging_graph_cursor = false;
            }

            // X軸目盛
            int xStep = (maxPly <= 20) ? 5 : 10;
            for (int xv = xStep; xv <= maxPly; xv += xStep) {
                double xr = static_cast<double>(xv - minPly) / static_cast<double>(std::max(1, maxPly - minPly));
                double px = plotX + xr * plotW;
                Line(px, plotY, px, plotY + plotH).draw(1.0, Color(235, 235, 240));
                tinyFont(U"{}手"_fmt(xv)).draw(Arg::topCenter(px, plotY + plotH + 2), Color(90, 90, 90));
            }

            if (pts.empty()) {
                smallFont(U"評価値を計算中...").drawAt(plotX + plotW / 2.0, plotY + plotH / 2.0, Color(150, 150, 150));
            } else {
                // 各プレイヤーの折れ線を描画
                for (int p = 0; p < N_PLAYERS; ++p) {
                    for (size_t i = 0; i < pts.size(); ++i) {
                        double xr = static_cast<double>(pts[i].ply - minPly) / static_cast<double>(std::max(1, maxPly - minPly));
                        double yr = (yMax - Math::Clamp(pts[i].scores[p], yMin, yMax)) / (yMax - yMin);
                        Vec2 curPos(plotX + xr * plotW, plotY + yr * plotH);
                        if (i > 0) {
                            double pxr = static_cast<double>(pts[i - 1].ply - minPly) / static_cast<double>(std::max(1, maxPly - minPly));
                            double pyr = (yMax - Math::Clamp(pts[i - 1].scores[p], yMin, yMax)) / (yMax - yMin);
                            Vec2 prevPos(plotX + pxr * plotW, plotY + pyr * plotH);
                            Line(prevPos, curPos).draw(2.2, PlayerColors[p]);
                        }
                        Circle(curPos, 3.0).draw(PlayerColors[p]);
                    }
                }
            }

            // 現在の手数位置にドラッグ可能な縦線＋つまみを常時描画
            {
                double drawCurXr = static_cast<double>(std::clamp(ply_count, minPly, maxPly) - minPly) / static_cast<double>(std::max(1, maxPly - minPly));
                double drawCurPx = plotX + drawCurXr * plotW;
                const bool highlightLine = dragging_graph_cursor || (can_scrub && cursorHitRect.mouseOver());
                const Color lineColor = highlightLine ? Color(35, 110, 220, 230) : Color(60, 65, 85, 190);
                Line(drawCurPx, plotY, drawCurPx, plotY + plotH).draw(highlightLine ? 2.8 : 2.0, lineColor);
                Triangle(Vec2(drawCurPx - 6.0, plotY - 7.0), Vec2(drawCurPx + 6.0, plotY - 7.0), Vec2(drawCurPx, plotY + 1.0)).draw(lineColor);
            }
        }

        // プレイヤー色選択リスト（ポップアップ）
        if (open_color_picker_player >= 0 && open_color_picker_player < N_PLAYERS) {
            double popupW = 220.0;
            double itemH = 34.0;
            double popupH = 12.0 + 4 * itemH; // 2列 x 4行
            double popupX = infoX + 245;
            double popupY = 100.0 + open_color_picker_player * 140.0 + 38.0;
            if (popupY + popupH > 880.0) {
                popupY = 100.0 + open_color_picker_player * 140.0 - popupH - 4.0;
            }

            RectF popupRect(popupX, popupY, popupW, popupH);
            popupRect.movedBy(3, 3).draw(ColorF(0, 0, 0, 0.18));
            popupRect.draw(Color(255, 255, 255));
            popupRect.drawFrame(1.5, 0, Color(110, 110, 110));

            bool clicked_item = false;
            for (int ci = 0; ci < N_COLOR_PALETTE; ++ci) {
                int col = ci % 2;
                int row = ci / 2;
                RectF itemRect(popupX + 8 + col * 104, popupY + 6 + row * itemH, 98, itemH - 4);
                bool is_cur = (player_color_idx[open_color_picker_player] == ci);
                bool is_hov = itemRect.mouseOver();

                if (is_cur) {
                    itemRect.draw(Color(232, 242, 255));
                    itemRect.drawFrame(1.5, 0, Color(50, 120, 220));
                } else if (is_hov) {
                    itemRect.draw(Color(240, 240, 240));
                    itemRect.drawFrame(1.0, 0, Color(180, 180, 180));
                }

                RectF sw(itemRect.x + 6, itemRect.y + 5, 20, 20);
                sw.draw(ColorPalette[ci].color);
                sw.drawFrame(1.0, 0, Color(60, 60, 60));
                smallFont(ColorPalette[ci].name).draw(itemRect.x + 34, itemRect.y + 2, Color(30, 30, 30));

                if (itemRect.leftClicked()) {
                    player_color_idx[open_color_picker_player] = ci;
                    PlayerColors[open_color_picker_player] = ColorPalette[ci].color;
                    open_color_picker_player = -1;
                    clicked_item = true;
                    break;
                }
            }

            // ポップアップ外クリックで閉じる
            if (!clicked_item && open_color_picker_player >= 0 && MouseL.down() && !popupRect.mouseOver()) {
                RectF triggerArea(infoX + 245, 100.0 + open_color_picker_player * 140.0, 155, 38);
                if (!triggerArea.mouseOver()) {
                    open_color_picker_player = -1;
                }
            }
        }
    }
    
    // メインループ終了時、バックグラウンド評価・AIスレッドが動いていたら中断してjoin
    stop_bg_eval();
    if (ai_thread.joinable()) {
        ai_cancel.store(true, std::memory_order_relaxed);
        ai_thinking.store(false);
        ai_thread.join();
    }
}

//
// - Debug ビルド: プログラムの最適化を減らす代わりに、エラーやクラッシュ時に詳細な情報を得られます。
//
// - Release ビルド: 最大限の最適化でビルドします。
//
// - [デバッグ] メニュー → [デバッグの開始] でプログラムを実行すると、[出力] ウィンドウに詳細なログが表示され、エラーの原因を探せます。
//
// - Visual Studio を更新した直後は、プログラムのリビルド（[ビルド]メニュー → [ソリューションのリビルド]）が必要な場合があります。
//
