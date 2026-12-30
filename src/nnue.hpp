#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstdlib>
#include <fstream>
#include <string>
#include <algorithm>
#include <bit>
#if defined(__AVX2__)
#include <immintrin.h>
#endif

namespace blokus_nnue {

// V1 (BLKCNN01): 4-ch 5x5 corner conv (C_EMB=24) -> 301 -> 96 -> 48 -> 8 (win_share[4] + score[4])
constexpr int C_EMB = 24;
constexpr int PLAYER_DIM = 2 * C_EMB + 27; // 75
constexpr int IN_GLOBAL = 4 * PLAYER_DIM + 1; // 301
constexpr int H1 = 96;
constexpr int H2 = 48;
constexpr int OUT = 8;

// V2 (BLKCNN02): 6-ch 5x5 corner conv (C_EMB=32) -> 365 -> 160 -> 80 -> 20 (rank_probs[4][4] + score[4])
constexpr int C_IN_V2 = 6;
constexpr int C_EMB_V2 = 32;
constexpr int PLAYER_DIM_V2 = 2 * C_EMB_V2 + 27; // 91
constexpr int IN_GLOBAL_V2 = 4 * PLAYER_DIM_V2 + 1; // 365
constexpr int H1_V2 = 160;
constexpr int H2_V2 = 80;
constexpr int OUT_V2 = 20;

constexpr uint32_t PENTOMINO_MASK = 0x1FFE00u; // bits 9..20

struct alignas(64) Evaluator {
    bool loaded = false;
    int version = 0; // 1 = BLKCNN01, 2 = BLKCNN02

    // V1 weights
    alignas(64) float cb[C_EMB];
    alignas(64) float cw[100][C_EMB];
    alignas(64) float b1[H1];
    alignas(64) float w1[IN_GLOBAL][H1];
    alignas(64) float b2[H2];
    alignas(64) float w2[H1][H2];
    alignas(64) float b3[OUT];
    alignas(64) float w3[H2][OUT];

    // V2 weights
    alignas(64) float cb_v2[C_EMB_V2];
    alignas(64) float cw_v2[150][C_EMB_V2];
    alignas(64) float b1_v2[H1_V2];
    alignas(64) float w1_v2[IN_GLOBAL_V2][H1_V2];
    alignas(64) float b2_v2[H2_V2];
    alignas(64) float w2_v2[H1_V2][H2_V2];
    alignas(64) float b3_v2[OUT_V2];
    alignas(64) float w3_v2[H2_V2][OUT_V2];

    bool load_from_file(const std::string& path) {
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return false;
        char magic[8];
        ifs.read(magic, 8);
        if (!ifs) return false;

        if (std::memcmp(magic, "BLKCNN01", 8) == 0) {
            uint32_t hdr[4];
            ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
            if (!ifs || hdr[0] != C_EMB || hdr[1] != H1 || hdr[2] != H2 || hdr[3] != OUT) return false;
            ifs.read(reinterpret_cast<char*>(cb), sizeof(cb));
            ifs.read(reinterpret_cast<char*>(cw), sizeof(cw));
            ifs.read(reinterpret_cast<char*>(b1), sizeof(b1));
            ifs.read(reinterpret_cast<char*>(w1), sizeof(w1));
            ifs.read(reinterpret_cast<char*>(b2), sizeof(b2));
            ifs.read(reinterpret_cast<char*>(w2), sizeof(w2));
            ifs.read(reinterpret_cast<char*>(b3), sizeof(b3));
            ifs.read(reinterpret_cast<char*>(w3), sizeof(w3));
            if (!ifs) return false;
            version = 1;
            loaded = true;
            return true;
        }
        if (std::memcmp(magic, "BLKCNN02", 8) == 0) {
            uint32_t hdr[6];
            ifs.read(reinterpret_cast<char*>(hdr), sizeof(hdr));
            if (!ifs || hdr[0] != C_IN_V2 || hdr[1] != C_EMB_V2 || hdr[2] != H1_V2 ||
                hdr[3] != H2_V2 || hdr[4] != OUT_V2) return false;
            ifs.read(reinterpret_cast<char*>(cb_v2), sizeof(cb_v2));
            ifs.read(reinterpret_cast<char*>(cw_v2), sizeof(cw_v2));
            ifs.read(reinterpret_cast<char*>(b1_v2), sizeof(b1_v2));
            ifs.read(reinterpret_cast<char*>(w1_v2), sizeof(w1_v2));
            ifs.read(reinterpret_cast<char*>(b2_v2), sizeof(b2_v2));
            ifs.read(reinterpret_cast<char*>(w2_v2), sizeof(w2_v2));
            ifs.read(reinterpret_cast<char*>(b3_v2), sizeof(b3_v2));
            ifs.read(reinterpret_cast<char*>(w3_v2), sizeof(w3_v2));
            if (!ifs) return false;
            version = 2;
            loaded = true;
            return true;
        }
        return false;
    }

