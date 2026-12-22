// SPDX-FileCopyrightText: 2026 ishad0w and the poulsback contributors
// SPDX-License-Identifier: MIT

#include "msvdx_vlc.h"
#include <string.h>

#define VLC_MAX_NODES 1024u

struct vlc_node {
    int16_t child[2];
    int16_t symbol;
};

struct vlc_trie {
    struct vlc_node nodes[VLC_MAX_NODES];
    uint16_t count;
};

struct vlc_emit_ctx {
    const struct vlc_trie *trie;
    uint16_t *ram;
    uint16_t cap;
    uint16_t used;
    bool failed;
};

static int16_t alloc_node(struct vlc_trie *t)
{
    int16_t id;
    if (t->count >= VLC_MAX_NODES)
        return -1;
    id = (int16_t)t->count++;
    t->nodes[id].child[0] = -1;
    t->nodes[id].child[1] = -1;
    t->nodes[id].symbol = -1;
    return id;
}

static bool insert_code(struct vlc_trie *t, uint32_t bits, uint8_t len, uint16_t symbol)
{
    int16_t cur = 0;
    uint8_t i;
    if (!len || len > MSVDX_VLC_MAX_CODE_BITS || symbol > 2047u)
        return false;
    for (i = 0; i < len; ++i) {
        uint8_t b = (uint8_t)((bits >> (len - 1u - i)) & 1u);
        if (t->nodes[cur].symbol >= 0)
            return false; /* existing codeword is a prefix */
        if (t->nodes[cur].child[b] < 0) {
            int16_t next = alloc_node(t);
            if (next < 0)
                return false;
            t->nodes[cur].child[b] = next;
        }
        cur = t->nodes[cur].child[b];
    }
    if (t->nodes[cur].symbol >= 0 || t->nodes[cur].child[0] >= 0 || t->nodes[cur].child[1] >= 0)
        return false; /* duplicate or prefix of an existing codeword */
    t->nodes[cur].symbol = (int16_t)symbol;
    return true;
}

static bool collect_leaves(const struct vlc_trie *t, int16_t u, uint8_t depth, uint16_t *syms,
                           uint8_t *pos)
{
    if (u < 0)
        return false;
    if (depth == 0u) {
        if (t->nodes[u].symbol < 0)
            return false;
        syms[(*pos)++] = (uint16_t)t->nodes[u].symbol;
        return true;
    }
    if (t->nodes[u].symbol >= 0)
        return false;
    return collect_leaves(t, t->nodes[u].child[0], (uint8_t)(depth - 1u), syms, pos) &&
           collect_leaves(t, t->nodes[u].child[1], (uint8_t)(depth - 1u), syms, pos);
}

/* A complete subtree of height 1..3 whose leaves hold consecutive symbols fits one OP_PACK_*
 * entry. */
static bool match_packed_leaf(const struct vlc_trie *t, int16_t u, uint16_t *entry_out)
{
    uint8_t k;
    for (k = 3u; k >= 1u; --k) {
        uint16_t syms[8];
        uint8_t pos = 0, i, n = (uint8_t)(1u << k);
        uint16_t base;
        if (!collect_leaves(t, u, k, syms, &pos) || pos != n)
            continue;
        base = syms[0];
        if (base >= 0x400u) {
            if ((base & 1u) != 0u || ((base - 0x400u) >> 1) > 511u)
                continue;
        } else if ((base >> 1) > 511u) {
            continue;
        }
        for (i = 1u; i < n; ++i)
            if (syms[i] != (uint16_t)(base + i))
                break;
        if (i == n) {
            uint8_t op;
            uint16_t val;
            if (base >= 0x400u) {
                op = MSVDX_VLC_OP_PACK_EVEN_HI;
                val = (uint16_t)((base - 0x400u) >> 1);
            } else {
                op = (base & 1u) ? MSVDX_VLC_OP_PACK_ODD : MSVDX_VLC_OP_PACK_EVEN;
                val = (uint16_t)(base >> 1);
            }
            *entry_out = msvdx_vlc_pack(op, (uint8_t)(k - 1u), val);
            return true;
        }
    }
    return false;
}

#define VLC_INF 0x10000u

struct vlc_dp {
    const struct vlc_trie *trie;
    uint32_t cost[VLC_MAX_NODES];
    uint8_t op[VLC_MAX_NODES];
    uint8_t param[VLC_MAX_NODES];
    bool solved[VLC_MAX_NODES];
};

static uint32_t dp_solve(struct vlc_dp *dp, int16_t u);

static uint32_t eval_direct(struct vlc_dp *dp, int16_t u, uint8_t rem, bool is_root)
{
    uint16_t dummy;
    if (u < 0)
        return 0u;
    if (dp->trie->nodes[u].symbol >= 0)
        return dp->trie->nodes[u].symbol <= 511 ? 0u : VLC_INF;
    if (rem == 0u)
        return match_packed_leaf(dp->trie, u, &dummy) ? 0u : dp_solve(dp, u);
    if (!is_root && match_packed_leaf(dp->trie, u, &dummy))
        return VLC_INF;
    {
        uint32_t c0 = eval_direct(dp, dp->trie->nodes[u].child[0], (uint8_t)(rem - 1u), false);
        uint32_t c1 = eval_direct(dp, dp->trie->nodes[u].child[1], (uint8_t)(rem - 1u), false);
        return (c0 >= VLC_INF || c1 >= VLC_INF) ? VLC_INF : (c0 + c1);
    }
}

