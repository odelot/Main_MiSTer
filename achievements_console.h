#ifndef ACHIEVEMENTS_CONSOLE_H
#define ACHIEVEMENTS_CONSOLE_H

#include <stdint.h>
#include <time.h>

#ifdef HAS_RCHEEVOS
#include "rc_client.h"

// rc_client_do_frame for the CD cores (PSX, Saturn, MegaCD, PCE-CD, NeoGeo CD):
// times it and serves the core's CD requests between triggers when it runs
// long (retroachievements.cfg eval_yield_us; ra_eval_yield.cpp).
void ra_do_frame_yield(rc_client_t* client);
// Log "EVAL(<tag>)" with the window's do_frame time and yield stats, then clear.
void ra_eval_yield_log(const char* tag);
#endif

// Common console state structure for Selective Address consoles
typedef struct {
	int seladdr;              // 1 if FPGA has Selective Address protocol
	int collecting;           // 1 during address collection do_frame
	int cache_ready;          // 1 when FPGA response matches request
	int needs_recollect;      // 1 if re-collection needed (PSX/N64/NeoGeo)
	uint32_t last_resp_frame; // Last processed response frame
	uint32_t game_frames;     // Frames processed since cache active
	uint32_t poll_logged;     // Last game_frames milestone logged
	int resolve_pass;         // Current pointer-resolution pass number
	struct timespec cache_time; // Timestamp when cache became active
	struct timespec stall_time; // Timestamp when resp_frame last advanced
	uint32_t stall_frame;       // resp_frame value when stall tracking started
} console_state_t;

// Console-specific interface
typedef struct {
	// Initialize console-specific state (called once at startup)
	void (*init)(void);

	// Reset console state (called on load_game)
	void (*reset)(void);

	// Read memory for this console
	uint32_t (*read_memory)(void *map, uint32_t address, uint8_t *buffer, uint32_t num_bytes);

	// Poll achievements for this console (called every frame from achievements_poll).
	// Returns 1 if this console handled the frame (achievements_poll should return immediately).
	// Returns 0 to fall through to the default frame-tracking path (NES, SNES VBlank-gated).
	int (*poll)(void *map, void *client, int game_loaded);

	// Calculate ROM hash (returns 1 on success, 0 to use default MD5)
	int (*calculate_hash)(const char *rom_path, char *md5_hex_out);

	// Set hardcore mode bits (NULL = no FPGA mapping for this console)
	void (*set_hardcore)(int enabled);

	// Detect FPGA protocol type (called when DDRAM mirror first activates).
	// Returns 1 if FPGA is adapted for RA, 0 if not (login/load will be suppressed).
	int (*detect_protocol)(void *map);

	// Get console ID (RC_CONSOLE_*)
	int console_id;

	// Console name (matches user_io_get_core_name)
	const char *name;

	// 1 if this core has been updated with FPGA hardcore protection guardrails
	// (cheats blocked, restore-state blocked via status register in hardware).
	// Used as static guard before the dynamic FPGA capability-bit check.
	int hardcore_protected;

	// Push retroachievements.cfg feature toggles to hidden core status bits
	// (NULL = none). Called once per core load, after the config is parsed.
	// Must write every bit it owns (on and off) so a stale value restored
	// from the core's own config never survives.
	void (*apply_features)(void);
} console_handler_t;

// Console handlers (implemented in separate files)
extern const console_handler_t g_console_nes;
extern const console_handler_t g_console_fds;
extern const console_handler_t g_console_snes;
extern const console_handler_t g_console_genesis;
extern const console_handler_t g_console_psx;
extern const console_handler_t g_console_n64;
extern const console_handler_t g_console_gameboy;
extern const console_handler_t g_console_sms;
extern const console_handler_t g_console_neogeo;
extern const console_handler_t g_console_gba;
extern const console_handler_t g_console_megacd;
extern const console_handler_t g_console_atari2600;
extern const console_handler_t g_console_atari7800; // not in lookup table: switched by .a78 extension
extern const console_handler_t g_console_saturn;
extern const console_handler_t g_console_tgfx16;
extern const console_handler_t g_console_s32x;
extern const console_handler_t g_console_virtualboy;

// Get console handler by core name (returns NULL if not found)
const console_handler_t *get_console_handler_by_name(const char *core_name);

// Get console handler by ID (returns NULL if not found)
const console_handler_t *get_console_handler_by_id(int console_id);

// Initialize all console handlers (called once at startup)
void init_all_console_handlers(void);

// Shared SelAddr stall recovery check.
// Call from the else branch of 'if (resp_frame > state->last_resp_frame)'.
// Returns 1 if recovery was triggered (caller should reset cache_ready etc).
// Requires: achievements_stall_recovery_enabled() from achievements.h
int seladdr_check_stall_recovery(console_state_t *state, uint32_t resp_frame,
                                  const char *console_name);

// Shared SelAddr backward-frame resync.
// Call right after reading resp_frame, before comparing it to last_resp_frame.
// If the FPGA frame counter went backward (core was reset without the ARM
// being notified — e.g. savestate load, download reset, PAL/NTSC switch, or a
// stale post-reset response), resyncs last_resp_frame so tracking resumes on
// the next VBlank instead of stalling until the counter catches up.
// Returns 1 if a resync happened.
int seladdr_resync_if_backward(console_state_t *state, uint32_t resp_frame,
                                const char *console_name);

// Shared smart-cache frame gate. Call around rc_client_do_frame() in the
// smart-cache path (the legacy paths already gate on is_ready directly):
//   if (seladdr_frame_evaluable(map, "Genesis")) rc_client_do_frame(client);
// Returns 1 when the VALCACHE ordering is confirmed for the current list
// revision, 0 (rate-limited log) when this response raced a list publish and
// its values may mix two orderings.
int seladdr_frame_evaluable(void *map, const char *console_name);

// GBA: dump valcache when an achievement triggers (call from event handler)
void gba_dump_trigger(uint32_t ach_id);

// Print the rolling value-cache window captured by the Selective Address
// handlers (see trigger_dump). Call from the achievement-triggered and
// leaderboard-submitted events so a false trigger can be traced to the exact
// address and frame that moved. The window is printed again a few frames later,
// which is what tells a one-frame false read from a real change in RAM.
void seladdr_trigdump_report(uint32_t ach_id, const char *title);

#endif // ACHIEVEMENTS_CONSOLE_H
