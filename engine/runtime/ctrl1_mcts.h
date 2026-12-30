#pragma once
// =============================================================================
// BoardPack :: Generic Zero-Malloc Freestanding PUCT MCTS Engine for `.ctrl1`
// Included by game_chess.c, game_go9.c, game_hex.c AFTER defining:
//   - GameState struct & GAME_MAX_LEGAL
//   - game_is_terminal(const GameState*, float* out_val)
//   - game_gen_moves(const GameState*, uint32_t* out_moves)
//   - game_apply_move(GameState*, uint32_t mv)
//   - game_hash(const GameState*)
//   - game_encode_planes(const GameState*, uint8_t* out_u8)
//   - game_compute_priors(const GameState*, int b, const uint32_t* moves, int nm, float* out_priors, float inv_t)
// =============================================================================

#include "ctrl1_common.h"

#ifndef MCTS_MAX_NODES
#define MCTS_MAX_NODES   65536
#endif
#ifndef MCTS_MAX_EDGES
#define MCTS_MAX_EDGES   1048576
#endif
#ifndef MCTS_TT_SIZE
#define MCTS_TT_SIZE     16384
#endif
#define MCTS_TT_MASK     (MCTS_TT_SIZE - 1)
#ifndef MCTS_TT_MAX_MV
#define MCTS_TT_MAX_MV   128
#endif
#ifndef MCTS_MAX_DEPTH
#define MCTS_MAX_DEPTH   96
#endif

typedef struct {
    uint32_t move;
    float    prior;
    float    w;
    int32_t  n;
    int32_t  child;
    uint16_t vl;
    uint16_t flags; // 1=proven_win, 2=proven_loss
} BpMctsEdge;

typedef struct {
    uint64_t hash;
    float    node_w;
    float    node_v;
    float    node_mar;
    float    vis_pol;  // incrementally maintained sum of priors of visited edges (n > 0)
    int32_t  edge_off;
    int32_t  node_n;
    int32_t  node_done;
    uint16_t num_moves;
    uint8_t  state;    // 0=unexpanded, 1=in-flight, 2=expanded
    uint8_t  is_term;
} BpMctsNode;

typedef struct {
    uint64_t hash;
    float    val;
    float    mar;
    uint16_t n_legal;
    uint16_t n_saved;
    uint32_t moves[MCTS_TT_MAX_MV];
    uint16_t prior_q16[MCTS_TT_MAX_MV];
} BpTtEntry;

static BpMctsNode g_nodes[MCTS_MAX_NODES];
static BpMctsEdge g_edges[MCTS_MAX_EDGES];
static BpTtEntry  g_tt[MCTS_TT_SIZE];

static GameState  g_root_state;
static int        g_root_id = -1;
static int        g_node_cnt = 0;
static int        g_edge_cnt = 0;
static int        g_total_sims = 0;
static int        g_cache_hits = 0;
static int        g_neural_evals = 0;
static int        g_in_flight = 0;
static uint32_t   g_mcts_gen = 1;

// 3-slot leaf banks enabling 3-wave async triple-buffered PBO CPU<->GPU pipelining!
#define MCTS_WAVE_SLOTS 3
static uint32_t   g_slot_gen[MCTS_WAVE_SLOTS];
static int        g_leaf_node[MCTS_WAVE_SLOTS][BP_MAX_B];
static GameState  g_leaf_state[MCTS_WAVE_SLOTS][BP_MAX_B];
static int        g_path_len[MCTS_WAVE_SLOTS][BP_MAX_B];
static int        g_path_node[MCTS_WAVE_SLOTS][BP_MAX_B][MCTS_MAX_DEPTH];
static uint16_t   g_path_edge[MCTS_WAVE_SLOTS][BP_MAX_B][MCTS_MAX_DEPTH];

// Shared Result struct exported to JS
static struct {
    int32_t  best_move;
    int32_t  total_sims;
    int32_t  cache_hits;
    int32_t  neural_evals;
    int32_t  nodes;
    int32_t  root_done;
    int32_t  pv_len;
    int32_t  pv_moves[8];
    float    root_q;
    float    root_mar;
    int32_t  num_root_moves;
    uint32_t move_id[GAME_MAX_LEGAL];
    int32_t  move_n[GAME_MAX_LEGAL];
    float    move_q[GAME_MAX_LEGAL];
    float    move_prior[GAME_MAX_LEGAL];
} g_mcts_res;