static uint32_t dp_solve(struct vlc_dp *dp, int16_t u)
{
    uint32_t best = VLC_INF;
    uint8_t best_op = MSVDX_VLC_OP_DIRECT, best_param = 1u;
    uint8_t d, bit;
    if (dp->solved[u])
        return dp->cost[u];
    dp->solved[u] = true;
    dp->cost[u] = VLC_INF;

    for (d = 1u; d <= 4u; ++d) {
        uint32_t sub = eval_direct(dp, u, d, true);
        if (sub < VLC_INF && (UINT32_C(1) << d) + sub <= best) {
            best = (UINT32_C(1) << d) + sub;
            best_op = MSVDX_VLC_OP_DIRECT;
            best_param = d;
        }
    }
    for (bit = 0u; bit < 2u; ++bit) {
        int16_t cur = u;
        uint32_t acc = 0u;
        uint8_t steps;
        uint16_t dummy;
        /* Not measured: a slot that starts with CL1. A root starts with DIRECT or CL0. */
        if (u == 0 && bit == 1u)
            continue;
        for (steps = 1u; steps <= 6u; ++steps) {
            int16_t term;
            uint32_t tc, cc;
            if (cur < 0 || dp->trie->nodes[cur].symbol >= 0 ||
                (steps > 1u && match_packed_leaf(dp->trie, cur, &dummy)) ||
                dp->trie->nodes[cur].child[bit] < 0)
                break;
            term = dp->trie->nodes[cur].child[bit ^ 1u];
            tc = eval_direct(dp, term, 0u, false);
            if (tc >= VLC_INF)
                break;
            acc += tc;
            cur = dp->trie->nodes[cur].child[bit];
            if (steps < 2u)
                continue;
            cc = eval_direct(dp, cur, 0u, false);
            if (cc < VLC_INF && (uint32_t)(steps + 1u) + acc + cc < best) {
                best = (uint32_t)(steps + 1u) + acc + cc;
                best_op = bit ? MSVDX_VLC_OP_CL1 : MSVDX_VLC_OP_CL0;
                best_param = steps;
            }
        }
    }
    dp->cost[u] = best;
    dp->op[u] = best_op;
    dp->param[u] = best_param;
    return best;
}

static bool compile_node(struct vlc_emit_ctx *ctx, const struct vlc_dp *dp, int16_t u,
                         uint16_t *addr_out, uint8_t *op_out, uint8_t *w_out);

static bool emit_slot_target(struct vlc_emit_ctx *ctx, const struct vlc_dp *dp, uint16_t slot_addr,
                             int16_t target, uint8_t step_bits)
{
    uint16_t packed, child_addr;
    uint8_t child_op, child_w;
    if (target < 0) {
        ctx->ram[slot_addr] =
            msvdx_vlc_pack(MSVDX_VLC_OP_INVALID, step_bits ? (uint8_t)(step_bits - 1u) : 0u, 0u);
        return true;
    }
    if (ctx->trie->nodes[target].symbol >= 0) {
        if (ctx->trie->nodes[target].symbol > 511 || !step_bits || step_bits > 6u) {
            ctx->failed = true;
            return false;
        }
        ctx->ram[slot_addr] = msvdx_vlc_pack(MSVDX_VLC_OP_SYMBOL, (uint8_t)(step_bits - 1u),
                                             (uint16_t)ctx->trie->nodes[target].symbol);
        return true;
    }
    if (match_packed_leaf(ctx->trie, target, &packed)) {
        ctx->ram[slot_addr] = packed;
        return true;
    }
    if (!compile_node(ctx, dp, target, &child_addr, &child_op, &child_w))
        return false;
    if (child_addr <= slot_addr || (unsigned)(child_addr - slot_addr) > 511u) {
        ctx->failed = true;
        return false;
    }
    ctx->ram[slot_addr] = msvdx_vlc_pack(child_op, child_w, (uint16_t)(child_addr - slot_addr));
    return true;
}

static bool alloc_ram_slots(struct vlc_emit_ctx *ctx, uint16_t count, uint16_t *base_out)
{
    uint16_t base = ctx->used;
    if ((uint32_t)base + count > ctx->cap) {
        ctx->failed = true;
        return false;
    }
    ctx->used = (uint16_t)(base + count);
    *base_out = base;
    return true;
}

static bool compile_cl(struct vlc_emit_ctx *ctx, const struct vlc_dp *dp, int16_t u,
                       uint8_t lead_bit, uint8_t steps, uint16_t *addr_out, uint8_t *op_out,
                       uint8_t *w_out)
{
    uint16_t base;
    uint8_t k;
    int16_t cur = u;
    if (!alloc_ram_slots(ctx, (uint16_t)(steps + 1u), &base))
        return false;
    for (k = 0; k < steps; ++k) {
        int16_t term = ctx->trie->nodes[cur].child[lead_bit ^ 1u];
        if (!emit_slot_target(ctx, dp, (uint16_t)(base + k), term, (uint8_t)(k + 1u)))
            return false;
        cur = ctx->trie->nodes[cur].child[lead_bit];
    }
    if (!emit_slot_target(ctx, dp, (uint16_t)(base + steps), cur, steps))
        return false;
    *addr_out = base;
    *op_out = lead_bit ? MSVDX_VLC_OP_CL1 : MSVDX_VLC_OP_CL0;
    *w_out = (uint8_t)(steps - 1u);
    return true;
}

static bool compile_direct(struct vlc_emit_ctx *ctx, const struct vlc_dp *dp, int16_t u, uint8_t d,
                           uint16_t *addr_out, uint8_t *op_out, uint8_t *w_out)
{
    uint16_t base, idx, nslots = (uint16_t)(1u << d);
    if (!alloc_ram_slots(ctx, nslots, &base))
        return false;
    for (idx = 0; idx < nslots; ++idx) {
        int16_t cur = u;
        uint8_t step, consumed = 0;
        for (step = 0; step < d; ++step) {
            uint8_t b = (uint8_t)(((unsigned)idx >> (d - 1u - step)) & 1u);
            cur = ctx->trie->nodes[cur].child[b];
            consumed = (uint8_t)(step + 1u);
            if (cur < 0 || ctx->trie->nodes[cur].symbol >= 0)
                break;
        }
        if (!emit_slot_target(ctx, dp, (uint16_t)(base + idx), cur, consumed))
            return false;
    }
    *addr_out = base;
    *op_out = MSVDX_VLC_OP_DIRECT;
    *w_out = (uint8_t)(d - 1u);
    return true;
}

