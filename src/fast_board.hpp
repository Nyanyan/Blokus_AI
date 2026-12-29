#pragma once

#include <cstdint>
#include <cstring>
#include <cmath>
#include <vector>
#include <array>
#include <algorithm>
#include <mutex>

#ifdef _MSC_VER
#include <intrin.h>
#endif

namespace blokus_fast {

inline int ctz32(uint32_t x) {
#ifdef _MSC_VER
    unsigned long idx;
    _BitScanForward(&idx, x);
    return static_cast<int>(idx);
#else
    return __builtin_ctz(x);
#endif
}

inline int popcount32(uint32_t x) {
#ifdef _MSC_VER
    return static_cast<int>(__popcnt(x));
#else
    return __builtin_popcount(x);
#endif
}

struct FastRng {
    uint64_t state;
    explicit FastRng(uint64_t seed = 0x9e3779b97f4a7c15ULL) : state(seed ? seed : 0x9e3779b97f4a7c15ULL) {}
    inline uint64_t next_u64() {
        uint64_t x = state;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state = x;
        return x * 0x2545F4914F6CDD1DULL;
    }
    inline uint32_t next_u32(uint32_t bound) {
        return static_cast<uint32_t>((static_cast<uint64_t>(static_cast<uint32_t>(next_u64())) * bound) >> 32);
    }
    inline double next_double() {
        return static_cast<double>(next_u64() >> 11) * (1.0 / 9007199254740992.0);
    }
};

constexpr int NUM_CELLS = BOARD_SIZE * BOARD_SIZE; // 400
constexpr int MAX_PIECES = 21;
constexpr uint16_t PLACEMENT_PASS = 0xFFFF;
constexpr uint32_t ROW_MASK = (1u << BOARD_SIZE) - 1u;
constexpr uint32_t INNER_COL_MASK = 0x7FFFEu; // columns 1..18

struct Placement {
    int16_t mino_index;
    int16_t pos;
    uint8_t piece_id;
    uint8_t size;
    uint8_t r0;
    uint8_t h;
    uint8_t er0;
    uint8_t eh;
    uint8_t cnr_count;
    uint8_t pad;
    uint32_t fil[5];
    uint32_t fil_edg[7];
    uint32_t cnr[7];
    float center_score;
};

struct PlacementTable {
    std::vector<Placement> placements;
    std::vector<uint16_t> cell_piece_list;
    uint32_t cell_piece_offset[NUM_CELLS][MAX_PIECES + 1];
    int mino_to_piece[128];
    int piece_size[MAX_PIECES];
    int piece_order_by_size[MAX_PIECES];
    int num_pieces = 0;
    bool initialized = false;
    std::once_flag init_flag;

    void ensure_init() {
        std::call_once(init_flag, [this]() { build(); });
    }

