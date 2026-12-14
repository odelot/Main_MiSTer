// ra_chain.cpp — AddAddress pointer chains resolved by the FPGA (see ra_chain.h)

#include "ra_chain.h"
#include "achievements.h"
#include <string.h>
#include <stdlib.h>
#include <time.h>

#ifdef HAS_RCHEEVOS
#include "rc_client.h"
#include "rc_client_internal.h"
#include "rc_internal.h"
#endif

// ---------------------------------------------------------------------------
// Node table (wire format: ra_ram_mirror_psx.sv)
// ---------------------------------------------------------------------------
enum { CN_DEREF = 0, CN_MULT, CN_AND, CN_XOR, CN_ADD, CN_SUB, CN_SUBP };
#define CN_NO_PARENT 0xFFFF

typedef struct {
	uint32_t operand;
	uint16_t parent;     // CN_NO_PARENT = root
	uint8_t  op;
	uint8_t  width;      // DEREF bytes: 1, 2 or 4
	uint8_t  psize;      // parent edge transform code
	uint8_t  is_parent;  // some node reads this one
} chain_node_t;

static chain_node_t g_nodes[RA_CHAIN_MAX_NODES];
static uint32_t     g_node_count;
static uint32_t     g_deref_count;
static uint32_t     g_addr_limit;
static uint32_t     g_built_modified;
static uint32_t     g_table_id;        // published id (0 = none)
static uint32_t     g_next_table_id;
static int          g_mode = RA_CHAIN_ON;
static ra_chain_stats_t g_st;

// Per-node values of the current frame (ARM replay of the FPGA walk)
static uint32_t g_vals[RA_CHAIN_MAX_NODES];
// Results copied out of DDRAM
static uint64_t g_res[RA_CHAIN_MAX_NODES];

static inline uint32_t ch_xform(uint32_t v, uint8_t psize)
{
	switch (psize) {
	case 1: return v & 0xFF;
	case 2: return v & 0xFFFF;
	case 3: return v & 0xFFFFFF;
	case 4: return ((v & 0xFF) << 8) | ((v >> 8) & 0xFF);
	case 5: return ((v & 0xFF) << 16) | (v & 0xFF00) | ((v >> 16) & 0xFF);
	case 6: return __builtin_bswap32(v);
	default: return v;
	}
}

static inline uint32_t ch_alu(uint8_t op, uint32_t pt, uint32_t k)
{
	switch (op) {
	case CN_MULT: return pt * k;
	case CN_AND:  return pt & k;
	case CN_XOR:  return pt ^ k;
	case CN_SUB:  return pt - k;
	case CN_SUBP: return k - pt;
	default:      return pt + k;   // ADD, DEREF address
	}
}

// ---------------------------------------------------------------------------
// Per-frame byte table (addr -> byte), generation-tagged so a new frame
// starts empty without clearing the arrays.
// ---------------------------------------------------------------------------
#define CH_HASH_SIZE 16384   // >= 4x the 4096 bytes a full table can ship
static uint32_t g_h_addr[CH_HASH_SIZE];
static uint16_t g_h_gen [CH_HASH_SIZE];
static uint8_t  g_h_val [CH_HASH_SIZE];
static uint16_t g_gen = 1;
static int      g_frame_valid;      // current generation holds an accepted walk

static inline uint32_t ch_hash(uint32_t a)
{
	a *= 0x9E3779B1u;
	return a >> (32 - 14);
}

static void ch_new_generation(void)
{
	g_frame_valid = 0;
	if (++g_gen == 0) {
		memset(g_h_gen, 0, sizeof(g_h_gen));
		g_gen = 1;
	}
}

static void ch_insert(uint32_t a, uint8_t v)
{
	uint32_t i = ch_hash(a);
	for (uint32_t n = 0; n < CH_HASH_SIZE; n++, i = (i + 1) & (CH_HASH_SIZE - 1)) {
		if (g_h_gen[i] != g_gen) {
			g_h_gen[i] = g_gen;
			g_h_addr[i] = a;
			g_h_val[i] = v;
			return;
		}
		if (g_h_addr[i] == a) return;   // first read of the walk wins
	}
}