static bool compile_node(struct vlc_emit_ctx *ctx, const struct vlc_dp *dp, int16_t u,
                         uint16_t *addr_out, uint8_t *op_out, uint8_t *w_out)
{
    if (ctx->failed || u < 0 || ctx->trie->nodes[u].symbol >= 0 || dp->cost[u] >= VLC_INF) {
        ctx->failed = true;
        return false;
    }
    if (dp->op[u] == MSVDX_VLC_OP_DIRECT)
        return compile_direct(ctx, dp, u, dp->param[u], addr_out, op_out, w_out);
    return compile_cl(ctx, dp, u, dp->op[u] == MSVDX_VLC_OP_CL1 ? 1u : 0u, dp->param[u], addr_out,
                      op_out, w_out);
}

bool msvdx_vlc_compile_table(const struct msvdx_vlc_code *codes, size_t count, uint16_t *ram,
                             uint16_t ram_cap, uint16_t *used_io, struct msvdx_vlc_slot *slot_out)
{
    struct vlc_trie trie;
    struct vlc_dp dp;
    struct vlc_emit_ctx ctx;
    struct msvdx_vlc_slot slot;
    size_t i;
    if (!codes || !count || !ram || !used_io || !slot_out || ram_cap > MSVDX_VLC_RAM_MAX_WORDS ||
        *used_io >= ram_cap)
        return false;
    memset(&trie, 0, sizeof(trie));
    if (alloc_node(&trie) != 0)
        return false;
    for (i = 0; i < count; ++i)
        if (!insert_code(&trie, codes[i].bits, codes[i].len, codes[i].symbol))
            return false;
    memset(&dp, 0, sizeof(dp));
    dp.trie = &trie;
    if (dp_solve(&dp, 0) >= VLC_INF)
        return false;
    ctx.trie = &trie;
    ctx.ram = ram;
    ctx.cap = ram_cap;
    ctx.used = *used_io;
    ctx.failed = false;
    if (!compile_node(&ctx, &dp, 0, &slot.addr, &slot.init_op, &slot.init_width) || ctx.failed)
        return false;
    *used_io = ctx.used;
    *slot_out = slot;
    return true;
}

bool msvdx_vlc_pack_regs(const struct msvdx_vlc_slot *slots, uint8_t slot_count,
                         struct msvdx_vlc_regs *out)
{
    struct msvdx_vlc_regs r;
    uint8_t i;
    if (!slots || !slot_count || slot_count > MSVDX_VLC_MAX_SLOTS || !out)
        return false;
    memset(&r, 0, sizeof(r));
    for (i = 0; i < slot_count; ++i) {
        if (slots[i].addr >= MSVDX_VLC_RAM_MAX_WORDS || slots[i].init_op > 2u ||
            slots[i].init_width > 7u)
            return false;
        r.addr[i / 2u] |= (uint32_t)slots[i].addr << (11u * (i % 2u));
        r.width[i / 10u] |= (uint32_t)slots[i].init_width << (3u * (i % 10u));
        r.opcode[i / 16u] |= (uint32_t)slots[i].init_op << (2u * (i % 16u));
    }
    r.addr_count = (uint8_t)((slot_count + 1u) / 2u);
    r.width_count = (uint8_t)((slot_count + 9u) / 10u);
    r.opcode_count = (uint8_t)((slot_count + 15u) / 16u);
    *out = r;
    return true;
}

bool msvdx_vlc_sim_decode(const uint16_t *ram, uint16_t ram_words,
                          const struct msvdx_vlc_slot *slot, uint32_t bits_msb, uint8_t avail_bits,
                          uint16_t *symbol_out, uint8_t *consumed_out)
{
    uint32_t addr, op, w, consumed = 0, guard;
    if (!ram || !slot || !symbol_out || !consumed_out || avail_bits > 32u || slot->init_op > 2u ||
        slot->init_width > 7u)
        return false;
    addr = slot->addr;
    op = slot->init_op;
    w = slot->init_width;
    for (guard = 0; guard < 32u; ++guard) {
        uint32_t idx = 0, step_bits = 0, entry_addr, entry, eop, ew, eval;
        if (op == MSVDX_VLC_OP_DIRECT) {
            uint32_t n = w + 1u;
            uint32_t shift_rem = avail_bits > consumed ? avail_bits - consumed : 0u;
            if (!shift_rem)
                return false;
            step_bits = n;
            idx = (bits_msb << consumed) >> (32u - n);
        } else {
            uint32_t lead = (op == MSVDX_VLC_OP_CL1) ? 1u : 0u;
            uint32_t k;
            for (k = 0; k <= w; ++k) {
                uint32_t bit;
                if (consumed + k >= avail_bits)
                    return false;
                bit = (bits_msb >> (31u - (consumed + k))) & 1u;
                if (bit != lead)
                    break;
            }
            idx = k;
            step_bits = (k <= w) ? (k + 1u) : (w + 1u);
        }
        entry_addr = addr + idx;
        if (entry_addr >= ram_words)
            return false;
        entry = ram[entry_addr];
        eop = (entry >> 12) & 7u;
        ew = (entry >> 9) & 7u;
        eval = entry & 0x1ffu;
        if (eop <= MSVDX_VLC_OP_CL0) {
            if (consumed + step_bits > avail_bits)
                return false;
            consumed += step_bits;
            addr = entry_addr + eval;
            op = eop;
            w = ew;
        } else if (eop == MSVDX_VLC_OP_SYMBOL) {
            uint32_t used = ew + 1u;
            if (consumed + used > avail_bits)
                return false;
            *symbol_out = (uint16_t)eval;
            *consumed_out = (uint8_t)(consumed + used);
            return true;
        } else if (eop == MSVDX_VLC_OP_PACK_EVEN || eop == MSVDX_VLC_OP_PACK_ODD ||
                   eop == MSVDX_VLC_OP_PACK_EVEN_HI) {
            uint32_t extra = ew + 1u, suffix, base;
            if (consumed + step_bits + extra > avail_bits)
                return false;
            consumed += step_bits;
            suffix = (bits_msb << consumed) >> (32u - extra);
            consumed += extra;
            if (eop == MSVDX_VLC_OP_PACK_EVEN_HI)
                base = 0x400u + (eval << 1);
            else
                base = (eval << 1) + (eop == MSVDX_VLC_OP_PACK_ODD ? 1u : 0u);
            *symbol_out = (uint16_t)(base + suffix);
            *consumed_out = (uint8_t)consumed;
            return true;
        } else {
            return false;
        }
    }
    return false;
}