    bool load_default() {
        if (loaded) return true;
#if defined(_MSC_VER)
        {
            char* env_p = nullptr;
            size_t env_len = 0;
            if (_dupenv_s(&env_p, &env_len, "BLOKUS_NNUE_PATH") == 0 && env_p != nullptr) {
                bool ok = (env_p[0] != '\0') && load_from_file(env_p);
                std::free(env_p);
                if (ok) return true;
            }
        }
#else
        if (const char* env_p = std::getenv("BLOKUS_NNUE_PATH")) {
            if (env_p[0] && load_from_file(env_p)) return true;
        }
#endif
        const char* candidates[] = {
            "blokus_nnue.bin",
            "model/blokus_nnue.bin",
            "../model/blokus_nnue.bin",
            "App/blokus_nnue.bin",
            "../App/blokus_nnue.bin",
            "../../App/blokus_nnue.bin",
            "../../../App/blokus_nnue.bin",
            "C:/github/etc/Blokus_AI/model/blokus_nnue.bin",
            "C:/github/etc/Blokus_AI/App/blokus_nnue.bin"
        };
        for (const char* p : candidates) {
            if (load_from_file(p)) return true;
        }
        return false;
    }

    template <typename FastBoardT>
    inline void evaluate(const FastBoardT& fb, int turn, uint8_t dead_mask,
                         double out_win_share[4], double out_scores[4]) const {
        if (version == 2) {
            evaluate_v2(fb, turn, dead_mask, out_win_share, out_scores);
        } else {
            evaluate_v1(fb, turn, dead_mask, out_win_share, out_scores);
        }
    }