int ra_chain_lookup(uint32_t a, uint8_t *v)
{
	if (!g_frame_valid) return 0;
	uint32_t i = ch_hash(a);
	for (uint32_t n = 0; n < CH_HASH_SIZE; n++, i = (i + 1) & (CH_HASH_SIZE - 1)) {
		if (g_h_gen[i] != g_gen) return 0;
		if (g_h_addr[i] == a) {
			*v = g_h_val[i];
			return 1;
		}
	}
	return 0;
}

// ---------------------------------------------------------------------------
// FPGA capability
// ---------------------------------------------------------------------------
int ra_chain_supported(const void *map)
{
	if (!map) return 0;
	return ((const volatile uint8_t *)map)[0x17] >= 0x03;
}

uint32_t ra_chain_capacity(const void *map)
{
	if (!map) return 0;
	return *(const volatile uint16_t *)((const uint8_t *)map + 0x26);
}

void ra_chain_reset(void)
{
	g_node_count = 0;
	g_deref_count = 0;
	g_built_modified = 0;
	g_table_id = 0;
	memset(&g_st, 0, sizeof(g_st));
	ch_new_generation();
}

int  ra_chain_mode(void)          { return g_mode; }
void ra_chain_set_mode(int mode)  { g_mode = mode; }
const ra_chain_stats_t *ra_chain_stats(void) { return &g_st; }
uint32_t ra_chain_built_modified_count(void) { return g_built_modified; }

#ifdef HAS_RCHEEVOS
// ---------------------------------------------------------------------------
// Compiler: rcheevos memref graph -> node table
// ---------------------------------------------------------------------------
// The walker must compute exactly what rc_client_update_memref_values does:
//   INDIRECT_READ: peek(parent_operand + offset, shared size)
//   combine:       rc_typed_value_combine(parent_operand, const) as unsigned
// where parent_operand = rc_evaluate_operand(parent) of an ADDRESS operand:
// the parent memref's current value through rc_transform_memref_value(size).
// Anything else (delta/prior/BCD/invert parents, memref modifiers, DIV/MOD,
// floats, sub-byte edges) is refused and keeps using the realtime query.

enum { REF_REFUSE = 0, REF_NODE, REF_CONST };
enum { WHY_NONE = 0, WHY_DP, WHY_SIZE, WHY_MOD, WHY_OP, WHY_ORDER, WHY_CAP };

typedef struct { uint8_t kind; uint8_t why; uint32_t v; } ch_ref_t;

// open-addressing map: memref pointer -> result / modified-memref index
typedef struct { const void *key; ch_ref_t ref; uint32_t mm_idx; uint8_t has_ref; } ch_memo_t;
static ch_memo_t *g_memo;
static uint32_t   g_memo_size;

static ch_memo_t *memo_slot(const void *key)
{
	uintptr_t h = (uintptr_t)key;
	h ^= h >> 15; h *= 0x2C1B3C6Du; h ^= h >> 12;
	uint32_t i = (uint32_t)h & (g_memo_size - 1);
	for (;;) {
		if (!g_memo[i].key || g_memo[i].key == key) return &g_memo[i];
		i = (i + 1) & (g_memo_size - 1);
	}
}

static uint32_t g_max_nodes;

static int edge_code(uint8_t size)
{
	switch (size) {
	case RC_MEMSIZE_32_BITS:    return 0;
	case RC_MEMSIZE_8_BITS:     return 1;
	case RC_MEMSIZE_16_BITS:    return 2;
	case RC_MEMSIZE_24_BITS:    return 3;
	case RC_MEMSIZE_16_BITS_BE: return 4;
	case RC_MEMSIZE_24_BITS_BE: return 5;
	case RC_MEMSIZE_32_BITS_BE: return 6;
	default:                    return -1;
	}
}

static int read_width(uint8_t size)
{
	switch (size) {
	case RC_MEMSIZE_8_BITS:  return 1;
	case RC_MEMSIZE_16_BITS: return 2;
	case RC_MEMSIZE_32_BITS: return 4;
	default:                 return 0;   // non-shared sizes only appear with prior reads
	}
}

static ch_ref_t ref_refuse(uint8_t why) { ch_ref_t r = { REF_REFUSE, why, 0 }; return r; }
static ch_ref_t ref_const(uint32_t v)   { ch_ref_t r = { REF_CONST, WHY_NONE, v }; return r; }
static ch_ref_t ref_node(uint32_t n)    { ch_ref_t r = { REF_NODE, WHY_NONE, n }; return r; }