/* MPEG-2 codebooks (ISO/IEC 13818-2). Slots: 0 and 1 DC sizes (luma, chroma), 2..4 the modes of
 * expand_mpeg2_ac, 5 macroblock address increment, 6 motion code. */

struct iso_ac_code {
    uint16_t bits;
    uint8_t len;
    uint8_t run;
    uint8_t level;
};

/* The VEC's 10-bit symbol for a run, level and sign. */
static uint16_t mpeg2_ac_symbol(uint8_t run, uint8_t level, uint8_t sign)
{
    if (run <= 1u)
        return (uint16_t)(0x100u | ((1u - (unsigned)run) << 7) | ((63u - (unsigned)level) << 1) |
                          (unsigned)sign);
    if (run <= 7u)
        return (uint16_t)(0x200u | ((15u - (unsigned)run) << 4) | ((7u - (unsigned)level) << 1) |
                          (unsigned)sign);
    return (uint16_t)(0x300u | ((3u - (unsigned)level) << 6) | ((31u - (unsigned)run) << 1) |
                      (unsigned)sign);
}

static const struct msvdx_vlc_code iso_b12_dc_luma[] = {
    {0x4u, 3, 0},  {0x0u, 2, 1},  {0x1u, 2, 2},  {0x5u, 3, 3},  {0x6u, 3, 4},    {0x0eu, 4, 5},
    {0x1eu, 5, 6}, {0x3eu, 6, 7}, {0x7eu, 7, 8}, {0xfeu, 8, 9}, {0x1feu, 9, 10}, {0x1ffu, 9, 11},
};

static const struct msvdx_vlc_code iso_b13_dc_chroma[] = {
    {0x0u, 2, 0},  {0x1u, 2, 1},  {0x2u, 2, 2},  {0x6u, 3, 3},   {0x0eu, 4, 4},    {0x1eu, 5, 5},
    {0x3eu, 6, 6}, {0x7eu, 7, 7}, {0xfeu, 8, 8}, {0x1feu, 9, 9}, {0x3feu, 10, 10}, {0x3ffu, 10, 11},
};

/* Table B.1 (increments 1..33) and Table B.10 (motion codes 0, +-1..16) share these codewords. */
struct iso_huff {
    uint16_t bits;
    uint8_t len;
};
static const struct iso_huff iso_b1_b10_codes[33] = {
    {0x01u, 1},  {0x03u, 3},  {0x02u, 3},  {0x03u, 4},  {0x02u, 4},  {0x03u, 5},  {0x02u, 5},
    {0x07u, 7},  {0x06u, 7},  {0x0bu, 8},  {0x0au, 8},  {0x09u, 8},  {0x08u, 8},  {0x07u, 8},
    {0x06u, 8},  {0x17u, 10}, {0x16u, 10}, {0x15u, 10}, {0x14u, 10}, {0x13u, 10}, {0x12u, 10},
    {0x23u, 11}, {0x22u, 11}, {0x21u, 11}, {0x20u, 11}, {0x1fu, 11}, {0x1eu, 11}, {0x1du, 11},
    {0x1cu, 11}, {0x1bu, 11}, {0x1au, 11}, {0x19u, 11}, {0x18u, 11},
};

/* Table B.14 without the sign bit; EOB and ESCAPE are added per slot. */
static const struct iso_ac_code iso_b14_ac[111] = {
    /* len 2..6 */
    {0x03u, 2, 0, 1},
    {0x03u, 3, 1, 1},
    {0x04u, 4, 0, 2},
    {0x05u, 4, 2, 1},
    {0x05u, 5, 0, 3},
    {0x07u, 5, 3, 1},
    {0x06u, 5, 4, 1},
    {0x06u, 6, 1, 2},
    {0x07u, 6, 5, 1},
    {0x05u, 6, 6, 1},
    {0x04u, 6, 7, 1},
    /* len 7..8 */
    {0x06u, 7, 0, 4},
    {0x04u, 7, 2, 2},
    {0x07u, 7, 8, 1},
    {0x05u, 7, 9, 1},
    {0x26u, 8, 0, 5},
    {0x21u, 8, 0, 6},
    {0x25u, 8, 1, 3},
    {0x24u, 8, 3, 2},
    {0x27u, 8, 10, 1},
    {0x23u, 8, 11, 1},
    {0x22u, 8, 12, 1},
    {0x20u, 8, 13, 1},
    /* len 10 */
    {0x0au, 10, 0, 7},
    {0x0cu, 10, 1, 4},
    {0x0bu, 10, 2, 3},
    {0x0fu, 10, 4, 2},
    {0x09u, 10, 5, 2},
    {0x0eu, 10, 14, 1},
    {0x0du, 10, 15, 1},
    {0x08u, 10, 16, 1},
    /* len 12 */
    {0x1du, 12, 0, 8},
    {0x18u, 12, 0, 9},
    {0x13u, 12, 0, 10},
    {0x10u, 12, 0, 11},
    {0x1bu, 12, 1, 5},
    {0x14u, 12, 2, 4},
    {0x1cu, 12, 3, 3},
    {0x12u, 12, 4, 3},
    {0x1eu, 12, 6, 2},
    {0x15u, 12, 7, 2},
    {0x11u, 12, 8, 2},
    {0x1fu, 12, 17, 1},
    {0x1au, 12, 18, 1},
    {0x19u, 12, 19, 1},
    {0x17u, 12, 20, 1},
    {0x16u, 12, 21, 1},
    /* len 13 */
    {0x1au, 13, 0, 12},
    {0x19u, 13, 0, 13},
    {0x18u, 13, 0, 14},
    {0x17u, 13, 0, 15},
    {0x16u, 13, 1, 6},
    {0x15u, 13, 1, 7},
    {0x14u, 13, 2, 5},
    {0x13u, 13, 3, 4},
    {0x12u, 13, 5, 3},
    {0x11u, 13, 9, 2},
    {0x10u, 13, 10, 2},
    {0x1fu, 13, 22, 1},
    {0x1eu, 13, 23, 1},
    {0x1du, 13, 24, 1},
    {0x1cu, 13, 25, 1},
    {0x1bu, 13, 26, 1},
    /* len 14 */
    {0x1fu, 14, 0, 16},
    {0x1eu, 14, 0, 17},
    {0x1du, 14, 0, 18},
    {0x1cu, 14, 0, 19},
    {0x1bu, 14, 0, 20},
    {0x1au, 14, 0, 21},
    {0x19u, 14, 0, 22},
    {0x18u, 14, 0, 23},
    {0x17u, 14, 0, 24},
    {0x16u, 14, 0, 25},
    {0x15u, 14, 0, 26},
    {0x14u, 14, 0, 27},
    {0x13u, 14, 0, 28},
    {0x12u, 14, 0, 29},
    {0x11u, 14, 0, 30},
    {0x10u, 14, 0, 31},
    /* len 15 */
    {0x18u, 15, 0, 32},
    {0x17u, 15, 0, 33},
    {0x16u, 15, 0, 34},
    {0x15u, 15, 0, 35},
    {0x14u, 15, 0, 36},
    {0x13u, 15, 0, 37},
    {0x12u, 15, 0, 38},
    {0x11u, 15, 0, 39},
    {0x10u, 15, 0, 40},
    {0x1fu, 15, 1, 8},
    {0x1eu, 15, 1, 9},
    {0x1du, 15, 1, 10},
    {0x1cu, 15, 1, 11},
    {0x1bu, 15, 1, 12},
    {0x1au, 15, 1, 13},
    {0x19u, 15, 1, 14},
    /* len 16 */
    {0x13u, 16, 1, 15},
    {0x12u, 16, 1, 16},
    {0x11u, 16, 1, 17},
    {0x10u, 16, 1, 18},
    {0x14u, 16, 6, 3},
    {0x1au, 16, 11, 2},
    {0x19u, 16, 12, 2},
    {0x18u, 16, 13, 2},
    {0x17u, 16, 14, 2},
    {0x16u, 16, 15, 2},
    {0x15u, 16, 16, 2},
    {0x1fu, 16, 27, 1},
    {0x1eu, 16, 28, 1},
    {0x1du, 16, 29, 1},
    {0x1cu, 16, 30, 1},
    {0x1bu, 16, 31, 1},
};

