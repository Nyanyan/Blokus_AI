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

inline int popcount64(uint64_t x) {
#ifdef _MSC_VER
    return static_cast<int>(__popcnt64(x));
#else
    return __builtin_popcountll(x);
#endif
}

// Build 4-row zero-padded, 4-bit left-shifted row array for branchless 41-bit diamond extraction
inline void build_padded_rows(const uint32_t src[BOARD_SIZE], uint32_t dst[28]) {
    dst[0] = dst[1] = dst[2] = dst[3] = 0u;
    for (int r = 0; r < BOARD_SIZE; ++r) dst[r + 4] = src[r] << 4;
    dst[24] = dst[25] = dst[26] = dst[27] = 0u;
}

// Extract the 41-bit Manhattan-distance <= 4 diamond centered at (r, c) into bits 0..40 (bits 41..63 are 0)
inline uint64_t extract_diamond41(const uint32_t fp[28], int r, int c) {
    const int rr = r + 4;
    uint64_t m = static_cast<uint64_t>((fp[rr - 4] >> (c + 4)) & 0x001u);
    m |= static_cast<uint64_t>((fp[rr - 3] >> (c + 3)) & 0x007u) << 1;
    m |= static_cast<uint64_t>((fp[rr - 2] >> (c + 2)) & 0x01Fu) << 4;
    m |= static_cast<uint64_t>((fp[rr - 1] >> (c + 1)) & 0x07Fu) << 9;
    m |= static_cast<uint64_t>((fp[rr    ] >> (c    )) & 0x1FFu) << 16;
    m |= static_cast<uint64_t>((fp[rr + 1] >> (c + 1)) & 0x07Fu) << 25;
    m |= static_cast<uint64_t>((fp[rr + 2] >> (c + 2)) & 0x01Fu) << 32;
    m |= static_cast<uint64_t>((fp[rr + 3] >> (c + 3)) & 0x007u) << 37;
    m |= static_cast<uint64_t>((fp[rr + 4] >> (c + 4)) & 0x001u) << 40;
    return m;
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
    std::vector<uint64_t> cell_piece_packed; // bits 0..40 = 41-bit diamond mask, bits 48..63 = pl_id
    uint32_t cell_piece_offset[NUM_CELLS][MAX_PIECES + 1];
    int mino_to_piece[128];
    int piece_size[MAX_PIECES];
    int piece_order_by_size[MAX_PIECES];
    float piece_awkwardness[MAX_PIECES];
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

        for (int i = 0; i < num_pieces; ++i) {
            piece_order_by_size[i] = i;
            piece_awkwardness[i] = 0.0f;
        }
        // Compute shape awkwardness (bulky 3x3 pentominoes like X, W, F, T, Z, V, U should be shed earlier)
        for (size_t mi = 0; mi < all_minos.size(); ++mi) {
            int pid = mino_to_piece[mi];
            if (piece_awkwardness[pid] != 0.0f) continue;
            const Mino& m = all_minos[mi];
            int min_r = 99, max_r = -1, min_c = 99, max_c = -1;
            for (int b = 0; b < BOARD_BIT_SIZE; ++b) {
                if (m.mino[FIL_IDX][b]) {
                    int r = b / BOARD_WITH_WALL_SIZE;
                    int c = b % BOARD_WITH_WALL_SIZE;
                    if (r < min_r) min_r = r;
                    if (r > max_r) max_r = r;
                    if (c < min_c) min_c = c;
                    if (c > max_c) max_c = c;
                }
            }
            int bh = max_r - min_r + 1;
            int bw = max_c - min_c + 1;
            int bbox = bh * bw;
            int sz = piece_size[pid];
            // Bulkiness = empty bounding-box slack + 3x3 footprint penalty (shed bulky shapes early, save sleek/compact ones)
            float awk = 0.0f;
            if (sz == 5) {
                if (bh == 3 && bw == 3) awk = 1.10f;       // X, W, F, T, Z, V, U
                else if (bbox == 8) awk = 0.55f;           // N, Y, L5
                else if (bbox == 6) awk = 0.20f;           // P (compact)
                else awk = 0.35f;                          // I5 (1x5)
            } else if (sz == 4) {
                if (bh == 2 && bw == 2) awk = 0.10f;       // O4 (2x2 compact)
                else if (bbox == 6) awk = 0.55f;           // T4, Z4, L4
                else awk = 0.25f;                          // I4
            }
            piece_awkwardness[pid] = awk;
        }
        std::stable_sort(piece_order_by_size, piece_order_by_size + num_pieces,
            [this](int a, int b) {
                if (piece_size[a] != piece_size[b]) return piece_size[a] > piece_size[b];
                return piece_awkwardness[a] > piece_awkwardness[b];
            });

        std::vector<std::vector<uint64_t>> buckets(NUM_CELLS * MAX_PIECES);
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

                uint32_t fp[28];
                build_padded_rows(full_fil, fp);
                uint64_t id_hi = static_cast<uint64_t>(pl_id) << 48;
                for (int k = 0; k < n_cells; ++k) {
                    int cr = cells_rc[k][0];
                    int cc = cells_rc[k][1];
                    int cell = cr * BOARD_SIZE + cc;
                    uint64_t dmask = extract_diamond41(fp, cr, cc);
                    buckets[cell * MAX_PIECES + pid].push_back(dmask | id_hi);
                }
            }
        }

        size_t total = 0;
        for (const auto& b : buckets) total += b.size();
        cell_piece_packed.reserve(total);
        for (int cell = 0; cell < NUM_CELLS; ++cell) {
            for (int pid = 0; pid < MAX_PIECES; ++pid) {
                cell_piece_offset[cell][pid] = static_cast<uint32_t>(cell_piece_packed.size());
                const auto& b = buckets[cell * MAX_PIECES + pid];
                cell_piece_packed.insert(cell_piece_packed.end(), b.begin(), b.end());
            }
            cell_piece_offset[cell][MAX_PIECES] = static_cast<uint32_t>(cell_piece_packed.size());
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

    // Extract corners that have at least one orthogonally adjacent non-forbidden cell (size >= 2 can expand)
    inline void compute_steppable_corners(int p, uint32_t out_step[BOARD_SIZE]) const {
        const uint32_t* pf = forbidden[p];
        const uint32_t* pc = corners[p];
        for (int r = 0; r < BOARD_SIZE; ++r) {
            uint32_t cm = pc[r];
            if (!cm) { out_step[r] = 0u; continue; }
            uint32_t open_r = (~pf[r]) & ROW_MASK;
            uint32_t has_step = ((open_r << 1) & ROW_MASK) | (open_r >> 1);
            if (r > 0) has_step |= (~pf[r - 1]) & ROW_MASK;
            if (r + 1 < BOARD_SIZE) has_step |= (~pf[r + 1]) & ROW_MASK;
            out_step[r] = cm & has_step;
        }
    }

    // Permanently absorb 1-cell isolated corners into forbidden when monomino is unavailable
    inline void absorb_isolated_corners(int p) {
        uint32_t* pf = forbidden[p];
        uint32_t* pc = corners[p];
        for (int r = 0; r < BOARD_SIZE; ++r) {
            uint32_t cm = pc[r];
            if (!cm) continue;
            uint32_t open_r = (~pf[r]) & ROW_MASK;
            uint32_t has_step = ((open_r << 1) & ROW_MASK) | (open_r >> 1);
            if (r > 0) has_step |= (~pf[r - 1]) & ROW_MASK;
            if (r + 1 < BOARD_SIZE) has_step |= (~pf[r + 1]) & ROW_MASK;
            uint32_t dead_c = cm & ~has_step;
            if (dead_c) {
                pf[r] |= dead_c;
                pc[r] &= ~dead_c;
            }
        }
    }

    // Exact monotonic dead-corner absorption: if a corner has 0 legal placements now,
    // it can never be covered by any future placement of player p; move it into forbidden[p].
    // Returns true if player p still has at least one legal placement.
    bool prune_dead_corners(int p) {
        const auto& tbl = get_table();
        uint32_t umask = usable_pieces[p];
        if (umask == 0) {
            for (int r = 0; r < BOARD_SIZE; ++r) corners[p][r] = 0u;
            return false;
        }
        uint32_t mono_bit = (1u << tbl.piece_order_by_size[20]);
        if (umask & mono_bit) {
            for (int r = 0; r < BOARD_SIZE; ++r) {
                if (corners[p][r]) return true;
            }
            return false;
        }

        absorb_isolated_corners(p);

        uint32_t* pf = forbidden[p];
        uint32_t* pc = corners[p];
        uint32_t fp[28];
        build_padded_rows(pf, fp);
        const uint64_t* packed_arr = tbl.cell_piece_packed.data();
        bool any_alive = false;
        for (int r = 0; r < BOARD_SIZE; ++r) {
            uint32_t cm = pc[r];
            while (cm) {
                int c = ctz32(cm);
                cm &= cm - 1;
                int cell = r * BOARD_SIZE + c;
                const uint32_t* offsets = tbl.cell_piece_offset[cell];
                const uint64_t forb64 = extract_diamond41(fp, r, c);
                bool cell_ok = false;
                uint32_t pm = umask;
                while (pm && !cell_ok) {
                    int pid = ctz32(pm);
                    pm &= pm - 1;
                    uint32_t beg = offsets[pid];
                    uint32_t end = offsets[pid + 1];
                    for (uint32_t idx = beg; idx < end; ++idx) {
                        if ((packed_arr[idx] & forb64) == 0) {
                            cell_ok = true;
                            break;
                        }
                    }
                }
                if (cell_ok) {
                    any_alive = true;
                } else {
                    pf[r] |= (1u << c);
                    pc[r] &= ~(1u << c);
                    fp[r + 4] |= (1u << (c + 4));
                }
            }
        }
        return any_alive;
    }

    void prune_all_dead_corners(uint8_t& dead_mask) {
        for (int p = 0; p < N_PLAYERS; ++p) {
            if (!(dead_mask & (1u << p))) {
                if (!prune_dead_corners(p)) {
                    dead_mask |= static_cast<uint8_t>(1u << p);
                }
            }
        }
    }

    int generate_legal_placements(int player_id, uint16_t* out_buf, int max_out = 4096) const {
        const auto& tbl = get_table();
        uint32_t umask = usable_pieces[player_id];
        if (umask == 0) return 0;

        const uint32_t* p_corners = corners[player_id];
        const uint32_t* p_forb = forbidden[player_id];
        uint32_t fp[28];
        build_padded_rows(p_forb, fp);
        const uint64_t* packed_arr = tbl.cell_piece_packed.data();
        int count = 0;

        for (int r = 0; r < BOARD_SIZE; ++r) {
            uint32_t cm = p_corners[r];
            while (cm) {
                int c = ctz32(cm);
                cm &= cm - 1;
                int cell = r * BOARD_SIZE + c;
                const uint32_t* offsets = tbl.cell_piece_offset[cell];
                const uint64_t forb64 = extract_diamond41(fp, r, c);

                uint32_t pm = umask;
                while (pm) {
                    int pid = ctz32(pm);
                    pm &= pm - 1;
                    uint32_t beg = offsets[pid];
                    uint32_t end = offsets[pid + 1];
                    for (uint32_t idx = beg; idx < end; ++idx) {
                        uint64_t packed = packed_arr[idx];
                        if ((packed & forb64) == 0) {
                            if (count < max_out) out_buf[count++] = static_cast<uint16_t>(packed >> 48);
                        }
                    }
                }
                // Mark processed corner in padded forbidden mask: exact 1-instruction deduplication
                fp[r + 4] |= (1u << (c + 4));
            }
        }
        return count;
    }

    struct ScoreContext {
        int mc;
        float center_w;
        float own_cnr_mult;
        float opp_blk_w[3];
        uint32_t free_row[BOARD_SIZE];
        uint32_t opp_cnr[3][BOARD_SIZE];
        uint32_t opp_forb_empty[3][BOARD_SIZE];
    };

    inline void build_score_context(int player_id, ScoreContext& ctx, uint8_t dead_mask = 0) const {
        const auto& tbl = get_table();
        const uint32_t mono_bit = (1u << tbl.piece_order_by_size[20]);
        ctx.mc = move_count[player_id];
        ctx.center_w = (ctx.mc < 7) ? (0.55f * (1.0f - 0.11f * ctx.mc)) : 0.06f;

        uint32_t own_step[BOARD_SIZE];
        const bool own_only_mono = (usable_pieces[player_id] == mono_bit);
        if (!own_only_mono) compute_steppable_corners(player_id, own_step);

        int own_cnr_cnt = 0;
        for (int r = 0; r < BOARD_SIZE; ++r) {
            own_cnr_cnt += popcount32(own_only_mono ? corners[player_id][r] : own_step[r]);
            ctx.free_row[r] = (~occupied[r]) & ROW_MASK;
        }
        ctx.own_cnr_mult = 1.0f + 2.30f / static_cast<float>(own_cnr_cnt + 2);

        int min_opp_rem = 100;
        for (int k = 0; k < N_PLAYERS; ++k) {
            if (k != player_id && !(dead_mask & (1u << k)) && remaining_size[k] < min_opp_rem) {
                min_opp_rem = remaining_size[k];
            }
        }
        int oi = 0;
        for (int k = 0; k < N_PLAYERS; ++k) {
            if (k == player_id) continue;
            if (dead_mask & (1u << k)) {
                for (int r = 0; r < BOARD_SIZE; ++r) {
                    ctx.opp_cnr[oi][r] = 0u;
                    ctx.opp_forb_empty[oi][r] = 0u;
                }
                ctx.opp_blk_w[oi] = 0.0f;
                oi++;
                continue;
            }
            uint32_t opp_step[BOARD_SIZE];
            const bool opp_only_mono = (usable_pieces[k] == mono_bit);
            if (!opp_only_mono) compute_steppable_corners(k, opp_step);
            int opp_cnr_cnt = 0;
            for (int r = 0; r < BOARD_SIZE; ++r) {
                uint32_t fr = ctx.free_row[r];
                uint32_t oc = opp_only_mono ? corners[k][r] : opp_step[r];
                ctx.opp_cnr[oi][r] = oc;
                ctx.opp_forb_empty[oi][r] = forbidden[k][r] & fr;
                opp_cnr_cnt += popcount32(oc);
            }
            if (opp_cnr_cnt == 0) {
                ctx.opp_blk_w[oi] = 0.0f;
            } else {
                float base_w = (remaining_size[k] <= min_opp_rem + 5) ? 1.80f : 0.80f;
                ctx.opp_blk_w[oi] = base_w + (2.00f / static_cast<float>(opp_cnr_cnt + 1));
            }
            oi++;
        }
    }

    inline float score_placement_ctx(int player_id, uint16_t pl_id, const ScoreContext& ctx) const {
        const auto& tbl = get_table();
        const Placement& pl = tbl.placements[pl_id];
        const uint32_t* p_forb = forbidden[player_id];
        const uint32_t* p_cnr = corners[player_id];

        float s = static_cast<float>(pl.size) * 5.40f + tbl.piece_awkwardness[pl.piece_id] * 0.90f;
        if (pl.size == 5) {
            s += 2.20f;
        } else if (pl.size == 4) {
            s += 0.60f;
        } else if (pl.size <= 2 && ctx.mc < 9) {
            s -= 2.50f * static_cast<float>(3 - pl.size);
        }

        s += pl.center_score * ctx.center_w;

        int new_inner_cnr = 0;
        int new_edge_cnr = 0;
        int lost_cnr = 0;
        int open_dirs = 0;
        int prot_cnr = 0;
        int cont_cnr = 0;
        int opp_choke = 0;
        for (int i = 0; i < pl.eh; ++i) {
            int r = pl.er0 + i;
            uint32_t fe = pl.fil_edg[i];
            uint32_t new_forb = p_forb[r] | fe;
            uint32_t added = pl.cnr[i] & ~new_forb & ~p_cnr[r];
            if (added) {
                uint32_t inner = (r >= 1 && r <= BOARD_SIZE - 2) ? (added & INNER_COL_MASK) : 0u;
                new_inner_cnr += popcount32(inner);
                new_edge_cnr += popcount32(added ^ inner);

                uint32_t free_r = ctx.free_row[r];
                open_dirs += popcount32(((added << 1) & ROW_MASK) & free_r);
                open_dirs += popcount32((added >> 1) & free_r);
                if (r > 0) open_dirs += popcount32(added & ctx.free_row[r - 1]);
                if (r + 1 < BOARD_SIZE) open_dirs += popcount32(added & ctx.free_row[r + 1]);

                prot_cnr += popcount32(added & ctx.opp_forb_empty[0][r])
                          + popcount32(added & ctx.opp_forb_empty[1][r])
                          + popcount32(added & ctx.opp_forb_empty[2][r]);
                cont_cnr += popcount32(added & ctx.opp_cnr[0][r])
                          + popcount32(added & ctx.opp_cnr[1][r])
                          + popcount32(added & ctx.opp_cnr[2][r]);
            }
            lost_cnr += popcount32(p_cnr[r] & fe);
            opp_choke += popcount32(fe & ctx.opp_cnr[0][r])
                       + popcount32(fe & ctx.opp_cnr[1][r])
                       + popcount32(fe & ctx.opp_cnr[2][r]);
        }
        s += (static_cast<float>(new_inner_cnr) * 1.40f
            + static_cast<float>(new_edge_cnr) * 0.98f
            - static_cast<float>(lost_cnr) * 0.85f) * ctx.own_cnr_mult
           + static_cast<float>(open_dirs) * 0.30f
           + static_cast<float>(prot_cnr) * 0.65f
           - static_cast<float>(cont_cnr) * 0.45f;

        int blk0 = 0, blk1 = 0, blk2 = 0, opp_flush = 0;
        for (int i = 0; i < pl.h; ++i) {
            int r = pl.r0 + i;
            uint32_t f = pl.fil[i];
            blk0 += popcount32(f & ctx.opp_cnr[0][r]);
            blk1 += popcount32(f & ctx.opp_cnr[1][r]);
            blk2 += popcount32(f & ctx.opp_cnr[2][r]);
            opp_flush += popcount32(f & ctx.opp_forb_empty[0][r])
                       + popcount32(f & ctx.opp_forb_empty[1][r])
                       + popcount32(f & ctx.opp_forb_empty[2][r]);
        }
        s += static_cast<float>(blk0) * ctx.opp_blk_w[0]
           + static_cast<float>(blk1) * ctx.opp_blk_w[1]
           + static_cast<float>(blk2) * ctx.opp_blk_w[2]
           + static_cast<float>(opp_choke) * 0.80f
           + static_cast<float>(opp_flush) * 0.30f;

        return s;
    }

    inline float score_placement(int player_id, uint16_t pl_id) const {
        ScoreContext ctx;
        build_score_context(player_id, ctx);
        return score_placement_ctx(player_id, pl_id, ctx);
    }

    // Fast 2-step bitboard Voronoi territory + corner mobility evaluator.
    // Outputs estimated final score (-remaining_size at game end) for each player in [-89, 0].
    inline void evaluate_heuristic_scores(double out_scores[N_PLAYERS]) const {
        constexpr uint32_t BOARD_ROW_MASK = (1u << BOARD_SIZE) - 1u;
        uint32_t reach[N_PLAYERS][BOARD_SIZE];
        int inner_cnr[N_PLAYERS] = {0, 0, 0, 0};
        int edge_cnr[N_PLAYERS] = {0, 0, 0, 0};

        for (int p = 0; p < N_PLAYERS; ++p) {
            if (usable_pieces[p] == 0) {
                for (int r = 0; r < BOARD_SIZE; ++r) reach[p][r] = 0u;
                continue;
            }
            uint32_t tmp[BOARD_SIZE];
            int c_tot = 0;
            for (int r = 0; r < BOARD_SIZE; ++r) {
                uint32_t c = corners[p][r];
                tmp[r] = c;
                if (c) {
                    uint32_t ic = (r >= 1 && r <= BOARD_SIZE - 2) ? (c & INNER_COL_MASK) : 0u;
                    int ni = popcount32(ic);
                    int ne = popcount32(c ^ ic);
                    inner_cnr[p] += ni;
                    edge_cnr[p] += ne;
                    c_tot += ni + ne;
                }
            }
            if (c_tot == 0) {
                for (int r = 0; r < BOARD_SIZE; ++r) reach[p][r] = 0u;
                continue;
            }
            const uint32_t* pf = forbidden[p];
            // Step 1 dilation
            uint32_t r1[BOARD_SIZE];
            for (int r = 0; r < BOARD_SIZE; ++r) {
                uint32_t m = tmp[r];
                uint32_t d = m | ((m << 1) & BOARD_ROW_MASK) | (m >> 1);
                if (r > 0) d |= tmp[r - 1];
                if (r + 1 < BOARD_SIZE) d |= tmp[r + 1];
                r1[r] = d & (~pf[r]) & BOARD_ROW_MASK;
            }
            // Step 2 dilation
            for (int r = 0; r < BOARD_SIZE; ++r) {
                uint32_t m = r1[r];
                uint32_t d = m | ((m << 1) & BOARD_ROW_MASK) | (m >> 1);
                if (r > 0) d |= r1[r - 1];
                if (r + 1 < BOARD_SIZE) d |= r1[r + 1];
                reach[p][r] = d & (~pf[r]) & BOARD_ROW_MASK;
            }
        }

        // Compute exclusive vs contested reachable territory
        for (int p = 0; p < N_PLAYERS; ++p) {
            int rem = static_cast<int>(remaining_size[p]);
            if (rem == 0 || (inner_cnr[p] + edge_cnr[p]) == 0) {
                out_scores[p] = -static_cast<double>(rem);
                continue;
            }
            const int o1 = (p + 1) & 3;
            const int o2 = (p + 2) & 3;
            const int o3 = (p + 3) & 3;
            int excl = 0;
            int shared = 0;
            for (int r = 0; r < BOARD_SIZE; ++r) {
                uint32_t rp = reach[p][r];
                if (!rp) continue;
                uint32_t ro = reach[o1][r] | reach[o2][r] | reach[o3][r];
                excl += popcount32(rp & ~ro);
                shared += popcount32(rp & ro);
            }
            // Estimate how many of the remaining squares player p can still place
            double cap = 0.58 * static_cast<double>(excl)
                       + 0.25 * static_cast<double>(shared)
                       + 1.35 * static_cast<double>(inner_cnr[p])
                       + 0.70 * static_cast<double>(edge_cnr[p]);
            // Small-piece flexibility bonus (easier to fit remaining squares)
            const auto& tbl = get_table();
            uint32_t um = usable_pieces[p];
            if (um & (1u << tbl.piece_order_by_size[20])) cap += 0.6; // monomino
            if (um & (1u << tbl.piece_order_by_size[19])) cap += 0.4; // domino
            if (cap > static_cast<double>(rem)) cap = static_cast<double>(rem);
            out_scores[p] = -static_cast<double>(rem) + cap;
        }
    }

    static inline void compute_rewards_from_scores(const double scores[N_PLAYERS], double out_rewards[N_PLAYERS]) {
        // Smooth win-share + margin reward so continuous heuristic scores work seamlessly
        double max_sc = scores[0];
        for (int p = 1; p < N_PLAYERS; ++p) if (scores[p] > max_sc) max_sc = scores[p];

        double exp_s[N_PLAYERS];
        double sum_exp = 0.0;
        for (int p = 0; p < N_PLAYERS; ++p) {
            exp_s[p] = std::exp((scores[p] - max_sc) * 0.35);
            sum_exp += exp_s[p];
        }
        double inv_sum = 1.0 / sum_exp;

        for (int p = 0; p < N_PLAYERS; ++p) {
            double best_other = -1e9;
            for (int q = 0; q < N_PLAYERS; ++q) {
                if (q != p && scores[q] > best_other) best_other = scores[q];
            }
            double margin = scores[p] - best_other;
            double margin_term = 1.0 / (1.0 + std::exp(-margin * 0.14));
            out_rewards[p] = 0.60 * (exp_s[p] * inv_sum) + 0.40 * margin_term;
        }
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

    // Full-board all-corners smart playout v3.2:
    // - Checks EVERY corner (zero blind spots)
    // - Rotates 2 pieces per corner when >3 pieces of max size exist (2x+ speedup, full fallback if none legal)
    // - Distinguishes leading opponent(s) corners vs trailing opponents for smart blocking
    // - Accounts for both new corners and destroyed own corners
    bool smart_playout(int start_player, FastRng& rng, int max_plies = 200, uint8_t initial_dead_mask = 0) {
        const auto& tbl = get_table();
        const uint32_t mono_bit = (1u << tbl.piece_order_by_size[20]);
        int cur = start_player;
        uint8_t dead_mask = initial_dead_mask;
        int plies = 0;

        static constexpr int size_beg[5] = { 0, 12, 17, 19, 20 };
        static constexpr int size_len[5] = { 12, 5, 2, 1, 1 };

        while (dead_mask != 0x0F) {
            if (plies >= max_plies) return false;
            if (!(dead_mask & (1u << cur))) {
                uint32_t umask = usable_pieces[cur];
                if (umask == 0) {
                    dead_mask |= (1u << cur);
                    cur = (cur + 1) & 3;
                    continue;
                }

                // Absorb 1-cell isolated dead-end corners immediately when monomino is unavailable
                if (!(umask & mono_bit)) {
                    absorb_isolated_corners(cur);
                }

                int c_cells[128];
                int c_row[128];
                int c_col[128];
                int n_corners = 0;
                const uint32_t* p_corners = corners[cur];
                const uint32_t* p_forb = forbidden[cur];
                uint32_t block_mask[BOARD_SIZE];
                uint32_t fp[28];
                fp[0] = fp[1] = fp[2] = fp[3] = 0u;
                for (int r = 0; r < BOARD_SIZE; ++r) {
                    uint32_t cm = p_corners[r];
                    block_mask[r] = p_forb[r] | cm;
                    fp[r + 4] = p_forb[r] << 4;
                    while (cm) {
                        int c = ctz32(cm);
                        cm &= cm - 1;
                        if (n_corners < 128) {
                            c_row[n_corners] = r;
                            c_col[n_corners] = c;
                            c_cells[n_corners] = r * BOARD_SIZE + c;
                            n_corners++;
                        }
                    }
                }
                fp[24] = fp[25] = fp[26] = fp[27] = 0u;
                if (n_corners == 0) {
                    dead_mask |= (1u << cur);
                    cur = (cur + 1) & 3;
                    continue;
                }

                bool solo_alive = ((dead_mask | (1u << cur)) == 0x0F);

                uint64_t c_forb64[128];
                uint64_t c_lead64[128];
                uint64_t c_other64[128];
                if (!solo_alive) {
                    int min_opp_rem = 100;
                    for (int k = 0; k < N_PLAYERS; ++k) {
                        if (k != cur && !(dead_mask & (1u << k)) && remaining_size[k] < min_opp_rem) {
                            min_opp_rem = remaining_size[k];
                        }
                    }
                    int lead_thresh = min_opp_rem + 4;
                    uint32_t lp[28], op[28];
                    lp[0] = lp[1] = lp[2] = lp[3] = 0u;
                    op[0] = op[1] = op[2] = op[3] = 0u;
                    for (int r = 0; r < BOARD_SIZE; ++r) {
                        uint32_t lm = 0u, om = 0u;
                        for (int k = 0; k < N_PLAYERS; ++k) {
                            if (k == cur || (dead_mask & (1u << k))) continue;
                            if (remaining_size[k] <= lead_thresh) lm |= corners[k][r];
                            else om |= corners[k][r];
                        }
                        lp[r + 4] = lm << 4;
                        op[r + 4] = (om & ~lm) << 4;
                    }
                    lp[24] = lp[25] = lp[26] = lp[27] = 0u;
                    op[24] = op[25] = op[26] = op[27] = 0u;
                    for (int ci = 0; ci < n_corners; ++ci) {
                        c_forb64[ci] = extract_diamond41(fp, c_row[ci], c_col[ci]);
                        c_lead64[ci] = extract_diamond41(lp, c_row[ci], c_col[ci]);
                        c_other64[ci] = extract_diamond41(op, c_row[ci], c_col[ci]);
                    }
                } else {
                    for (int ci = 0; ci < n_corners; ++ci) {
                        c_forb64[ci] = extract_diamond41(fp, c_row[ci], c_col[ci]);
                    }
                }

                const uint64_t* packed_arr = tbl.cell_piece_packed.data();
                int mc = move_count[cur];
                float center_w = (mc < 6) ? 0.48f : 0.04f;
                float noise_scale = solo_alive ? (0.20f / 256.0f) : (1.35f / 256.0f);

                uint16_t best_pl = PLACEMENT_PASS;
                float best_sc = -1e9f;
                int found_size = 0;
                bool allow_second_size = !solo_alive && ((rng.next_u64() & 15u) == 0);

                for (int sg = 0; sg < 5; ++sg) {
                    int beg_oi = size_beg[sg];
                    int len_oi = size_len[sg];
                    int psz = 5 - sg;
                    if (found_size > 0) {
                        if (!allow_second_size && psz < found_size) break;
                        if (allow_second_size && psz < found_size - 1) break;
                    }

                    int avail_p[12];
                    int n_avail = 0;
                    for (int pi = 0; pi < len_oi; ++pi) {
                        int pid = tbl.piece_order_by_size[beg_oi + pi];
                        if (umask & (1u << pid)) avail_p[n_avail++] = pid;
                    }
                    if (n_avail == 0) continue;

                    // Fast rotating sampling: check 3 pieces per corner across ALL corners when many pieces/corners exist;
                    // automatically fall back to remaining pieces if pass 0 finds no legal placement of this size.
                    int try_limit = (!solo_alive && n_avail > 3 && n_corners >= 4) ? 3 : n_avail;
                    int p_off = (n_avail > 1) ? static_cast<int>(rng.next_u64() % static_cast<uint64_t>(n_avail)) : 0;

                    for (int pass = 0; pass < 2; ++pass) {
                        int p_start = (pass == 0) ? 0 : try_limit;
                        int p_end = (pass == 0) ? try_limit : n_avail;
                        if (p_start >= p_end) break;

                        int cur_off = p_off;
                        for (int ci = 0; ci < n_corners; ++ci) {
                            int cell = c_cells[ci];
                            const uint32_t* offsets = tbl.cell_piece_offset[cell];
                            const uint64_t forb64 = c_forb64[ci];
                            const uint64_t lead64 = solo_alive ? 0ULL : c_lead64[ci];
                            const uint64_t other64 = solo_alive ? 0ULL : c_other64[ci];
                            int idx_p = (cur_off + p_start) % n_avail;
                            for (int pi = p_start; pi < p_end; ++pi) {
                                int pid = avail_p[idx_p];
                                if (++idx_p >= n_avail) idx_p = 0;
                                uint32_t beg = offsets[pid];
                                uint32_t end = offsets[pid + 1];
                                for (uint32_t idx = beg; idx < end; ++idx) {
                                    uint64_t packed = packed_arr[idx];
                                    if ((packed & forb64) != 0) continue;

                                    uint16_t pl_id = static_cast<uint16_t>(packed >> 48);
                                    const Placement& pl = tbl.placements[pl_id];
                                    int lead_blk = solo_alive ? 0 : popcount64(packed & lead64);
                                    int other_blk = solo_alive ? 0 : popcount64(packed & other64);

                                    if (found_size == 0) found_size = psz;
                                    int new_cnr = 0;
                                    int lost_cnr = 0;
                                    for (int i = 0; i < pl.eh; ++i) {
                                        int rr = pl.er0 + i;
                                        new_cnr += popcount32(pl.cnr[i] & ~block_mask[rr]);
                                        lost_cnr += popcount32(p_corners[rr] & pl.fil_edg[i]);
                                    }
                                    float noise = static_cast<float>(rng.next_u64() & 255u) * noise_scale;
                                    float sc = static_cast<float>(psz) * 3.8f
                                             + tbl.piece_awkwardness[pl.piece_id] * 0.70f
                                             + pl.center_score * center_w
                                             + static_cast<float>(lead_blk) * 2.00f
                                             + static_cast<float>(other_blk) * 1.15f
                                             + static_cast<float>(new_cnr) * 0.90f
                                             - static_cast<float>(lost_cnr) * 0.80f
                                             + noise;
                                    if (sc > best_sc) {
                                        best_sc = sc;
                                        best_pl = pl_id;
                                    }
                                }
                            }
                            if (n_avail > 1) {
                                cur_off += 2;
                                while (cur_off >= n_avail) cur_off -= n_avail;
                            }
                        }
                        if (found_size >= psz) break;
                    }
                }

                if (best_pl == PLACEMENT_PASS) {
                    dead_mask |= (1u << cur);
                } else {
                    apply_placement(cur, best_pl);
                    plies++;
                }
            }
            cur = (cur + 1) & 3;
        }
        return true;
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
            double margin_term = 1.0 / (1.0 + std::exp(-margin * 0.16));
            out_rewards[p] = 0.72 * win_share + 0.28 * margin_term;
        }
    }
};

} // namespace blokus_fast