    template <typename FastBoardT>
    inline void evaluate_v1(const FastBoardT& fb, int turn, uint8_t dead_mask,
                            double out_win_share[4], double out_scores[4]) const {
        uint32_t occ_pad[24] = {};
        uint32_t cnr_pad[4][24] = {};
        uint32_t ef_pad[4][24] = {};
        for (int r = 0; r < 20; ++r) {
            uint32_t o = fb.occupied[r] & 0xFFFFFu;
            occ_pad[r + 2] = o << 2;
            for (int p = 0; p < 4; ++p) {
                cnr_pad[p][r + 2] = (fb.corners[p][r] & 0xFFFFFu) << 2;
                ef_pad[p][r + 2] = ((fb.forbidden[p][r] & ~o) & 0xFFFFFu) << 2;
            }
        }
        static constexpr uint32_t OFF_ROW_FULL = 0xFFFFFFu;
        static constexpr uint32_t OFF_ROW_MID  = 0xC00003u;

        alignas(64) float g_in[IN_GLOBAL];
        int min_rem = std::min({fb.remaining_size[0], fb.remaining_size[1],
                                fb.remaining_size[2], fb.remaining_size[3]});

#if defined(__AVX2__)
        const __m256 v_zero = _mm256_setzero_ps();
        const __m256 v_one = _mm256_set1_ps(1.0f);
        const __m256 v_cb0 = _mm256_load_ps(cb + 0);
        const __m256 v_cb1 = _mm256_load_ps(cb + 8);
        const __m256 v_cb2 = _mm256_load_ps(cb + 16);
#endif

        for (int k = 0; k < 4; ++k) {
            int p = (turn + k) & 3;
            int p1 = (p + 1) & 3, p2 = (p + 2) & 3, p3 = (p + 3) & 3;
            uint32_t opp_pad[24];
            opp_pad[0] = opp_pad[1] = opp_pad[22] = opp_pad[23] = 0u;
            for (int r = 2; r < 22; ++r) {
                opp_pad[r] = cnr_pad[p1][r] | cnr_pad[p2][r] | cnr_pad[p3][r];
            }

            float* p_out = g_in + k * PLAYER_DIM;
            int cnr_cnt = 0;

#if defined(__AVX2__)
            __m256 sum0 = v_zero, sum1 = v_zero, sum2 = v_zero;
            __m256 max0 = v_zero, max1 = v_zero, max2 = v_zero;

            for (int r = 0; r < 20; ++r) {
                uint32_t cm = fb.corners[p][r] & 0xFFFFFu;
                while (cm) {
                    int c = std::countr_zero(cm);
                    cm &= cm - 1;
                    cnr_cnt++;

                    __m256 c0 = v_cb0, c1 = v_cb1, c2 = v_cb2;
                    for (int dr = 0; dr < 5; ++dr) {
                        int rr = r + dr;
                        uint32_t m0 = (occ_pad[rr] >> c) & 0x1Fu;
                        uint32_t m1 = (ef_pad[p][rr] >> c) & 0x1Fu;
                        uint32_t m2 = (opp_pad[rr] >> c) & 0x1Fu;
                        uint32_t off_row = (rr < 2 || rr >= 22) ? OFF_ROW_FULL : OFF_ROW_MID;
                        uint32_t m3 = (off_row >> c) & 0x1Fu;

                        int b0 = dr * 5;
                        while (m0) {
                            int dc = std::countr_zero(m0); m0 &= m0 - 1;
                            const float* w = cw[b0 + dc];
                            c0 = _mm256_add_ps(c0, _mm256_load_ps(w + 0));
                            c1 = _mm256_add_ps(c1, _mm256_load_ps(w + 8));
                            c2 = _mm256_add_ps(c2, _mm256_load_ps(w + 16));
                        }
                        int b1_i = 25 + dr * 5;
                        while (m1) {
                            int dc = std::countr_zero(m1); m1 &= m1 - 1;
                            const float* w = cw[b1_i + dc];
                            c0 = _mm256_add_ps(c0, _mm256_load_ps(w + 0));
                            c1 = _mm256_add_ps(c1, _mm256_load_ps(w + 8));
                            c2 = _mm256_add_ps(c2, _mm256_load_ps(w + 16));
                        }
                        int b2_i = 50 + dr * 5;
                        while (m2) {
                            int dc = std::countr_zero(m2); m2 &= m2 - 1;
                            const float* w = cw[b2_i + dc];
                            c0 = _mm256_add_ps(c0, _mm256_load_ps(w + 0));
                            c1 = _mm256_add_ps(c1, _mm256_load_ps(w + 8));
                            c2 = _mm256_add_ps(c2, _mm256_load_ps(w + 16));
                        }
                        int b3_i = 75 + dr * 5;
                        while (m3) {
                            int dc = std::countr_zero(m3); m3 &= m3 - 1;
                            const float* w = cw[b3_i + dc];
                            c0 = _mm256_add_ps(c0, _mm256_load_ps(w + 0));
                            c1 = _mm256_add_ps(c1, _mm256_load_ps(w + 8));
                            c2 = _mm256_add_ps(c2, _mm256_load_ps(w + 16));
                        }
                    }
                    c0 = _mm256_min_ps(_mm256_max_ps(c0, v_zero), v_one); c0 = _mm256_mul_ps(c0, c0);
                    c1 = _mm256_min_ps(_mm256_max_ps(c1, v_zero), v_one); c1 = _mm256_mul_ps(c1, c1);
                    c2 = _mm256_min_ps(_mm256_max_ps(c2, v_zero), v_one); c2 = _mm256_mul_ps(c2, c2);
                    sum0 = _mm256_add_ps(sum0, c0);
                    sum1 = _mm256_add_ps(sum1, c1);
                    sum2 = _mm256_add_ps(sum2, c2);
                    max0 = _mm256_max_ps(max0, c0);
                    max1 = _mm256_max_ps(max1, c1);
                    max2 = _mm256_max_ps(max2, c2);
                }
            }
            const __m256 v_inv16 = _mm256_set1_ps(1.0f / 16.0f);
            _mm256_storeu_ps(p_out + 0,  _mm256_mul_ps(sum0, v_inv16));
            _mm256_storeu_ps(p_out + 8,  _mm256_mul_ps(sum1, v_inv16));
            _mm256_storeu_ps(p_out + 16, _mm256_mul_ps(sum2, v_inv16));
            _mm256_storeu_ps(p_out + 24, max0);
            _mm256_storeu_ps(p_out + 32, max1);
            _mm256_storeu_ps(p_out + 40, max2);
#else
            float sumv[C_EMB] = {};
            float maxv[C_EMB] = {};
            for (int r = 0; r < 20; ++r) {
                uint32_t cm = fb.corners[p][r] & 0xFFFFFu;
                while (cm) {
                    int c = std::countr_zero(cm);
                    cm &= cm - 1;
                    cnr_cnt++;
                    float cv[C_EMB];
                    std::memcpy(cv, cb, sizeof(cv));
                    for (int dr = 0; dr < 5; ++dr) {
                        int rr = r + dr;
                        uint32_t masks[4] = {
                            (occ_pad[rr] >> c) & 0x1Fu,
                            (ef_pad[p][rr] >> c) & 0x1Fu,
                            (opp_pad[rr] >> c) & 0x1Fu,
                            (((rr < 2 || rr >= 22) ? OFF_ROW_FULL : OFF_ROW_MID) >> c) & 0x1Fu
                        };
                        for (int ch = 0; ch < 4; ++ch) {
                            uint32_t m = masks[ch];
                            int base = ch * 25 + dr * 5;
                            while (m) {
                                int dc = std::countr_zero(m); m &= m - 1;
                                const float* w = cw[base + dc];
                                for (int j = 0; j < C_EMB; ++j) cv[j] += w[j];
                            }
                        }
                    }
                    for (int j = 0; j < C_EMB; ++j) {
                        float v = cv[j] < 0.0f ? 0.0f : (cv[j] > 1.0f ? 1.0f : cv[j]);
                        v *= v;
                        sumv[j] += v;
                        if (v > maxv[j]) maxv[j] = v;
                    }
                }
            }
            for (int j = 0; j < C_EMB; ++j) {
                p_out[j] = sumv[j] * (1.0f / 16.0f);
                p_out[C_EMB + j] = maxv[j];
            }
#endif

            uint32_t um = fb.usable_pieces[p] & 0x1FFFFFu;
            float* up_dst = p_out + 2 * C_EMB;
            for (int i = 0; i < 21; ++i) up_dst[i] = (um & (1u << i)) ? 1.0f : 0.0f;
            float* sc_dst = up_dst + 21;
            sc_dst[0] = static_cast<float>(fb.remaining_size[p]) * (1.0f / 89.0f);
            sc_dst[1] = static_cast<float>(fb.remaining_size[p] - min_rem) * (1.0f / 30.0f);
            sc_dst[2] = static_cast<float>(std::popcount(um)) * (1.0f / 21.0f);
            sc_dst[3] = static_cast<float>(std::popcount(um & PENTOMINO_MASK)) * (1.0f / 12.0f);
            sc_dst[4] = static_cast<float>(cnr_cnt) * (1.0f / 25.0f);
            sc_dst[5] = (dead_mask & (1u << p)) ? 1.0f : 0.0f;
        }
        int ply = static_cast<int>(fb.move_count[0]) + static_cast<int>(fb.move_count[1])
                + static_cast<int>(fb.move_count[2]) + static_cast<int>(fb.move_count[3]);
        g_in[4 * PLAYER_DIM] = static_cast<float>(ply) * (1.0f / 84.0f);

        alignas(64) float h1[H1];
        alignas(64) float h2[H2];
        alignas(32) float out[OUT];

#if defined(__AVX2__)
        __m256 z1[12];
        for (int j = 0; j < 12; ++j) z1[j] = _mm256_load_ps(b1 + j * 8);
        for (int i = 0; i < IN_GLOBAL; ++i) {
            float xi = g_in[i];
            if (xi == 0.0f) continue;
            __m256 vx = _mm256_set1_ps(xi);
            const float* row = w1[i];
            for (int j = 0; j < 12; ++j) {
                z1[j] = _mm256_fmadd_ps(vx, _mm256_load_ps(row + j * 8), z1[j]);
            }
        }
        for (int j = 0; j < 12; ++j) {
            __m256 v = _mm256_min_ps(_mm256_max_ps(z1[j], v_zero), v_one);
            _mm256_store_ps(h1 + j * 8, _mm256_mul_ps(v, v));
        }

        __m256 z2[6];
        for (int j = 0; j < 6; ++j) z2[j] = _mm256_load_ps(b2 + j * 8);
        for (int i = 0; i < H1; ++i) {
            float hi = h1[i];
            if (hi == 0.0f) continue;
            __m256 vx = _mm256_set1_ps(hi);
            const float* row = w2[i];
            for (int j = 0; j < 6; ++j) {
                z2[j] = _mm256_fmadd_ps(vx, _mm256_load_ps(row + j * 8), z2[j]);
            }
        }
        for (int j = 0; j < 6; ++j) {
            __m256 v = _mm256_min_ps(_mm256_max_ps(z2[j], v_zero), v_one);
            _mm256_store_ps(h2 + j * 8, _mm256_mul_ps(v, v));
        }

        __m256 vo = _mm256_load_ps(b3);
        for (int i = 0; i < H2; ++i) {
            float hi = h2[i];
            if (hi == 0.0f) continue;
            vo = _mm256_fmadd_ps(_mm256_set1_ps(hi), _mm256_load_ps(w3[i]), vo);
        }
        _mm256_store_ps(out, vo);
#else
        std::memcpy(h1, b1, sizeof(h1));
        for (int i = 0; i < IN_GLOBAL; ++i) {
            float xi = g_in[i];
            if (xi == 0.0f) continue;
            const float* row = w1[i];
            for (int j = 0; j < H1; ++j) h1[j] += xi * row[j];
        }
        for (int j = 0; j < H1; ++j) {
            float v = h1[j] < 0.0f ? 0.0f : (h1[j] > 1.0f ? 1.0f : h1[j]);
            h1[j] = v * v;
        }
        std::memcpy(h2, b2, sizeof(h2));
        for (int i = 0; i < H1; ++i) {
            float hi = h1[i];
            if (hi == 0.0f) continue;
            const float* row = w2[i];
            for (int j = 0; j < H2; ++j) h2[j] += hi * row[j];
        }
        for (int j = 0; j < H2; ++j) {
            float v = h2[j] < 0.0f ? 0.0f : (h2[j] > 1.0f ? 1.0f : h2[j]);
            h2[j] = v * v;
        }
        std::memcpy(out, b3, sizeof(out));
        for (int i = 0; i < H2; ++i) {
            float hi = h2[i];
            if (hi == 0.0f) continue;
            const float* row = w3[i];
            for (int k = 0; k < OUT; ++k) out[k] += hi * row[k];
        }
#endif

        float max_l = std::max({out[0], out[1], out[2], out[3]});
        float ex[4], sum_ex = 0.0f;
        for (int k = 0; k < 4; ++k) {
            ex[k] = std::exp(out[k] - max_l);
            sum_ex += ex[k];
        }
        float inv_sum = 1.0f / sum_ex;
        for (int k = 0; k < 4; ++k) {
            int p = (turn + k) & 3;
            out_win_share[p] = static_cast<double>(ex[k] * inv_sum);
            out_scores[p] = static_cast<double>(out[4 + k] * 89.0f);
        }
    }