/* Table B.15, where it differs from B.14. */
static const struct iso_ac_code iso_b15_overrides[] = {
    {0x02u, 2, 0, 1},   {0x06u, 3, 0, 2},   {0x02u, 3, 1, 1},   {0x07u, 4, 0, 3},
    {0x1cu, 5, 0, 4},   {0x1du, 5, 0, 5},   {0x06u, 5, 1, 2},   {0x05u, 5, 2, 1},
    {0x05u, 6, 0, 6},   {0x04u, 6, 0, 7},   {0x06u, 6, 4, 1},   {0x7bu, 7, 0, 8},
    {0x7cu, 7, 0, 9},   {0x79u, 7, 1, 3},   {0x07u, 7, 2, 2},   {0x06u, 7, 6, 1},
    {0x04u, 7, 7, 1},   {0x05u, 7, 8, 1},   {0x78u, 7, 9, 1},   {0x7au, 7, 10, 1},
    {0x23u, 8, 0, 10},  {0x22u, 8, 0, 11},  {0xfau, 8, 0, 12},  {0xfbu, 8, 0, 13},
    {0xfeu, 8, 0, 14},  {0xffu, 8, 0, 15},  {0x27u, 8, 1, 4},   {0x20u, 8, 1, 5},
    {0xfcu, 8, 2, 3},   {0x26u, 8, 3, 2},   {0xfdu, 8, 4, 2},   {0x21u, 8, 11, 1},
    {0x25u, 8, 12, 1},  {0x24u, 8, 13, 1},  {0x04u, 9, 5, 2},   {0x05u, 9, 14, 1},
    {0x07u, 9, 15, 1},  {0x0cu, 10, 2, 4},  {0x0du, 10, 16, 1}, {0x11u, 13, 9, 2},
    {0x1fu, 12, 17, 1}, {0x1fu, 16, 27, 1},
};

static bool find_b15_override(uint8_t run, uint8_t level, struct iso_ac_code *out)
{
    size_t i;
    for (i = 0; i < sizeof(iso_b15_overrides) / sizeof(iso_b15_overrides[0]); ++i)
        if (iso_b15_overrides[i].run == run && iso_b15_overrides[i].level == level) {
            *out = iso_b15_overrides[i];
            return true;
        }
    return false;
}

static void push_signed_ac(struct msvdx_vlc_code *out, size_t *n, const struct iso_ac_code *c)
{
    uint8_t s;
    for (s = 0; s < 2u; ++s) {
        out[*n].bits = ((uint32_t)c->bits << 1) | s;
        out[*n].len = (uint8_t)(c->len + 1u);
        out[*n].symbol = mpeg2_ac_symbol(c->run, c->level, s);
        ++(*n);
    }
}

static size_t expand_mpeg2_ac(int mode, struct msvdx_vlc_code *out)
{
    /* mode 0: B.14 first (1s for r=0,l=1; no EOB); mode 1: B.14 next; mode 2: B.15 */
    size_t n = 0, i;
    for (i = 0; i < sizeof(iso_b14_ac) / sizeof(iso_b14_ac[0]); ++i) {
        struct iso_ac_code c = iso_b14_ac[i];
        if (mode == 0 && c.run == 0u && c.level == 1u) {
            c.bits = 0x01u;
            c.len = 1u;
        } else if (mode == 2) {
            (void)find_b15_override(c.run, c.level, &c);
        }
        push_signed_ac(out, &n, &c);
    }
    if (mode == 2) {
        out[n++] = (struct msvdx_vlc_code){0x06u, 4, 0x0feu}; /* B.15 EOB */
    } else if (mode == 1) {
        out[n++] = (struct msvdx_vlc_code){0x02u, 2, 0x0feu}; /* B.14 EOB */
    }
    out[n++] = (struct msvdx_vlc_code){0x01u, 6, 0x0ffu}; /* ESCAPE */
    return n;
}

