// ra_chain.h — AddAddress pointer chains resolved by the FPGA in the capture
//
// At game load the ARM compiles every AddAddress (INDIRECT_READ) chain of the
// loaded set into a node table and publishes it in DDRAM. On each capture the
// core walks the table right after the flat values and ships one
// {address, value} word per memory read. The ARM checks every shipped address
// against its own walk of the same values, then serves those bytes to
// rcheevos keyed by address. A byte the walk did not produce simply misses
// and falls back to the realtime query, as before.
//
// Generic: any Selective Address core can implement the same table walk.
// Core ALU: DEREF/MULT/AND/XOR/ADD with little-endian edge masks (SUB is
// emitted as ADD of -k, k-parent as XOR ~0 + ADD k+1; big-endian edges stay
// on the realtime query).

#ifndef RA_CHAIN_H
#define RA_CHAIN_H

#include <stdint.h>

// DDRAM layout (byte offsets from the RA base), see ra_ram_mirror_psx.sv
#define RA_CHAIN_HDR_OFFSET   0x60000  // ARM -> FPGA: table_id(32) + node_count(16) + 0(16)
#define RA_CHAIN_NODE_OFFSET  0x60008  // ARM -> FPGA: one 64-bit word per node
#define RA_CHAIN_RESP_OFFSET  0x68000  // FPGA -> ARM: frame(32) + table_id(32)
#define RA_CHAIN_STAT_OFFSET  0x68008  // FPGA -> ARM: results(16) + capacity(16) + walk_cycles(24)
#define RA_CHAIN_RES_OFFSET   0x68010  // FPGA -> ARM: address in [63:32], value in [31:0], per DEREF node
#define RA_CHAIN_MAX_NODES    1024     // largest table any core accepts

// Modes (retroachievements.cfg: chain_prefetch)
#define RA_CHAIN_OFF     0
#define RA_CHAIN_SHADOW  1   // walk + verify + compare against normal reads, never served
#define RA_CHAIN_ON      2   // walked bytes are served to rcheevos

typedef struct {
	// census (last build)
	uint32_t modified;       // modified memrefs in the runtime
	uint32_t indirect;       // INDIRECT_READ modified memrefs (chain links)
	uint32_t eligible;       // ... compiled into the table
	uint32_t refused_dp;     // parent read with delta/prior/BCD/invert
	uint32_t refused_size;   // parent size or read size the walker lacks
	uint32_t refused_mod;    // modifier is not a constant
	uint32_t refused_op;     // DIV/MOD/float combine
	uint32_t refused_order;  // parent updated after the child in rcheevos
	uint32_t refused_cap;    // table full
	uint32_t nodes;
	uint32_t derefs;
	// runtime (cumulative since build; the handler logs deltas)
	uint32_t frames_ok;      // captures whose walk was accepted
	uint32_t frames_missing; // capture without a walk for it (not ready/torn)
	uint32_t frames_bad;     // walk rejected: address mismatch or wrong count
	uint32_t addr_mismatch;  // shipped addresses that differ from the ARM walk
	uint32_t xchk_ok;        // pointer bytes equal to the flat capture
	uint32_t xchk_bad;       // pointer bytes that differ (skew or bug)
	uint32_t hits;           // bytes served to rcheevos from the walk
	uint32_t shadow_ok;      // shadow: walk byte == byte rcheevos got
	uint32_t shadow_bad;
	uint32_t walk_cycles;    // last walk duration (FPGA clock cycles)
} ra_chain_stats_t;

// Returns 1 if the FPGA mirror (version byte at 0x17) walks chains.
int  ra_chain_supported(const void *map);
// FPGA node capacity (0 if not reported yet).
uint32_t ra_chain_capacity(const void *map);

void ra_chain_reset(void);
// Compile the chains of the loaded game. addr_limit = first address past the
// console's RA map. Returns the node count (0 = nothing to walk).
int  ra_chain_build(void *rc_client, uint32_t max_nodes, uint32_t addr_limit);
// Number of modified memrefs now in the runtime (rebuild when it changes).
// Same, from an rc_memrefs_t (rc_runtime_t.memrefs); used by host tests.
int  ra_chain_build_memrefs(const void *memrefs, uint32_t max_nodes, uint32_t addr_limit);
uint32_t ra_chain_modified_count(void *rc_client);
uint32_t ra_chain_built_modified_count(void);
// Write the table (nodes first, header last) under a fresh table_id.
void ra_chain_publish(void *map);
// Tell the FPGA there is no table.
void ra_chain_disable(void *map);

// Read and verify the walk of the capture tagged resp_frame. flat_lookup (may
// be NULL) returns 1 and the flat-capture byte for addresses the selective
// list also holds; it is used to cross-check the pointer bytes.
// Returns 1 if this frame's walk is now served by ra_chain_lookup.
int  ra_chain_ingest(const void *map, uint32_t resp_frame,
                     int (*flat_lookup)(uint32_t addr, uint8_t *val));
// Byte produced by the current frame's walk.
int  ra_chain_lookup(uint32_t addr, uint8_t *val);

int  ra_chain_mode(void);         // effective mode (may drop ON -> SHADOW)
void ra_chain_set_mode(int mode);
void ra_chain_shadow_compare(uint32_t addr, uint8_t got);
const ra_chain_stats_t *ra_chain_stats(void);

#endif