    template <typename FastBoardT>
    inline void evaluate_v2(const FastBoardT& fb, int turn, uint8_t dead_mask,
                            double out_win_share[4], double out_scores[4]) const {
        uint32_t occ_pad[24] = {};
        uint32_t cnr_pad[4][24] = {};
        uint32_t ef_pad[4][24] = {};
        for (int r = 0; r < 20; ++r) {
            uint32_t o = fb.occupied[r] & 0xFFFFFu;
            occ_pad[r + 2] = o << 2;
            for (int p = 0; p < 4; ++p) {
                cnr_pad[p][r + 2] = (fb.corners[p][r] & 0xFFFFFu) << 2;
                ef_pad[p][r + 2] = ((fb.forbidden[p][r] & ~o) & 0xFFFFFu) << 2;
            }
        }
        static constexpr uint32_t OFF_ROW_FULL = 0xFFFFFFu;
        static constexpr uint32_t OFF_ROW_MID  = 0xC00003u;

        alignas(64) float g_in[IN_GLOBAL_V2];
        int min_rem = std::min({fb.remaining_size[0], fb.remaining_size[1],
                                fb.remaining_size[2], fb.remaining_size[3]});

#if defined(__AVX2__)
        const __m256 v_zero = _mm256_setzero_ps();
        const __m256 v_one = _mm256_set1_ps(1.0f);
        const __m256 v_cb0 = _mm256_load_ps(cb_v2 + 0);
        const __m256 v_cb1 = _mm256_load_ps(cb_v2 + 8);
        const __m256 v_cb2 = _mm256_load_ps(cb_v2 + 16);
        const __m256 v_cb3 = _mm256_load_ps(cb_v2 + 24);
#endif

        for (int k = 0; k < 4; ++k) {
            int p = (turn + k) & 3;
            int p1 = (p + 1) & 3, p2 = (p + 2) & 3, p3 = (p + 3) & 3;
            uint32_t opp_cnr_pad[24];
            uint32_t opp_ef_pad[24];
            opp_cnr_pad[0] = opp_cnr_pad[1] = opp_cnr_pad[22] = opp_cnr_pad[23] = 0u;
            opp_ef_pad[0] = opp_ef_pad[1] = opp_ef_pad[22] = opp_ef_pad[23] = 0u;
            for (int r = 2; r < 22; ++r) {
                opp_cnr_pad[r] = cnr_pad[p1][r] | cnr_pad[p2][r] | cnr_pad[p3][r];
                opp_ef_pad[r] = ef_pad[p1][r] | ef_pad[p2][r] | ef_pad[p3][r];
            }

            float* p_out = g_in + k * PLAYER_DIM_V2;
            int cnr_cnt = 0;

#if defined(__AVX2__)
            __m256 sum0 = v_zero, sum1 = v_zero, sum2 = v_zero, sum3 = v_zero;
            __m256 max0 = v_zero, max1 = v_zero, max2 = v_zero, max3 = v_zero;

            for (int r = 0; r < 20; ++r) {
                uint32_t cm = fb.corners[p][r] & 0xFFFFFu;
                while (cm) {
                    int c = std::countr_zero(cm);
                    cm &= cm - 1;
                    cnr_cnt++;

                    __m256 c0 = v_cb0, c1 = v_cb1, c2 = v_cb2, c3 = v_cb3;
                    for (int dr = 0; dr < 5; ++dr) {
                        int rr = r + dr;
                        uint32_t masks[6] = {
                            (occ_pad[rr] >> c) & 0x1Fu,
                            (ef_pad[p][rr] >> c) & 0x1Fu,
                            (opp_cnr_pad[rr] >> c) & 0x1Fu,
                            (((rr < 2 || rr >= 22) ? OFF_ROW_FULL : OFF_ROW_MID) >> c) & 0x1Fu,
                            (cnr_pad[p][rr] >> c) & 0x1Fu,
                            (opp_ef_pad[rr] >> c) & 0x1Fu
                        };
                        for (int ch = 0; ch < 6; ++ch) {
                            uint32_t m = masks[ch];
                            int base = ch * 25 + dr * 5;
                            while (m) {
                                int dc = std::countr_zero(m); m &= m - 1;
                                const float* w = cw_v2[base + dc];
                                c0 = _mm256_add_ps(c0, _mm256_load_ps(w + 0));
                                c1 = _mm256_add_ps(c1, _mm256_load_ps(w + 8));
                                c2 = _mm256_add_ps(c2, _mm256_load_ps(w + 16));
                                c3 = _mm256_add_ps(c3, _mm256_load_ps(w + 24));
                            }
                        }
                    }
                    c0 = _mm256_min_ps(_mm256_max_ps(c0, v_zero), v_one); c0 = _mm256_mul_ps(c0, c0);
                    c1 = _mm256_min_ps(_mm256_max_ps(c1, v_zero), v_one); c1 = _mm256_mul_ps(c1, c1);
                    c2 = _mm256_min_ps(_mm256_max_ps(c2, v_zero), v_one); c2 = _mm256_mul_ps(c2, c2);
                    c3 = _mm256_min_ps(_mm256_max_ps(c3, v_zero), v_one); c3 = _mm256_mul_ps(c3, c3);
                    sum0 = _mm256_add_ps(sum0, c0); sum1 = _mm256_add_ps(sum1, c1);
                    sum2 = _mm256_add_ps(sum2, c2); sum3 = _mm256_add_ps(sum3, c3);
                    max0 = _mm256_max_ps(max0, c0); max1 = _mm256_max_ps(max1, c1);
                    max2 = _mm256_max_ps(max2, c2); max3 = _mm256_max_ps(max3, c3);
                }
            }
            const __m256 v_inv16 = _mm256_set1_ps(1.0f / 16.0f);
            _mm256_storeu_ps(p_out + 0,  _mm256_mul_ps(sum0, v_inv16));
            _mm256_storeu_ps(p_out + 8,  _mm256_mul_ps(sum1, v_inv16));
            _mm256_storeu_ps(p_out + 16, _mm256_mul_ps(sum2, v_inv16));
            _mm256_storeu_ps(p_out + 24, _mm256_mul_ps(sum3, v_inv16));
            _mm256_storeu_ps(p_out + 32, max0);
            _mm256_storeu_ps(p_out + 40, max1);
            _mm256_storeu_ps(p_out + 48, max2);
            _mm256_storeu_ps(p_out + 56, max3);
#else
            float sumv[C_EMB_V2] = {};
            float maxv[C_EMB_V2] = {};
            for (int r = 0; r < 20; ++r) {
                uint32_t cm = fb.corners[p][r] & 0xFFFFFu;
                while (cm) {
                    int c = std::countr_zero(cm);
                    cm &= cm - 1;
                    cnr_cnt++;
                    float cv[C_EMB_V2];
                    std::memcpy(cv, cb_v2, sizeof(cv));
                    for (int dr = 0; dr < 5; ++dr) {
                        int rr = r + dr;
                        uint32_t masks[6] = {
                            (occ_pad[rr] >> c) & 0x1Fu,
                            (ef_pad[p][rr] >> c) & 0x1Fu,
                            (opp_cnr_pad[rr] >> c) & 0x1Fu,
                            (((rr < 2 || rr >= 22) ? OFF_ROW_FULL : OFF_ROW_MID) >> c) & 0x1Fu,
                            (cnr_pad[p][rr] >> c) & 0x1Fu,
                            (opp_ef_pad[rr] >> c) & 0x1Fu
                        };
                        for (int ch = 0; ch < 6; ++ch) {
                            uint32_t m = masks[ch];
                            int base = ch * 25 + dr * 5;
                            while (m) {
                                int dc = std::countr_zero(m); m &= m - 1;
                                const float* w = cw_v2[base + dc];
                                for (int j = 0; j < C_EMB_V2; ++j) cv[j] += w[j];
                            }
                        }
                    }
                    for (int j = 0; j < C_EMB_V2; ++j) {
                        float v = cv[j] < 0.0f ? 0.0f : (cv[j] > 1.0f ? 1.0f : cv[j]);
                        v *= v;
                        sumv[j] += v;
                        if (v > maxv[j]) maxv[j] = v;
                    }
                }
            }
            for (int j = 0; j < C_EMB_V2; ++j) {
                p_out[j] = sumv[j] * (1.0f / 16.0f);
                p_out[C_EMB_V2 + j] = maxv[j];
            }
#endif

            uint32_t um = fb.usable_pieces[p] & 0x1FFFFFu;
            float* up_dst = p_out + 2 * C_EMB_V2;
            for (int i = 0; i < 21; ++i) up_dst[i] = (um & (1u << i)) ? 1.0f : 0.0f;
            float* sc_dst = up_dst + 21;
            sc_dst[0] = static_cast<float>(fb.remaining_size[p]) * (1.0f / 89.0f);
            sc_dst[1] = static_cast<float>(fb.remaining_size[p] - min_rem) * (1.0f / 30.0f);
            sc_dst[2] = static_cast<float>(std::popcount(um)) * (1.0f / 21.0f);
            sc_dst[3] = static_cast<float>(std::popcount(um & PENTOMINO_MASK)) * (1.0f / 12.0f);
            sc_dst[4] = static_cast<float>(cnr_cnt) * (1.0f / 25.0f);
            sc_dst[5] = (dead_mask & (1u << p)) ? 1.0f : 0.0f;
        }
        int ply = static_cast<int>(fb.move_count[0]) + static_cast<int>(fb.move_count[1])
                + static_cast<int>(fb.move_count[2]) + static_cast<int>(fb.move_count[3]);
        g_in[4 * PLAYER_DIM_V2] = static_cast<float>(ply) * (1.0f / 84.0f);

        alignas(64) float h1[H1_V2];
        alignas(64) float h2[H2_V2];
        alignas(64) float out[24] = {};

#if defined(__AVX2__)
        // FC1: 365 -> 160 (20 ymm, computed in 2 blocks of 10 ymm to keep all accumulators in registers)
        for (int blk = 0; blk < 2; ++blk) {
            int off = blk * 80;
            __m256 z[10];
            for (int j = 0; j < 10; ++j) z[j] = _mm256_load_ps(b1_v2 + off + j * 8);
            for (int i = 0; i < IN_GLOBAL_V2; ++i) {
                float xi = g_in[i];
                if (xi == 0.0f) continue;
                __m256 vx = _mm256_set1_ps(xi);
                const float* row = w1_v2[i] + off;
                for (int j = 0; j < 10; ++j) {
                    z[j] = _mm256_fmadd_ps(vx, _mm256_load_ps(row + j * 8), z[j]);
                }
            }
            for (int j = 0; j < 10; ++j) {
                __m256 v = _mm256_min_ps(_mm256_max_ps(z[j], v_zero), v_one);
                _mm256_store_ps(h1 + off + j * 8, _mm256_mul_ps(v, v));
            }
        }

        // FC2: 160 -> 80 (10 ymm)
        __m256 z2[10];
        for (int j = 0; j < 10; ++j) z2[j] = _mm256_load_ps(b2_v2 + j * 8);
        for (int i = 0; i < H1_V2; ++i) {
            float hi = h1[i];
            if (hi == 0.0f) continue;
            __m256 vx = _mm256_set1_ps(hi);
            const float* row = w2_v2[i];
            for (int j = 0; j < 10; ++j) {
                z2[j] = _mm256_fmadd_ps(vx, _mm256_load_ps(row + j * 8), z2[j]);
            }
        }
        for (int j = 0; j < 10; ++j) {
            __m256 v = _mm256_min_ps(_mm256_max_ps(z2[j], v_zero), v_one);
            _mm256_store_ps(h2 + j * 8, _mm256_mul_ps(v, v));
        }

        // FC3: 80 -> 20
        std::memcpy(out, b3_v2, OUT_V2 * sizeof(float));
        for (int i = 0; i < H2_V2; ++i) {
            float hi = h2[i];
            if (hi == 0.0f) continue;
            const float* row = w3_v2[i];
            __m256 vx = _mm256_set1_ps(hi);
            _mm256_store_ps(out + 0, _mm256_fmadd_ps(vx, _mm256_loadu_ps(row + 0), _mm256_load_ps(out + 0)));
            _mm256_store_ps(out + 8, _mm256_fmadd_ps(vx, _mm256_loadu_ps(row + 8), _mm256_load_ps(out + 8)));
            for (int j = 16; j < 20; ++j) out[j] += hi * row[j];
        }
#else
        std::memcpy(h1, b1_v2, sizeof(h1));
        for (int i = 0; i < IN_GLOBAL_V2; ++i) {
            float xi = g_in[i];
            if (xi == 0.0f) continue;
            const float* row = w1_v2[i];
            for (int j = 0; j < H1_V2; ++j) h1[j] += xi * row[j];
        }
        for (int j = 0; j < H1_V2; ++j) {
            float v = h1[j] < 0.0f ? 0.0f : (h1[j] > 1.0f ? 1.0f : h1[j]);
            h1[j] = v * v;
        }
        std::memcpy(h2, b2_v2, sizeof(h2));
        for (int i = 0; i < H1_V2; ++i) {
            float hi = h1[i];
            if (hi == 0.0f) continue;
            const float* row = w2_v2[i];
            for (int j = 0; j < H2_V2; ++j) h2[j] += hi * row[j];
        }
        for (int j = 0; j < H2_V2; ++j) {
            float v = h2[j] < 0.0f ? 0.0f : (h2[j] > 1.0f ? 1.0f : h2[j]);
            h2[j] = v * v;
        }
        std::memcpy(out, b3_v2, OUT_V2 * sizeof(float));
        for (int i = 0; i < H2_V2; ++i) {
            float hi = h2[i];
            if (hi == 0.0f) continue;
            const float* row = w3_v2[i];
            for (int j = 0; j < OUT_V2; ++j) out[j] += hi * row[j];
        }
#endif

        // Monotonic rank utility from 1st..4th probability distribution:
        // w = (1.00, 0.45, 0.15, 0.00) -> strongly rewards 1st while distinguishing 2nd > 3rd > 4th
        static constexpr double RANK_W[4] = {1.00, 0.45, 0.15, 0.00};
        for (int k = 0; k < 4; ++k) {
            int p = (turn + k) & 3;
            const float* rl = out + k * 4;
            float max_l = std::max({rl[0], rl[1], rl[2], rl[3]});
            float ex[4], sum_ex = 0.0f;
            for (int r = 0; r < 4; ++r) {
                ex[r] = std::exp(rl[r] - max_l);
                sum_ex += ex[r];
            }
            double inv_s = 1.0 / static_cast<double>(sum_ex);
            double util = 0.0;
            for (int r = 0; r < 4; ++r) util += RANK_W[r] * (static_cast<double>(ex[r]) * inv_s);
            out_win_share[p] = util;
            out_scores[p] = static_cast<double>(out[16 + k] * 89.0f);
        }
    }
};

inline Evaluator& get_evaluator() {
    static Evaluator ev;
    static bool tried = false;
    if (!tried) {
        tried = true;
        ev.load_default();
    }
    return ev;
}

} // namespace blokus_nnue