static int bp_alloc_node(const GameState* st) {
    if (g_node_cnt >= MCTS_MAX_NODES) return -1;
    int nid = g_node_cnt++;
    BpMctsNode* nd = &g_nodes[nid];
    nd->hash = game_hash(st);
    nd->node_w = 0.0f;
    nd->node_v = 0.0f;
    nd->node_mar = 0.0f;
    nd->vis_pol = 0.0f;
    nd->edge_off = 0;
    nd->node_n = 0;
    nd->node_done = 0;
    nd->num_moves = 0;
    float tv = 0.0f;
    if (game_is_terminal(st, &tv)) {
        nd->is_term = 1;
        nd->state = 2;
        nd->node_v = tv;
    } else {
        nd->is_term = 0;
        nd->state = 0;
    }
    return nid;
}

static int bp_publish_edges(int nid, const uint32_t* moves, const float* priors, int nm, float val, float mar) {
    BpMctsNode* nd = &g_nodes[nid];
    nd->node_v = val;
    nd->node_mar = mar;
    if (nm <= 0) {
        nd->is_term = 1;
        nd->state = 2;
        nd->num_moves = 0;
        return 1;
    }
    if (g_edge_cnt + nm > MCTS_MAX_EDGES) {
        nd->state = 0;
        return 0;
    }
    nd->edge_off = g_edge_cnt;
    nd->num_moves = (uint16_t)nm;
    for (int k = 0; k < nm; ++k) {
        BpMctsEdge* e = &g_edges[g_edge_cnt++];
        e->move = moves[k];
        e->prior = priors[k];
        e->w = 0.0f;
        e->n = 0;
        e->child = -1;
        e->vl = 0;
        e->flags = 0;
    }
    nd->state = 2;
    return 1;
}

static int bp_probe_tt_and_expand(int nid, const GameState* st, float* out_val) {
    uint64_t h = g_nodes[nid].hash;
    if (h == 0ULL) return 0;
    BpTtEntry* ent = &g_tt[(uint32_t)(h & MCTS_TT_MASK)];
    if (ent->hash != h || ent->n_legal == 0) return 0;
    uint32_t moves[GAME_MAX_LEGAL];
    int nm = game_gen_moves(st, moves);
    if (nm <= 0 || nm != (int)ent->n_legal) return 0;
    float priors[GAME_MAX_LEGAL];
    float saved_sum = 0.0f;
    int unsaved_cnt = 0;
    for (int i = 0; i < nm; ++i) {
        float pr = -1.0f;
        for (int j = 0; j < (int)ent->n_saved; ++j) {
            if (ent->moves[j] == moves[i]) { pr = (float)ent->prior_q16[j] * (1.0f / 65535.0f); break; }
        }
        priors[i] = pr;
        if (pr >= 0.0f) saved_sum += pr;
        else ++unsaved_cnt;
    }
    if (unsaved_cnt > 0) {
        float rem = 1.0f - saved_sum;
        float fallback = (rem > 0.0f) ? (rem / (float)unsaved_cnt) : 1e-6f;
        if (fallback < 1e-6f) fallback = 1e-6f;
        for (int i = 0; i < nm; ++i) {
            if (priors[i] < 0.0f) priors[i] = fallback;
        }
    }
    float psum = 0.0f;
    for (int i = 0; i < nm; ++i) psum += priors[i];
    float inv = 1.0f / (psum > 1e-12f ? psum : 1.0f);
    for (int i = 0; i < nm; ++i) priors[i] *= inv;
    if (!bp_publish_edges(nid, moves, priors, nm, ent->val, ent->mar)) return 0;
    *out_val = ent->val;
    return 1;
}