static ch_ref_t emit_node(uint32_t operand, uint16_t parent, uint8_t op, uint8_t width, uint8_t psize)
{
	if (g_node_count >= g_max_nodes) return ref_refuse(WHY_CAP);
	chain_node_t *n = &g_nodes[g_node_count];
	n->operand = operand;
	n->parent = parent;
	n->op = op;
	n->width = width;
	n->psize = psize;
	n->is_parent = 0;
	if (parent != CN_NO_PARENT) g_nodes[parent].is_parent = 1;
	if (op == CN_DEREF) g_deref_count++;
	return ref_node(g_node_count++);
}

static ch_ref_t emit_memref(const rc_memref_t *m, int depth);

// Value of a parent operand: a node (with its edge transform) or a constant.
static ch_ref_t emit_operand(const rc_operand_t *op, uint32_t child_mm_idx, uint8_t *psize_out, int depth)
{
	uint8_t access = op->type;
	*psize_out = 0;

	if (op->type == RC_OPERAND_CONST)
		return ref_const(op->value.num);              // no size transform for constants

	if (op->type == RC_OPERAND_RECALL) {
		if (!rc_operand_type_is_memref(op->memref_access_type)) {
			if (op->memref_access_type == RC_OPERAND_CONST) return ref_const(op->value.num);
			return ref_refuse(WHY_DP);
		}
		if (!op->value.memref) return ref_const(0);
		access = op->memref_access_type;
	}
	if (access != RC_OPERAND_ADDRESS) return ref_refuse(WHY_DP);

	int code = edge_code(op->size);
	if (code < 0) return ref_refuse(WHY_SIZE);

	const rc_memref_t *pm = op->value.memref;
	if (!pm) return ref_refuse(WHY_SIZE);
	if (pm->value.memref_type == RC_MEMREF_TYPE_MODIFIED_MEMREF) {
		// rcheevos updates modified memrefs in list order: a parent listed
		// after its child still holds the previous frame's value there.
		ch_memo_t *s = memo_slot(pm);
		if (!s->key || s->mm_idx >= child_mm_idx) return ref_refuse(WHY_ORDER);
	}

	ch_ref_t r = emit_memref(pm, depth + 1);
	if (r.kind == REF_CONST) return ref_const(ch_xform(r.v, (uint8_t)code));
	if (r.kind == REF_NODE && code > 3) return ref_refuse(WHY_SIZE);   // core masks LE edges only
	*psize_out = (uint8_t)code;
	return r;
}

static ch_ref_t emit_memref_uncached(const rc_memref_t *m, int depth)
{
	if (depth > 64) return ref_refuse(WHY_ORDER);

	if (m->value.memref_type != RC_MEMREF_TYPE_MODIFIED_MEMREF) {
		// plain memref: read at a fixed address
		if (m->value.type == RC_VALUE_TYPE_NONE) return ref_const(0);  // invalidated: never updated
		int w = read_width(m->value.size);
		if (!w) return ref_refuse(WHY_SIZE);
		return emit_node(m->address, CN_NO_PARENT, CN_DEREF, (uint8_t)w, 0);
	}

	const rc_modified_memref_t *mm = (const rc_modified_memref_t *)m;
	if (mm->memref.value.type != RC_VALUE_TYPE_UNSIGNED) return ref_refuse(WHY_OP);
	if (mm->modifier.type != RC_OPERAND_CONST) return ref_refuse(WHY_MOD);
	const uint32_t k = mm->modifier.value.num;

	uint8_t op;
	switch (mm->modifier_type) {
	case RC_OPERATOR_INDIRECT_READ:   op = CN_DEREF; break;
	case RC_OPERATOR_MULT:            op = CN_MULT; break;
	case RC_OPERATOR_AND:             op = CN_AND; break;
	case RC_OPERATOR_XOR:             op = CN_XOR; break;
	case RC_OPERATOR_ADD:
	case RC_OPERATOR_ADD_ACCUMULATOR: op = CN_ADD; break;
	case RC_OPERATOR_SUB:
	case RC_OPERATOR_SUB_ACCUMULATOR: op = CN_SUB; break;    // emitted as ADD of -k
	case RC_OPERATOR_SUB_PARENT:      op = CN_SUBP; break;   // emitted as XOR ~0, ADD k+1
	default:                          return ref_refuse(WHY_OP);
	}

	int w = 0;
	if (op == CN_DEREF) {
		w = read_width(mm->memref.value.size);
		if (!w) return ref_refuse(WHY_SIZE);
	}

	ch_memo_t *self = memo_slot(m);
	uint8_t psize;
	ch_ref_t p = emit_operand(&mm->parent, self->mm_idx, &psize, depth);
	if (p.kind == REF_REFUSE) return p;

	if (p.kind == REF_CONST) {
		uint32_t v = ch_alu(op, p.v, k);
		if (op != CN_DEREF) return ref_const(v);
		return emit_node(v, CN_NO_PARENT, CN_DEREF, (uint8_t)w, 0);   // fixed address
	}
	// The core ALU is DEREF/MULT/AND/XOR/ADD (it has to fit a full PSX
	// build): subtractions become additions in 32-bit wrap arithmetic.
	if (op == CN_SUB) return emit_node(0u - k, (uint16_t)p.v, CN_ADD, 0, psize);
	if (op == CN_SUBP) {
		// k - parent = ~parent + (k + 1)
		ch_ref_t x = emit_node(0xFFFFFFFFu, (uint16_t)p.v, CN_XOR, 0, psize);
		if (x.kind == REF_REFUSE) return x;
		return emit_node(k + 1, (uint16_t)x.v, CN_ADD, 0, 0);
	}
	return emit_node(k, (uint16_t)p.v, op, (uint8_t)w, psize);
}