bool msvdx_vlc_compile_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx,
                            const struct msvdx_vlc_code *codes, size_t count)
{
    return msvdx_vlc_compile_table(codes, count, out->ram, MSVDX_VLC_RAM_MAX_WORDS, used,
                                   &out->slots[slot_idx]);
}

static bool build_b1_b10_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx,
                              bool is_mbai)
{
    struct msvdx_vlc_code buf[34];
    size_t i, count = 33u;
    for (i = 0; i < 33u; ++i) {
        buf[i].bits = iso_b1_b10_codes[i].bits;
        buf[i].len = iso_b1_b10_codes[i].len;
        buf[i].symbol = is_mbai ? (uint16_t)((30u - (unsigned)i) & 0x3fu) : (uint16_t)(62u - i);
    }
    if (is_mbai)
        buf[count++] = (struct msvdx_vlc_code){0x08u, 11, 0x0e2u};
    return msvdx_vlc_compile_slot(out, used, slot_idx, buf, count);
}

bool msvdx_vlc_finish_set(struct msvdx_vlc_table_set *out, uint16_t used, uint8_t slots)
{
    out->word_count = used;
    out->slot_count = slots;
    return msvdx_vlc_pack_regs(out->slots, out->slot_count, &out->regs);
}

bool msvdx_vlc_build_mpeg2(struct msvdx_vlc_table_set *out)
{
    struct msvdx_vlc_code buf[240];
    uint16_t used = 0;
    size_t i;
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (!msvdx_vlc_compile_slot(out, &used, 0u, iso_b12_dc_luma, 12u) ||
        !msvdx_vlc_compile_slot(out, &used, 1u, iso_b13_dc_chroma, 12u))
        return false;
    for (i = 0; i < 3u; ++i)
        if (!msvdx_vlc_compile_slot(out, &used, (uint8_t)(2u + i), buf,
                                    expand_mpeg2_ac((int)i, buf)))
            return false;
    if (!build_b1_b10_slot(out, &used, 5u, true) || !build_b1_b10_slot(out, &used, 6u, false))
        return false;
    return msvdx_vlc_finish_set(out, used, 7u);
}

/* H.264 CAVLC codebooks (ITU-T H.264 Tables 9-5, 9-7, 9-8, 9-9a, 9-10). Slots:
 *   0..3  : coeff_token (nC in [0,2), [2,4), [4,8), [8,+inf)), sym=(TC<<2)|T1
 *   4, 5  : coeff_token chroma DC 2x2 (nC=-1) and 2x4 (nC=-2), sym=(TC<<2)|T1
 *   6..20 : total_zeros 4x4 (TotalCoeff=1..15)
 *   21..23: total_zeros chroma DC 2x2 (TotalCoeff=1..3)
 *   24..30: run_before (zerosLeft=1..6, >=7) */
struct h264_bl {
    uint16_t bits;
    uint8_t len;
};

/* Valid (TotalCoeff, TrailingOnes) order for Table 9-5:
 * (0,0), then for TC=1..max_tc: T1=0..min(3, TC). */
static const struct h264_bl itu_h264_t95_nc0[62] = {
    {1, 1},                                 /* TC=0 */
    {5, 6},   {1, 2},                       /* TC=1 */
    {7, 8},   {4, 6},   {1, 3},             /* TC=2 */
    {7, 9},   {6, 8},   {5, 7},   {3, 5},   /* TC=3 */
    {7, 10},  {6, 9},   {5, 8},   {3, 6},   /* TC=4 */
    {7, 11},  {6, 10},  {5, 9},   {4, 7},   /* TC=5 */
    {15, 13}, {6, 11},  {5, 10},  {4, 8},   /* TC=6 */
    {11, 13}, {14, 13}, {5, 11},  {4, 9},   /* TC=7 */
    {8, 13},  {10, 13}, {13, 13}, {4, 10},  /* TC=8 */
    {15, 14}, {14, 14}, {9, 13},  {4, 11},  /* TC=9 */
    {11, 14}, {10, 14}, {13, 14}, {12, 13}, /* TC=10 */
    {15, 15}, {14, 15}, {9, 14},  {12, 14}, /* TC=11 */
    {11, 15}, {10, 15}, {13, 15}, {8, 14},  /* TC=12 */
    {15, 16}, {1, 15},  {9, 15},  {12, 15}, /* TC=13 */
    {11, 16}, {14, 16}, {13, 16}, {8, 15},  /* TC=14 */
    {7, 16},  {10, 16}, {9, 16},  {12, 16}, /* TC=15 */
    {4, 16},  {6, 16},  {5, 16},  {8, 16},  /* TC=16 */
};

static const struct h264_bl itu_h264_t95_nc2[62] = {
    {3, 2},                                 /* TC=0 */
    {11, 6},  {2, 2},                       /* TC=1 */
    {7, 6},   {7, 5},   {3, 3},             /* TC=2 */
    {7, 7},   {10, 6},  {9, 6},   {5, 4},   /* TC=3 */
    {7, 8},   {6, 6},   {5, 6},   {4, 4},   /* TC=4 */
    {4, 8},   {6, 7},   {5, 7},   {6, 5},   /* TC=5 */
    {7, 9},   {6, 8},   {5, 8},   {8, 6},   /* TC=6 */
    {15, 11}, {6, 9},   {5, 9},   {4, 6},   /* TC=7 */
    {11, 11}, {14, 11}, {13, 11}, {4, 7},   /* TC=8 */
    {15, 12}, {10, 11}, {9, 11},  {4, 9},   /* TC=9 */
    {11, 12}, {14, 12}, {13, 12}, {12, 11}, /* TC=10 */
    {8, 12},  {10, 12}, {9, 12},  {8, 11},  /* TC=11 */
    {15, 13}, {14, 13}, {13, 13}, {12, 12}, /* TC=12 */
    {11, 13}, {10, 13}, {9, 13},  {12, 13}, /* TC=13 */
    {7, 13},  {11, 14}, {6, 13},  {8, 13},  /* TC=14 */
    {9, 14},  {8, 14},  {10, 14}, {1, 13},  /* TC=15 */
    {7, 14},  {6, 14},  {5, 14},  {4, 14},  /* TC=16 */
};