static void bp_store_tt(uint64_t h, float val, float mar, const uint32_t* moves, const float* priors, int nm) {
    if (h == 0ULL || nm <= 0) return;
    BpTtEntry* ent = &g_tt[(uint32_t)(h & MCTS_TT_MASK)];
    ent->hash = h;
    ent->val = val;
    ent->mar = mar;
    ent->n_legal = (uint16_t)nm;
    if (nm <= MCTS_TT_MAX_MV) {
        ent->n_saved = (uint16_t)nm;
        for (int i = 0; i < nm; ++i) {
            ent->moves[i] = moves[i];
            int q = (int)(priors[i] * 65535.0f + 0.5f);
            if (q < 0) q = 0; else if (q > 65535) q = 65535;
            ent->prior_q16[i] = (uint16_t)q;
        }
        return;
    }
    // Keep the top MCTS_TT_MAX_MV moves by highest prior so wide-branching games (Tak/Chess) never drop top moves!
    int top_idx[MCTS_TT_MAX_MV];
    float top_p[MCTS_TT_MAX_MV];
    int min_pos = 0;
    for (int i = 0; i < MCTS_TT_MAX_MV; ++i) {
        top_idx[i] = i;
        top_p[i] = priors[i];
        if (top_p[i] < top_p[min_pos]) min_pos = i;
    }
    for (int i = MCTS_TT_MAX_MV; i < nm; ++i) {
        if (priors[i] > top_p[min_pos]) {
            top_idx[min_pos] = i;
            top_p[min_pos] = priors[i];
            int mp = 0;
            for (int j = 1; j < MCTS_TT_MAX_MV; ++j) if (top_p[j] < top_p[mp]) mp = j;
            min_pos = mp;
        }
    }
    ent->n_saved = (uint16_t)MCTS_TT_MAX_MV;
    for (int i = 0; i < MCTS_TT_MAX_MV; ++i) {
        int idx = top_idx[i];
        ent->moves[i] = moves[idx];
        int q = (int)(priors[idx] * 65535.0f + 0.5f);
        if (q < 0) q = 0; else if (q > 65535) q = 65535;
        ent->prior_q16[i] = (uint16_t)q;
    }
}

BP_EXPORT int wasm_mcts_get_max_legal(void) {
    return GAME_MAX_LEGAL;
}

BP_EXPORT void wasm_mcts_clear_cache(void) {
    for (int i = 0; i < MCTS_TT_SIZE; ++i) g_tt[i].hash = 0ULL;
    g_root_id = -1;
    g_node_cnt = 0;
    g_edge_cnt = 0;
    g_in_flight = 0;
    g_mcts_gen += 1u;
}

static int bp_mcts_reset_to_state(const GameState* st, int reuse) {
    g_root_state = *st;
    uint64_t target_h = game_hash(st);
    float term_val = 0.0f;
    uint8_t target_term = (uint8_t)(game_is_terminal(st, &term_val) ? 1 : 0);
    int prev_in_flight = g_in_flight;
    g_total_sims = 0;
    g_cache_hits = 0;
    g_neural_evals = 0;
    g_in_flight = 0;
    g_mcts_gen += 1u;

    int reused = 0;
    if (reuse && prev_in_flight == 0 && g_root_id >= 0 && g_root_id < g_node_cnt &&
        g_node_cnt > 0 &&
        g_node_cnt < (MCTS_MAX_NODES / 2) && g_edge_cnt < (MCTS_MAX_EDGES / 2)) {
        int r = g_root_id;
        if (g_nodes[r].hash == target_h && g_nodes[r].state != 1 && g_nodes[r].is_term == target_term) {
            reused = 1;
        } else if (g_nodes[r].state == 2) {
            int nm = g_nodes[r].num_moves;
            for (int k = 0; k < nm && !reused; ++k) {
                int c1 = g_edges[g_nodes[r].edge_off + k].child;
                if (c1 < 0 || c1 >= g_node_cnt) continue;
                if (g_nodes[c1].hash == target_h && g_nodes[c1].state != 1 && g_nodes[c1].is_term == target_term) {
                    g_root_id = c1; reused = 1; break;
                }
                if (g_nodes[c1].state == 2) {
                    int nm2 = g_nodes[c1].num_moves;
                    for (int j = 0; j < nm2 && !reused; ++j) {
                        int c2 = g_edges[g_nodes[c1].edge_off + j].child;
                        if (c2 >= 0 && c2 < g_node_cnt && g_nodes[c2].hash == target_h &&
                            g_nodes[c2].state != 1 && g_nodes[c2].is_term == target_term) {
                            g_root_id = c2; reused = 1; break;
                        }
                    }
                }
            }
        }
    }
    if (!reused) {
        g_node_cnt = 0;
        g_edge_cnt = 0;
        g_root_id = bp_alloc_node(st);
    }
    return (g_root_id >= 0 && g_nodes[g_root_id].state == 2) ? 1 : 0;
}