    void build() {
        if (all_minos.empty()) {
            init_unique_minos();
            init_all_minos();
        }

        std::vector<int> fam_reps;
        for (size_t mi = 0; mi < all_minos.size(); ++mi) {
            int rep = all_minos[mi].families[0];
            for (int f : all_minos[mi].families) {
                if (f < rep) rep = f;
            }
            int pid = -1;
            for (size_t k = 0; k < fam_reps.size(); ++k) {
                if (fam_reps[k] == rep) {
                    pid = static_cast<int>(k);
                    break;
                }
            }
            if (pid == -1) {
                pid = static_cast<int>(fam_reps.size());
                fam_reps.push_back(rep);
                piece_size[pid] = all_minos[mi].size;
            }
            mino_to_piece[mi] = pid;
        }
        num_pieces = static_cast<int>(fam_reps.size());

        for (int i = 0; i < num_pieces; ++i) piece_order_by_size[i] = i;
        std::stable_sort(piece_order_by_size, piece_order_by_size + num_pieces,
            [this](int a, int b) { return piece_size[a] > piece_size[b]; });

        std::vector<std::vector<uint16_t>> buckets(NUM_CELLS * MAX_PIECES);
        placements.reserve(31000);

        for (size_t mi = 0; mi < all_minos.size(); ++mi) {
            const Mino& m = all_minos[mi];
            std::vector<int> fil_bits;
            for (int b = 0; b < BOARD_BIT_SIZE; ++b) {
                if (m.mino[FIL_IDX][b]) fil_bits.push_back(b);
            }
            int pid = mino_to_piece[mi];

            for (int pos = 0; pos < BOARD_BIT_SIZE; ++pos) {
                bool ok = true;
                int min_r = BOARD_SIZE, max_r = -1;
                int cells_rc[5][2];
                int n_cells = 0;
                for (int b : fil_bits) {
                    int nb = b + pos;
                    if (nb >= BOARD_BIT_SIZE || !BOARD_MASK[nb]) {
                        ok = false;
                        break;
                    }
                    int br = (nb / BOARD_WITH_WALL_SIZE) - 1;
                    int bc = (nb % BOARD_WITH_WALL_SIZE) - 1;
                    cells_rc[n_cells][0] = br;
                    cells_rc[n_cells][1] = bc;
                    n_cells++;
                    if (br < min_r) min_r = br;
                    if (br > max_r) max_r = br;
                }
                if (!ok) continue;

                Placement pl{};
                pl.mino_index = static_cast<int16_t>(mi);
                pl.pos = static_cast<int16_t>(pos);
                pl.piece_id = static_cast<uint8_t>(pid);
                pl.size = static_cast<uint8_t>(n_cells);
                pl.r0 = static_cast<uint8_t>(min_r);
                pl.h = static_cast<uint8_t>(max_r - min_r + 1);
                int er0 = std::max(0, min_r - 1);
                int er1 = std::min(BOARD_SIZE - 1, max_r + 1);
                pl.er0 = static_cast<uint8_t>(er0);
                pl.eh = static_cast<uint8_t>(er1 - er0 + 1);

                uint32_t full_fil[BOARD_SIZE] = {};
                uint32_t full_edg[BOARD_SIZE] = {};
                uint32_t full_cnr[BOARD_SIZE] = {};

                float cscore = 0.0f;
                for (int k = 0; k < n_cells; ++k) {
                    int r = cells_rc[k][0];
                    int c = cells_rc[k][1];
                    full_fil[r] |= (1u << c);
                    float dr = static_cast<float>(r) - 9.5f;
                    float dc = static_cast<float>(c) - 9.5f;
                    float d = std::sqrt(dr * dr + dc * dc);
                    cscore += (14.0f - d);
                }
                pl.center_score = cscore / static_cast<float>(n_cells);

                for (int r = min_r; r <= max_r; ++r) {
                    uint32_t f = full_fil[r];
                    pl.fil[r - min_r] = f;
                    full_edg[r] |= f | ((f << 1) & ROW_MASK) | (f >> 1);
                    if (r > 0) full_edg[r - 1] |= f;
                    if (r + 1 < BOARD_SIZE) full_edg[r + 1] |= f;
                    uint32_t diag = ((f << 1) & ROW_MASK) | (f >> 1);
                    if (r > 0) full_cnr[r - 1] |= diag;
                    if (r + 1 < BOARD_SIZE) full_cnr[r + 1] |= diag;
                }

                int cnr_cnt = 0;
                for (int r = er0; r <= er1; ++r) {
                    pl.fil_edg[r - er0] = full_edg[r];
                    uint32_t cm = full_cnr[r] & ~full_edg[r];
                    pl.cnr[r - er0] = cm;
                    cnr_cnt += popcount32(cm);
                }
                pl.cnr_count = static_cast<uint8_t>(cnr_cnt);

                uint16_t pl_id = static_cast<uint16_t>(placements.size());
                placements.push_back(pl);

                for (int k = 0; k < n_cells; ++k) {
                    int cell = cells_rc[k][0] * BOARD_SIZE + cells_rc[k][1];
                    buckets[cell * MAX_PIECES + pid].push_back(pl_id);
                }
            }
        }

        size_t total = 0;
        for (const auto& b : buckets) total += b.size();
        cell_piece_list.reserve(total);
        for (int cell = 0; cell < NUM_CELLS; ++cell) {
            for (int pid = 0; pid < MAX_PIECES; ++pid) {
                cell_piece_offset[cell][pid] = static_cast<uint32_t>(cell_piece_list.size());
                const auto& b = buckets[cell * MAX_PIECES + pid];
                cell_piece_list.insert(cell_piece_list.end(), b.begin(), b.end());
            }
            cell_piece_offset[cell][MAX_PIECES] = static_cast<uint32_t>(cell_piece_list.size());
        }
        initialized = true;
    }
};

inline PlacementTable& get_table() {
    static PlacementTable tbl;
    tbl.ensure_init();
    return tbl;
}

struct FastBoard {
    uint32_t occupied[BOARD_SIZE];
    uint32_t forbidden[N_PLAYERS][BOARD_SIZE];
    uint32_t corners[N_PLAYERS][BOARD_SIZE];
    uint32_t usable_pieces[N_PLAYERS];
    int8_t remaining_size[N_PLAYERS];
    uint8_t move_count[N_PLAYERS];