static const struct h264_bl itu_h264_t95_nc4[62] = {
    {15, 4},                                /* TC=0 */
    {15, 6},  {14, 4},                      /* TC=1 */
    {11, 6},  {15, 5},  {13, 4},            /* TC=2 */
    {8, 6},   {12, 5},  {14, 5},  {12, 4},  /* TC=3 */
    {15, 7},  {10, 5},  {11, 5},  {11, 4},  /* TC=4 */
    {11, 7},  {8, 5},   {9, 5},   {10, 4},  /* TC=5 */
    {9, 7},   {14, 6},  {13, 6},  {9, 4},   /* TC=6 */
    {8, 7},   {10, 6},  {9, 6},   {8, 4},   /* TC=7 */
    {15, 8},  {14, 7},  {13, 7},  {13, 5},  /* TC=8 */
    {11, 8},  {14, 8},  {10, 7},  {12, 6},  /* TC=9 */
    {15, 9},  {10, 8},  {13, 8},  {12, 7},  /* TC=10 */
    {11, 9},  {14, 9},  {9, 8},   {12, 8},  /* TC=11 */
    {8, 9},   {10, 9},  {13, 9},  {8, 8},   /* TC=12 */
    {13, 10}, {7, 9},   {9, 9},   {12, 9},  /* TC=13 */
    {9, 10},  {12, 10}, {11, 10}, {10, 10}, /* TC=14 */
    {5, 10},  {8, 10},  {7, 10},  {6, 10},  /* TC=15 */
    {1, 10},  {4, 10},  {3, 10},  {2, 10},  /* TC=16 */
};

static const struct h264_bl itu_h264_t95_dc2x2[14] = {
    {1, 2},                         /* TC=0 */
    {7, 6}, {1, 1},                 /* TC=1 */
    {4, 6}, {6, 6}, {1, 3},         /* TC=2 */
    {3, 6}, {3, 7}, {2, 7}, {5, 6}, /* TC=3 */
    {2, 6}, {3, 8}, {2, 8}, {0, 7}, /* TC=4 */
};

static const struct h264_bl itu_h264_t95_dc2x4[30] = {
    {1, 1},                             /* TC=0 */
    {15, 7}, {1, 2},                    /* TC=1 */
    {14, 7}, {13, 7}, {1, 3},           /* TC=2 */
    {7, 9},  {12, 7}, {11, 7}, {1, 5},  /* TC=3 */
    {6, 9},  {5, 9},  {10, 7}, {1, 6},  /* TC=4 */
    {7, 10}, {6, 10}, {4, 9},  {9, 7},  /* TC=5 */
    {7, 11}, {6, 11}, {5, 10}, {8, 7},  /* TC=6 */
    {7, 12}, {6, 12}, {5, 11}, {4, 10}, /* TC=7 */
    {7, 13}, {5, 12}, {4, 12}, {4, 11}, /* TC=8 */
};

/* ITU-T H.264 Tables 9-7 & 9-8: total_zeros for 4x4 blocks (TC=1..15,
 * lengths 16 down to 2 -> 135 entries packed sequentially). */
static const struct h264_bl itu_h264_tz4x4[135] = {
    /* TC=1 (16) */
    {1, 1},
    {3, 3},
    {2, 3},
    {3, 4},
    {2, 4},
    {3, 5},
    {2, 5},
    {3, 6},
    {2, 6},
    {3, 7},
    {2, 7},
    {3, 8},
    {2, 8},
    {3, 9},
    {2, 9},
    {1, 9},
    /* TC=2 (15) */
    {7, 3},
    {6, 3},
    {5, 3},
    {4, 3},
    {3, 3},
    {5, 4},
    {4, 4},
    {3, 4},
    {2, 4},
    {3, 5},
    {2, 5},
    {3, 6},
    {2, 6},
    {1, 6},
    {0, 6},
    /* TC=3 (14) */
    {5, 4},
    {7, 3},
    {6, 3},
    {5, 3},
    {4, 4},
    {3, 4},
    {4, 3},
    {3, 3},
    {2, 4},
    {3, 5},
    {2, 5},
    {1, 6},
    {1, 5},
    {0, 6},
    /* TC=4 (13) */
    {3, 5},
    {7, 3},
    {5, 4},
    {4, 4},
    {6, 3},
    {5, 3},
    {4, 3},
    {3, 4},
    {3, 3},
    {2, 4},
    {2, 5},
    {1, 5},
    {0, 5},
    /* TC=5 (12) */
    {5, 4},
    {4, 4},
    {3, 4},
    {7, 3},
    {6, 3},
    {5, 3},
    {4, 3},
    {3, 3},
    {2, 4},
    {1, 5},
    {1, 4},
    {0, 5},
    /* TC=6 (11) */
    {1, 6},
    {1, 5},
    {7, 3},
    {6, 3},
    {5, 3},
    {4, 3},
    {3, 3},
    {2, 3},
    {1, 4},
    {1, 3},
    {0, 6},
    /* TC=7 (10) */
    {1, 6},
    {1, 5},
    {5, 3},
    {4, 3},
    {3, 3},
    {3, 2},
    {2, 3},
    {1, 4},
    {1, 3},
    {0, 6},
    /* TC=8 (9) */
    {1, 6},
    {1, 4},
    {1, 5},
    {3, 3},
    {3, 2},
    {2, 2},
    {2, 3},
    {1, 3},
    {0, 6},
    /* TC=9 (8) */
    {1, 6},
    {0, 6},
    {1, 4},
    {3, 2},
    {2, 2},
    {1, 3},
    {1, 2},
    {1, 5},
    /* TC=10 (7) */
    {1, 5},
    {0, 5},
    {1, 3},
    {3, 2},
    {2, 2},
    {1, 2},
    {1, 4},
    /* TC=11 (6) */
    {0, 4},
    {1, 4},
    {1, 3},
    {2, 3},
    {1, 1},
    {3, 3},
    /* TC=12 (5) */
    {0, 4},
    {1, 4},
    {1, 2},
    {1, 1},
    {1, 3},
    /* TC=13 (4) */
    {0, 3},
    {1, 3},
    {1, 1},
    {1, 2},
    /* TC=14 (3) */
    {0, 2},
    {1, 2},
    {1, 1},
    /* TC=15 (2) */
    {0, 1},
    {1, 1},
};