BP_EXPORT int wasm_mcts_select_batch_slot(int slot, int B_target, int max_sims,
                                          float c_puct, float vl_weight, float fpu_red, float inv_pol_temp) {
    (void)inv_pol_temp;
    slot = ((slot % MCTS_WAVE_SLOTS) + MCTS_WAVE_SLOTS) % MCTS_WAVE_SLOTS;
    if (B_target > BP_MAX_B) B_target = BP_MAX_B;
    if (B_target < 1) B_target = 1;
    int root = g_root_id;
    if (root < 0 || root >= g_node_cnt || g_nodes[root].is_term) return 0;

    // Expand root first if unexpanded (don't pipeline before root is expanded!)
    if (g_nodes[root].state == 0) {
        float tv = 0.0f;
        if (bp_probe_tt_and_expand(root, &g_root_state, &tv)) {
            g_nodes[root].node_done += 1;
            g_nodes[root].node_w += tv;
            g_total_sims += 1;
            g_cache_hits += 1;
        } else {
            g_nodes[root].state = 1;
            g_slot_gen[slot] = g_mcts_gen;
            g_leaf_node[slot][0] = root;
            g_leaf_state[slot][0] = g_root_state;
            g_path_len[slot][0] = 0;
            game_encode_planes(&g_root_state, g_batch_planes_u8);
            ctrl_pack_one_plane_gpu(0);
            g_in_flight += 1;
            return 1;
        }
    }
    if (g_nodes[root].state != 2) return 0;

    int root_done = g_nodes[root].node_done;
    int eff_B = root_done + 16;
    if (eff_B < 16) eff_B = 16;
    if (eff_B > B_target) eff_B = B_target;
    int rem_budget = (max_sims > 0) ? (max_sims - g_total_sims - g_in_flight) : eff_B;
    if (eff_B > rem_budget) eff_B = rem_budget;
    if (eff_B <= 0) return 0;

    int bn = 0;
    int max_tries = eff_B * 6 + 48;
    int pn[MCTS_MAX_DEPTH];
    uint16_t pe[MCTS_MAX_DEPTH];

    for (int tr = 0; tr < max_tries && bn < eff_B; ++tr) {
        if (max_sims > 0 && g_total_sims + g_in_flight + bn >= max_sims) break;
        if (g_node_cnt >= MCTS_MAX_NODES - 4 || g_edge_cnt >= MCTS_MAX_EDGES - GAME_MAX_LEGAL) break;

        int cur = root;
        GameState st = g_root_state;
        int depth = 0;
        int aborted = 0;

        while (depth < MCTS_MAX_DEPTH) {
            BpMctsNode* nd = &g_nodes[cur];
            if (nd->state != 2 || nd->is_term || nd->num_moves == 0) break;
            int nm = nd->num_moves;
            float pq = (nd->node_done > 0) ? (nd->node_w / (float)nd->node_done) : nd->node_v;
            BpMctsEdge* edges = &g_edges[nd->edge_off];

            float fpu = pq - fpu_red * bp_sqrtf(nd->vis_pol > 0.0f ? nd->vis_pol : 0.0f);
            if (fpu > 1.0f) fpu = 1.0f; else if (fpu < -1.0f) fpu = -1.0f;

            float n_par = (float)(nd->node_n > 1 ? nd->node_n : 1);
            float cp = c_puct + bp_logf((n_par + 19653.0f) / 19652.0f);
            float c_sqrt = cp * bp_sqrtf(n_par);

            float best_sc = -1e30f;
            int best_k = -1;
            int k = 0;
#ifdef __wasm_simd128__
            v128_t vfpu = wasm_f32x4_splat(fpu);
            v128_t vfpu_vl = wasm_f32x4_splat(fpu - vl_weight);
            v128_t vvlw = wasm_f32x4_splat(vl_weight);
            v128_t vcsq = wasm_f32x4_splat(c_sqrt);
            v128_t vone = wasm_f32x4_splat(1.0f);
            v128_t vzero = wasm_i32x4_splat(0);
            for (; k + 4 <= nm; k += 4) {
                const BpMctsEdge* e0 = &edges[k];
                const BpMctsEdge* e1 = &edges[k + 1];
                const BpMctsEdge* e2 = &edges[k + 2];
                const BpMctsEdge* e3 = &edges[k + 3];
                v128_t ven  = wasm_i32x4_make(e0->n, e1->n, e2->n, e3->n);
                v128_t vevl = wasm_i32x4_make((int32_t)e0->vl, (int32_t)e1->vl, (int32_t)e2->vl, (int32_t)e3->vl);
                v128_t vnv  = wasm_f32x4_convert_i32x4(wasm_i32x4_add(ven, vevl));
                v128_t vw   = wasm_f32x4_make(e0->w, e1->w, e2->w, e3->w);
                v128_t vpr  = wasm_f32x4_make(e0->prior, e1->prior, e2->prior, e3->prior);
                v128_t vq_vis = wasm_f32x4_div(
                    wasm_f32x4_sub(vw, wasm_f32x4_mul(vvlw, wasm_f32x4_convert_i32x4(vevl))),
                    wasm_f32x4_max(vnv, vone)
                );
                v128_t vq_unv = wasm_v128_bitselect(vfpu_vl, vfpu, wasm_i32x4_gt(vevl, vzero));
                v128_t vq     = wasm_v128_bitselect(vq_vis, vq_unv, wasm_i32x4_gt(ven, vzero));
                v128_t vsc    = wasm_f32x4_add(vq, wasm_f32x4_div(wasm_f32x4_mul(vcsq, vpr), wasm_f32x4_add(vone, vnv)));
                float s0 = wasm_f32x4_extract_lane(vsc, 0); if (s0 > best_sc) { best_sc = s0; best_k = k; }
                float s1 = wasm_f32x4_extract_lane(vsc, 1); if (s1 > best_sc) { best_sc = s1; best_k = k + 1; }
                float s2 = wasm_f32x4_extract_lane(vsc, 2); if (s2 > best_sc) { best_sc = s2; best_k = k + 2; }
                float s3 = wasm_f32x4_extract_lane(vsc, 3); if (s3 > best_sc) { best_sc = s3; best_k = k + 3; }
            }
#endif
            for (; k < nm; ++k) {
                int en = edges[k].n, evl = edges[k].vl;
                int nv = en + evl;
                float q = (en > 0) ? ((edges[k].w - vl_weight * (float)evl) / (float)nv)
                                   : ((evl > 0) ? (fpu - vl_weight) : fpu);
                float sc = q + c_sqrt * edges[k].prior / (1.0f + (float)nv);
                if (sc > best_sc) { best_sc = sc; best_k = k; }
            }
            if (best_k < 0) { aborted = 1; break; }

            pn[depth] = cur;
            pe[depth] = (uint16_t)best_k;
            edges[best_k].vl += 1;
            nd->node_n += 1;

            game_apply_move(&st, edges[best_k].move);
            int nxt = edges[best_k].child;
            if (nxt < 0) {
                nxt = bp_alloc_node(&st);
                if (nxt < 0) { ++depth; aborted = 1; break; }
                edges[best_k].child = nxt;
            }
            cur = nxt;
            ++depth;
        }

        if (aborted) {
            for (int d = depth - 1; d >= 0; --d) {
                BpMctsNode* p = &g_nodes[pn[d]];
                if (g_edges[p->edge_off + pe[d]].vl > 0) g_edges[p->edge_off + pe[d]].vl -= 1;
                if (p->node_n > 0) p->node_n -= 1;
            }
            continue;
        }

        BpMctsNode* leaf = &g_nodes[cur];
        if (leaf->is_term) {
            float v = leaf->node_v;
            leaf->node_done += 1;
            leaf->node_w += v;
            for (int d = depth - 1; d >= 0; --d) {
                v = -v;
                BpMctsNode* p = &g_nodes[pn[d]];
                BpMctsEdge* e = &g_edges[p->edge_off + pe[d]];
                if (e->n == 0) p->vis_pol += e->prior;
                if (e->vl > 0) e->vl -= 1;
                e->n += 1; e->w += v;
                p->node_done += 1; p->node_w += v;
            }
            g_total_sims += 1;
        } else if (leaf->state == 0) {
            float tv = 0.0f;
            if (bp_probe_tt_and_expand(cur, &st, &tv)) {
                leaf->node_done += 1;
                leaf->node_w += tv;
                float v = tv;
                for (int d = depth - 1; d >= 0; --d) {
                    v = -v;
                    BpMctsNode* p = &g_nodes[pn[d]];
                    BpMctsEdge* e = &g_edges[p->edge_off + pe[d]];
                    if (e->n == 0) p->vis_pol += e->prior;
                    if (e->vl > 0) e->vl -= 1;
                    e->n += 1; e->w += v;
                    p->node_done += 1; p->node_w += v;
                }
                g_total_sims += 1;
                g_cache_hits += 1;
            } else {
                leaf->state = 1;
                g_leaf_node[slot][bn] = cur;
                g_leaf_state[slot][bn] = st;
                g_path_len[slot][bn] = depth;
                for (int d = 0; d < depth; ++d) { g_path_node[slot][bn][d] = pn[d]; g_path_edge[slot][bn][d] = pe[d]; }
                game_encode_planes(&st, &g_batch_planes_u8[bn * g_sp.C_in * g_sp.N]);
                ctrl_pack_one_plane_gpu(bn);
                ++bn;
            }
        } else {
            for (int d = depth - 1; d >= 0; --d) {
                BpMctsNode* p = &g_nodes[pn[d]];
                if (g_edges[p->edge_off + pe[d]].vl > 0) g_edges[p->edge_off + pe[d]].vl -= 1;
                if (p->node_n > 0) p->node_n -= 1;
            }
        }
    }

    if (bn > 0) {
        g_slot_gen[slot] = g_mcts_gen;
        g_in_flight += bn;
    }
    return bn;
}