    void init_empty() {
        const auto& tbl = get_table();
        std::memset(occupied, 0, sizeof(occupied));
        std::memset(forbidden, 0, sizeof(forbidden));
        std::memset(corners, 0, sizeof(corners));
        uint32_t full_mask = (1u << tbl.num_pieces) - 1u;
        int total_sz = 0;
        for (int p = 0; p < tbl.num_pieces; ++p) total_sz += tbl.piece_size[p];
        for (int i = 0; i < N_PLAYERS; ++i) {
            usable_pieces[i] = full_mask;
            remaining_size[i] = static_cast<int8_t>(total_sz);
            move_count[i] = 0;
        }
        corners[0][0] = (1u << 0);
        corners[1][0] = (1u << (BOARD_SIZE - 1));
        corners[2][BOARD_SIZE - 1] = (1u << (BOARD_SIZE - 1));
        corners[3][BOARD_SIZE - 1] = (1u << 0);
    }

    static FastBoard from_board(const Board& b) {
        const auto& tbl = get_table();
        FastBoard fb;
        std::memset(fb.occupied, 0, sizeof(fb.occupied));
        std::memset(fb.forbidden, 0, sizeof(fb.forbidden));
        std::memset(fb.corners, 0, sizeof(fb.corners));

        uint32_t pcells[N_PLAYERS][BOARD_SIZE] = {};
        for (int r = 0; r < BOARD_SIZE; ++r) {
            for (int c = 0; c < BOARD_SIZE; ++c) {
                int bit_pos = (r + 1) * BOARD_WITH_WALL_SIZE + (c + 1);
                for (int p = 0; p < N_PLAYERS; ++p) {
                    if (b.cells[p][bit_pos]) {
                        pcells[p][r] |= (1u << c);
                        fb.occupied[r] |= (1u << c);
                        break;
                    }
                }
            }
        }

        static const int start_r[4] = {0, 0, BOARD_SIZE - 1, BOARD_SIZE - 1};
        static const int start_c[4] = {0, BOARD_SIZE - 1, BOARD_SIZE - 1, 0};

        for (int p = 0; p < N_PLAYERS; ++p) {
            bool has_any_stone = false;
            for (int r = 0; r < BOARD_SIZE; ++r) {
                uint32_t f = pcells[p][r];
                if (f) has_any_stone = true;
                fb.forbidden[p][r] |= fb.occupied[r] | f | ((f << 1) & ROW_MASK) | (f >> 1);
                if (r > 0) fb.forbidden[p][r - 1] |= f;
                if (r + 1 < BOARD_SIZE) fb.forbidden[p][r + 1] |= f;
            }
            if (!has_any_stone) {
                if ((fb.occupied[start_r[p]] & (1u << start_c[p])) == 0) {
                    fb.corners[p][start_r[p]] = (1u << start_c[p]);
                }
            } else {
                for (int r = 0; r < BOARD_SIZE; ++r) {
                    uint32_t f = pcells[p][r];
                    if (!f) continue;
                    uint32_t diag = ((f << 1) & ROW_MASK) | (f >> 1);
                    if (r > 0) fb.corners[p][r - 1] |= diag;
                    if (r + 1 < BOARD_SIZE) fb.corners[p][r + 1] |= diag;
                }
                for (int r = 0; r < BOARD_SIZE; ++r) {
                    fb.corners[p][r] &= ~fb.forbidden[p][r];
                }
            }

            uint32_t umask = 0;
            int rem = 0;
            int used_cnt = 0;
            for (size_t mi = 0; mi < b.players[p].minos.size(); ++mi) {
                if (b.players[p].minos[mi].usable) {
                    int pid = tbl.mino_to_piece[mi];
                    if (!(umask & (1u << pid))) {
                        umask |= (1u << pid);
                        rem += tbl.piece_size[pid];
                    }
                }
            }
            for (int pid = 0; pid < tbl.num_pieces; ++pid) {
                if (!(umask & (1u << pid))) used_cnt++;
            }
            fb.usable_pieces[p] = umask;
            fb.remaining_size[p] = static_cast<int8_t>(rem);
            fb.move_count[p] = static_cast<uint8_t>(used_cnt);
        }
        return fb;
    }