/* ITU-T H.264 Table 9-9a: total_zeros Chroma DC 2x2 (TC=1..3 -> 4,3,2 entries). */
static const struct h264_bl itu_h264_tz_dc2x2[9] = {
    {1, 1}, {1, 2}, {1, 3}, {0, 3}, /* TC=1 */
    {1, 1}, {1, 2}, {0, 2},         /* TC=2 */
    {1, 1}, {0, 1},                 /* TC=3 */
};

/* ITU-T H.264 Table 9-10: run_before for zerosLeft=1..6 (2,3,4,5,6,7 entries). */
static const struct h264_bl itu_h264_run_before[27] = {
    {1, 1}, {0, 1},                                         /* zl=1 */
    {1, 1}, {1, 2}, {0, 2},                                 /* zl=2 */
    {3, 2}, {2, 2}, {1, 2}, {0, 2},                         /* zl=3 */
    {3, 2}, {2, 2}, {1, 2}, {1, 3}, {0, 3},                 /* zl=4 */
    {3, 2}, {2, 2}, {3, 3}, {2, 3}, {1, 3}, {0, 3},         /* zl=5 */
    {3, 2}, {0, 3}, {1, 3}, {3, 3}, {2, 3}, {5, 3}, {4, 3}, /* zl=6 */
};

static bool build_h264_t95_slot(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t slot_idx,
                                const struct h264_bl *tbl, uint8_t max_tc)
{
    struct msvdx_vlc_code buf[64];
    size_t n = 0;
    uint8_t tc, t1;
    buf[n++] = (struct msvdx_vlc_code){tbl[0].bits, tbl[0].len, 0u};
    for (tc = 1u; tc <= max_tc; ++tc) {
        uint8_t max_t1 = tc < 3u ? tc : 3u;
        for (t1 = 0u; t1 <= max_t1; ++t1) {
            uint16_t sym = (uint16_t)(((unsigned)tc << 2) | t1);
            buf[n] = (struct msvdx_vlc_code){tbl[n].bits, tbl[n].len, sym};
            ++n;
        }
    }
    return msvdx_vlc_compile_slot(out, used, slot_idx, buf, n);
}

static bool build_h264_seq_group(struct msvdx_vlc_table_set *out, uint16_t *used, uint8_t base_slot,
                                 uint8_t num_slots, int start_len, int len_step,
                                 const struct h264_bl *tbl)
{
    struct msvdx_vlc_code buf[16];
    uint8_t s;
    size_t off = 0, i;
    for (s = 0; s < num_slots; ++s) {
        size_t cnt = (size_t)(start_len + (int)s * len_step);
        for (i = 0; i < cnt; ++i)
            buf[i] = (struct msvdx_vlc_code){tbl[off + i].bits, tbl[off + i].len, (uint16_t)i};
        if (!msvdx_vlc_compile_slot(out, used, (uint8_t)(base_slot + s), buf, cnt))
            return false;
        off += cnt;
    }
    return true;
}

struct h264_t95_spec {
    uint8_t slot;
    uint8_t max_tc;
    const struct h264_bl *tbl;
};

static const struct h264_t95_spec h264_t95_specs[5] = {
    {0u, 16u, itu_h264_t95_nc0},  {1u, 16u, itu_h264_t95_nc2},  {2u, 16u, itu_h264_t95_nc4},
    {4u, 4u, itu_h264_t95_dc2x2}, {5u, 8u, itu_h264_t95_dc2x4},
};

bool msvdx_vlc_build_h264(struct msvdx_vlc_table_set *out)
{
    struct msvdx_vlc_code buf[64];
    uint16_t used = 0;
    size_t n = 0;
    uint8_t i, tc, t1;
    if (!out)
        return false;
    memset(out, 0, sizeof(*out));

    for (i = 0; i < 5u; ++i) {
        const struct h264_t95_spec *sp = &h264_t95_specs[i];
        if (sp->slot == 4u) {
            /* Slot 3: Table 9-5 fixed 6-bit coeff_token for nC >= 8. */
            buf[n++] = (struct msvdx_vlc_code){3u, 6, 0u};
            for (tc = 1u; tc <= 16u; ++tc) {
                uint8_t max_t1 = tc < 3u ? tc : 3u;
                for (t1 = 0u; t1 <= max_t1; ++t1)
                    buf[n++] = (struct msvdx_vlc_code){(((uint32_t)(tc - 1u) << 2) | t1), 6,
                                                       (uint16_t)(((unsigned)tc << 2) | t1)};
            }
            if (!msvdx_vlc_compile_slot(out, &used, 3u, buf, n))
                return false;
        }
        if (!build_h264_t95_slot(out, &used, sp->slot, sp->tbl, sp->max_tc))
            return false;
    }

    if (!build_h264_seq_group(out, &used, 6u, 15u, 16, -1, itu_h264_tz4x4) ||
        !build_h264_seq_group(out, &used, 21u, 3u, 4, -1, itu_h264_tz_dc2x2) ||
        !build_h264_seq_group(out, &used, 24u, 6u, 2, 1, itu_h264_run_before))
        return false;

    /* Slot 30: Table 9-10 run_before for zerosLeft >= 7 (0..6: 3-bit inverted, 7..14: unary). */
    for (i = 0; i < 7u; ++i)
        buf[i] = (struct msvdx_vlc_code){7u - i, 3, i};
    for (i = 7u; i <= 14u; ++i)
        buf[i] = (struct msvdx_vlc_code){1u, (uint8_t)(i - 3u), i};
    if (!msvdx_vlc_compile_slot(out, &used, 30u, buf, 15u))
        return false;

    return msvdx_vlc_finish_set(out, used, 31u);
}