BP_EXPORT int wasm_mcts_select_batch(int B_target, int max_sims, float c_puct, float vl_weight, float fpu_red) {
    return wasm_mcts_select_batch_slot(0, B_target, max_sims, c_puct, vl_weight, fpu_red, 1.0f);
}

BP_EXPORT void wasm_mcts_expand_backprop_slot(int slot, int bn, float inv_pol_temp) {
    slot = ((slot % MCTS_WAVE_SLOTS) + MCTS_WAVE_SLOTS) % MCTS_WAVE_SLOTS;
    if (g_slot_gen[slot] != g_mcts_gen) return;
    if (bn < 0) return;
    if (bn > BP_MAX_B) bn = BP_MAX_B;
    if (inv_pol_temp <= 0.0f) inv_pol_temp = 1.0f;
    for (int b = 0; b < bn; ++b) {
        int nid = g_leaf_node[slot][b];
        if (nid < 0 || nid >= g_node_cnt) continue;
        float val = g_batch_val[b];
        float mar = g_batch_mar[b];
        if (val > 1.0f) val = 1.0f; else if (val < -1.0f) val = -1.0f;
        BpMctsNode* leaf = &g_nodes[nid];
        int published = 1;
        if (!leaf->is_term && leaf->state == 1) {
            uint32_t moves[GAME_MAX_LEGAL];
            float priors[GAME_MAX_LEGAL];
            int nm = game_gen_moves(&g_leaf_state[slot][b], moves);
            if (nm > 0) {
                game_compute_priors(&g_leaf_state[slot][b], b, moves, nm, priors, inv_pol_temp);
                bp_store_tt(leaf->hash, val, mar, moves, priors, nm);
            }
            published = bp_publish_edges(nid, moves, priors, nm, val, mar);
        }
        float v = val;
        if (published || nid != g_root_id) {
            leaf->node_done += 1;
            leaf->node_w += v;
        }
        int plen = g_path_len[slot][b];
        for (int d = plen - 1; d >= 0; --d) {
            v = -v;
            BpMctsNode* p = &g_nodes[g_path_node[slot][b][d]];
            BpMctsEdge* e = &g_edges[p->edge_off + g_path_edge[slot][b][d]];
            if (e->n == 0) p->vis_pol += e->prior;
            if (e->vl > 0) e->vl -= 1;
            e->n += 1; e->w += v;
            p->node_done += 1; p->node_w += v;
        }
        if (published || nid != g_root_id) g_total_sims += 1;
        g_neural_evals += 1;
    }
    g_in_flight -= bn;
    if (g_in_flight < 0) g_in_flight = 0;
}