    inline void apply_placement(int player_id, uint16_t pl_id) {
        if (pl_id == PLACEMENT_PASS) return;
        const auto& tbl = get_table();
        const Placement& pl = tbl.placements[pl_id];

        for (int i = 0; i < pl.h; ++i) {
            int r = pl.r0 + i;
            uint32_t f = pl.fil[i];
            occupied[r] |= f;
            for (int k = 0; k < N_PLAYERS; ++k) {
                if (k != player_id) {
                    forbidden[k][r] |= f;
                    corners[k][r] &= ~f;
                }
            }
        }
        for (int i = 0; i < pl.eh; ++i) {
            int r = pl.er0 + i;
            forbidden[player_id][r] |= pl.fil_edg[i];
            corners[player_id][r] = (corners[player_id][r] | pl.cnr[i]) & ~forbidden[player_id][r];
        }

        usable_pieces[player_id] &= ~(1u << pl.piece_id);
        remaining_size[player_id] -= static_cast<int8_t>(pl.size);
        move_count[player_id]++;
    }

    int generate_legal_placements(int player_id, uint16_t* out_buf, int max_out = 4096) const {
        const auto& tbl = get_table();
        uint32_t umask = usable_pieces[player_id];
        if (umask == 0) return 0;

        uint32_t visited[BOARD_SIZE] = {};
        int count = 0;
        const uint32_t* p_corners = corners[player_id];
        const uint32_t* p_forb = forbidden[player_id];

        for (int r = 0; r < BOARD_SIZE; ++r) {
            uint32_t cm = p_corners[r];
            while (cm) {
                int c = ctz32(cm);
                cm &= cm - 1;
                int cell = r * BOARD_SIZE + c;
                const uint32_t* offsets = tbl.cell_piece_offset[cell];

                uint32_t pm = umask;
                while (pm) {
                    int pid = ctz32(pm);
                    pm &= pm - 1;
                    uint32_t beg = offsets[pid];
                    uint32_t end = offsets[pid + 1];
                    for (uint32_t idx = beg; idx < end; ++idx) {
                        uint16_t pl_id = tbl.cell_piece_list[idx];
                        const Placement& pl = tbl.placements[pl_id];
                        bool ok = true;
                        for (int i = 0; i < pl.h; ++i) {
                            int rr = pl.r0 + i;
                            if ((pl.fil[i] & (p_forb[rr] | visited[rr])) != 0) {
                                ok = false;
                                break;
                            }
                        }
                        if (ok) {
                            if (count < max_out) out_buf[count++] = pl_id;
                        }
                    }
                }
                visited[r] |= (1u << c);
            }
        }
        return count;
    }

    inline float score_placement(int player_id, uint16_t pl_id) const {
        const auto& tbl = get_table();
        const Placement& pl = tbl.placements[pl_id];
        const uint32_t* p_forb = forbidden[player_id];
        const uint32_t* p_cnr = corners[player_id];
        const int mc = move_count[player_id];

        // 1. Piece size & shape curve (deploy bulky 5-cell pieces early, preserve 1-2 cell pieces for endgame)
        float s = static_cast<float>(pl.size) * 4.4f;
        if (pl.size == 5) {
            s += 1.8f;
            if (pl.h >= 3) s += 0.50f;
        } else if (pl.size == 4) {
            s += 0.65f;
        } else if (pl.size == 1 && mc < 10) {
            s -= 3.0f;
        } else if (pl.size == 2 && mc < 7) {
            s -= 1.5f;
        }

        // 2. Center control (stronger in opening moves)
        float center_w = (mc < 7) ? (0.55f - 0.06f * mc) : 0.06f;
        s += pl.center_score * center_w;

        // 3. Own corner delta + openness of new corners (2-step mobility)
        int new_inner_cnr = 0;
        int new_edge_cnr = 0;
        int lost_cnr = 0;
        int open_dirs = 0;
        constexpr uint32_t ROW_MASK = (1u << BOARD_SIZE) - 1u;
        for (int i = 0; i < pl.eh; ++i) {
            int r = pl.er0 + i;
            uint32_t new_forb = p_forb[r] | pl.fil_edg[i];
            uint32_t added = pl.cnr[i] & ~new_forb & ~p_cnr[r];
            uint32_t removed = p_cnr[r] & pl.fil_edg[i];
            if (added) {
                uint32_t inner = (r >= 1 && r <= BOARD_SIZE - 2) ? (added & INNER_COL_MASK) : 0u;
                new_inner_cnr += popcount32(inner);
                new_edge_cnr += popcount32(added ^ inner);

                uint32_t free_r = (~occupied[r]) & ROW_MASK;
                open_dirs += popcount32(((added << 1) & ROW_MASK) & free_r);
                open_dirs += popcount32((added >> 1) & free_r);
                if (r > 0) open_dirs += popcount32(added & ((~occupied[r - 1]) & ROW_MASK));
                if (r + 1 < BOARD_SIZE) open_dirs += popcount32(added & ((~occupied[r + 1]) & ROW_MASK));
            }
            lost_cnr += popcount32(removed);
        }
        s += static_cast<float>(new_inner_cnr) * 1.15f
           + static_cast<float>(new_edge_cnr) * 0.60f
           + static_cast<float>(open_dirs) * 0.35f
           - static_cast<float>(lost_cnr) * 0.85f;

        // 4. Threat-weighted blocking of opponents' active corners
        int min_opp_rem = 100;
        for (int k = 0; k < N_PLAYERS; ++k) {
            if (k != player_id && remaining_size[k] < min_opp_rem) min_opp_rem = remaining_size[k];
        }
        float opp_block_score = 0.0f;
        for (int k = 0; k < N_PLAYERS; ++k) {
            if (k == player_id) continue;
            int blk = 0;
            for (int i = 0; i < pl.h; ++i) {
                int r = pl.r0 + i;
                blk += popcount32(pl.fil[i] & corners[k][r]);
            }
            if (blk > 0) {
                float w = (remaining_size[k] <= min_opp_rem + 5) ? 1.80f : 1.15f;
                opp_block_score += static_cast<float>(blk) * w;
            }
        }
        s += opp_block_score;

        return s;
    }