static ch_ref_t emit_memref(const rc_memref_t *m, int depth)
{
	ch_memo_t *s = memo_slot(m);
	if (s->key && s->has_ref) return s->ref;
	ch_ref_t r = emit_memref_uncached(m, depth);
	s = memo_slot(m);
	if (!s->key) s->mm_idx = 0xFFFFFFFF;
	s->key = m;
	s->ref = r;
	s->has_ref = 1;
	return r;
}

uint32_t ra_chain_modified_count(void *client_ptr)
{
	rc_client_t *client = (rc_client_t *)client_ptr;
	if (!client || !client->game || !client->game->runtime.memrefs) return 0;
	uint32_t n = 0;
	for (const rc_modified_memref_list_t *l = &client->game->runtime.memrefs->modified_memrefs; l; l = l->next)
		n += l->count;
	return n;
}

int ra_chain_build(void *client_ptr, uint32_t max_nodes, uint32_t addr_limit)
{
	rc_client_t *client = (rc_client_t *)client_ptr;
	if (!client || !client->game || !client->game->runtime.memrefs) {
		ra_chain_reset();
		return 0;
	}
	return ra_chain_build_memrefs(client->game->runtime.memrefs, max_nodes, addr_limit);
}

int ra_chain_build_memrefs(const void *memrefs_ptr, uint32_t max_nodes, uint32_t addr_limit)
{
	const rc_memrefs_t *memrefs = (const rc_memrefs_t *)memrefs_ptr;
	ra_chain_reset();
	g_addr_limit = addr_limit;
	g_max_nodes = (max_nodes && max_nodes < RA_CHAIN_MAX_NODES) ? max_nodes : RA_CHAIN_MAX_NODES;
	if (!memrefs) return 0;

	uint32_t mm_total = 0;
	for (const rc_modified_memref_list_t *l = &memrefs->modified_memrefs; l; l = l->next)
		mm_total += l->count;
	g_built_modified = mm_total;
	g_st.modified = mm_total;
	if (!mm_total) return 0;

	// memo: every modified memref plus their plain roots
	g_memo_size = 1024;
	while (g_memo_size < mm_total * 4 + 1024) g_memo_size <<= 1;
	g_memo = (ch_memo_t *)calloc(g_memo_size, sizeof(ch_memo_t));
	if (!g_memo) return 0;

	uint32_t idx = 0;
	for (const rc_modified_memref_list_t *l = &memrefs->modified_memrefs; l; l = l->next)
		for (uint32_t i = 0; i < l->count; i++) {
			ch_memo_t *s = memo_slot(&l->items[i].memref);
			s->key = &l->items[i].memref;
			s->mm_idx = idx++;
		}

	for (const rc_modified_memref_list_t *l = &memrefs->modified_memrefs; l; l = l->next)
		for (uint32_t i = 0; i < l->count; i++) {
			const rc_modified_memref_t *mm = &l->items[i];
			if (mm->modifier_type != RC_OPERATOR_INDIRECT_READ) continue;
			g_st.indirect++;
			ch_ref_t r = emit_memref(&mm->memref, 0);
			if (r.kind != REF_REFUSE) { g_st.eligible++; continue; }
			switch (r.why) {
			case WHY_DP:    g_st.refused_dp++; break;
			case WHY_SIZE:  g_st.refused_size++; break;
			case WHY_MOD:   g_st.refused_mod++; break;
			case WHY_OP:    g_st.refused_op++; break;
			case WHY_ORDER: g_st.refused_order++; break;
			default:        g_st.refused_cap++; break;
			}
		}

	free(g_memo);
	g_memo = NULL;
	g_st.nodes = g_node_count;
	g_st.derefs = g_deref_count;

	ra_log_write("CHAIN: built mm=%u indirect=%u eligible=%u (%u%%) refused[dp=%u size=%u mod=%u op=%u order=%u cap=%u] nodes=%u/%u derefs=%u\n",
		g_st.modified, g_st.indirect, g_st.eligible,
		g_st.indirect ? (g_st.eligible * 100u / g_st.indirect) : 100u,
		g_st.refused_dp, g_st.refused_size, g_st.refused_mod, g_st.refused_op,
		g_st.refused_order, g_st.refused_cap, g_node_count, g_max_nodes, g_deref_count);
	return (int)g_node_count;
}
#else
uint32_t ra_chain_modified_count(void *) { return 0; }
int ra_chain_build(void *, uint32_t, uint32_t) { ra_chain_reset(); return 0; }
int ra_chain_build_memrefs(const void *, uint32_t, uint32_t) { ra_chain_reset(); return 0; }
#endif