BP_EXPORT void wasm_mcts_expand_backprop(int bn, float inv_pol_temp) {
    wasm_mcts_expand_backprop_slot(0, bn, inv_pol_temp);
}

BP_EXPORT int wasm_mcts_get_total_sims(void) {
    return g_total_sims;
}

static uintptr_t bp_fill_mcts_result_from_node(int root, const GameState* st, int use_lcb) {
    g_mcts_res.total_sims = g_total_sims;
    g_mcts_res.cache_hits = g_cache_hits;
    g_mcts_res.neural_evals = g_neural_evals;
    g_mcts_res.nodes = g_node_cnt;
    if (root < 0 || root >= g_node_cnt) {
        g_mcts_res.root_done = 0;
        g_mcts_res.num_root_moves = 0;
        g_mcts_res.best_move = -1;
        g_mcts_res.root_q = 0.0f;
        g_mcts_res.root_mar = 0.0f;
        g_mcts_res.pv_len = 0;
        return (uintptr_t)&g_mcts_res;
    }
    BpMctsNode* nd = &g_nodes[root];
    g_mcts_res.root_mar = nd->node_mar;
    int nm = nd->num_moves;
    if (nm > GAME_MAX_LEGAL) nm = GAME_MAX_LEGAL;
    g_mcts_res.root_done = nd->node_done;
    g_mcts_res.num_root_moves = nm;
    if (nm <= 0) {
        float tv = 0.0f;
        if (!nd->is_term && st && !game_is_terminal(st, &tv)) {
            uint32_t tmp[GAME_MAX_LEGAL];
            int nfb = game_gen_moves(st, tmp);
            if (nfb > 0) {
                g_mcts_res.num_root_moves = 1;
                g_mcts_res.move_id[0] = tmp[0];
                g_mcts_res.move_n[0] = 0;
                g_mcts_res.move_q[0] = nd->node_v;
                g_mcts_res.move_prior[0] = 1.0f;
                g_mcts_res.best_move = (int32_t)tmp[0];
                g_mcts_res.root_q = nd->node_v;
                g_mcts_res.pv_moves[0] = (int32_t)tmp[0];
                g_mcts_res.pv_len = 1;
                return (uintptr_t)&g_mcts_res;
            }
        }
        g_mcts_res.best_move = -1;
        g_mcts_res.root_q = nd->node_v;
        g_mcts_res.pv_len = 0;
        return (uintptr_t)&g_mcts_res;
    }
    BpMctsEdge* edges = &g_edges[nd->edge_off];
    int max_n = 0;
    for (int k = 0; k < nm; ++k) {
        g_mcts_res.move_id[k]    = edges[k].move;
        g_mcts_res.move_n[k]     = edges[k].n;
        g_mcts_res.move_q[k]     = (edges[k].n > 0) ? (edges[k].w / (float)edges[k].n) : nd->node_v;
        g_mcts_res.move_prior[k] = edges[k].prior;
        if (edges[k].n > max_n) max_n = edges[k].n;
    }
    int best_k = 0, best_n = -1;
    float best_q = -1e30f;
    if (max_n <= 0) {
        float best_p = -1e30f;
        for (int k = 0; k < nm; ++k) if (edges[k].prior > best_p) { best_p = edges[k].prior; best_k = k; }
        best_q = nd->node_v;
    } else if (use_lcb) {
        int min_n = max_n >> 2; if (min_n < 1) min_n = 1;
        float best_lcb = -1e30f;
        for (int k = 0; k < nm; ++k) {
            if (edges[k].n < min_n) continue;
            float q = edges[k].w / (float)edges[k].n;
            float lcb = q - 1.25f / bp_sqrtf((float)edges[k].n);
            if (lcb > best_lcb || (lcb == best_lcb && edges[k].n > best_n)) {
                best_lcb = lcb; best_q = q; best_n = edges[k].n; best_k = k;
            }
        }
    } else {
        for (int k = 0; k < nm; ++k) {
            float q = (edges[k].n > 0) ? (edges[k].w / (float)edges[k].n) : (-1e6f + edges[k].prior);
            if (edges[k].n > best_n || (edges[k].n == best_n && q > best_q)) {
                best_n = edges[k].n; best_q = q; best_k = k;
            }
        }
    }
    g_mcts_res.best_move = (int32_t)edges[best_k].move;
    g_mcts_res.root_q = best_q;

    int pvl = 0;
    g_mcts_res.pv_moves[pvl++] = (int32_t)edges[best_k].move;
    int cur = edges[best_k].child;
    while (cur >= 0 && cur < g_node_cnt && pvl < 8) {
        BpMctsNode* cn = &g_nodes[cur];
        if (cn->num_moves <= 0 || cn->state != 2) break;
        BpMctsEdge* ce = &g_edges[cn->edge_off];
        int ck = -1, best_cn = 0;
        for (int k = 0; k < cn->num_moves; ++k) if (ce[k].n > best_cn) { best_cn = ce[k].n; ck = k; }
        if (ck < 0) break;
        g_mcts_res.pv_moves[pvl++] = (int32_t)ce[ck].move;
        cur = ce[ck].child;
    }
    g_mcts_res.pv_len = pvl;
    return (uintptr_t)&g_mcts_res;
}