    void random_playout(int start_player, FastRng& rng) {
        uint16_t buf[2048];
        int cur = start_player;
        uint8_t dead_mask = 0;
        while (dead_mask != 0x0F) {
            if (!(dead_mask & (1u << cur))) {
                int n = generate_legal_placements(cur, buf, 2048);
                if (n == 0) {
                    dead_mask |= (1u << cur);
                } else {
                    apply_placement(cur, buf[rng.next_u32(static_cast<uint32_t>(n))]);
                }
            }
            cur = (cur + 1) & 3;
        }
    }

    void smart_playout(int start_player, FastRng& rng) {
        const auto& tbl = get_table();
        int cur = start_player;
        uint8_t dead_mask = 0;

        while (dead_mask != 0x0F) {
            if (!(dead_mask & (1u << cur))) {
                uint32_t umask = usable_pieces[cur];
                if (umask == 0) {
                    dead_mask |= (1u << cur);
                    cur = (cur + 1) & 3;
                    continue;
                }

                int c_cells[128];
                int n_corners = 0;
                const uint32_t* p_corners = corners[cur];
                for (int r = 0; r < BOARD_SIZE; ++r) {
                    uint32_t cm = p_corners[r];
                    while (cm) {
                        int c = ctz32(cm);
                        cm &= cm - 1;
                        if (n_corners < 128) c_cells[n_corners++] = r * BOARD_SIZE + c;
                    }
                }
                if (n_corners == 0) {
                    dead_mask |= (1u << cur);
                    cur = (cur + 1) & 3;
                    continue;
                }

                bool solo_alive = ((dead_mask | (1u << cur)) == 0x0F);

                uint32_t opp_corners[BOARD_SIZE];
                if (!solo_alive) {
                    const int o1 = (cur + 1) & 3;
                    const int o2 = (cur + 2) & 3;
                    const int o3 = (cur + 3) & 3;
                    for (int r = 0; r < BOARD_SIZE; ++r) {
                        opp_corners[r] = corners[o1][r] | corners[o2][r] | corners[o3][r];
                    }
                }

                const uint32_t* p_forb = forbidden[cur];
                int mc = move_count[cur];
                float center_w = (mc < 6) ? 0.42f : 0.04f;
                float noise_scale = solo_alive ? (0.3f / 256.0f) : (2.6f / 256.0f);

                int c_start = (n_corners > 1) ? static_cast<int>(rng.next_u32(static_cast<uint32_t>(n_corners))) : 0;

                uint16_t best_pl = PLACEMENT_PASS;
                float best_sc = -1e9f;
                int found_size = 0;
                int cand_count = 0;
                const int max_cand = solo_alive ? 56 : 32;

                static constexpr int size_beg[5] = { 0, 12, 17, 19, 20 };
                static constexpr int size_len[5] = { 12, 5, 2, 1, 1 };

                // Outer loop: piece size 5 down to 1; within each size, iterate corners outer so we sample across the whole board!
                for (int sg = 0; sg < 5; ++sg) {
                    int beg_oi = size_beg[sg];
                    int len_oi = size_len[sg];
                    int psz = 5 - sg;
                    if (found_size > 0 && psz < found_size) break;

                    // Collect usable pieces in this size group
                    int avail_p[12];
                    int n_avail = 0;
                    for (int pi = 0; pi < len_oi; ++pi) {
                        int pid = tbl.piece_order_by_size[beg_oi + pi];
                        if (umask & (1u << pid)) avail_p[n_avail++] = pid;
                    }
                    if (n_avail == 0) continue;

                    int p_off = (n_avail > 1) ? static_cast<int>(rng.next_u32(static_cast<uint32_t>(n_avail))) : 0;
                    int per_corner_cap = solo_alive ? 16 : 6;

                    for (int ci = 0; ci < n_corners; ++ci) {
                        int cell = c_cells[(c_start + ci) % n_corners];
                        int corner_found = 0;
                        for (int pi = 0; pi < n_avail; ++pi) {
                            int pid = avail_p[(p_off + pi) % n_avail];
                            uint32_t beg = tbl.cell_piece_offset[cell][pid];
                            uint32_t end = tbl.cell_piece_offset[cell][pid + 1];
                            for (uint32_t idx = beg; idx < end; ++idx) {
                                uint16_t pl_id = tbl.cell_piece_list[idx];
                                const Placement& pl = tbl.placements[pl_id];
                                bool ok = true;
                                int opp_blk = 0;
                                for (int i = 0; i < pl.h; ++i) {
                                    int rr = pl.r0 + i;
                                    uint32_t f = pl.fil[i];
                                    if ((f & p_forb[rr]) != 0) {
                                        ok = false;
                                        break;
                                    }
                                    if (!solo_alive) opp_blk += popcount32(f & opp_corners[rr]);
                                }
                                if (!ok) continue;

                                if (found_size == 0) found_size = psz;
                                int new_cnr = 0;
                                for (int i = 0; i < pl.eh; ++i) {
                                    int rr = pl.er0 + i;
                                    new_cnr += popcount32(pl.cnr[i] & ~p_forb[rr]);
                                }
                                float noise = static_cast<float>(rng.next_u64() & 255u) * noise_scale;
                                float sc = static_cast<float>(psz) * 3.4f
                                         + pl.center_score * center_w
                                         + static_cast<float>(opp_blk) * 1.6f
                                         + static_cast<float>(new_cnr) * 0.72f
                                         + noise;
                                if (sc > best_sc) {
                                    best_sc = sc;
                                    best_pl = pl_id;
                                }
                                ++cand_count;
                                if (cand_count >= max_cand) goto done_move;
                                if (++corner_found >= per_corner_cap) break;
                            }
                            if (corner_found >= per_corner_cap) break;
                        }
                    }
                }
                done_move:

                if (best_pl == PLACEMENT_PASS) {
                    dead_mask |= (1u << cur);
                } else {
                    apply_placement(cur, best_pl);
                }
            }
            cur = (cur + 1) & 3;
        }
    }

    inline void compute_rewards(double out_rewards[N_PLAYERS]) const {
        int scores[N_PLAYERS];
        int max_score = -1000;
        for (int p = 0; p < N_PLAYERS; ++p) {
            scores[p] = -static_cast<int>(remaining_size[p]);
            if (scores[p] > max_score) max_score = scores[p];
        }
        int tie_count = 0;
        for (int p = 0; p < N_PLAYERS; ++p) {
            if (scores[p] == max_score) tie_count++;
        }

        for (int p = 0; p < N_PLAYERS; ++p) {
            double win_share = (scores[p] == max_score) ? (1.0 / static_cast<double>(tie_count)) : 0.0;
            int best_other = -1000;
            for (int q = 0; q < N_PLAYERS; ++q) {
                if (q != p && scores[q] > best_other) best_other = scores[q];
            }
            double margin = static_cast<double>(scores[p] - best_other);
            double margin_term = 1.0 / (1.0 + std::exp(-margin * 0.12));
            out_rewards[p] = 0.70 * win_share + 0.30 * margin_term;
        }
    }
};

} // namespace blokus_fast