// ---------------------------------------------------------------------------
// DDRAM publish
// ---------------------------------------------------------------------------
void ra_chain_disable(void *map)
{
	g_table_id = 0;
	ch_new_generation();
	if (!map) return;
	volatile uint32_t *hdr = (volatile uint32_t *)((uint8_t *)map + RA_CHAIN_HDR_OFFSET);
	hdr[0] = 0;
	hdr[1] = 0;
	__sync_synchronize();
}

void ra_chain_publish(void *map)
{
	if (!map) return;
	ra_chain_disable(map);
	if (!g_node_count) return;

	volatile uint64_t *nodes = (volatile uint64_t *)((uint8_t *)map + RA_CHAIN_NODE_OFFSET);
	for (uint32_t i = 0; i < g_node_count; i++) {
		const chain_node_t *n = &g_nodes[i];
		uint64_t wcode = (n->width == 4) ? 3 : (n->width == 2) ? 1 : 0;
		nodes[i] = (uint64_t)n->operand
		         | ((uint64_t)n->parent << 32)
		         | ((uint64_t)(n->op & 7) << 48)
		         | (wcode << 51)
		         | ((uint64_t)(n->psize & 7) << 56);
	}
	__sync_synchronize();

	// Fresh id per publish, never reused across games: the FPGA reloads its
	// BRAM copy only when the id changes.
	if (!g_next_table_id) g_next_table_id = ((uint32_t)time(NULL) << 8) | 1;
	if (++g_next_table_id == 0) g_next_table_id = 1;
	g_table_id = g_next_table_id;

	volatile uint32_t *hdr = (volatile uint32_t *)((uint8_t *)map + RA_CHAIN_HDR_OFFSET);
	hdr[1] = g_node_count;      // node_count(16) + 0(16)
	__sync_synchronize();
	hdr[0] = g_table_id;        // table_id last
	__sync_synchronize();
	ra_log_write("CHAIN: published table_id=0x%08X nodes=%u derefs=%u\n", g_table_id, g_node_count, g_deref_count);
}