BP_EXPORT uintptr_t wasm_mcts_get_result(int use_lcb) {
    return bp_fill_mcts_result_from_node(g_root_id, &g_root_state, use_lcb);
}

// Strictly read-only peek into existing MCTS tree (zero mutation to tree, root, or TT!)
static uintptr_t bp_mcts_peek_state(const GameState* st, int use_lcb) {
    if (g_in_flight != 0 || g_root_id < 0 || g_root_id >= g_node_cnt || g_node_cnt <= 0) return 0;
    uint64_t target_h = game_hash(st);
    float term_val = 0.0f;
    uint8_t target_term = (uint8_t)(game_is_terminal(st, &term_val) ? 1 : 0);
    int r = g_root_id;
    int hit = -1;
    if (g_nodes[r].hash == target_h && g_nodes[r].state == 2 && g_nodes[r].is_term == target_term) {
        hit = r;
    } else if (g_nodes[r].state == 2) {
        int nm = g_nodes[r].num_moves;
        for (int k = 0; k < nm && hit < 0; ++k) {
            int c1 = g_edges[g_nodes[r].edge_off + k].child;
            if (c1 < 0 || c1 >= g_node_cnt) continue;
            if (g_nodes[c1].hash == target_h && g_nodes[c1].state == 2 && g_nodes[c1].is_term == target_term) {
                hit = c1; break;
            }
            if (g_nodes[c1].state == 2) {
                int nm2 = g_nodes[c1].num_moves;
                for (int j = 0; j < nm2 && hit < 0; ++j) {
                    int c2 = g_edges[g_nodes[c1].edge_off + j].child;
                    if (c2 >= 0 && c2 < g_node_cnt && g_nodes[c2].hash == target_h &&
                        g_nodes[c2].state == 2 && g_nodes[c2].is_term == target_term) {
                        hit = c2; break;
                    }
                }
            }
        }
    }
    if (hit < 0) return 0;
    if (!target_term && g_nodes[hit].num_moves == 0) return 0;
    return bp_fill_mcts_result_from_node(hit, st, use_lcb);
}

