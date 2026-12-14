// ra_eval_yield.cpp -- serve CD I/O while rcheevos evaluates a long frame
//
// rc_client_do_frame runs on the Main loop: while it evaluates, user_io_poll
// does not run, so the CD requests of the core wait. FF8 (3 sets, ~410
// triggers) costs ~5.5 ms per frame on the ARM, peaks 16 ms, and the PSX core
// pauses when a sector is late ("pause when CD slow"): 30 pauses in a scene,
// 0 with eval_skip=1, 1 with this yield (2026-12-13). The other CD cores
// (Saturn, MegaCD, PCE-CD, NeoGeo CD) get their sectors and CD status from
// the Main loop the same way, through their timer-paced *_poll.
//
// rcheevos reads every memref at the start of the frame and then evaluates
// without calling back, so the read_memory callback cannot be the yield
// point. The per-trigger call rc_client.c -> rc_evaluate_trigger (trigger.c)
// crosses object files, so the linker can redirect it here with
//   -Wl,--wrap=rc_evaluate_trigger -Wl,--wrap=rc_evaluate_lboard
// (see Makefile) without touching the library sources. Between two triggers
// rcheevos holds no state we touch: user_io_cd_service() only talks to the
// core over SPI and reads the disc image, and nothing in it calls rc_client.
//
// Armed only inside ra_do_frame_yield (the CD-core handlers); everywhere
// else the wrappers are a flag test. Below eval_yield_us of evaluation it
// never fires, so small sets run exactly as before.

#include <stdint.h>
#include <time.h>

#include "achievements.h"
#include "achievements_console.h"
#include "user_io.h"

#ifdef HAS_RCHEEVOS

#include "rc_runtime_types.h"

static int      g_armed;            // inside a hooked do_frame
static uint32_t g_interval_us;      // service at most this often (0 = off)
static uint32_t g_tick;             // evaluations since begin (clock read every 8th)
static uint64_t g_last_us;          // last service (or begin)
// window stats, cleared by achievements_eval_yield_stats / ra_eval_yield_log
static uint32_t g_services;
static uint32_t g_max_gap_us;       // longest stretch inside do_frame without service
static uint32_t g_max_svc_us;       // longest single service
static uint32_t g_frames;           // ra_do_frame_yield calls
static uint64_t g_frame_total_us;
static uint32_t g_frame_max_us;

static uint64_t now_us(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000ULL + (uint64_t)t.tv_nsec / 1000ULL;
}

static void note_gap(uint64_t now)
{
	uint64_t gap = now - g_last_us;
	if (gap > g_max_gap_us) g_max_gap_us = (uint32_t)gap;
}

static void tick(void)
{
	// a clock_gettime is a real syscall on the Cortex-A9 (no arch timer);
	// a trigger costs ~13 us on average, so every 8th keeps us well under 1 ms
	if (++g_tick & 7) return;
	uint64_t t0 = now_us();
	if (t0 - g_last_us < g_interval_us) return;
	note_gap(t0);
	g_armed = 0;                      // no re-entry from anything the service does
	user_io_cd_service();
	uint64_t t1 = now_us();
	g_armed = 1;
	g_services++;
	if (t1 - t0 > g_max_svc_us) g_max_svc_us = (uint32_t)(t1 - t0);
	g_last_us = t1;
}

void achievements_eval_yield_begin(uint32_t interval_us)
{
	g_interval_us = interval_us;
	if (!interval_us) return;
	g_tick = 0;
	g_last_us = now_us();
	g_armed = 1;
}

void achievements_eval_yield_end(void)
{
	if (!g_armed) return;
	g_armed = 0;
	note_gap(now_us());
}

void achievements_eval_yield_stats(uint32_t *services, uint32_t *max_gap_us, uint32_t *max_svc_us)
{
	*services = g_services;
	*max_gap_us = g_max_gap_us;
	*max_svc_us = g_max_svc_us;
	g_services = g_max_gap_us = g_max_svc_us = 0;
	g_frames = 0; g_frame_total_us = 0; g_frame_max_us = 0;
}

void ra_do_frame_yield(rc_client_t* client)
{
	uint64_t t0 = now_us();
	achievements_eval_yield_begin((uint32_t)achievements_eval_yield_us());
	rc_client_do_frame(client);
	achievements_eval_yield_end();
	uint64_t dt = now_us() - t0;
	g_frames++;
	g_frame_total_us += dt;
	if (dt > g_frame_max_us) g_frame_max_us = (uint32_t)dt;
}

void ra_eval_yield_log(const char* tag)
{
	uint32_t frames = g_frames, fmax = g_frame_max_us;
	uint64_t avg = frames ? g_frame_total_us / frames : 0;
	uint32_t s, gap, svc;
	achievements_eval_yield_stats(&s, &gap, &svc);
	ra_log_write("EVAL(%s): frames=%u dofrm_avg=%lluus max=%uus yld=%u gap=%uus svc=%uus\n",
		tag, frames, (unsigned long long)avg, fmax, s, gap, svc);
}

extern "C" {
int __real_rc_evaluate_trigger(rc_trigger_t* trigger, rc_peek_t peek, void* ud, void* unused_L);
int __real_rc_evaluate_lboard(rc_lboard_t* lboard, int32_t* value, rc_peek_t peek, void* peek_ud, void* unused_L);

int __wrap_rc_evaluate_trigger(rc_trigger_t* trigger, rc_peek_t peek, void* ud, void* unused_L)
{
	int r = __real_rc_evaluate_trigger(trigger, peek, ud, unused_L);
	if (g_armed) tick();
	return r;
}

int __wrap_rc_evaluate_lboard(rc_lboard_t* lboard, int32_t* value, rc_peek_t peek, void* peek_ud, void* unused_L)
{
	int r = __real_rc_evaluate_lboard(lboard, value, peek, peek_ud, unused_L);
	if (g_armed) tick();
	return r;
}
}

#else

void achievements_eval_yield_begin(uint32_t) {}
void achievements_eval_yield_end(void) {}
void achievements_eval_yield_stats(uint32_t *s, uint32_t *g, uint32_t *v) { *s = *g = *v = 0; }

#endif