// ---------------------------------------------------------------------------
// Per-frame ingest
// ---------------------------------------------------------------------------
int ra_chain_ingest(const void *map, uint32_t resp_frame,
                    int (*flat_lookup)(uint32_t addr, uint8_t *val))
{
	ch_new_generation();
	if (!map || !g_table_id || !g_deref_count || g_mode == RA_CHAIN_OFF) return 0;

	const uint8_t *base = (const uint8_t *)map;
	const volatile uint32_t *resp = (const volatile uint32_t *)(base + RA_CHAIN_RESP_OFFSET);
	const volatile uint32_t *stat = (const volatile uint32_t *)(base + RA_CHAIN_STAT_OFFSET);

	// seqlock: the core writes frame=0 before walking and the frame tag after
	uint32_t f1 = resp[0], id1 = resp[1];
	__sync_synchronize();
	if (f1 != resp_frame || id1 != g_table_id) { g_st.frames_missing++; return 0; }
	uint32_t s0 = stat[0];
	if ((s0 & 0xFFFF) != g_deref_count) { g_st.frames_bad++; return 0; }
	g_st.walk_cycles = stat[1] & 0xFFFFFF;
	memcpy(g_res, (const void *)(base + RA_CHAIN_RES_OFFSET), g_deref_count * sizeof(uint64_t));
	__sync_synchronize();
	if (resp[0] != f1 || resp[1] != id1) { g_st.frames_missing++; return 0; }

	// Replay the walk on the shipped values: every DEREF address the core
	// used must be the one this table yields. One mismatch rejects the frame.
	uint32_t k = 0;
	for (uint32_t i = 0; i < g_node_count; i++) {
		const chain_node_t *n = &g_nodes[i];
		uint32_t pt = (n->parent == CN_NO_PARENT) ? 0 : ch_xform(g_vals[n->parent], n->psize);
		if (n->op == CN_DEREF) {
			uint32_t want = pt + n->operand;
			uint32_t addr = (uint32_t)(g_res[k] >> 32);   // {address, value}
			uint32_t val  = (uint32_t)g_res[k];
			k++;
			if (addr != want) {
				g_st.addr_mismatch++;
				g_st.frames_bad++;
				if (g_st.addr_mismatch <= 8)
					ra_log_write("CHAIN: addr mismatch node=%u op=%u got=0x%08X want=0x%08X (frame %u)\n",
						i, n->op, addr, want, resp_frame);
				return 0;
			}
			if (n->width < 4) val &= (1u << (n->width * 8)) - 1;
			g_vals[i] = val;
		} else {
			g_vals[i] = ch_alu(n->op, pt, n->operand);
		}
	}

	// Publish the bytes; cross-check pointer reads against the flat capture.
	k = 0;
	for (uint32_t i = 0; i < g_node_count; i++) {
		const chain_node_t *n = &g_nodes[i];
		if (n->op != CN_DEREF) continue;
		uint32_t addr = (uint32_t)(g_res[k++] >> 32);
		for (uint32_t b = 0; b < n->width; b++) {
			uint32_t a = addr + b;
			if (a < addr) break;                  // wrapped
			if (a >= g_addr_limit) continue;      // rc_client never reads it
			uint8_t v = (uint8_t)(g_vals[i] >> (8 * b));
			ch_insert(a, v);
			uint8_t fv;
			if (n->is_parent && flat_lookup && flat_lookup(a, &fv)) {
				if (fv == v) g_st.xchk_ok++;
				else g_st.xchk_bad++;
			}
		}
	}
	g_frame_valid = 1;
	g_st.frames_ok++;

	// Safety net: pointer bytes are read twice in the same capture (flat list
	// and walk, microseconds apart), so they only differ when the game writes
	// a pointer in between. A high mismatch rate means a read bug: stop
	// serving walk bytes and keep comparing.
	uint32_t xt = g_st.xchk_ok + g_st.xchk_bad;
	if (g_mode == RA_CHAIN_ON && xt >= 512 && g_st.xchk_bad * 20 > xt) {
		g_mode = RA_CHAIN_SHADOW;
		ra_log_write("CHAIN: pointer cross-check failing (%u/%u bytes differ) -- switching to shadow mode\n",
			g_st.xchk_bad, xt);
	}
	return 1;
}

void ra_chain_shadow_compare(uint32_t addr, uint8_t got)
{
	uint8_t v;
	if (!ra_chain_lookup(addr, &v)) return;
	if (v == got) { g_st.shadow_ok++; return; }
	g_st.shadow_bad++;
	if (g_st.shadow_bad <= 16)
		ra_log_write("CHAIN shadow: addr=0x%06X read=0x%02X walk=0x%02X\n", addr, got, v);
}