// Strictly read-only 0-ply root priors from batch slot 0 outputs (zero mutation to tree or TT!)
static uintptr_t bp_mcts_eval_root_priors(const GameState* st) {
    float val = g_batch_val[0];
    float mar = g_batch_mar[0];
    if (val > 1.0f) val = 1.0f; else if (val < -1.0f) val = -1.0f;
    uint32_t moves[GAME_MAX_LEGAL];
    float priors[GAME_MAX_LEGAL];
    int nm = game_gen_moves(st, moves);
    if (nm > GAME_MAX_LEGAL) nm = GAME_MAX_LEGAL;
    if (nm > 0) game_compute_priors(st, 0, moves, nm, priors, 1.0f);
    g_mcts_res.total_sims = 0;
    g_mcts_res.cache_hits = 0;
    g_mcts_res.neural_evals = 0;
    g_mcts_res.nodes = 0;
    g_mcts_res.root_done = 0;
    g_mcts_res.root_q = val;
    g_mcts_res.root_mar = mar;
    g_mcts_res.num_root_moves = nm;
    int best_k = -1;
    float best_p = -1e30f;
    for (int k = 0; k < nm; ++k) {
        g_mcts_res.move_id[k] = moves[k];
        g_mcts_res.move_n[k] = 0;
        g_mcts_res.move_q[k] = val;
        g_mcts_res.move_prior[k] = priors[k];
        if (priors[k] > best_p) { best_p = priors[k]; best_k = k; }
    }
    if (best_k >= 0) {
        g_mcts_res.best_move = (int32_t)moves[best_k];
        g_mcts_res.pv_moves[0] = (int32_t)moves[best_k];
        g_mcts_res.pv_len = 1;
    } else {
        g_mcts_res.best_move = -1;
        g_mcts_res.pv_len = 0;
    }
    return (uintptr_t)&g_mcts_res;
}
