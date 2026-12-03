/* SPDX-License-Identifier: MIT AND PolyForm-Noncommercial-1.0.0 */
/* Diatom - a minimal libretro frontend.
 *
 * Standalone is the primary mode:  diatom --core X.so --rom game.nes
 * A host application driving a resident Diatom over a socket (ADR-0009) is an
 * additional mode, not the fundamental one. Designing for a program that stands
 * alone is a stricter test than designing for one embedder.
 *
 * The frame is copied inside the core's video callback and presented AFTER
 * retro_run returns - ADR-0007. Cores emit video and audio from inside
 * retro_run in an order that varies, so presenting from the callback means
 * committing to a frame before knowing how much audio it produced.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <math.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>   /* malloc_trim, run_session */
#include <sys/stat.h>
#endif

#include "cheevos.h"
#include "diatom.h"
#include "hotkeys.h"
#include "shot.h"
#include "stylus.h"
#include "rewind.h"

/* --- the frame the core last handed us ----------------------------------- */
static void       *g_frame;
static size_t      g_frame_cap;
static int         g_frame_w, g_frame_h;
static size_t      g_frame_pitch;
static bool        g_frame_fresh;

/* ADR-0020's state plane, defined below but reachable from the menu loop that
 * comes first. */
/* The session, up here because menu_pause reads its persistence paths. The
 * lifecycle comment lives with run_session_inner below, which is what actually
 * runs one. */
/* --save, and the dir the current RUN named in its place (RUN save=). */
static const char *g_save_default;
static char        g_run_save[1024];

typedef struct diatom_session {
	const char   *core, *rom, *shot, *state_load, *state_exit;
	const char   *preview;    /* BMP of the frame, written on pause and exit */
	const char   *exit_preview; /* state_exit's picture: a save hotkey writes it too (TortOS plorpos-rgds.43) */
	const char   *shots;      /* the screenshot hotkey's folder, plorpos-gkd.86.2 */
	const char   *firmware;   /* what the launcher says this content needs */
	const char   *cheevos;    /* an achievement set to watch, ADR-0026 */
	int           console;    /* which console's address space it is written against */
	int           disc;       /* image to start an .m3u on, -1 = the core's choice */
	long          limit;
	int           mode;
	diatom_filter filter;
	bool          list_only;
} diatom_session;

static bool state_plane_msg(const diatom_msg *m);
static void levels_forget(void);
static void apply_display(int mode, diatom_filter filter);
/* Which DS screen is the big one: the swap hotkey's (plorpos-3yv.47). */
/* Menu held 700 ms, seen by the main loop itself (plorpos-gl5.4). */
static bool g_menu_held_switcher;
/* SETHOTKEYS hold=off (TortOS plorpos-bn9.21): the launcher's Menu Hold is
 * off, so a hold pauses nothing - no PAUSED for the launcher to RESUME. */
static bool g_hold_off;

static diatom_core     *g_core;   /* resident, never unloaded - ADR-0006 */

/* Run one core frame without trusting the core with d8-d15. On 32-bit hard-float ARM
 * those are callee-saved and the pacing loop keeps frame_us/next_us in them across the
 * call; pcsx_rearmed on the Flip left them changed on some paths, the loop's clock went
 * NaN, never slept or resynced, and PlayStation ran at 85-115 fps (plorpos-f1p.35,
 * frame_us read -nan at exit). Saving and restoring costs a few ns a frame and covers
 * every core. Deliberately NOT declared as clobbered: the restore leaves the registers
 * as the compiler believes them. */
static inline void core_run(void)
{
#if defined(__arm__) && defined(__ARM_PCS_VFP)
	double vsave[8];
	__asm__ volatile("vstmia %0, {d8-d15}" : : "r"(vsave) : "memory");
	g_core->run();
	__asm__ volatile("vldmia %0, {d8-d15}" : : "r"(vsave) : "memory");
#else
	g_core->run();
#endif
}
static diatom_policy    g_policy;

/* An overlay image, from the launcher, to be composited over the game.
 *
 * Diatom has no font and is not getting one: drawing text means a face, a
 * layout, and opinions about wording, all of which belong to whoever is
 * saying something. So the launcher renders the line and this carries the
 * pixels. The port composites (diatom_port.h), for the reason the level bar
 * is drawn there too - the OSD is screen space, after scaling.
 *
 * The file is eight bytes of header and then BGRA rows:
 *
 *     "DTOV"  uint16 width LE  uint16 height LE  w*h*4 bytes
 *
 * Deliberately not BMP, which is the obvious choice and the wrong one here:
 * getting an alpha channel through BMP means BI_BITFIELDS, SDL will not write
 * it, and a notice with no alpha is a hard rectangle stamped over the game.
 * This is a private channel between two programs in one repository pair,
 * written and read within milliseconds, so it is worth being exactly what is
 * needed and saying so.
 *
 * The buffer is held HERE because the port borrows rather than copies - one
 * buffer instead of one per port. */
#define OVERLAY_MAX_W 1024
#define OVERLAY_MAX_H 256

static uint8_t *g_overlay;

static bool show_overlay(const char *path, unsigned ms)
{
	unsigned char hdr[8];
	FILE *f;
	size_t need;
	int w, h;

	if (!path || !*path || ms == 0) {
		diatom_port_overlay(NULL, 0, 0, 0);
		return true;
	}
	f = fopen(path, "rb");
	if (!f) return false;
	if (fread(hdr, 1, sizeof hdr, f) != sizeof hdr || memcmp(hdr, "DTOV", 4) != 0) {
		fclose(f);
		return false;
	}
	w = hdr[4] | (hdr[5] << 8);
	h = hdr[6] | (hdr[7] << 8);
	if (w <= 0 || h <= 0 || w > OVERLAY_MAX_W || h > OVERLAY_MAX_H) {
		fclose(f);
		return false;
	}
	need = (size_t)w * (size_t)h * 4;

	/* Replacing frees the previous one, so at most one is ever held. The port
	 * is cleared first: it is holding the pointer about to be freed. */
	diatom_port_overlay(NULL, 0, 0, 0);
	free(g_overlay);
	g_overlay = malloc(need);
	if (!g_overlay) { fclose(f); return false; }
	if (fread(g_overlay, 1, need, f) != need) {
		fclose(f);
		free(g_overlay);
		g_overlay = NULL;
		return false;
	}
	fclose(f);

	diatom_port_overlay(g_overlay, w, h, ms);
	return true;
}

/* The preview is the CORE'S frame, not the screen. Three reasons, none of
 * them taste: it is 8-30x smaller (a 256x224 frame against a 1024x768 panel),
 * it never contains the OSD bar or a menu, and it needs nothing from the port
 * - the host already holds the last frame for dupe handling. minarch's
 * previews are small for the same reason a launcher cares: it decodes one per
 * visible card, on a shelf of dozens. BMP because that is what TortOS already
 * reads, top-down rows because that is what BMP wants for a positive height...
 * negative height, rather - top-down needs biHeight < 0, and getting that
 * wrong renders every card upside down. */
static bool write_preview(const char *path)
{
	FILE *f;
	unsigned char hdr[54];
	int w = g_frame_w, h = g_frame_h, y, x;
	size_t row = (size_t)w * 3, pad = (4 - (row & 3)) & 3;
	unsigned int size = 54 + (unsigned int)((row + pad) * (size_t)h);

	if (!g_frame || w <= 0 || h <= 0) return false;
	f = fopen(path, "wb");
	if (!f) return false;

	memset(hdr, 0, sizeof hdr);
	hdr[0] = 'B'; hdr[1] = 'M';
	hdr[2]  = (unsigned char)size;       hdr[3]  = (unsigned char)(size >> 8);
	hdr[4]  = (unsigned char)(size >> 16); hdr[5] = (unsigned char)(size >> 24);
	hdr[10] = 54;
	hdr[14] = 40;
	hdr[18] = (unsigned char)w; hdr[19] = (unsigned char)(w >> 8);
	hdr[22] = (unsigned char)h; hdr[23] = (unsigned char)(h >> 8);
	hdr[26] = 1;                          /* planes */
	hdr[28] = 24;                         /* bpp */
	fwrite(hdr, 1, sizeof hdr, f);

	/* Bottom-up, as positive-height BMP requires. */
	for (y = h - 1; y >= 0; y--) {
		const unsigned char *src = (const unsigned char *)g_frame
		                         + (size_t)y * g_frame_pitch;
		unsigned char px[3] = { 0, 0, 0 };

		for (x = 0; x < w; x++) {
			if (g_policy.pixfmt == DIATOM_PIX_RGB565) {
				unsigned v = ((const unsigned short *)src)[x];
				px[2] = (unsigned char)(((v >> 11) & 0x1f) * 255 / 31);
				px[1] = (unsigned char)(((v >>  5) & 0x3f) * 255 / 63);
				px[0] = (unsigned char)(( v        & 0x1f) * 255 / 31);
			} else {   /* XRGB8888 */
				unsigned v = ((const unsigned *)src)[x];
				px[2] = (unsigned char)(v >> 16);
				px[1] = (unsigned char)(v >> 8);
				px[0] = (unsigned char)v;
			}
			fwrite(px, 1, 3, f);
		}
		if (pad) { unsigned char z[3] = {0,0,0}; fwrite(z, 1, pad, f); }
	}
	fclose(f);
	return true;
}

static diatom_port_caps g_caps;
static diatom_rect      g_dst;   /* locked at load - ADR-0011 */

/* Set from a signal handler and read by the frame loop. The handler does NO
 * file I/O: it flips this, the loop notices after retro_run returns and does
 * the flush itself. Measured on the Brick, SIGTERM arrives about 810 ms before
 * the process dies on power-off, and one frame of retro_run is ~10 ms of that
 * budget - a 1% price for not calling malloc or open from a handler. */
static volatile sig_atomic_t g_terminate;
/* The STOP that ended this game came from the in-game menu's Quit, which may
 * leave the exit state to a thread. Never set by power, sleep, a signal or any
 * other way out: those save in line, as before (plorpos-2wl.12). */
static bool g_stop_lazy;
static bool g_hk_quit;         /* the Save and Quit hotkey was pressed this frame */
static bool g_quit_requested;   /* launcher said QUIT */
/* --host-menu: something outside Diatom owns MENU (TortOS's PortMaster
 * RetroArch stand-in, plorpos-3yv.86.6, runs it one-shot under a launcher
 * that freezes the port and draws its own menu), so a tap is nothing here. */
static bool g_host_menu;

/* The pipe that lets a blocked poll notice the flag above. See
 * diatom_proto_wake_fd - the flag alone is not enough, because the signal may
 * be delivered to any of SDL's threads while the main one sits in poll(-1). */
static int g_wake_pipe[2] = { -1, -1 };

static void on_terminate(int sig)
{
	(void)sig;
	g_terminate = 1;
	/* write() is on the async-signal-safe list; one byte down a non-blocking
	 * pipe, and a full pipe means a wake is already pending, so the failure
	 * case is the case that needed nothing. The result is read to keep the
	 * compiler quiet about a return value there is genuinely nothing to do
	 * about. */
	if (g_wake_pipe[1] >= 0) {
		ssize_t rc = write(g_wake_pipe[1], "", 1);
		(void)rc;
	}
}

#if !defined(DIATOM_NO_PREMAP)
/* Socket mode's premap, on its own thread. A signal may land on this thread
 * too, which the wake pipe above already allows for. */
static void *premap_cores(void *dir)
{
	int n = diatom_core_premap(dir);

	fprintf(stderr, "diatom: premapped %d core(s) from %s\n", n, (const char *)dir);
	return NULL;
}
#endif

/* Called once, before anything can be signaled.
 *
 * The per-session sigaction further down is about saving a game's state on
 * power-off. This is about the process being able to exit at all, which an
 * idle one could not: that sigaction is the ONLY install there was, and it
 * runs as part of starting a game, so a Diatom that had not run one had no
 * handler of its own at all.
 *
 * Measured on the device 2026-08-30, on a Diatom sitting at the shelf:
 * SigCgt had SIGTERM but not SIGHUP, and this function installs all three -
 * so what was catching SIGTERM was SDL's own handler, which sets an SDL quit
 * flag that the idle loop below never looks at. SIGTERM was delivered,
 * caught, and swallowed; the main thread stayed in poll_schedule_timeout
 * through six seconds of waiting and every attempt after that. The pre-fix
 * binary reproduces it on a desktop, which is where the two halves of this -
 * an install that happens early enough, and a poll that can be woken - were
 * checked against each other. */
static void terminate_init(void)
{
	struct sigaction sa;

	if (pipe(g_wake_pipe) == 0) {
		fcntl(g_wake_pipe[0], F_SETFL, O_NONBLOCK);
		fcntl(g_wake_pipe[1], F_SETFL, O_NONBLOCK);
		fcntl(g_wake_pipe[0], F_SETFD, FD_CLOEXEC);
		fcntl(g_wake_pipe[1], F_SETFD, FD_CLOEXEC);
		diatom_proto_wake_fd(g_wake_pipe[0]);
	}

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_terminate;
	/* No SA_RESTART, deliberately: a poll that resumes where it left off is
	 * a poll that never returns to the loop that would read the flag. */
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT,  &sa, NULL);
	sigaction(SIGHUP,  &sa, NULL);
}

/* --- crash reporting - ADR-0009's `EXIT reason=crash` --------------------- */

/* A core is dlopen'd into this address space (ADR-0006), so a core that dies
 * kills Diatom. That rules out the trick on_terminate uses: there is no "after
 * retro_run returns" to defer the work to, because the process is going away
 * inside the handler.
 *
 * Which side of RUNNING the crash lands on decides the message, and that comes
 * straight from proto.c's rule rather than from taste. A core that dies while
 * loading means the game never started, so the launcher is still drawing and
 * must be told ERROR. A core that dies mid-game means it ran and stopped, so
 * the launcher is NOT drawing and must be told EXIT to take the display back.
 * Sending the wrong one leaves a handheld showing a dead frame.
 *
 * What this deliberately does not do is try to survive. Continuing after a
 * fault in a dlopen'd core - longjmp back to the protocol loop, accept the next
 * RUN - is tempting precisely because residency makes the process valuable, and
 * it is wrong: the address space is already suspect, the core's own state is
 * arbitrary, and the next game would inherit both. */
enum { PHASE_IDLE, PHASE_LOADING, PHASE_RUNNING };
static volatile sig_atomic_t g_phase;

/* Complete lines, one per signal per phase, because a handler cannot build a
 * string: snprintf is not async-signal-safe. Repetitive on purpose - the
 * alternative is assembling the line in pieces, and a torn write would put a
 * malformed message on the socket at the worst possible moment.
 *
 * `signal=` is an extra key, which ADR-0009 makes free: unknown keys are
 * ignored, so an older launcher sees a plain crash and a newer one can log
 * which signal it was. That name is the only trace that survives - the process
 * is about to die, and nothing else records it. */
static const struct {
	int         sig;
	const char *running;   /* crashed after RUNNING: it ran and stopped */
	const char *loading;   /* crashed before RUNNING: it never started */
} crash_lines[] = {
	{ SIGSEGV, "EXIT\treason=crash\tsignal=SIGSEGV\n", "ERROR\tcode=crash\tmsg=SIGSEGV\n" },
	{ SIGBUS,  "EXIT\treason=crash\tsignal=SIGBUS\n",  "ERROR\tcode=crash\tmsg=SIGBUS\n"  },
	{ SIGILL,  "EXIT\treason=crash\tsignal=SIGILL\n",  "ERROR\tcode=crash\tmsg=SIGILL\n"  },
	{ SIGFPE,  "EXIT\treason=crash\tsignal=SIGFPE\n",  "ERROR\tcode=crash\tmsg=SIGFPE\n"  },
	{ SIGABRT, "EXIT\treason=crash\tsignal=SIGABRT\n", "ERROR\tcode=crash\tmsg=SIGABRT\n" },
};

/* Deliberately no diatom_port_present_stop() below. It waits on a condition
 * variable, which is not async-signal-safe, and a crashed game that tears on
 * its way out is a far better outcome than one that deadlocks in a signal
 * handler with the display held. The tear is milliseconds; the deadlock would
 * be a power cycle. */
static void on_crash(int sig)
{
	size_t i;

	/* PHASE_IDLE says no game was in flight, so there is nothing to report
	 * about one. Diatom dying between sessions reaches the launcher as the
	 * socket closing, which ADR-0009 already relies on for liveness. */
	if (g_phase != PHASE_IDLE)
		for (i = 0; i < sizeof crash_lines / sizeof crash_lines[0]; i++)
			if (crash_lines[i].sig == sig) {
				diatom_proto_emit_fatal(g_phase == PHASE_RUNNING
				                        ? crash_lines[i].running
				                        : crash_lines[i].loading);
				break;
			}

	/* Then die of the original signal with its original disposition. Anything
	 * else lies about how the process ended: the wait status is how a
	 * supervisor tells a crash from a clean stop, and the core dump is how
	 * anyone finds out why. Returning instead would re-run the faulting
	 * instruction and loop here forever.
	 *
	 * signal() and raise() are both on the async-signal-safe list; sigaction()
	 * with a memset struct is not, which is why the older-looking call is the
	 * correct one here. */
	signal(sig, SIG_DFL);
	raise(sig);
}

/* A core that calls exit() on a fatal error - some do - raises no signal, so
 * the handler above never runs and the launcher would wait forever on a
 * process that has already gone. Not signal context, so the ordinary send is
 * fine here.
 *
 * Fires on every exit including the clean ones, which is what PHASE_IDLE is
 * for: after a normal EXIT there is nothing left to say. */
static void on_exit_hook(void)
{
	if (g_phase == PHASE_IDLE) return;
	if (g_phase == PHASE_RUNNING)
		diatom_proto_send("EXIT\treason=crash\tmsg=core called exit");
	else
		diatom_proto_send("ERROR\tcode=crash\tmsg=core called exit");
}

/* 64 KB, a fixed size rather than SIGSTKSZ: since glibc 2.34 that expands to a
 * sysconf() call, which cannot size an array at file scope, and the Brick
 * builds against a newer glibc than the desktop does. */
static char g_crash_stack[65536];

static void install_crash_handlers(void)
{
	static stack_t ss;
	struct sigaction sa;
	size_t i;

	/* A private stack, because the failure most likely to arrive here is a
	 * core recursing without bound, and a SIGSEGV raised by an exhausted stack
	 * cannot run a handler on that same stack.
	 *
	 * MEASURED on the Brick, 2026-08-25, A/B on one binary an hour apart -
	 * stubcore recursing until the 8 MB stack is gone:
	 *
	 *   SA_ONSTACK      EXIT reason=crash signal=SIGSEGV
	 *   without it      nothing; the launcher saw only the socket close
	 *
	 * So this is load-bearing rather than defensive. Both runs still died on
	 * signal 11 - what the flag buys is the report, not the death.
	 *
	 * Per-thread, so this covers the main thread only. The port's flip thread
	 * does not recurse; a fault there still reports, just not the overflow. */
	ss.ss_sp    = g_crash_stack;
	ss.ss_size  = sizeof g_crash_stack;
	ss.ss_flags = 0;
	sigaltstack(&ss, NULL);

	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_crash;
	sa.sa_flags   = SA_ONSTACK;
	/* Block everything for the duration: a second fault inside the handler
	 * then cannot re-enter it, and the kernel kills us outright instead. That
	 * is the right outcome - it is already the second failure. */
	sigfillset(&sa.sa_mask);
	for (i = 0; i < sizeof crash_lines / sizeof crash_lines[0]; i++)
		sigaction(crash_lines[i].sig, &sa, NULL);

	atexit(on_exit_hook);
}

/* How long a rect has to survive before it counts as the real mode. Herzog
 * Zwei, the slowest observed, corrects at frame 29; three seconds is two orders
 * of margin over that and still far short of anything a person would reach by
 * opening a menu. */
#define SETTLE_FRAMES 180

/* Display mode state. The BASE geometry is kept because that, not the current
 * geometry, is what a rect is ever computed from: ADR-0011's invariant is
 * "never recompute from a mid-run SET_GEOMETRY", which a deliberate user-driven
 * mode change does not violate as long as it recomputes from the base. */
static int           g_base_w, g_base_h;
static bool          g_geom_follow;   /* the core's SET_GEOMETRY always re-derives the rect (PokeDaisy) */
static double        g_base_aspect;
static int           g_mode;
static diatom_filter g_filter;

/* The shader chain as last applied, kept in the protocol's own words so
 * DISPLAY can say it back exactly. ADR-0041. */
static char g_shader[1024] = "none";
static char g_sfinal[16]   = "nearest";

/* Per-combination measurement, so a mode that looks best can be checked
 * against what it costs. Printed on every change and again at exit. */
#define SLOT(m, f) ((m) * 3 + (int)(f))
static struct {
	long     frames;
	uint64_t present_us;
	long     resyncs;
} g_stat[16 * 3];   /* 16 modes or fewer (13 today), three filters */

/* Called from inside retro_run. Copy and return; do not present here. */
void diatom_on_video(const void *data, unsigned w, unsigned h, size_t pitch)
{
	size_t need;

	if (!data) return;          /* dupe: keep the previous frame */
	need = pitch * h;
	if (need > g_frame_cap) {
		void *p = realloc(g_frame, need);
		if (!p) return;
		g_frame = p;
		g_frame_cap = need;
	}
#ifdef DIATOM_PORT_SOFTROTATE
	if (diatom_env_rotation() && (g_policy.pixfmt == DIATOM_PIX_RGB565 || g_policy.pixfmt == DIATOM_PIX_XRGB8888)) {
		/* Turn the frame as it is copied (plorpos-f1p.33): a vertical arcade game arrives as
		 * its landscape raster with SET_ROTATION asking the frontend for the turn. Quarter
		 * turns counter-clockwise: 1 = 90, 2 = 180, 3 = 270. Odd ones swap width and height,
		 * the shape the core announced. The copy walks the destination in order. */
		const unsigned rot = diatom_env_rotation();
		const size_t bpp = g_policy.pixfmt == DIATOM_PIX_RGB565 ? 2 : 4;
		const unsigned dw = (rot & 1) ? h : w, dh = (rot & 1) ? w : h;
		const size_t dpitch = (size_t)dw * bpp, dneed = dpitch * dh;
		unsigned x, y;

		if (dneed > g_frame_cap) {
			void *p = realloc(g_frame, dneed);
			if (!p) return;
			g_frame = p;
			g_frame_cap = dneed;
		}
		for (y = 0; y < dh; y++) {
			uint8_t *d = (uint8_t *)g_frame + (size_t)y * dpitch;
			for (x = 0; x < dw; x++, d += bpp) {
				unsigned sx, sy;
				if (rot == 1)      { sx = w - 1 - y; sy = x; }
				else if (rot == 2) { sx = w - 1 - x; sy = h - 1 - y; }
				else               { sx = y;         sy = h - 1 - x; }
				memcpy(d, (const uint8_t *)data + (size_t)sy * pitch + (size_t)sx * bpp, bpp);
			}
		}
		g_frame_w = (int)dw;
		g_frame_h = (int)dh;
		g_frame_pitch = dpitch;
		g_frame_fresh = true;
		return;
	}
#endif
	memcpy(g_frame, data, need);
	g_frame_w = (int)w;
	g_frame_h = (int)h;
	g_frame_pitch = pitch;
	g_frame_fresh = true;
}

/* Raised for the warmup frames only. Their audio is pre-roll for a game that
 * has not started, produced by three unpaced calls to retro_run, and queueing
 * it is what filled the buffer before the paced loop ever ran:
 *
 *   prime to half   2048
 *   warmup frame 1  3008
 *   warmup frame 2  3968
 *   warmup frame 3  4096, and 831 of 960 frames refused
 *
 * Measured on the Brick 2026-08-25 - 4120 frames dropped at every launch,
 * identical at 300, 600, 1200 and 2400 frames of run, because it is entirely a
 * startup transient. Dropping this audio deliberately is more honest than
 * queueing it and then having the port refuse it. */
static bool g_audio_warmup;

void diatom_on_audio_batch_store(const int16_t *data, size_t frames)
{
	diatom_audio_note_input(data, frames);
	if (g_audio_warmup) return;
	diatom_audio_push(data, frames);
}

static void usage(void)
{
	int i;
	fprintf(stderr,
		"usage: diatom --core <core.so> --rom <file> [--system <dir>] [--save <dir>]\n"
		"              [--display <mode>] [--filter nearest|sharp|linear]\n"
		"              [--shader <spec>]   as SETDISPLAY shader=, ADR-0041\n"
		"              [--load-state <file>] [--state-on-exit <file>]\n"
		"              [--firmware <name>]  required in --system, checked first\n"
		"              [--disc <n>]         multi-disc content: start on image n (0-based)\n"
		"              [--frames <n>] [--shot <file.bmp>] [--preview-on-exit <file.bmp>]\n"
		"              [--shots <dir>]     the screenshot hotkey's folder, made if missing\n"
		"              [--socket <path>]   launcher protocol, ADR-0009\n"
		"              [--cores <dir>]     map every core there before listening\n"
		"              [--core-option key=value] ...   repeatable\n"
		"              [--list-options]    what this core offers, then exit\n"
		"              [--host-menu]       standalone, MENU belongs to the host: a tap does nothing\n"
		"\n--firmware names a file the content needs, e.g. syscard3.pce for a PC\n"
		"Engine CD. Diatom does not know which content needs what and will not\n"
		"learn - it has no core list - so whoever launches it says (ADR-0017).\n"
		"\nSRAM is automatic: read at load, written when it changes, flushed on\n"
		"exit and on SIGTERM. Save states take paths, never slot numbers - slots\n"
		"belong to the launcher (ADR-0016).\n"
		"\non device: display mode and filter are hotkeys the launcher binds\n"
		"(SETHOTKEYS display/filter); standalone has none\n\n");
	for (i = 0; i < diatom_mode_count; i++)
		fprintf(stderr, "  %-10s %s\n",
		        diatom_modes[i].name, diatom_modes[i].note);
}

static const char *const FILTER_NAMES[] = { "nearest", "sharp", "linear" };   /* by diatom_filter */

static const char *filter_name(diatom_filter f) { return FILTER_NAMES[f]; }

static bool filter_parse(const char *name, diatom_filter *out)
{
	for (int i = 0; i < (int)(sizeof FILTER_NAMES / sizeof *FILTER_NAMES); i++)
		if (!strcmp(name, FILTER_NAMES[i])) { *out = (diatom_filter)i; return true; }
	return false;
}

static diatom_fill g_ds_fill;   /* defined with the DS layouts below */

/* What present samples with: the setting, except that an integer mode is
 * whole pixels whatever it says (ADR-9001). */
static diatom_filter present_filter(void)
{
	diatom_scale_mode m = diatom_modes[g_mode].mode;

	if (m == DIATOM_SCALE_INTEGER || m == DIATOM_SCALE_INTEGER_OVER) return DIATOM_FILTER_NEAREST;
	/* One DS screen at a whole multiple (fill=integer) is an integer mode too. */
	if ((m == DIATOM_SCALE_DS_TOP || m == DIATOM_SCALE_DS_BOTTOM) && g_ds_fill == DIATOM_FILL_INTEGER)
		return DIATOM_FILTER_NEAREST;
	return g_filter;
}

/* The DS's layouts in pairs, the top screen big then the bottom (TortOS plorpos-jcj): Screen Layout rounds the
 * pairs for this run - the launcher keeps the one chosen in its menu - and Swap Screens turns within one, which the
 * launcher keeps per game. A port that draws a split (GKD, Rotate): Overlay, Offset, Even Split (one screen pair, so
 * Swap Screens does nothing there), Single Screen; the Brick and H700: Overlay, Single Screen, Hybrid. Same order as
 * the launcher's DS_RING. */
static const char *const DS_PAIRS[][4][2] = {
	{ { "ds-topoverlay", "ds-bottomoverlay" }, { "ds-a", "ds-a-swap" }, { "ds-b", "ds-b" }, { "ds-top", "ds-bottom" } },
	{ { "ds-topoverlay", "ds-bottomoverlay" }, { "ds-top", "ds-bottom" }, { "ds-topfocus", "ds-bottomfocus" }, { NULL, NULL } },
	/* The Zero 40's 480x800 (TortOS plorpos-auv.4): Even Split first - with no split to draw, the DS frame whole,
	 * top screen over bottom, 480x720 - then the Brick's three. */
	{ { "ds-b", "ds-b" }, { "ds-topoverlay", "ds-bottomoverlay" }, { "ds-top", "ds-bottom" }, { "ds-topfocus", "ds-bottomfocus" } },
};
#ifdef DIATOM_PORT_ZERO40
#define DS_PAIRS_ROW (g_caps.split ? 0 : 2)
#else
#define DS_PAIRS_ROW (g_caps.split ? 0 : 1)
#endif
static bool g_ds_bottom_big;   /* the side a layout change keeps, across Even Split, which has none */

static int mode_index(const char *name)
{
	for (int m = 0; m < diatom_mode_count; m++)
		if (!strcmp(diatom_modes[m].name, name)) return m;
	return -1;
}

/* Where the current mode sits in this port's pairs: false when it is not a DS layout here. */
static bool ds_pair_of(int *pair, int *side, int *n)
{
	const char *const (*p)[2] = DS_PAIRS[DS_PAIRS_ROW];
	const char *cur = diatom_modes[g_mode].name;

	for (*n = 0; *n < 4 && p[*n][0]; (*n)++) ;
	for (int i = 0; i < *n; i++)
		for (int s = 0; s < 2; s++)
			if (!strcmp(cur, p[i][s])) { *pair = i; *side = s; return true; }
	return false;
}

static void layout_step(int dir)
{
	const char *const (*p)[2] = DS_PAIRS[DS_PAIRS_ROW];
	int pair, side, n, m;

	if (!ds_pair_of(&pair, &side, &n)) return;
	if (strcmp(p[pair][0], p[pair][1])) g_ds_bottom_big = side == 1;
	pair = (pair + dir + n) % n;
	if ((m = mode_index(p[pair][g_ds_bottom_big ? 1 : 0])) >= 0) apply_display(m, g_filter);
}

static void swap_screens(void)
{
	const char *const (*p)[2] = DS_PAIRS[DS_PAIRS_ROW];
	int pair, side, n, m;

	if (!ds_pair_of(&pair, &side, &n) || !strcmp(p[pair][0], p[pair][1])) return;
	g_ds_bottom_big = side == 0;
	if ((m = mode_index(p[pair][side ^ 1])) >= 0) apply_display(m, g_filter);
}

static bool is_overlay(diatom_scale_mode m)
{
	return m == DIATOM_SCALE_DS_TOP_OVERLAY || m == DIATOM_SCALE_DS_BOTTOM_OVERLAY;
}

static bool ds_stacked(void) { return g_base_h == g_base_w * 3 / 2; }

/* Nearest-neighbour copy of a whole 4:3 DS screen into r of the canvas. */
static void blit_screen(uint8_t *canvas, size_t cpitch, diatom_rect r,
                        const uint8_t *src, size_t spitch, int sw, int sh, int bpp)
{
	static int xmap[4096];
	int x, y;

	if (r.w <= 0 || r.h <= 0 || r.w > 4096) return;
	for (x = 0; x < r.w; x++) xmap[x] = (int)((long)x * sw / r.w);
	long last = -1;

	for (y = 0; y < r.h; y++) {
		long sy = (long)y * sh / r.h;
		const uint8_t *s = src + (size_t)sy * spitch;
		uint8_t *d = canvas + (size_t)(r.y + y) * cpitch + (size_t)r.x * bpp;

		/* A source row scaled once, then copied for as long as it lasts. */
		if (sy == last) {
			memcpy(d, d - cpitch, (size_t)r.w * bpp);
			continue;
		}
		last = sy;
		if (r.w == sw) { memcpy(d, s, (size_t)r.w * bpp); continue; }
		if (bpp == 4)
			for (x = 0; x < r.w; x++) ((uint32_t *)(void *)d)[x] = ((const uint32_t *)(const void *)s)[xmap[x]];
		else
			for (x = 0; x < r.w; x++) ((uint16_t *)(void *)d)[x] = ((const uint16_t *)(const void *)s)[xmap[x]];
	}
}

/* The Focus layouts: both screens scaled into a panel-sized frame, which the
 * port then draws as any other. */
static void *g_canvas;
static size_t g_canvas_cap;
static diatom_scale_mode g_canvas_mode;
/* The DS's one-screen and Overlay layouts: the big screen at 4:3, filling the
 * panel, or at a whole multiple (fill=, TortOS plorpos-6ei.12, .17). Kept
 * across games, as the mode. */
static diatom_fill g_ds_fill;

static void compose_focus(bool top_focus, int bpp)
{
	const int W = g_caps.surface_w, H = g_caps.surface_h, sh = g_frame_h / 2;
	const size_t pitch = (size_t)W * bpp;
	const uint8_t *top = g_frame, *bot = (const uint8_t *)g_frame + (size_t)sh * g_frame_pitch;
	diatom_rect big, small;

	if (pitch * H > g_canvas_cap) {
		void *p = realloc(g_canvas, pitch * H);
		if (!p) return;
		g_canvas = p;
		g_canvas_cap = pitch * H;
		g_canvas_mode = (diatom_scale_mode)-1;
	}
	if (g_canvas_mode != diatom_modes[g_mode].mode) {   /* the bars stay black */
		memset(g_canvas, 0, pitch * H);
		g_canvas_mode = diatom_modes[g_mode].mode;
	}
	diatom_ds_focus_rects(W, H, top_focus, &big, &small);
	blit_screen(g_canvas, pitch, big, top_focus ? top : bot, g_frame_pitch, g_frame_w, sh, bpp);
	blit_screen(g_canvas, pitch, small, top_focus ? bot : top, g_frame_pitch, g_frame_w, sh, bpp);
}

/* The Overlays' small screen where the port draws no split: blit_screen's
 * nearest copy, mixed 13/16 (~80%) over what is under it. */
static void blend_screen(uint8_t *canvas, size_t cpitch, diatom_rect r,
                         const uint8_t *src, size_t spitch, int sw, int sh, int bpp)
{
	static int xmap[4096];
	int x, y;

	if (r.w <= 0 || r.h <= 0 || r.w > 4096) return;
	for (x = 0; x < r.w; x++) xmap[x] = (int)((long)x * sw / r.w);
	for (y = 0; y < r.h; y++) {
		const uint8_t *s = src + (size_t)((long)y * sh / r.h) * spitch;
		uint8_t *d = canvas + (size_t)(r.y + y) * cpitch + (size_t)r.x * bpp;

		if (bpp == 4)
			for (x = 0; x < r.w; x++) {
				uint32_t a = ((const uint32_t *)(const void *)s)[xmap[x]];
				uint32_t *p = (uint32_t *)(void *)d + x, b = *p;
				*p = ((((a & 0xff00ff) * 13 + (b & 0xff00ff) * 3) >> 4) & 0xff00ff)
				   | ((((a & 0x00ff00) * 13 + (b & 0x00ff00) * 3) >> 4) & 0x00ff00);
			}
		else                                /* 565 spread to 0x07e0f81f */
			for (x = 0; x < r.w; x++) {
				uint32_t a = ((const uint16_t *)(const void *)s)[xmap[x]];
				uint16_t *p = (uint16_t *)(void *)d + x;
				uint32_t b = *p;

				a = (a | a << 16) & 0x07e0f81f;
				b = (b | b << 16) & 0x07e0f81f;
				b = ((a * 26 + b * 6) >> 5) & 0x07e0f81f;
				*p = (uint16_t)(b | b >> 16);
			}
	}
}

/* The Overlays, composed: the big screen with black bars, the small one
 * blended over the corner - all of it every frame, so no bars to keep. */
static void compose_overlay(bool top_big, int bpp)
{
	const int W = g_caps.surface_w, H = g_caps.surface_h, sh = g_frame_h / 2;
	const size_t pitch = (size_t)W * bpp;
	const uint8_t *top = g_frame, *bot = (const uint8_t *)g_frame + (size_t)sh * g_frame_pitch;
	diatom_rect big, small;

	if (pitch * H > g_canvas_cap) {
		void *p = realloc(g_canvas, pitch * H);
		if (!p) return;
		g_canvas = p;
		g_canvas_cap = pitch * H;
		g_canvas_mode = (diatom_scale_mode)-1;
	}
	if (g_canvas_mode != diatom_modes[g_mode].mode) {
		memset(g_canvas, 0, pitch * H);
		g_canvas_mode = diatom_modes[g_mode].mode;
	}
	diatom_ds_overlay_rects(W, H, g_ds_fill, &big, &small);
	blit_screen(g_canvas, pitch, big, top_big ? top : bot, g_frame_pitch, g_frame_w, sh, bpp);
	blend_screen(g_canvas, pitch, small, top_big ? bot : top, g_frame_pitch, g_frame_w, sh, bpp);
}

/* Present the core's frame. A DS screen shown alone is the top or bottom half
 * of the stacked frame, cropped here so the port draws an ordinary frame; the
 * bottom one carries Stylus Mode's cursor. */
static void present_frame(bool fresh)
{
	const diatom_scale_mode m = diatom_modes[g_mode].mode;
	const int bpp = g_policy.pixfmt == DIATOM_PIX_RGB565 ? 2 : 4;
	uint8_t *src = fresh ? g_frame : NULL;
	int h = g_frame_h;

	if (g_frame_h == g_frame_w * 3 / 2
	    && (m == DIATOM_SCALE_DS_TOP_FOCUS || m == DIATOM_SCALE_DS_BOTTOM_FOCUS
	        || (is_overlay(m) && !g_caps.split))) {
		if (fresh) {
			sty_stamp((uint8_t *)g_frame + (size_t)(h / 2) * g_frame_pitch, g_frame_pitch, bpp);
			if (is_overlay(m)) compose_overlay(m == DIATOM_SCALE_DS_TOP_OVERLAY, bpp);
			else               compose_focus(m == DIATOM_SCALE_DS_TOP_FOCUS, bpp);
		}
		if (g_canvas && g_canvas_mode == m)
			diatom_port_present(fresh ? g_canvas : NULL, g_caps.surface_w, g_caps.surface_h,
			                    (size_t)g_caps.surface_w * bpp, g_policy.pixfmt, g_dst, present_filter());
		return;
	}
	if ((m == DIATOM_SCALE_DS_TOP || m == DIATOM_SCALE_DS_BOTTOM)
	    && g_frame_h == g_frame_w * 3 / 2) {
		h /= 2;
		if (m == DIATOM_SCALE_DS_BOTTOM) {
			if (fresh) {
				src += (size_t)h * g_frame_pitch;
				sty_stamp(src, g_frame_pitch, bpp);
			}
		}
	}
	diatom_port_present(src, g_frame_w, h, g_frame_pitch, g_policy.pixfmt, g_dst, present_filter());
}
static void apply_display(int mode, diatom_filter filter)
{
	diatom_rect top, bot;
	char screens[128] = "";

	g_mode   = mode;
	g_filter = filter;
	g_dst = diatom_scale_rect(diatom_modes[mode].mode, g_base_w, g_base_h,
	                          g_base_aspect, g_caps.surface_w, g_caps.surface_h);
	if (g_ds_fill != DIATOM_FILL_ASPECT && ds_stacked()
	    && (diatom_modes[mode].mode == DIATOM_SCALE_DS_TOP
	        || diatom_modes[mode].mode == DIATOM_SCALE_DS_BOTTOM))
		g_dst = diatom_ds_big_rect(g_caps.surface_w, g_caps.surface_h, g_ds_fill);
	/* Stylus Mode follows the bottom screen being the one shown alone. */
	sty_screen((diatom_modes[mode].mode == DIATOM_SCALE_DS_BOTTOM
	            || diatom_modes[mode].mode == DIATOM_SCALE_DS_TOP_FOCUS
	            || diatom_modes[mode].mode == DIATOM_SCALE_DS_BOTTOM_FOCUS
	            || is_overlay(diatom_modes[mode].mode)) && ds_stacked(),
	           g_base_w, g_base_h / 2);
	/* A DS layout: two rects for the two screens, the port draws both. */
	if ((g_caps.split || !is_overlay(diatom_modes[mode].mode))
	    && diatom_ds_rects(diatom_modes[mode].mode, g_base_w, g_base_h,
	                       g_caps.surface_w, g_caps.surface_h, g_ds_fill, &top, &bot)) {
		diatom_port_split(true, top, bot);
		/* The preview is the raw stacked core frame. Its consumer needs
		 * both actual destinations, not the single-frame fallback rect. */
		snprintf(screens, sizeof screens, "\ttop=%dx%d+%d+%d\tbottom=%dx%d+%d+%d",
		         top.w, top.h, top.x, top.y, bot.w, bot.h, bot.x, bot.y);
		printf("diatom: ds screens top %dx%d+%d+%d bottom %dx%d+%d+%d\n",
		       top.w, top.h, top.x, top.y, bot.w, bot.h, bot.x, bot.y);
	} else {
		diatom_rect z = { 0, 0, 0, 0 };
		diatom_port_split(false, z, z);
	}
	printf("diatom: display %-10s %-7s %4dx%-4d at %4d,%-4d  %s%s\n",
	       diatom_modes[mode].name, filter_name(filter),
	       g_dst.w, g_dst.h, g_dst.x, g_dst.y, diatom_modes[mode].note,
	       g_ds_fill == DIATOM_FILL_STRETCH ? " (fill stretch)"
	       : g_ds_fill == DIATOM_FILL_INTEGER ? " (fill integer)" : "");
	fflush(stdout);

	/* Reported from the ONE place the mode ever changes, so a launcher hears
	 * about it whether it asked, the user cycled it with a hotkey, or the rect
	 * settled underneath it (ADR-0021). `rect=` is free here and is what a
	 * launcher would otherwise have to recompute from geometry it does not
	 * have. ADR-0022. */
	if (diatom_proto_connected())
		diatom_proto_send("DISPLAY\tmode=%s\tfilter=%s\trect=%dx%d+%d+%d"
		                  "\tshader=%s\tfinal=%s%s",
		                  diatom_modes[mode].name, filter_name(filter),
		                  g_dst.w, g_dst.h, g_dst.x, g_dst.y, g_shader, g_sfinal, screens);
}

/* The log is a file on the SD card (the launcher's, inherited), and a core
 * that prints every frame writes it as fast as it can - 16 GB in eight
 * minutes from a melonDS DS stuck in a warning loop (plorpos-3yv.81). The
 * core log cap in env.c covers what comes through libretro; this covers what
 * does not (a core's own printf, anything else): past LOG_GAME_BYTES in one
 * game, stdout and stderr go to /dev/null until the game ends, said once
 * each way. Checked every 64 frames, an fstat. */
#define LOG_GAME_BYTES (16L << 20)
static off_t g_log_at_start = -1;
static int   g_log_saved[2] = { -1, -1 };

static off_t log_size(void)
{
	struct stat st;

	return fstat(1, &st) == 0 && S_ISREG(st.st_mode) ? st.st_size : -1;
}

static void log_guard_begin(void)
{
	fflush(stdout);
	g_log_at_start = log_size();
}

static void log_guard_check(void)
{
	off_t now;
	int null;

	if (g_log_at_start < 0 || g_log_saved[0] >= 0) return;
	fflush(stdout); fflush(stderr);
	now = log_size();
	if (now < 0 || now - g_log_at_start <= LOG_GAME_BYTES) return;
	if ((null = open("/dev/null", O_WRONLY | O_CLOEXEC)) < 0) return;
	printf("diatom: log: %ld MB this game, the rest of it goes nowhere\n",
	       (long)((now - g_log_at_start) >> 20));
	fflush(stdout);
	g_log_saved[0] = dup(1);
	g_log_saved[1] = dup(2);
	dup2(null, 1);
	dup2(null, 2);
	close(null);
}

static void log_guard_end(void)
{
	if (g_log_saved[0] < 0) return;
	fflush(stdout); fflush(stderr);
	dup2(g_log_saved[0], 1);
	dup2(g_log_saved[1], 2);
	close(g_log_saved[0]);
	close(g_log_saved[1]);
	g_log_saved[0] = g_log_saved[1] = -1;
	printf("diatom: log: back after a game that wrote too much\n");
}

/* Report what a combination cost, so the look and the price are read together.
 * A mode that is prettier and misses frames is a trade, not a win. */
static void report_slot(int mode, diatom_filter filter)
{
	int  s = SLOT(mode, filter);
	long f = g_stat[s].frames;

	if (f <= 0) return;
	printf("diatom:   %-10s %-7s %5ld frames, present avg %5.2f ms, %ld resync(s)\n",
	       diatom_modes[mode].name, filter_name(filter), f,
	       (double)g_stat[s].present_us / (double)f / 1000.0,
	       g_stat[s].resyncs);
	fflush(stdout);
}

/* The in-game menu handover - ADR-0016.
 *
 * MENU pauses the game and gives the display to the launcher, which draws its
 * own menu and answers. Diatom draws nothing: it has no UI, and the handoff
 * spike proved an fbdev presenter and an EGL launcher can alternate safely so
 * long as only one presents at a time.
 *
 * Blocks until the launcher answers, because a paused game is paused - running
 * the core would advance a world the player cannot see.
 *
 * Returns false if the session should end. */
/* The launcher asking for the menu. Exists for one case that has no other
 * answer: coming back after a shutdown, where the game has to be loaded and
 * the menu has to be up, and nobody pressed anything. Edge-consumed, so a
 * launcher that sends it twice gets one menu. */
static bool g_pause_requested;

/* BEGIN PolyForm-Noncommercial-1.0.0 - NextUI-derived: fast-forward and rewind state, NextUI's setFastForward/limitFF. See NOTICE. */
/* Fast-forward and rewind - ported from NextUI's frontend-side approach
 * (ma_runframe.c setFastForward/limitFF, ma_rewind.c), not libretro's
 * fast-forward-ratio API. See src/rewind.c and THIRD-PARTY.md.
 *
 * g_ff_speed is a divisor on the per-frame sleep target, same shape as
 * NextUI's ff_frame_time = 1e6/(fps*(max_ff_speed+1)) - it runs the loop
 * faster, it does not ask the core for more frames per retro_run call. */
#define DIATOM_MAX_FF_SPEED 8
/* Optional port hook: true when this port's present will wait for the panel this frame (so the loop needs no clock of
 * its own). A port without one never waits. */
__attribute__((weak)) bool diatom_port_vsync_lock(bool want) { (void)want; return false; }
/* Optional port hook: whether this core runs locked unless the player opts out (set per session, before the loop). */
__attribute__((weak)) void diatom_port_vsync_default(bool on) { (void)on; }
/* Optional port hook: the core's library_name, once per session as it loads (the Flip locks by core). */
__attribute__((weak)) void diatom_port_core_name(const char *name) { (void)name; }
/* Optional port hook: the core's reported fps once per game as it starts, and 0 as it ends (the Flip retimes its panel
 * to it, TortOS plorpos-f1p.68). */
__attribute__((weak)) void diatom_port_content_fps(double fps) { (void)fps; }
/* The core reads a touch panel's finger over its whole picture (PokeDaisy's companion, HUD and quick menu: a port with a
 * panel passes it as the libretro pointer, TortOS plorpos-oe0.41). */
__attribute__((weak)) void diatom_port_touch_core(bool on) { (void)on; }
/* Optional port hook: the panel's measured refresh in Hz, 0 when unknown. */
__attribute__((weak)) double diatom_port_panel_hz(void) { return 0.0; }
/* Optional port hook: block until the frame just presented has latched at a vsync (only after a lock said yes). */
__attribute__((weak)) void diatom_port_vsync_wait(void) {}
static int  g_ff_speed = 1;      /* 1 = normal; SETSPEED clamps to [1, MAX] */
/* Fast Forward (Toggle)'s state (TortOS plorpos-73b): on from one press to the next. Kept through the pause menu and a
 * state save; off at every RUN and on any state load (owner). */
static bool g_ff_toggled;
static bool g_rewind_active;     /* SETREWIND on=1: step the ring backward */
/* END PolyForm-Noncommercial-1.0.0 */
#ifdef DIATOM_PORT_FF_SKIP
/* Fast-forward on a port whose panel shows far fewer frames than FF makes (the Brick): a frame is shown only this long
 * after the last shown one finished presenting. The others are neither drawn by the core (GET_AUDIO_VIDEO_ENABLE without
 * video: armGBA's Fast-Forward Skip) nor presented. Decided before the core runs, so both sides agree on which frames
 * are seen. Three quarters of the panel's ~16.7 ms: the Mali swap waits for the next vsync whatever the swap interval,
 * so swapping every frame capped FF at the panel's rate (plorpos-reo.13), and on the fb path the blit of a frame the
 * flip thread replaces unseen, with the core's drawing, kept armGBA at 3x of a 4x FF (TortOS plorpos-881.3). */
#define DIATOM_FF_SHOW_US 12500
static uint64_t g_ff_shown_us;   /* when the last shown fast-forward frame finished presenting */
#endif
/* A core still emits one frame's worth of audio per retro_run() call while
 * fast-forwarding - nothing skips samples, only the sleep between frames
 * shrinks - so unthrottled output would play sped-up and garbled. Quieted
 * for the duration through the SAME switch SETQUIET already uses (ADR-0032),
 * restored on the way out ONLY if fast-forward is what quieted it - a
 * launcher that quieted the game itself for an unrelated reason keeps that
 * choice across a speed change. */
static bool g_ff_quieted_us;

/* Idleness, for the launcher's auto-off.
 *
 * Reported rather than acted on: Diatom does not decide that a device should
 * turn itself off, and does not know whether it is on a charger or what the
 * player set. It knows one thing the launcher cannot see - whether anybody is
 * pressing anything - because it owns the pad while a game runs and the
 * launcher is blocked on a socket. ADR-0009: the launcher drives.
 *
 * A held button counts. Reading a map with a direction pressed is somebody
 * being there.
 *
 * IDLE and nothing else. There is no ACTIVE, because nothing would consume
 * one: the launcher acts on IDLE at once rather than warning first, since
 * powering off costs about two seconds and lands the player back in the same
 * game with the menu up. A window to cancel is only worth having when the
 * thing being canceled is expensive. */
static unsigned g_idle_after_ms;      /* 0: not asked for */
static uint64_t g_idle_since_us;
static bool     g_idle_said;

/* Start the count again from now.
 *
 * For the stretches when this loop is not running and somebody is plainly
 * there anyway - the in-game menu, where the player is operating the
 * LAUNCHER's pad and nothing here polls it. The clock is a timestamp, so it
 * goes on advancing through a pause it is not being read across, and the
 * first read after the menu closes would see the whole menu as idle time and
 * power the device off in the frame after RESUME.
 *
 * Safe when nobody asked for idle reporting: idle_note_input returns before
 * it looks at any of this. */
static void idle_restart(void)
{
	g_idle_since_us = diatom_port_now_us();
	g_idle_said = false;
}

static void idle_note_input(bool any)
{
	if (!g_idle_after_ms) return;

	if (any) {
		g_idle_since_us = diatom_port_now_us();
		g_idle_said = false;
		return;
	}
	if (!g_idle_said && g_idle_since_us &&
	    diatom_port_now_us() - g_idle_since_us >
	        (uint64_t)g_idle_after_ms * 1000ull) {
		g_idle_said = true;
		diatom_proto_send("IDLE");
	}
}

static bool take_pause_request(void)
{
	bool v = g_pause_requested;
	g_pause_requested = false;
	return v;
}

static bool menu_pause(const diatom_session *sn, bool switcher)
{
	/* The pause preview goes out BEFORE PAUSED, so by the time the launcher
	 * hears it owns the display, the frame it will dim and draw its menu over
	 * is already on disk. The order is the contract. ADR-0024. */
	if (sn->preview && write_preview(sn->preview))
		diatom_proto_send("PREVIEW\tpath=%s", sn->preview);

	/* The same handover as EXIT, and the same requirement: nothing in flight
	 * before the launcher starts drawing. This was a 20ms sleep, which is a
	 * guess at how long a pan takes rather than a wait for one - right often
	 * enough to look correct and wrong whenever the panel or the load
	 * disagreed.
	 *
	 * KEEP, because the launcher is about to draw its menu over the frame the
	 * player stopped on. Parking the same picture that is already showing is
	 * invisible, which is why this handover never flashed. */
	diatom_port_present_stop(DIATOM_PARK_KEEP);

	/* A menu or a sleep is where a player stops, and a sleeping device may
	 * never wake. The SRAM write starts here, but the pause does not wait for
	 * it: a synced write was 0.4-2.1 s on the RG35XX H's card, with the menu
	 * (or the screen, going to sleep) held up for all of it. What sleep needs
	 * is durability BEFORE it suspends, and the launcher asks for exactly that
	 * with FLUSH once the screen is dark; an exit flushes in shutdown. So the
	 * 60 s autosave interval still never decides what a sleep or an exit loses
	 * (plorpos-gkd.88, ADR-0016; plorpos-2wl.12). */
	diatom_save_kick();

	/* Symmetrical with RUNNING: the launcher may draw from here. A Menu
	 * hold says so, and the launcher opens its game switcher instead of
	 * the menu (TortOS plorpos-gl5.3). */
	diatom_proto_send(switcher ? "PAUSED\tfor=switcher" : "PAUSED");

	/* NOT for(;;). A paused Diatom blocks here on a socket with no timeout,
	 * and this loop used to ignore g_terminate entirely - so SIGTERM set the
	 * flag and nothing read it, and the process could not be signaled out of
	 * an open menu at all. Seen on the device 2026-08-29: the launcher was
	 * asked to quit, left its menu loop without sending RESUME, and went back
	 * to waiting on a game that would never report anything, while this sat
	 * waiting for a message that would never come. Each on the other.
	 *
	 * Ending the pause is enough. The caller stops the game, which is what a
	 * termination means anyway. */
	while (!g_terminate) {
		diatom_msg m;

		switch (diatom_proto_poll(&m, -1, false)) {
		case DIATOM_MSG_RESUME:
			/* The launcher had the display and therefore owned the levels;
			 * it may have moved either while its menu was up. Re-read rather
			 * than step from a cached value nobody is at. ADR-0020. */
			diatom_port_level_invalidate();
			levels_forget();
			/* The menu was time somebody spent pressing buttons, on a pad
			 * this loop could not see. Counting it as idle is the opposite of
			 * what happened. */
			idle_restart();
			diatom_proto_send("RUNNING");
			return true;
		case DIATOM_MSG_FLUSH:
			diatom_save_now();
			diatom_proto_send("FLUSHED");
			break;
		case DIATOM_MSG_STOP:
			g_stop_lazy = m.lazy;
			return false;
		case DIATOM_MSG_QUIT:
			g_quit_requested = true;
			return false;
		case DIATOM_MSG_SAVE:
			diatom_proto_send(diatom_state_save(g_core, m.path)
			                  ? "SAVED\tpath=%s" : "ERROR\tcode=save_failed\tmsg=%s",
			                  m.path);
			break;
		case DIATOM_MSG_LOAD:
			g_ff_toggled = false;   /* off on a load (plorpos-73b) */
			diatom_proto_send(diatom_state_load(g_core, m.path)
			                  ? "LOADED\tpath=%s" : "ERROR\tcode=state_rejected\tmsg=%s",
			                  m.path);
			break;
		case DIATOM_MSG_RESET:
			/* The menu's Reset row. The game stays paused - the launcher
			 * still owns the display and sends RESUME when it is done.
			 * A disc picked just before boots with its lid shut, not into
			 * the BIOS shell (plorpos-gkd.47.1). */
			diatom_disk_close(g_core);
			diatom_disk_settle(g_core);
			g_core->reset();
			/* Same reason as a state load, one step further: the game is
			 * back at the title screen and nothing in progress survived. */
			diatom_cheevos_runtime_reset();
			diatom_proto_send("RESETDONE");
			break;
		case DIATOM_MSG_OPTIONS:
			diatom_options_emit();
			break;
		case DIATOM_MSG_SETOPT:
			diatom_proto_send(diatom_options_set(m.key, m.value)
			                  ? "OPTSET\tkey=%s" : "ERROR\tcode=bad_option\tmsg=%s",
			                  m.key);
			break;
		case DIATOM_MSG_HANGUP:
			/* The launcher died while holding the menu open. Resuming is the
			 * kinder failure: the alternative strands the player in a paused
			 * game with nothing left to talk to. */
			diatom_port_log(DIATOM_LOG_WARN,
			                "launcher vanished during menu; resuming the game");
			return true;
		/* The whole state plane, by falling through rather than by a list.
		 * This enumerated five of the seven, so DISPLAY and SETDISPLAY sent
		 * from an open menu parsed correctly, reached here, and were dropped
		 * with no reply and no log line - silence indistinguishable from the
		 * launcher never having sent them. Display mode was then the one
		 * state-plane setting unreachable at the one moment a launcher has a
		 * menu open to reach it from, which is what ADR-0020 and ADR-0022 say
		 * it must not be.
		 *
		 * The running loop always dispatched this way and so could not go
		 * stale; a hand-kept list here would go stale again the next time
		 * something joins the plane. state_plane_msg returns false for
		 * anything it does not own, so this discards exactly what the old
		 * default discarded. */
		default:
			state_plane_msg(&m);
			break;
		}
	}

	/* Terminated while paused. False means "do not resume", and the caller's
	 * loop then ends the session the same way STOP does - which is the right
	 * reading of a termination arriving with the menu open. */
	return false;
}

/* BEGIN PolyForm-Noncommercial-1.0.0 - NextUI-derived: the hotkey chords, NextUI's OptionShortcuts_* (hotkey_chord). See NOTICE. */
/* ---- hotkeys: sibling TortOS feature, ported from NextUI's OptionShortcuts_*
 * (ma_frontend_opts.c) alongside the fast-forward/rewind port above - see
 * THIRD-PARTY.md. One key, chosen by the player and MENU by default
 * (hotkeys_modifier, ADR-0038), is the frontend modifier; a binding fires with
 * it held, or - a direct binding (ADR-0039) - on its own button alone
 * (plorpos-gkd.22 retired the fixed SELECT+L1/R1/A display chord into the
 * display/filter actions). The modifier layer wins while the modifier is held.
 * The very first frame of a modifier chord still reaches the core, which reads
 * input inside retro_run before this runs - harmless, not worth a pre-run
 * poll. A direct binding's button is hidden on every frame instead, so it
 * never leaks.
 *
 * Display and filter are edge-triggered like save/load: display steps to
 * the next mode and wraps, filter flips sharp/nearest.
 * (ADR-0037's Home is one of the choices on the GKD, as "home".)
 *
 * FF and rewind are level-triggered - the bound button's own hold state
 * drives g_ff_speed/g_rewind_active for as long as it is held, mirroring
 * NextUI's HOLD_FF/HOLD_REWIND rather than the TOGGLE_* variants, which
 * would need persistent on/off state this does not track. Save/load state
 * are edge-triggered, firing once per press against sn->state_exit - the
 * same Auto-slot path the launcher already hands over at RUN, autosaves to,
 * and the pause menu's own Save/Load-to-Auto row already targets.
 *
 * g_hotkey_ff_active/g_hotkey_rewind_active track whether THIS mechanism is
 * what currently has g_ff_speed/g_rewind_active raised, so releasing a
 * hotkey only ever undoes what a hotkey itself set - never a value some
 * other caller (the launcher-driven SETSPEED/SETREWIND above) raised for
 * an unrelated reason. Nothing in this fork drives both at once today, but
 * cheap to keep separate rather than to assume that stays true. */
#define DIATOM_HOTKEY_FF_SPEED 4   /* within DIATOM_MAX_FF_SPEED; see rewind.c */
/* The player's choice of it (plorpos-pyz.5): SETFFSPEED, reset at every RUN
 * and re-sent by the launcher after it, as SETREWINDSPEED is. */
static int g_hotkey_ff_speed = DIATOM_HOTKEY_FF_SPEED;

/* Whether THIS mechanism is what currently has g_ff_speed/g_rewind_active
 * raised, so releasing a hotkey only ever undoes what a hotkey itself set -
 * never a value some other caller (the launcher-driven SETSPEED/SETREWIND
 * above) raised for an unrelated reason. Nothing in this fork drives both
 * at once today, but cheap to keep separate rather than to assume that
 * stays true. */
static bool g_hotkey_ff_active, g_hotkey_rewind_active;


/* Checked every frame. Returns what the core must not see: every direct-bound
 * button, always - that system's game has given it up - and, while a
 * modifier is held, it plus every input bound under it. Whether or
 * not any of them changed anything this frame, because a bound button must
 * disappear from the core for as long as it is held, not only on the frame
 * this function acted on it. The binding table itself (parsing, validation,
 * storage) is hotkeys.c/.h - SDL-free and tested there; this is the part
 * that touches g_ff_speed/g_rewind_active/g_core and so stays
 * here, next to them. */
/* The modifiers held this frame: the global one (MENU unless set) and every
 * key a binding names as its own (TortOS plorpos-6ei.6). */
static uint32_t hotkey_mods_held(uint32_t buttons)
{
	uint32_t mods = DIATOM_BIT(hotkeys_modifier());
	int i, n = hotkeys_count();

	for (i = 0; i < n; i++) {
		int btn, mod;
		hk_action action;

		hotkeys_at(i, &btn, &action, &mod);
		if (mod >= 0) mods |= DIATOM_BIT(mod);
	}
	return buttons & mods;
}

/* Whether binding i's layer is the active one: its modifier held, or for a
 * direct one no modifier held at all. */
static bool hotkey_layer(int mod, uint32_t buttons, uint32_t held_mods)
{
	return mod < 0 ? !held_mods : (buttons & DIATOM_BIT(mod)) != 0;
}

static uint32_t hotkey_chord(uint32_t buttons, uint32_t prev, const diatom_session *sn)
{
	const uint32_t held_mods = hotkey_mods_held(buttons);
	uint32_t pressed = buttons & ~prev;
	uint32_t mask = held_mods;
	int i, n = hotkeys_count();
	bool ff_held = false, rewind_held = false, stylus_held = false, blow_held = false;

	for (i = 0; i < n; i++) {
		int btn, mod;
		hk_action action;
		uint32_t bit;

		hotkeys_at(i, &btn, &action, &mod);
		bit = DIATOM_BIT(btn);
		if (mod < 0) mask |= bit;
		/* One layer at a time: a modifier's while it is held, the direct
		 * one otherwise. Switching layers mid-hold therefore lets go of an
		 * FF/rewind the other layer was holding - ff_held stays false and
		 * the release below runs - so neither is left stuck on with nothing
		 * held to notice it should stop. */
		if (!hotkey_layer(mod, buttons, held_mods)) continue;
		mask |= bit;
		switch (action) {
		case HK_FF:     if (buttons & bit) ff_held = true;     break;
		case HK_REWIND: if (buttons & bit) rewind_held = true; break;
		case HK_STYLUS: if (buttons & bit) stylus_held = true; break;
		case HK_BLOW:   if (buttons & bit) blow_held = true;   break;
		case HK_FFTOGGLE: if (pressed & bit) g_ff_toggled = !g_ff_toggled; break;
		case HK_SAVEQUIT: if (pressed & bit) g_hk_quit = true; break;
		case HK_STYLUSMODE: if (pressed & bit) sty_toggle(); break;
		case HK_SAVESTATE:
			/* The state's card gets its picture with it, so it shows what
			 * the save holds (TortOS plorpos-rgds.43). */
			if ((pressed & bit) && sn->state_exit &&
			    diatom_state_save(g_core, sn->state_exit) && sn->exit_preview)
				write_preview(sn->exit_preview);
			break;
		case HK_LOADSTATE:
			if ((pressed & bit) && sn->state_exit) {
				g_ff_toggled = false;   /* off on a load (plorpos-73b) */
				diatom_state_load(g_core, sn->state_exit);
			}
			break;
		case HK_SCREENSHOT:
			if (pressed & bit) shot_take(sn->shots, sn->rom);
			break;
		/* Display Mode (TortOS plorpos-3yv.62): Focus Top, Focus Bottom,
		 * Even Split, round again - a DS's layouts only, for this run;
		 * the launcher keeps the one chosen in its menu. */
		case HK_SWAP:
			if (pressed & bit) layout_step(1);
			break;
		case HK_SWAPSCREENS:
			if (pressed & bit) swap_screens();
			break;
		default: break;
		}
	}

	if (ff_held || g_ff_toggled)          { g_ff_speed = g_hotkey_ff_speed; g_hotkey_ff_active = true; }
	else if (g_hotkey_ff_active)          { g_ff_speed = 1; g_hotkey_ff_active = false; }
	if (rewind_held)                      { g_rewind_active = true;  g_hotkey_rewind_active = true; }
	else if (g_hotkey_rewind_active)      { g_rewind_active = false; g_hotkey_rewind_active = false; }
	diatom_port_stylus(stylus_held);
	diatom_env_mic_blow(blow_held);
	/* Stylus Mode (stylus.h): the d-pad is the cursor's, and the game does
	 * not see it. */
	{
		/* The d-pad, or one stick: the stick's four bits sit in the same
		 * order, so the same shift reads either. A stick that moves the
		 * cursor is hidden from the game; the d-pad then stays the game's. */
		const int src = sty_source();
		const int first = src == STY_SRC_LSTICK ? DIATOM_BTN_SUP
		                : src == STY_SRC_RSTICK ? DIATOM_BTN_RSUP : DIATOM_BTN_UP;
		const unsigned dirs = ((buttons >> first) & 1 ? STY_UP : 0)
		                    | ((buttons >> (first + 1)) & 1 ? STY_DOWN : 0)
		                    | ((buttons >> (first + 2)) & 1 ? STY_LEFT : 0)
		                    | ((buttons >> (first + 3)) & 1 ? STY_RIGHT : 0);

		sty_frame(dirs, stylus_held, diatom_port_now_us());
		if (sty_active())
			mask |= (0xFu << first);
	}

	return mask;
}
/* END PolyForm-Noncommercial-1.0.0 */

/* One game, start to finish. Extracted so the protocol loop (ADR-0009) can run
 * it repeatedly in a process that never exits - which is what makes a warm
 * launch ~35 ms instead of ~700 ms, measured. Standalone mode calls it once.
 *
 * Returns 0 on a clean run, or a non-zero code that main turns into an exit
 * status or an ERROR message depending on how Diatom was started. */

/* ---- ADR-0020's state plane ------------------------------------------- */

static const char *const level_kind_name[DIATOM_LEVEL_COUNT] = {
	"volume", "brightness", "brightness2"
};
static int g_last_index[DIATOM_LEVEL_COUNT];
static int g_last_count[DIATOM_LEVEL_COUNT];

static void levels_forget(void)
{
	int k;
	for (k = 0; k < DIATOM_LEVEL_COUNT; k++) g_last_index[k] = g_last_count[k] = -1;
}

static void level_emit(int k, int idx, int cnt)
{
	g_last_index[k] = idx;
	g_last_count[k] = cnt;
	diatom_proto_send("LEVEL\tkind=%s\tindex=%d\tcount=%d",
	                  level_kind_name[k], idx, cnt);
}

/* Polled with the input bitfield and emitted on change. The port cannot send
 * anything itself - it must not know the protocol exists (ADR-0007) - so this
 * is the whole path by which a volume press during a game reaches a launcher
 * that is not drawing and cannot see it. */
static void levels_tick(void)
{
	int k, idx, cnt;

	if (!diatom_proto_connected()) return;
	/* A volume key held while Muse plays: the launcher's next/previous track. */
	if ((k = diatom_port_take_skip()) != 0)
		diatom_proto_send("SKIP\tdir=%s", k == DIATOM_SKIP_TOGGLE ? "toggle" :
		                  k > 0 ? "next" : "prev");
	for (k = 0; k < DIATOM_LEVEL_COUNT; k++) {
		if (!diatom_port_level_get((diatom_level_kind)k, &idx, &cnt)) continue;
		if (idx == g_last_index[k] && cnt == g_last_count[k]) continue;
		level_emit(k, idx, cnt);
	}
}

static void levels_emit_all(void)
{
	int k, idx, cnt, n = 0;

	for (k = 0; k < DIATOM_LEVEL_COUNT; k++)
		if (diatom_port_level_get((diatom_level_kind)k, &idx, &cnt)) n++;

	/* count=0 is the answer on a port with no level control of its own, and
	 * says "expect no events" instead of leaving it to be inferred. */
	diatom_proto_send("LEVELS\tcount=%d", n);
	for (k = 0; k < DIATOM_LEVEL_COUNT; k++)
		if (diatom_port_level_get((diatom_level_kind)k, &idx, &cnt))
			level_emit(k, idx, cnt);
}

/* ---- audio output, ADR-0029 --------------------------------------------- */

/* What was last reported, so a change can be told from a restatement. Empty is
 * a real value here - the default device - so `said` carries "reported at all"
 * rather than overloading the empty string with it. */
static char g_audio_said[128];
static bool g_audio_ever;

/* Restated on the next tick rather than assumed to be still known. Called at
 * game start beside levels_forget, for the same reason: a launcher that has
 * just connected, or just launched, should be told where sound is going
 * without having to ask. Unlike the levels there is no invalidate to pair with
 * it - the port's sink can only be moved through SETAUDIO, which Diatom
 * handles itself, so it cannot change behind this process's back. */
static void audio_forget(void)
{
	g_audio_ever = false;
	g_audio_said[0] = '\0';
}

static void audio_emit(void)
{
	char dev[128];

	diatom_port_audio_get(dev, sizeof dev);
	snprintf(g_audio_said, sizeof g_audio_said, "%s", dev);
	g_audio_ever = true;
	diatom_proto_send("AUDIO\tdevice=%s", dev);
}

/* Polled beside the levels, and for the identical reason: the port cannot send
 * anything itself (ADR-0007), so this is the whole path by which a sink that
 * died under it - a headset switched off mid-game - reaches a launcher that is
 * not drawing and cannot see it. */
static void audio_tick(void)
{
	char dev[128];

	if (!diatom_proto_connected()) return;
	diatom_port_audio_get(dev, sizeof dev);
	if (g_audio_ever && !strcmp(dev, g_audio_said)) return;
	audio_emit();
}

/* No ERROR branch, deliberately. A device that will not open is not a refusal:
 * the port falls back, keeps the game running, and AUDIO then says where the
 * sound actually ended up. Answering with an error as well would describe the
 * same event twice and invite a launcher to treat it as fatal, which is the
 * behavior ADR-0029 exists to remove. */
static void audio_set(const diatom_msg *m)
{
	char actual[128];

	diatom_port_audio_set(m->device, actual, sizeof actual);
	audio_emit();
}

/* ---- mute, ADR-0031 ------------------------------------------------------
 *
 * The one state on the plane this host does not own. The launcher reads a
 * hardware switch; all this side does is hold the output off and, crucially,
 * stop putting it back. See include/diatom_port.h. */
static void mute_emit(void)
{
	diatom_proto_send("MUTE\ton=%d", diatom_port_mute_get() ? 1 : 0);
}

static void mute_set(const diatom_msg *m)
{
	diatom_port_mute_set(m->on != 0);
	mute_emit();
}

/* ---- quiet, ADR-0032 -----------------------------------------------------
 *
 * The launcher decides - it knows what else is playing - and this host does
 * it, in its own stream (audio.c). Never emitted unsolicited: nothing on this
 * side ever changes it. */
static void quiet_emit(void)
{
	diatom_proto_send("QUIET\ton=%d", diatom_audio_quiet_get() ? 1 : 0);
}

static void quiet_set(const diatom_msg *m)
{
	diatom_audio_quiet(m->on != 0);
	quiet_emit();
}

/* The launcher's volume ceiling, on its own ladder: SETLEVEL max= (TortOS
 * plorpos-bn9.20, its Volume Limiter). Every volume SETLEVEL restates it, and
 * one without max= clears it, so an old launcher never leaves one behind. */
static int g_vol_max = -1, g_vol_max_count;

int diatom_volume_top(int positions)
{
	if (positions < 2) return 0;
	if (g_vol_max < 0 || g_vol_max_count < 2) return positions - 1;
	/* The ports' rescale, so a SETLEVEL at the ceiling lands on this rung. */
	return (g_vol_max * (positions - 1) + (g_vol_max_count - 1) / 2) /
	       (g_vol_max_count - 1);
}

static void level_set(const diatom_msg *m)
{
	int k, idx, cnt, index = m->index;

	for (k = 0; k < DIATOM_LEVEL_COUNT; k++)
		if (!strcmp(level_kind_name[k], m->lkind)) break;

	/* Before the level, which it may lower: never set above the ceiling. */
	if (k == DIATOM_LEVEL_VOLUME && m->count > 0) {
		g_vol_max = m->lmax < 0 ? -1 : m->lmax > m->count - 1 ? m->count - 1 : m->lmax;
		g_vol_max_count = m->count;
		if (g_vol_max >= 0 && index > g_vol_max) index = g_vol_max;
	}
	if (k == DIATOM_LEVEL_COUNT || m->count <= 0 ||
	    !diatom_port_level_set((diatom_level_kind)k, index, m->count)) {
		diatom_proto_send("ERROR\tcode=bad_level\tmsg=%s", m->lkind);
		return;
	}
	/* Answer in OUR positions rather than echoing theirs. The launcher sent a
	 * fraction of its own ladder and needs to know which rung it landed on. */
	if (diatom_port_level_get((diatom_level_kind)k, &idx, &cnt))
		level_emit(k, idx, cnt);
}

/* "none", or up to DIATOM_SHADER_MAX_PASSES "path:nearest|linear:scale"
 * joined by commas. Cuts `buf` up: the passes point into it. -1 if malformed.
 * The path is split from the right, so only its last two colons are taken. */
static int shader_parse(char *buf, diatom_shader_pass *p)
{
	char *pass, *save = NULL;
	int n = 0;

	if (!strcmp(buf, "none")) return 0;
	for (pass = strtok_r(buf, ",", &save); pass; pass = strtok_r(NULL, ",", &save)) {
		char *f, *sc, *end;
		long scale;

		if (n == DIATOM_SHADER_MAX_PASSES) return -1;
		if (!(sc = strrchr(pass, ':'))) return -1;
		*sc++ = '\0';
		if (!(f = strrchr(pass, ':'))) return -1;
		*f++ = '\0';
		scale = strtol(sc, &end, 10);
		/* 4 is already 2560 wide from a 640 source; past it the next pass's
		 * texture is what fails, and that fails as a black screen. */
		if (!*pass || end == sc || *end || scale < 0 || scale > 4) return -1;
		if      (!strcmp(f, "nearest")) p[n].linear = false;
		else if (!strcmp(f, "linear"))  p[n].linear = true;
		else return -1;
		p[n].path  = pass;
		p[n].scale = (int)scale;
		n++;
	}
	return n ? n : -1;
}

/* All or nothing, as the port's half is: on false the previous chain is still
 * drawing and `err` is one line, fit for an ERROR msg. ADR-0041. */
static bool shader_apply(const char *spec, const char *fin, char *err, size_t cap)
{
	diatom_shader_pass p[DIATOM_SHADER_MAX_PASSES];
	char buf[sizeof g_shader];
	bool linear;
	int n;

	if      (!strcmp(fin, "nearest")) linear = false;
	else if (!strcmp(fin, "linear"))  linear = true;
	else { snprintf(err, cap, "final=%s", fin); return false; }
	if (strlen(spec) >= sizeof buf) { snprintf(err, cap, "spec too long"); return false; }
	snprintf(buf, sizeof buf, "%s", spec);
	if ((n = shader_parse(buf, p)) < 0) { snprintf(err, cap, "bad spec: %s", spec); return false; }
	if (!diatom_port_shader_set(p, n, linear, err, cap)) {
		/* A compile log is many lines, and the protocol is one per message. */
		for (char *c = err; *c; c++) if (*c == '\n' || *c == '\t' || *c == '\r') *c = ' ';
		return false;
	}
	/* Either may be the global itself (a final= alone re-applies g_shader). */
	if (spec != g_shader) snprintf(g_shader, sizeof g_shader, "%s", spec);
	snprintf(g_sfinal, sizeof g_sfinal, "%s", linear ? "linear" : "nearest");
	printf("diatom: shader %s (final %s)\n", g_shader, g_sfinal);
	return true;
}

/* fill= by name; false for a name that is not one. */
static bool fill_parse(const char *s, diatom_fill *out)
{
	if      (!strcmp(s, "aspect"))  *out = DIATOM_FILL_ASPECT;
	else if (!strcmp(s, "stretch")) *out = DIATOM_FILL_STRETCH;
	else if (!strcmp(s, "integer")) *out = DIATOM_FILL_INTEGER;
	else return false;
	return true;
}

/* A fill change redraws the canvas from black: its bars are the old fill's. */
static void set_fill(diatom_fill f)
{
	if (f != g_ds_fill) g_canvas_mode = (diatom_scale_mode)-1;
	g_ds_fill = f;
}

static void display_set(const diatom_msg *m)
{
	int mode = g_mode, i;
	diatom_filter filter = g_filter;
	diatom_fill fill = g_ds_fill;

	if (m->dmode[0]) {
		for (i = 0; i < diatom_mode_count; i++)
			if (!strcmp(diatom_modes[i].name, m->dmode)) break;
		if (i == diatom_mode_count) {
			diatom_proto_send("ERROR\tcode=bad_display\tmsg=%s", m->dmode);
			return;
		}
		mode = i;
	}
	if (m->dfilter[0] && !filter_parse(m->dfilter, &filter)) {
		diatom_proto_send("ERROR\tcode=bad_display\tmsg=%s", m->dfilter);
		return;
	}
	if (m->dfill[0] && !fill_parse(m->dfill, &fill)) {
		diatom_proto_send("ERROR\tcode=bad_display\tmsg=%s", m->dfill);
		return;
	}
	/* The shader last of the checks and first of the changes: it is the one
	 * that can still fail (a file, a compile) after everything else has been
	 * validated, and the port's half changes nothing when it does. */
	if (m->shader[0] || m->sfinal[0]) {
		char err[512] = "";

		if (!shader_apply(m->shader[0] ? m->shader : g_shader,
		                  m->sfinal[0] ? m->sfinal : g_sfinal, err, sizeof err)) {
			diatom_proto_send("ERROR\tcode=bad_shader\tmsg=%s", err);
			return;
		}
	}
	/* Every field validated before any is applied, for the same reason
	 * SETMAP is all-or-nothing: a half-applied setting is one nobody asked
	 * for and neither side believes in. */
	set_fill(fill);
	apply_display(mode, filter);
}

/* Disc swapping, plorpos-gkd.47. `count=0` is the whole answer for a core with
 * no disk interface, and while idle: the launcher draws no Disc row for it. */
static void disc_emit(void)
{
	unsigned index, count;
	bool open;
	char label[128];

	if (!diatom_disk_report(g_core, &index, &count, &open, label, sizeof label)) {
		diatom_proto_send("DISC\tindex=0\tcount=0");
		return;
	}
	diatom_proto_send("DISC\tindex=%u\tcount=%u\ttray=%s\tlabel=%s",
	                  index, count, open ? "open" : "closed", label);
}

/* Answered either way, as SETMAP is, so a refusal cannot leave the launcher
 * believing in a disc that is not in the drive. */
static void disc_set(const diatom_msg *m)
{
	if (m->index < 0 || !diatom_disk_swap(g_core, (unsigned)m->index)) {
		diatom_proto_send("ERROR\tcode=bad_disc\tmsg=%d", m->index);
	} else {
		/* Rewinding across the swap would restore the old disc's RAM with
		 * the new disc in the drive. History starts again here. */
		diatom_rewind_reset(g_core);
		g_rewind_active = false;
	}
	disc_emit();
}

/* Shared by all three message loops. A launcher may read or write any of this
 * whenever it likes: the two moments it is drawing - menu and idle - are
 * exactly the moments Diatom is not, and it is no less valid mid-game. */
static bool state_plane_msg(const diatom_msg *m)
{
	switch (m->kind) {
	case DIATOM_MSG_INPUTS: diatom_input_emit_labels(); return true;
	case DIATOM_MSG_MAP:    diatom_input_emit_map();    return true;
	case DIATOM_MSG_SETMAP:
		if (!diatom_input_set_map(m->map))
			diatom_proto_send("ERROR\tcode=bad_map\tmsg=%s", m->map);
		/* Answered either way, so a refusal cannot leave the launcher
		 * believing a map it does not have. */
		diatom_input_emit_map();
		return true;
	case DIATOM_MSG_DISC:     disc_emit();       return true;
	case DIATOM_MSG_SETDISC:  disc_set(m);       return true;
	case DIATOM_MSG_LEVELS:   levels_emit_all(); return true;
	case DIATOM_MSG_SETLEVEL: level_set(m);      return true;
	case DIATOM_MSG_AUDIO:    audio_emit();      return true;
	case DIATOM_MSG_SETAUDIO: audio_set(m);      return true;
	case DIATOM_MSG_MUTE:     mute_emit();       return true;
	case DIATOM_MSG_SETMUTE:  mute_set(m);       return true;
	case DIATOM_MSG_QUIET:    quiet_emit();      return true;
	case DIATOM_MSG_SETQUIET: quiet_set(m);      return true;
	case DIATOM_MSG_SETSKIP:  diatom_skip_keys(m->index); return true;
	case DIATOM_MSG_SETRUMBLE: diatom_env_rumble_enable(m->index != 0); return true;
	case DIATOM_MSG_DISPLAY:
		/* apply_display is what emits, so ask it to restate the current one
		 * rather than growing a second path that could disagree with it. */
		apply_display(g_mode, g_filter);
		return true;
	case DIATOM_MSG_SETDISPLAY: display_set(m); return true;
	case DIATOM_MSG_OVERLAY:
		/* Not on the state plane's query/write shape, because there is no
		 * state to query: it is a thing that happens and then stops. The
		 * launcher is told whether the image was usable, and nothing else. */
		diatom_proto_send(show_overlay(m->path, (unsigned)m->count)
		                  ? "OVERLAID" : "ERROR\tcode=bad_overlay\tmsg=%s",
		                  m->path);
		return true;
	case DIATOM_MSG_CHEEVOS: diatom_cheevos_emit(); return true;
	case DIATOM_MSG_SETCHEEVOS:
		if (m->console) diatom_cheevos_set_console((unsigned)m->console);
		diatom_cheevos_load(m->path);
		diatom_cheevos_emit();
		return true;
	case DIATOM_MSG_SPEED:
		diatom_proto_send("SPEED\tspeed=%d", g_ff_speed);
		return true;
	case DIATOM_MSG_SETSPEED: {
		int old = g_ff_speed;
		g_ff_speed = m->speed < 1 ? 1
		           : m->speed > DIATOM_MAX_FF_SPEED ? DIATOM_MAX_FF_SPEED
		           : m->speed;
		if (g_ff_speed > 1 && old == 1) {
			g_ff_quieted_us = !diatom_audio_quiet_get();
			if (g_ff_quieted_us) diatom_audio_quiet(true);
		} else if (g_ff_speed == 1 && old > 1 && g_ff_quieted_us) {
			diatom_audio_quiet(false);
			g_ff_quieted_us = false;
		}
		/* Answered either way, same reasoning as SETMAP: a launcher that sent
		 * an out-of-range value learns what actually took effect. */
		diatom_proto_send("SPEED\tspeed=%d", g_ff_speed);
		return true;
	}
	case DIATOM_MSG_HOTKEYS:
		diatom_proto_send("HOTKEYS\thotkeys=%s\tmodifier=%s",
		                  hotkeys_spec(), hotkeys_modifier_name());
		return true;
	case DIATOM_MSG_SETHOTKEYS: {
		/* Whole line or nothing: the modifier is checked before the bindings
		 * are applied, and applied only after they were accepted. An absent
		 * modifier keeps the current one. */
		int mod = m->modifier[0] ? hotkeys_modifier_from_name(m->modifier) : -1;

		/* Not part of the bindings' all-or-nothing: what a Menu hold does
		 * (TortOS plorpos-bn9.21), restated by every SETHOTKEYS. */
		g_hold_off = m->hold_off;

		if ((m->modifier[0] && mod < 0) || !hotkeys_set(m->hotkeys))
			diatom_proto_send("ERROR\tcode=bad_hotkeys\tmsg=%s", m->hotkeys);
		else
			hotkeys_set_modifier(mod);
		/* Answered either way, same reasoning as SETMAP: a refusal cannot
		 * leave the launcher believing bindings it does not have. */
		diatom_proto_send("HOTKEYS\thotkeys=%s\tmodifier=%s",
		                  hotkeys_spec(), hotkeys_modifier_name());
	}
		return true;
	case DIATOM_MSG_REWIND:
		diatom_proto_send("REWIND\ton=%d", g_rewind_active ? 1 : 0);
		return true;
	case DIATOM_MSG_SETREWIND:
		/* Only meaningful mid-game - the ring is per-session (see rewind.c) -
		 * but harmless to accept idle, the same as SETMUTE/SETQUIET already
		 * are: it just has nothing to step through yet. */
		g_rewind_active = m->on != 0;
		diatom_proto_send("REWIND\ton=%d", g_rewind_active ? 1 : 0);
		return true;
	case DIATOM_MSG_REWINDSPEED:
		diatom_proto_send("REWINDSPEED\tevery=%u", diatom_rewind_every());
		return true;
	case DIATOM_MSG_SETREWINDSPEED:
		/* Accepted idle as well: it lasts until the next RUN resets it, which
		 * is why the launcher sends it after RUN. Answered either way, as
		 * SETHOTKEYS is, so a refusal leaves no wrong belief behind. */
		if (!diatom_rewind_set_every(m->every))
			diatom_proto_send("ERROR\tcode=bad_rewindspeed\tmsg=%d", m->every);
		diatom_proto_send("REWINDSPEED\tevery=%u", diatom_rewind_every());
		return true;
	case DIATOM_MSG_SETSTYLUSSTICK:
		/* After RUN, like SETREWINDSPEED, and answered either way. */
		if (!sty_set_source(m->stick))
			diatom_proto_send("ERROR\tcode=bad_stylusstick\tmsg=%s", m->stick);
		diatom_proto_send("STYLUSSTICK\tstick=%s", sty_source_name());
		return true;
	case DIATOM_MSG_FFSPEED:
		diatom_proto_send("FFSPEED\tspeed=%d", g_hotkey_ff_speed);
		return true;
	case DIATOM_MSG_SETFFSPEED:
		/* Same shape as SETREWINDSPEED: idle or not, until the next RUN, and
		 * answered either way. Takes hold at the next press of the hotkey;
		 * one held now keeps the speed it started at. */
		if (m->speed >= 2 && m->speed <= DIATOM_MAX_FF_SPEED) g_hotkey_ff_speed = m->speed;
		else diatom_proto_send("ERROR\tcode=bad_ffspeed\tmsg=%d", m->speed);
		diatom_proto_send("FFSPEED\tspeed=%d", g_hotkey_ff_speed);
		return true;
	default: return false;
	}
}

extern double diatom_core_read_ms;
extern double diatom_core_prefault_ms;
extern size_t diatom_core_prefault_bytes;

static int run_session_inner(const diatom_session *sn)
{
	struct retro_system_av_info av;
	struct retro_system_info si;
	double   frame_us, next_us;
	bool     vlock = false;   /* the port waits for the panel in present (diatom_port_vsync_lock) */
	uint64_t t_start, paused_us = 0;   /* menu time, excluded from the rate */
	diatom_rewind_stat rw_stat = { 0 };   /* taken before the ring is freed */
	uint32_t buttons = 0, prev_buttons = 0, held_at_entry = 0;
	bool menu_tap = false;   /* MENU down with nothing else pressed yet */
	bool menu_now;
	long     locked_at = 0;     /* frame the current rect was computed on */

	/* Every game starts from identity and from an unknown level, so a launcher
	 * that sends no map gets no map, and the first poll reports where the
	 * levels actually are without being asked. ADR-0020. */
	diatom_input_reset_map();
	levels_forget();
	audio_forget();
	diatom_port_level_invalidate();
	long frames = 0, geom_changes = 0, resyncs = 0, skipped = 0;
	/* Frame skip (TortOS plorpos-reo.21). A heavy scene can need more than a
	 * frame's time for the core plus the 5 ms blit; the core then runs slow
	 * (a DS 3D scene on the Brick: 13-17 ms + 5 ms against 16.7). When
	 * presenting would leave the schedule more than FS_TOL behind, only the
	 * blit is skipped - the core still runs every frame, so speed and audio
	 * hold and the panel repeats one picture - never more than twice in a
	 * row. DIATOM_FRAMESKIP_MS sets the tolerance, 0 turns it off. */
#ifdef DIATOM_PORT_FRAMESKIP   /* a port opts in: measured on the Brick and the H700 */
#ifndef DIATOM_FRAMESKIP_DEFAULT_MS
#define DIATOM_FRAMESKIP_DEFAULT_MS 8.0
#endif
	const double fs_tol_us = (getenv("DIATOM_FRAMESKIP_MS") ? atof(getenv("DIATOM_FRAMESKIP_MS")) : DIATOM_FRAMESKIP_DEFAULT_MS) * 1000.0;
#else
	const double fs_tol_us = 0;
#endif
	double pres_est_us = 5000.0;
	int fs_run = 0;
#ifdef DIATOM_PORT_FRAMESKIP
	int  cs_run = 0;      /* frames in a row the core was told to skip drawing */
	long cskipped = 0;
#endif
#if defined(DIATOM_PORT_PACED) && defined(DIATOM_PORT_FRAMESKIP)
	/* Paced play resets next_us every frame, so the debt is kept here: how far
	 * the frames since the last present exceeded the panel's period, summed,
	 * never below 0 (waiting for the panel is not credit). */
	double pdebt_us = 0;
	uint64_t fs_exit = 0;
	const double panel_us = 1000000.0 / diatom_port_refresh_hz();
#endif
	size_t q_min = (size_t)-1, q_max = 0;
	bool q_live = false;
	bool stop = false;
#ifdef DIATOM_PORT_PACED
	bool paced = false, pace_ok = false;
#endif
	int i;

	/* Per-game state that must not carry over from the previous session. */
	memset(g_stat, 0, sizeof g_stat);
	g_frame_w = g_frame_h = 0;
	g_frame_pitch = 0;
	g_frame_fresh = false;

	uint64_t st0 = diatom_port_now_us(), st1, st2, st3, st4;

	g_stop_lazy = false;
	g_core = diatom_core_resident(sn->core);
	if (!g_core) {
		diatom_proto_send("ERROR\tcode=core_missing\tmsg=%s", sn->core);
		return 3;
	}
	diatom_env_bind(g_core, &g_policy, &g_caps);

	g_core->get_system_info(&si);
	printf("diatom: %s %s\n",
	       si.library_name ? si.library_name : "?",
	       si.library_version ? si.library_version : "?");
	/* PokeDaisy's canvas is its aspect (EXPAND 4x, ZOOM OUT 3x on the Brick): its SET_GEOMETRY is a deliberate change
	 * that re-derives the integer factor from the new size, at any time, not a boot artifact or a hires excursion. */
	g_geom_follow = si.library_name && !strcmp(si.library_name, "PokeDaisy");
	/* The vsync lock is on by default for PokeDaisy (its frames beat against the panel worst; plorpos-rk0.9). */
	diatom_port_vsync_default(g_geom_follow);
	diatom_port_core_name(si.library_name);
	diatom_port_touch_core(g_geom_follow);

	/* Most cores declare their options during core open, but not all: some
	 * wait until content is loaded, because what they offer depends on the
	 * ROM. So list after loading when a ROM was given, and before when it was
	 * not - listing what a core offers should not *require* owning a game. */
	if (sn->list_only && !sn->rom) {
		diatom_options_list();
		return 0;
	}

	if (!sn->rom && !g_policy.supports_no_game) {
		fprintf(stderr, "diatom: this core needs content; pass --rom\n");
		diatom_proto_send("ERROR\tcode=rom_unreadable\tmsg=core needs content");
		return 4;
	}
	/* Firmware, checked BEFORE the core is asked to load - ADR-0017.
	 *
	 * Diatom does not know that a PC Engine CD needs `syscard3.pce`, and will
	 * not learn: it has no core list, and a firmware table is a core list by
	 * another name. The launcher already maps system to core, so it is the
	 * thing that knows, and it says so with `firmware=`.
	 *
	 * Checked here rather than after a failed load because the distinction
	 * ADR-0009 draws is about the DISPLAY. A missing System Card means the game
	 * never started, so the launcher must keep drawing and hear ERROR. The core
	 * only ever tells us `retro_load_game` returned false, which is the same
	 * answer it gives for a corrupt ROM. */
	if (sn->firmware && *sn->firmware) {
		char path[1024];
		snprintf(path, sizeof path, "%s/%s", g_policy.system_dir, sn->firmware);
		if (access(path, R_OK) != 0) {
			fprintf(stderr, "diatom: missing firmware %s\n", path);
			diatom_proto_send("ERROR\tcode=bios_missing\tmsg=%s", sn->firmware);
			return 4;
		}
	}

	/* Before the core starts, because the address space is resolved during
	 * the load and it cannot be laid out until someone says which console it
	 * belongs to. ADR-0026: Diatom never guesses this. */
	diatom_cheevos_set_console((unsigned)sn->console);

	if (!diatom_core_start(g_core, sn->rom, sn->disc)) {
		/* Say the firmware was found, so a launcher that reports this does not
		 * send someone hunting for a BIOS they already have. */
		if (sn->firmware && *sn->firmware)
			diatom_proto_send("ERROR\tcode=rom_unreadable"
			                  "\tmsg=core refused the rom (%s was present)",
			                  sn->firmware);
		else
			diatom_proto_send("ERROR\tcode=rom_unreadable\tmsg=core refused the rom");
		return 4;
	}

	st1 = diatom_port_now_us();
	if (sn->list_only) {
		diatom_options_list();
		diatom_core_stop(g_core);
		return 0;
	}

	/* THE PLAIN JOYPAD, WHICH IS NOT THE THREE-BUTTON PAD. This comment used
	 * to say it was, and TortOS's backlog carried a whole item built on that
	 * reading: Genesis six-button games were supposed to be playing with three
	 * because of this line.
	 *
	 * They are not. Read out of genesis_plus_gx on 2026-09-17, after Eric
	 * pressed L1 in a fighter and it threw a punch: RETRO_DEVICE_JOYPAD is a
	 * case in its retro_set_controller_port_device, and it sets padtype to
	 * DEVICE_PAD2B | DEVICE_PAD6B | DEVICE_PAD3B - every pad at once, which is
	 * also what config_default() starts with. The core decides per game from
	 * there, and it puts Genesis X, Y and Z on L1, X and R1.
	 *
	 * So this is "give me the core's ordinary pad", not a choice between pad
	 * types, and it is the right call for every core here. A core that wants a
	 * specific device type needs the controller_type field in diatom_policy,
	 * which is still unused, and a launcher that knows to ask. Digital-only
	 * (ADR-0003) removes axes, not device types. */
	g_core->set_controller_port_device(0, RETRO_DEVICE_JOYPAD);

	/* SRAM first: it is the game's own data and is not optional. A state, if
	 * the launcher asked for one, is layered on top - and a state that fails
	 * to load is not an error, it just means the game starts normally. That
	 * fallback is what makes resume-by-default safe across a core update. */
	diatom_save_init(g_core, g_policy.save_dir, sn->rom);
	if (sn->state_load && !diatom_state_load(g_core, sn->state_load))
		printf("diatom: no usable state at %s; starting the game normally\n",
		       sn->state_load);

	/* Standalone's install. Socket mode did this in terminate_init before it
	 * ever listened, and re-doing it here is idempotent; standalone has no
	 * such moment, because there is nothing before the game. */
	{
		struct sigaction sa;
		memset(&sa, 0, sizeof sa);
		sa.sa_handler = on_terminate;
		sigaction(SIGTERM, &sa, NULL);
		sigaction(SIGINT,  &sa, NULL);
		sigaction(SIGHUP,  &sa, NULL);
	}

	st2 = diatom_port_now_us();
	g_core->get_system_av_info(&av);
	printf("diatom: %ux%u (max %ux%u) aspect %.4f, %.4f fps, %.0f Hz -> %d Hz\n",
	       av.geometry.base_width, av.geometry.base_height,
	       av.geometry.max_width, av.geometry.max_height,
	       (double)av.geometry.aspect_ratio,
	       av.timing.fps, av.timing.sample_rate, g_caps.audio_rate);
	diatom_port_content_fps(av.timing.fps);

#ifdef DIATOM_PORT_PACED
	/* A core faster than the panel runs at the panel's rate, every frame
	 * shown; the resampler is told so, as RetroArch scales its input rate by
	 * refresh/fps under vsync. A slower core keeps its own clock. */
	pace_ok = av.timing.fps > diatom_port_refresh_hz();
	diatom_audio_configure(av.timing.sample_rate *
	                       (pace_ok ? diatom_port_refresh_hz() / av.timing.fps : 1.0),
	                       g_caps.audio_rate, g_caps.audio_buffer_frames);
#else
	diatom_audio_configure(av.timing.sample_rate, g_caps.audio_rate,
	                       g_caps.audio_buffer_frames);
#endif

	/* The rect is computed from BASE geometry and does not move again unless
	 * the user asks - ADR-0011.
	 *
	 * Cores announce hires by calling SET_GEOMETRY with a larger base_width
	 * mid-run (measured: 3 of 6 do this). Recomputing an integer factor from
	 * the new width collapses 3x to 1x and the picture shrinks to a fifth.
	 * Holding the rect fixed keeps the picture the same size AND is more
	 * faithful: SNES and PC Engine hires pixels are physically half-width, so
	 * 512 columns belong in the same screen width as 256.
	 *
	 * A mode change recomputes from these same base values, never from the
	 * current geometry, which is what keeps the invariant intact. */
	g_base_w      = (int)av.geometry.base_width;
	g_base_h      = (int)av.geometry.base_height;
	g_base_aspect = (double)av.geometry.aspect_ratio;
	apply_display(sn->mode, sn->filter);
	locked_at = 0;

	/* Pace against a monotonic clock at the core's own rate, on an ABSOLUTE
	 * schedule kept in floating point.
	 *
	 * Absolute matters: an incremental "sleep frame_us each time" accumulates
	 * every scheduler overshoot forever, while a running deadline absorbs them -
	 * a long sleep is followed by a correspondingly short one.
	 *
	 * Floating point matters too, if less: 1000000/59.7275 is 16742.63us, and
	 * truncating loses 38ms per hour.
	 *
	 * Audio drift is not this loop's problem. It is handled by rate control,
	 * because no panel and no core will ever agree on a rate. */
	frame_us = 1000000.0 / (av.timing.fps > 0 ? av.timing.fps : 60.0);

	/* Each capture is sized against the core's current serialize_size() -
	 * a core with no savestate support never captures and rewind is
	 * simply unavailable this session, discovered the same way SAVE/LOAD
	 * already discover it (serialize_size() returning 0). Also resets any
	 * previous session's ring, wrong core or not: state from one core
	 * restored into another is not a smaller rewind, it is a crash. */
	diatom_rewind_reset(g_core);
	g_ff_speed = 1;
	g_ff_toggled = false;
	g_hotkey_ff_speed = DIATOM_HOTKEY_FF_SPEED;
	g_rewind_active = false;
	g_ff_quieted_us = false;
	/* Reset to no bindings, the same reason SETMAP is reset to identity on
	 * every RUN (ADR-0020): a table sent for a different game must not
	 * silently keep governing this one. The launcher re-sends SETHOTKEYS
	 * after RUN, on the same terms turbo's SETMAP already is. */
	hotkeys_reset();
	sty_reset();
	g_hotkey_ff_active = g_hotkey_rewind_active = false;

	/* Idle reporting belongs to this game, and this game has not asked yet.
	 * The launcher's SETIDLE comes behind SETLEVEL, SETMUTE and SETDISPLAY,
	 * and the loop reads one message a frame, so the first frames checked the
	 * LAST game's timeout against the last game's last press. Anyone who had
	 * sat on the shelf longer than Auto Off had the device switch off seven
	 * frames into the next game - measured on the device 2026-09-28, and seen
	 * by a reviewer before that. Off until SETIDLE turns it back on. */
	g_idle_after_ms = 0;
	idle_restart();

	/* The display handover, and the reason ADR-0009 separates ERROR from EXIT:
	 * from here the launcher must stop drawing. Announced before the warmup,
	 * because the warmup already puts frames on the panel. */
	st3 = diatom_port_now_us();
	diatom_proto_send("RUNNING");
	g_phase = PHASE_RUNNING;   /* a crash from here on is EXIT, not ERROR */

	/* A set sent with RUN is watched from the first frame. A launcher that is
	 * still fetching one sends SETCHEEVOS when it arrives; both paths run the
	 * same loader. */
	if (sn->cheevos) diatom_cheevos_load(sn->cheevos);

	/* Warm up before starting the clock. The first frames create the texture,
	 * fault in code paths and prime the audio device; measured on a COLD
	 * process, they overrun the frame budget badly enough to trip a resync
	 * every single run. Timing them reports a rate the loop never actually
	 * sustains - and, worse, hides whether the steady-state loop is correct.
	 *
	 * Note for anyone tempted to skip this when resident: measured 2026-08-25
	 * across five launches in one process, the warmup costs 23-34 ms every
	 * time, flat. It is not cold-start overhead that residency has already
	 * paid; it is three real frames of emulation and blitting at ~8 ms each.
	 * Skipping it would save frames, not overhead. */
	/* Input already held when the game begins is not the game's. Pressing A on
	 * the shelf to launch otherwise fires a weapon in the game: the launcher's
	 * A is still down when the first frame runs, `prev_buttons` starts at 0 so
	 * it reads as a fresh edge, and `cb_input_state` returns the level.
	 *
	 * Same fault as the menu resume below, at the sibling entry point that fix
	 * did not cover, and its reasoning transfers word for word - including
	 * suppressing until genuine RELEASE rather than narrowing to what went down
	 * recently, since the player may well have released A on the shelf and
	 * pressed it again to launch.
	 *
	 * BEFORE the warmup rather than after it. The warmup calls `retro_run`
	 * three times and the core polls the pad from inside it, so a mask set
	 * after would leak on exactly the frames it exists to protect.
	 *
	 * This is also the only thing that clears a mask left over from the
	 * previous game. `g_suppress` is static and the resident process never
	 * resets it, so quitting with SELECT held used to carry that suppression
	 * into the next game's warmup frames. */
	diatom_port_input_poll();
	prev_buttons  = diatom_port_input_state();
	held_at_entry = prev_buttons;
	diatom_env_suppress(held_at_entry);

	/* From here the core's DEBUG/INFO goes nowhere. Load-time chatter was worth
	 * keeping - it is where a core states its version - but per-frame chatter is
	 * not, and under the launcher it is written to the SD card. The measurement
	 * is in env.c; the short version is that mGBA's per-DMA logging cost 16 fps
	 * and put a real hole in the audio. */
	diatom_env_core_log_quiet(true);

	{
		uint64_t w0 = diatom_port_now_us();
		int w;
		g_audio_warmup = true;
		for (w = 0; w < 3; w++) {
			core_run();
			present_frame(true);
		}
		g_audio_warmup = false;
		st4 = diatom_port_now_us();
		printf("diatom: warmup 3 frames in %.1f ms\n", (st4 - w0) / 1000.0);
		/* One line a game: where RUN to first frame went (2wl.12). */
		unsigned long dirty = 0, wb = 0;
		FILE *mi = fopen("/proc/meminfo", "r");
		char ml[96];

		while (mi && fgets(ml, sizeof ml, mi)) {
			sscanf(ml, "Dirty: %lu", &dirty);
			sscanf(ml, "Writeback: %lu", &wb);
		}
		if (mi) fclose(mi);
		printf("diatom: mapped pages read in %.1f ms (%zu kB were absent from the page cache)\n", diatom_core_prefault_ms, diatom_core_prefault_bytes / 1024);
		printf("diatom: stages core %.0f (rom read %.0f), save+state %.0f, "
		       "setup %.0f, to-warmup %.0f, total %.0f ms; dirty %lu wb %lu kB\n",
		       (st1 - st0) / 1000.0, diatom_core_read_ms, (st2 - st1) / 1000.0,
		       (st3 - st2) / 1000.0, (st4 - st3) / 1000.0,
		       (st4 - st0) / 1000.0, dirty, wb);
	}

	/* Primed here, after the warmup and not before it. The warmup is three unpaced runs (7 ms warm, 30-850 ms on a cold
	 * process) whose own audio is discarded; a buffer primed ahead of it is drained by the sink while the warmup runs, and the
	 * loop started on an empty queue (measured: Brick 0 of 2048 at the first frame on every launch, GKD 0 on a cold one) and
	 * then crept up under rate control for seconds. Primed last, every launch starts the clock on the same buffer, cold or warm.
	 * A quarter of the capacity, not the target: a core that pushes in chunks (fake-08: 1600 frames every second frame, into a
	 * sink that drains in steps of 1024) peaks about 2600 frames above the level the loop samples, and starting at the full
	 * 2048 put those peaks on the 4096 cap within the first half second on the Flip (measured 2026-11-12). */
	diatom_audio_prime();
	t_start = diatom_port_now_us();
	next_us = (double)t_start;
	double   lk_grid = 0;     /* locked: when the core runs so far are due on the panel's clock (0 = not locked) */
	double   lk_owed = 0;     /* us the locked loop is behind that clock: a catch-up run per whole period */
	bool     lk_extra = false; /* this iteration ran the core a second time (catch-up): two periods' worth */
	bool     lk_dupe = false;  /* the previous locked iteration had no new picture */
	(void)lk_dupe;
	bool     catch_up = false; /* a whole panel period is owed: run the core once more next iteration */
#ifdef DIATOM_PORT_PACED
	uint64_t pc_last = 0;      /* paced: when the previous iteration ended (0 = not paced) */
	bool     pc_dupe = false;  /* paced: the previous iteration had no new picture */
#endif
	log_guard_begin();

	while (!diatom_port_should_quit() && !g_terminate && !stop &&
	       (sn->limit <= 0 || frames < sn->limit)) {
		uint64_t now;
		bool ff_hide = false;   /* a fast-forward frame nobody will see: not drawn, not presented */

		g_frame_fresh = false;
		vlock = diatom_port_vsync_lock(g_ff_speed == 1 && !g_rewind_active);
		diatom_audio_set_reach(vlock);
		diatom_env_set_throttle(g_ff_speed > 1, g_rewind_active);
#ifdef DIATOM_PORT_FF_SKIP
		ff_hide = g_ff_speed > 1 && !g_rewind_active && diatom_port_now_us() - g_ff_shown_us < DIATOM_FF_SHOW_US;
#endif
		diatom_env_set_video(!ff_hide);
		/* Rewind steps the ring backward and then runs the core once to
		 * render the frame the restore corresponds to - see rewind.c's
		 * header comment on the one-frame forward nudge this costs, judged
		 * imperceptible against the granularity a ring slot represents.
		 * An exhausted ring (nothing left to step back through) holds the
		 * frame until rewind is released. Capture is skipped while
		 * rewinding, so history stops growing at exactly the point it stops
		 * shrinking. */
		/* Rewind switched off (SETREWINDSPEED every=0) makes the hotkey
		 * do nothing, rather than hold the frame the way an exhausted ring
		 * does - there is no history to have run out of. */
		if (g_rewind_active && diatom_rewind_every() && !diatom_rewind_refused()) {
			/* Ring exhausted: diatom_rewind_step_back()'s own contract is to
			 * hold here, not to be called again - skipping run() keeps
			 * g_frame exactly as it was instead of quietly resuming forward
			 * play the player never un-paused. */
			if (diatom_rewind_step_back(g_core))
				core_run();   /* renders the frame the restore left us at */
		} else {
			/* Locked, an iteration that slipped a vsync took two panel periods and made one frame of audio against two of
			 * consumption; nothing else puts it back, and the queue empties while the player scrolls. Run the core one
			 * extra time (told it is late, so it leaves the picture out: the cheap run) so frames per second stay at the panel's rate. */
			/* Both runs push before the sink drains anything, so a queue above half would overflow on the pair. */
			diatom_audio_set_state((vlock ? DIATOM_AUDIO_ST_LOCK : 0) | (g_rewind_active ? DIATOM_AUDIO_ST_REWIND : 0) |
			                       (g_ff_speed > 1 ? DIATOM_AUDIO_ST_FF : 0));
			if (catch_up && vlock && !g_rewind_active && g_ff_speed == 1 &&
			    diatom_port_audio_queued() < (size_t)(g_caps.audio_buffer_frames / 2))
			{
				diatom_audio_set_state(DIATOM_AUDIO_ST_LOCK | DIATOM_AUDIO_ST_CATCHUP);
				if (g_core->audio_status) g_core->audio_status(true, 50, true);
				core_run();
				lk_extra = true;
			}
			catch_up = false;
#ifdef DIATOM_PORT_FRAMESKIP
			/* Behind by more than the tolerance: tell the core, which then
			 * leaves the next frame's rendering out - the work the blit skip
			 * below cannot save. Twice in a row at most, as with the blit. */
			if (g_core->audio_status) {
#ifdef DIATOM_PORT_PACED
				double behind = pdebt_us;
#else
				double behind = (double)diatom_port_now_us() - next_us;
#endif
				bool late = fs_tol_us > 0 && g_ff_speed == 1 && !g_rewind_active
#ifdef DIATOM_PORT_PACED
				            && paced
#endif
				            && behind > fs_tol_us && cs_run < 2;
				cs_run = late ? cs_run + 1 : 0;
				if (late) cskipped++;
				g_core->audio_status(true, 50, late);
			}
#endif
			core_run();   /* renders forward play */
			if (!vlock) diatom_rewind_capture(g_core);   /* locked: after present, in the panel's slack (below) */
			diatom_disk_tick(g_core);   /* a swapped disc's tray closes */
		}
		/* During play the pad is read from the core's input callback, inside
		 * run(). A frame where that did not happen - run() skipped, or a core
		 * that stops polling - would freeze the buttons as they were, MENU
		 * included, and leave no way out of the game:
		 *   - an exhausted rewind ring skips run(), with the rewind hotkey
		 *     still "held" (GKD 2026-09-29, plorpos-gkd.23);
		 *   - FBNeo's "romset is unknown" screen never polls, and a Menu
		 *     tap did nothing (GKD 2026-10-01, plorpos-gkd.56).
		 * So the host reads the pad itself whenever the core did not. */
		if (!diatom_env_polled()) diatom_port_input_poll();
		if (diatom_env_shutdown()) stop = true;
		/* Save and Quit, the hotkey: the menu's Quit without the menu, so
		 * the exit state goes the same lazy way (TortOS plorpos-5tm.3). */
		if (g_hk_quit) { g_hk_quit = false; stop = true; g_stop_lazy = diatom_proto_active(); }
		frames++;
		if (!(frames & 63)) log_guard_check();

		/* Immediately after the frame the core produced, and before anything
		 * else can touch memory. This is the whole of ADR-0025 in one line:
		 * conditions compare against the previous frame, so they have to be
		 * evaluated once per frame, here, and not over a socket at 10Hz. */
		diatom_cheevos_frame();

		/* ADR-0011 locked the rect and never moved it. That is right when the
		 * load-time geometry is the mode the game runs in and the change is an
		 * excursion - SNES and PC Engine hires - and wrong when the load-time
		 * value is a boot artifact.
		 *
		 * Measured 2026-08-26 with tools/envlog.c over 3600 frames:
		 *
		 *   genesis_plus_gx  Herzog Zwei       256x192 for 29 frames, then
		 *                                      320x224 for the other 3571
		 *                    Phantasy Star IV  256x192 for ONE frame
		 *   snes9x2010       four games        256x224 for all 3600
		 *   mednafen_pce_fast three games      256x243 for all 3600
		 *
		 * So the discriminator is not what changed, it is whether what we
		 * locked onto ever really held: relock only if the geometry we are
		 * displaying turned out to be transient. Genesis corrects itself
		 * within half a second, during the boot logo. A hires menu opened
		 * minutes in does not qualify and the rect stays put, which is the
		 * behavior ADR-0011 exists to protect. */
		if (diatom_env_geometry_changed()) {
			int nw, nh;
			double na;

			geom_changes++;
			if ((g_geom_follow || frames - locked_at < SETTLE_FRAMES) &&
			    diatom_env_new_geometry(&nw, &nh, &na) &&
			    (nw != g_base_w || nh != g_base_h)) {
				if (!g_geom_follow)   /* a following core changes it with its aspect: no line per change */
				printf("diatom: geometry settled %dx%d -> %dx%d "
				       "at frame %ld\n",
				       g_base_w, g_base_h, nw, nh, frames);
				/* Reprinted in the SAME format as the load-time
				 * line so anything parsing that format sees the
				 * mode the game actually runs in by taking the
				 * last one. tools/corefacts.sh took the first and
				 * recorded Genesis as 256x192 at 1.5238 - twenty-
				 * nine frames of boot - which ADR-0018's display
				 * table was then computed from. */
				if (!g_geom_follow)
				printf("diatom: %dx%d (max %ux%u) aspect %.4f, "
				       "%.4f fps, %.0f Hz -> %d Hz\n",
				       nw, nh, av.geometry.max_width,
				       av.geometry.max_height, na,
				       av.timing.fps, av.timing.sample_rate,
				       g_caps.audio_rate);
				g_base_w      = nw;
				g_base_h      = nh;
				g_base_aspect = na;
				apply_display(g_mode, g_filter);
				locked_at = frames;
			}
		}

		if (!ff_hide) {
			uint64_t p0 = diatom_port_now_us();
#ifdef DIATOM_PORT_PACED
			paced = diatom_port_pace(pace_ok && g_ff_speed == 1);
#endif
#if defined(DIATOM_PORT_PACED) && defined(DIATOM_PORT_FRAMESKIP)
			/* Core time since the last present left, plus the blit, against
			 * the panel's period, on top of the debt already carried. */
			bool fs = fs_tol_us > 0 && paced && g_ff_speed == 1 && !g_rewind_active
			          && g_frame_fresh && fs_run < 2 && fs_exit
			          && pdebt_us + (double)(p0 - fs_exit) + pres_est_us - panel_us > fs_tol_us;
#else
			bool fs = fs_tol_us > 0 && g_ff_speed == 1 && !g_rewind_active && g_frame_fresh && fs_run < 2
			          && (double)p0 + pres_est_us - (next_us + frame_us) > fs_tol_us;
#endif

			if (fs) { fs_run++; skipped++; present_frame(false); }
			else {
				fs_run = 0;
				present_frame(g_frame_fresh);
#if defined(DIATOM_PORT_PACED) && defined(DIATOM_PORT_FRAMESKIP)
				if (g_frame_fresh && diatom_port_blit_us())
					pres_est_us += ((double)diatom_port_blit_us() - pres_est_us) * 0.1;
#else
				if (g_frame_fresh) pres_est_us += ((double)(diatom_port_now_us() - p0) - pres_est_us) * 0.1;
#endif
			}
#if defined(DIATOM_PORT_PACED) && defined(DIATOM_PORT_FRAMESKIP)
			{
				uint64_t e = diatom_port_now_us();
				double per = fs_exit ? (double)(e - fs_exit) : 0;
				/* A stall (menu, pause) is not debt. */
				if (per > 100000.0) pdebt_us = 0;
				else if (fs_exit) {
					pdebt_us += per - panel_us;
					if (pdebt_us < 0) pdebt_us = 0;
					/* Repaying a long debt would run the core flat out for
					 * seconds, faster than the sound device drains: the
					 * queue overflows and the game runs fast. Two frames is
					 * what the audio queue can take back; a scene that cannot
					 * hold speed plays slow rather than catching up. */
					if (pdebt_us > 2 * panel_us) pdebt_us = 2 * panel_us;
				}
				fs_exit = e;
			}
#endif
			g_stat[SLOT(g_mode, g_filter)].present_us
				+= diatom_port_now_us() - p0;
			g_stat[SLOT(g_mode, g_filter)].frames++;
#ifdef DIATOM_PORT_FF_SKIP
			if (g_ff_speed > 1) g_ff_shown_us = diatom_port_now_us();
#endif
		}

		/* Display switching lives after present, so the timing above covers
		 * exactly one combination's work. */
		/* The capture's serialize (3 ms on the Brick, every few frames) belongs in the slack after the frame is published,
		 * not in front of it: there it costs the next frame a fraction of a ms instead of this one a vsync. */
		if (vlock && g_frame_fresh && !g_rewind_active) diatom_rewind_capture(g_core);
		diatom_save_tick();

		if (diatom_proto_active()) {
			diatom_msg m;
			switch (diatom_proto_poll(&m, 0, true)) {
			case DIATOM_MSG_STOP: stop = true; g_stop_lazy = m.lazy; break;
			case DIATOM_MSG_FLUSH: diatom_save_now(); diatom_proto_send("FLUSHED"); break;
			case DIATOM_MSG_QUIT: stop = true; g_quit_requested = true; break;
			/* Consumed at the top of the next frame, beside the MENU press it
			 * stands in for - not here, because the menu takes the display and
			 * this is the middle of a frame that has already been presented. */
			case DIATOM_MSG_PAUSE: g_pause_requested = true; break;
			case DIATOM_MSG_SETIDLE:
				g_idle_after_ms = (unsigned)(m.count > 0 ? m.count : 0);
				g_idle_since_us = diatom_port_now_us();
				g_idle_said = false;
				break;
			case DIATOM_MSG_OPTIONS: diatom_options_emit(); break;
			case DIATOM_MSG_SETOPT:
				diatom_proto_send(diatom_options_set(m.key, m.value)
				                  ? "OPTSET\tkey=%s"
				                  : "ERROR\tcode=bad_option\tmsg=%s", m.key);
				break;
			/* Also honored while running, not only from the menu. ADR-0016
			 * puts slot CHOICE in the launcher's menu, but nothing about that
			 * requires the game to be paused to write a state. */
			/* `preview=`: the frame beside it, the core's last one, so a
			 * save made with the game running has a picture too - no pause
			 * to get one (plorpos-rgds.38). */
			case DIATOM_MSG_SAVE: {
				bool ok = diatom_state_save(g_core, m.path);

				if (ok && m.preview[0]) write_preview(m.preview);
				diatom_proto_send(ok ? "SAVED\tpath=%s"
				                     : "ERROR\tcode=save_failed\tmsg=%s", m.path);
				break;
			}
			case DIATOM_MSG_LOAD:
				g_ff_toggled = false;   /* off on a load (plorpos-73b) */
				diatom_proto_send(diatom_state_load(g_core, m.path)
				                  ? "LOADED\tpath=%s"
				                  : "ERROR\tcode=state_rejected\tmsg=%s", m.path);
				break;
			case DIATOM_MSG_RESET:
				diatom_disk_close(g_core);
				diatom_disk_settle(g_core);
				g_core->reset();
				/* Same reason as a state load, one step further: the game
				 * is back at the title screen and nothing in progress
				 * survived. */
				diatom_cheevos_runtime_reset();
				diatom_proto_send("RESETDONE");
				break;
			/* HANGUP is deliberately not a stop. ADR-0008 exists so a
			 * launcher that died cannot take a running game with it. */
			default: state_plane_msg(&m); break;
			}
		}

		levels_tick();
		audio_tick();

		buttons = diatom_port_input_state() | diatom_env_take_menu();
		idle_note_input(buttons != 0);

		/* Latched at whichever entry point began these frames - game start or
		 * menu resume - and narrowed here: a button the player has genuinely
		 * let go of becomes the game's again on its next real press. Tested
		 * against the raw pad state, so a button that is suppressed but still
		 * physically down stays latched. */
		held_at_entry &= buttons;

		/* The single writer. Both reasons to hide a button end up here,
		 * so neither can clear the other. */
		diatom_env_suppress(hotkey_chord(buttons, prev_buttons, sn) | held_at_entry);

		/* A screenshot that has reached the card, for the launcher to say so
		 * (it has the font). From here rather than the writer's thread:
		 * this is the thread that talks to the launcher. */
		{
			const char *shot;
			bool ok;

			if (shot_done(&ok, &shot))
				diatom_proto_send("SHOT\tpath=%s\tok=%d", shot, ok ? 1 : 0);
		}

		/* MENU is Diatom's own key and the ports no longer act on it, because
		 * what it means is host policy: standalone it ends the session, under
		 * the launcher it opens the launcher's menu. Edge-triggered, or holding
		 * it would re-enter the menu every frame.
		 *
		 * It acts on the RELEASE, and only for a tap: any other button pressed
		 * while it was down made it a chord (MENU is the default hotkey
		 * modifier, ADR-0038), and a chord is not a menu. */
		{
			const uint32_t menu_bit = DIATOM_BIT(DIATOM_BTN_MENU);
			uint32_t pressed = buttons & ~prev_buttons;

			/* Whatever the modifier (TortOS plorpos-46o.8): with another,
			 * a press-edge menu left a Menu hold nothing to be - no
			 * switcher in a game. */
			{
				/* Held alone 700 ms: the switcher (TortOS plorpos-gl5.4).
				 * Only where the port hands Menu over raw - the Brick, the
				 * GKD; the Rotate and H700 ports show it as a one-poll tap
				 * and time the hold themselves (diatom_port_take_switcher). */
				static uint64_t menu_down_us;

				if (pressed & menu_bit) menu_down_us = diatom_port_now_us();
				else if (menu_tap && (buttons & menu_bit) && !(buttons & ~menu_bit) &&
				         diatom_port_now_us() - menu_down_us >= DIATOM_SWITCHER_HOLD_US) {
					menu_tap = false;          /* and its release is nothing */
					g_menu_held_switcher = !g_hold_off;   /* off: no pause either */
				}
				if (pressed & menu_bit)
					menu_tap = !(pressed & ~menu_bit);
				else if ((buttons & menu_bit) && (pressed & ~menu_bit))
					menu_tap = false;
				menu_now = (prev_buttons & ~buttons & menu_bit) && menu_tap;
				/* Spent. Otherwise a MENU pressed in the launcher's menu to
				 * close it, still held as the game resumes, is released here
				 * as a second tap and reopens the menu. */
				if (menu_now) menu_tap = false;
			}
		}
		/* Menu held 700 ms: the switcher, which only a launcher has - and
		 * nothing when its Menu Hold is off (plorpos-bn9.21). The port's is
		 * taken either way, so an old one cannot fire later. */
		bool switcher_now = (diatom_port_take_switcher() || g_menu_held_switcher) &&
		                    diatom_proto_active() && !g_hold_off;

		g_menu_held_switcher = false;

		if (menu_now || switcher_now || take_pause_request()) {
			if (!diatom_proto_active()) {
				if (!g_host_menu) stop = true;
			} else {
				uint64_t pause_t0 = diatom_port_now_us();
				bool resumed;

				diatom_env_rumble_hold(true);   /* no buzz under the menu */
				resumed = menu_pause(sn, switcher_now && !menu_now);
				if (resumed) diatom_env_rumble_hold(false);

				/* The summary line divides frames by wall clock, and an open
				 * menu produces no frames, so without this a long menu reads
				 * as the core having run slow. Measured on device: "364
				 * frames in 25.20s = 14.44 fps" was six seconds of play and
				 * nineteen of menu. Pacing already rebases next_us below for
				 * the same reason; the summary was simply never told. */
				paused_us += diatom_port_now_us() - pause_t0;

				if (!resumed) {
					stop = true;
				} else {
					/* The clock ran on while the menu was open. Without this the
					 * loop believes it is thousands of frames late and spends the
					 * next second catching up. */
					next_us = (double)diatom_port_now_us();
					q_live = false;   /* a pause may have released the codec */

					/* Re-read input and treat it as already-seen, so MENU must be
					 * RELEASED before it can open the menu again.
					 *
					 * Clearing prev_buttons instead looks equivalent and is not:
					 * the pause happens the instant the key goes down, so a finger
					 * is still on it when the launcher resumes, and the next frame
					 * reads that as a fresh press. Measured with a human 2026-08-25
					 * - one press produced two menus. */
					diatom_port_input_poll();
					prev_buttons = diatom_port_input_state();

					/* prev_buttons covers everything edge-triggered, which is
					 * every consumer except the one that matters: the core reads
					 * the LEVEL, in cb_input_state. So choosing Continue with A
					 * put an A into the game - a stray jump on every dismissal.
					 *
					 * menu_pause blocks in proto_poll and never polls the pad, so
					 * the whole menu session's events queue up and land in one
					 * drain here. Nothing in that batch was aimed at the game.
					 *
					 * Suppressed until RELEASE rather than until the next press,
					 * and deliberately not narrowed to buttons that went down
					 * while paused. That narrowing looks more precise and has a
					 * hole: release A during the menu, press it again to choose
					 * Continue, and it was held before the menu too, so it would
					 * not be caught. Holding a direction across a menu is the cost,
					 * and it self-corrects on the next press.
					 *
					 * Set here as well as at the top of the loop because `continue`
					 * goes straight to retro_run - recording the latch without
					 * applying it would leak the button on exactly the frame this
					 * exists to protect. */
					held_at_entry = prev_buttons;
					diatom_env_suppress(held_at_entry);
					continue;
				}
			}
		}
		/* A quit from the menu lands here after the pause drained and
		 * released the queue: sampling it would record an empty buffer as the
		 * session's minimum and pin rate control at full deviation, neither of
		 * which happened during play. */
		if (stop) break;
		prev_buttons = buttons;

		{
			size_t q = diatom_port_audio_queued();

			/* Empty until the codec opens - on the h700 a handover thread
			 * opens it some 250 ms after a start or Continue - and then
			 * drained to nothing by its first period while the loop is still
			 * filling it: measured 810 -> 0 at frame 17. Neither says
			 * anything about underrun margin in play, so the minimum counts
			 * from the first time the queue reaches its target. */
			if (q >= (size_t)(g_caps.audio_buffer_frames / 2)) q_live = true;
			if (q_live && q < q_min) q_min = q;
			if (q > q_max) q_max = q;
		}
		/* Locked to the panel: the loop runs at the panel's rate, which the port measures; rate control is told its ratio
		 * to the core's, instead of learning it over a minute. (Not the loop's own rate over a short window: one repeated
		 * frame moves that by 1%.) */
		{
			double hz = vlock ? diatom_port_panel_hz() : 0.0;

			diatom_audio_set_feedforward(hz > 30.0 ? (1e6 / frame_us > 0 ? hz / (1e6 / frame_us) - 1.0 : 0.0) : 0.0);
		}
		diatom_audio_sync();

		/* BEGIN PolyForm-Noncommercial-1.0.0 - NextUI-derived: the fast-forward deadline, NextUI's setFastForward/limitFF. See NOTICE. */
		/* Fast-forward: a shorter deadline, not fewer frames - ported from
		 * NextUI's setFastForward/limitFF, which computes exactly this
		 * ratio (ff_frame_time = 1e6/(fps*(max_ff_speed+1))) against SDL_Delay
		 * rather than this loop's absolute-schedule nanosleep. Recomputed
		 * every iteration rather than once before the loop, unlike frame_us
		 * itself, because g_ff_speed can change mid-session via SETSPEED. */
		{
			double target_us = frame_us / g_ff_speed;
		/* END PolyForm-Noncommercial-1.0.0 */

			if (vlock) {
				double pu = diatom_port_panel_hz() > 0 ? 1e6 / diatom_port_panel_hz() : 0;
				double late;

				/* A dupe frame (no new picture: pcsx_rearmed sends one every other frame in a 30 fps game) hands
				 * the port nothing to wait for, and the fresh frame after it finds the flip thread idle, so neither
				 * waits for the panel: PS1 on the Flip ran 66 iterations a second locked and overflowed the audio.
				 * Every locked iteration therefore keeps to the panel's clock: one period per core run (two after a
				 * catch-up run). Only a dupe and the fresh frame after it sleep to that clock: a core that always draws
				 * is held by the port's wait as before (sleeping its quick frames cost Star Fox 1% and made Super Mario
				 * World slip), and its lead over the clock is capped at a period so a real slip still counts.
				 * Behind it, the time is owed, and a whole period owed buys one catch-up run (the old rule, a run per
				 * slipped iteration, counted a late-early pair of 25 + 15 ms as a whole frame and ran PS1 62 times a
				 * second). An early iteration pays debt back first; at most a period and a half is ever owed. */
				diatom_port_vsync_wait();   /* a dupe: returns at once, but the port's slip window counts it */
				now = diatom_port_now_us();
				if (pu <= 0) lk_grid = 0;
				else if (lk_grid == 0) lk_grid = (double)now;
				else {
					lk_grid += pu * (lk_extra ? 2 : 1);
					late = (double)now - lk_grid;
					if (late > 0) {
						lk_owed = fmin(lk_owed + late, pu * 1.5);
						lk_grid = (double)now;
					} else {
						double pay = fmin(lk_owed, -late);

						lk_owed -= pay;
						lk_grid -= pay;
#ifndef DIATOM_PORT_DUPE_VSYNC   /* the Flip's port waits a vsync for a dupe as for a picture: no sleep (plorpos-f1p.96) */
						if (!g_frame_fresh || lk_dupe) {
							double d = lk_grid - (double)now;
							struct timespec ts = { (time_t)(d / 1e6), (long)(fmod(d, 1e6) * 1000.0) };

							nanosleep(&ts, NULL);
						} else
#endif
						if (lk_grid > (double)now + pu) {
							lk_grid = (double)now + pu;
						}
					}
				}
				catch_up = pu > 0 && lk_owed >= pu;
				if (catch_up) lk_owed -= pu;
				lk_dupe = !g_frame_fresh;
			} else {
				lk_grid = 0;
			}
			lk_extra = false;
			next_us += target_us;
			now = diatom_port_now_us();
#ifdef DIATOM_PORT_PACED
			/* The panel is the clock: present has just waited for it, so
			 * neither sleep (that phase can miss the next refresh) nor count
			 * being behind (always, by the panel's shortfall) as a stall.
			 * Rate control follows the panel's rate instead.
			 *
			 * Except on a dupe frame (no new picture: pcsx_rearmed sends one
			 * every other frame in a 30 fps game). Present has nothing to
			 * show and returns at once, and the fresh frame after it finds
			 * the flip thread idle, so neither waits: PS1 on the H700 ran at
			 * 2x (plorpos-8ah). Those two sleep to one panel period after
			 * the previous iteration, as the vsync lock does (f1p.81). */
			if (paced) {
				uint64_t mark = now;   /* the next due time counts from here */

				if ((!g_frame_fresh || pc_dupe) && pc_last) {
					double due = (double)pc_last + 1e6 / diatom_port_refresh_hz();

					if (due > (double)now) {
						double d = due - (double)now;
						struct timespec ts = { (time_t)(d / 1e6), (long)(fmod(d, 1e6) * 1000.0) };

						nanosleep(&ts, NULL);
						now = diatom_port_now_us();
						/* From the due time, not the wakeup: nanosleep's
						 * ~0.1 ms overshoot per sleep ran PS1 0.6% slow. */
						mark = (uint64_t)due;
#ifdef DIATOM_PORT_FRAMESKIP
						/* The wait for the panel, as present's own: not core
						 * time the frame-skip rule should count as late. */
						if (fs_exit) fs_exit = now;
#endif
					}
				}
				pc_dupe = !g_frame_fresh;
				pc_last = mark;
				next_us = (double)now;
			} else {
				pc_last = 0;
				pc_dupe = false;
			}
#endif
			/* A port that waits for the panel in present (the Brick's vsync lock): that wait is the clock, as above. */
			if (vlock) next_us = (double)now;

			if (next_us > (double)now) {
				struct timespec ts;
				double d = next_us - (double)now;
				ts.tv_sec  = (time_t)(d / 1000000.0);
				ts.tv_nsec = (long)(fmod(d, 1000000.0) * 1000.0);
				nanosleep(&ts, NULL);
			} else if ((double)now - next_us > target_us * 4.0) {
				/* More than four frames behind. Something stalled - the
				 * scheduler, a page fault, a slow core - and trying to catch
				 * up would just run fast for a while, which looks worse than
				 * dropping the debt. Counted, because a loop that resyncs
				 * often is a loop that is lying about its frame rate. */
				next_us = (double)now;
				resyncs++;
				g_stat[SLOT(g_mode, g_filter)].resyncs++;
			}
			/* Otherwise keep the debt and let the next short sleep repay it. */
		}
	}

	(void)diatom_port_vsync_lock(false);   /* the resident outlives the game: hand the CPU governor back */

	/* Read the clock before the capture: converting and writing a full-screen
	 * BMP costs hundreds of milliseconds, and it happens after the last frame.
	 * Measured on the Brick: leaving it inside the timed span understated a
	 * perfectly paced 59.73fps loop as 58.1 - a measurement bug wearing the
	 * costume of a pacing bug. The exit saves below are the same cost by
	 * another name: ActRaiser's 826 KB state took 0.58s, read as 59.53 for a
	 * 60.10 loop. */
	const uint64_t t_end = diatom_port_now_us();
	diatom_env_core_log_flush();
	log_guard_end();

	if (g_terminate)
		printf("diatom: terminated by signal; saving\n");

	/* Both paths, and in this order: the game's own save first, because losing
	 * it is a defect, then the state, which is a convenience. */
	diatom_env_rumble_end();
	diatom_save_shutdown();
	if (sn->state_exit) {
		if (g_stop_lazy && !g_terminate) diatom_state_save_lazy(g_core, sn->state_exit);
		else diatom_state_save(g_core, sn->state_exit);
	}
	diatom_rewind_stats(&rw_stat);   /* for the summary, before the ring goes */
	diatom_rewind_shutdown();
	if (g_ff_quieted_us) { diatom_audio_quiet(false); g_ff_quieted_us = false; }

	/* The frame the player was looking at, for the launcher's card - written
	 * with the exit state so a card that shows a preview always has a state
	 * to resume, and announced before EXIT so it is on disk before the
	 * launcher redraws. ADR-0024. */
	if (sn->preview && write_preview(sn->preview))
		diatom_proto_send("PREVIEW\tpath=%s", sn->preview);

	shot_wait();     /* a screenshot still being written is on the card first */
	{
		if (sn->shot)
			printf("diatom: capture %s: %s\n", sn->shot,
			       shot_capture_bmp(sn->shot) ? "ok" : "FAILED");

		uint64_t span = t_end - t_start;
		double secs = (span > paused_us ? span - paused_us : 0) / 1000000.0;

		double target = av.timing.fps;
#ifdef DIATOM_PORT_PACED
		/* Paced play runs at the panel's rate on purpose; the core's own
		 * figure would make every paced run read as slow. */
		if (pace_ok) target = diatom_port_refresh_hz();
#endif
		printf("diatom: %ld frames in %.2fs = %.2f fps (target %.4f%s)\n",
		       frames, secs, secs > 0 ? frames / secs : 0.0, target,
		       target != av.timing.fps ? ", paced by the panel" : "");
		/* Stated rather than silently subtracted, so the line cannot be read
		 * as wall clock by anyone who does not know it is not. */
		if (paused_us)
			printf("diatom: %.2fs paused, excluded from the rate above\n",
			       paused_us / 1000000.0);
		printf("diatom: %ld geometry change(s), last rect %dx%d at %d,%d\n",
		       geom_changes, g_dst.w, g_dst.h, g_dst.x, g_dst.y);
		printf("diatom: %ld resync(s)\n", resyncs);
		if (skipped) printf("diatom: %ld frame(s) not presented to keep time\n", skipped);
#ifdef DIATOM_PORT_FRAMESKIP
		if (cskipped) printf("diatom: %ld frame(s) the core was told to skip drawing\n", cskipped);
#endif
		{
			const diatom_rewind_stat rs = rw_stat;

			printf("diatom: rewind every %u: %zu entries (%.1fs hold), %zu KB of %u MB;"
			       " %lu captures, %lu skipped, serialize avg %.2f max %.2f ms\n",
			       rs.every, rs.entries, rs.entries / 60.0, rs.bytes / 1024,
			       (unsigned)(rs.budget >> 20), rs.captures,
			       rs.dropped, rs.serialize_avg_us / 1000.0,
			       rs.serialize_max_us / 1000.0);
		}
		printf("diatom: per display mode:\n");
		for (i = 0; i < diatom_mode_count; i++) {
			report_slot(i, DIATOM_FILTER_NEAREST);
			report_slot(i, DIATOM_FILTER_SHARP);
			report_slot(i, DIATOM_FILTER_LINEAR);
		}
		printf("diatom: audio dropped %llu frame(s)\n",
		       (unsigned long long)diatom_audio_dropped());
		if (diatom_audio_dropped() || diatom_audio_ff_discarded()) {   /* by what the loop was doing (lock/rewind/ff/catch-up bits) */
			unsigned m;

			printf("diatom: audio dropped by state:");
			for (m = 0; m < 16; m++)
				if (diatom_audio_dropped_in(m))
					printf(" %s%s%s%s%s=%llu", m & DIATOM_AUDIO_ST_LOCK ? "lock" : "free", m & DIATOM_AUDIO_ST_REWIND ? "+rewind" : "",
					       m & DIATOM_AUDIO_ST_FF ? "+ff" : "", m & DIATOM_AUDIO_ST_CATCHUP ? "+catchup" : "",
					       "", (unsigned long long)diatom_audio_dropped_in(m));
			printf("; fast-forward audio not queued %llu\n", (unsigned long long)diatom_audio_ff_discarded());
		}
		printf("diatom: audio IN  peak %d rms %.0f, %llu of %llu non-zero\n",
		       diatom_audio_in_peak(), diatom_audio_in_rms(),
		       (unsigned long long)diatom_audio_in_nonzero(),
		       (unsigned long long)diatom_audio_in_samples());
		printf("diatom: audio OUT peak %d rms %.0f (%.1f%% fs), "
		       "%llu of %llu samples non-zero\n",
		       diatom_audio_peak(), diatom_audio_rms(), diatom_audio_peak() * 100.0 / 32767.0,
		       (unsigned long long)diatom_audio_nonzero(),
		       (unsigned long long)diatom_audio_samples());
		printf("diatom: audio quiet for %llu frame(s), fades included\n",
		       (unsigned long long)diatom_audio_quiet_frames());
		printf("diatom: audio queued min %zu max %zu final %zu, target %d, capacity %d\n",
		       q_min == (size_t)-1 ? 0 : q_min, q_max,
		       diatom_port_audio_queued(),
		       g_caps.audio_buffer_frames / 2, g_caps.audio_buffer_frames);
		printf("diatom: rate control drift %+.3f%% (max %+.3f%%)\n",
		       diatom_audio_ratio_drift() * 100.0, 0.5);
	}

	diatom_core_stop(g_core);
	/* No dlclose. Ever. ADR-0006. */

	/* Stop presenting BEFORE saying so. The launcher begins drawing the moment
	 * it reads EXIT, and until this call returned the flip thread could still
	 * have a pan in flight - two processes driving one framebuffer, which
	 * measured from the launcher side as a boundary sweeping down the panel
	 * over several frames. Not a wedge, because the window is milliseconds,
	 * but the contract below is only true once this has returned.
	 *
	 * BLANK, and the asymmetry with the pause above is the whole point. This
	 * park replaces whatever is on glass, and at an exit that is often the
	 * launcher's own in-game menu - the player quit from it. Parking the last
	 * frame there showed a bare game frame, without the menu, for the few tens
	 * of milliseconds before the shelf faded up: a flash on quit and never on
	 * opening the menu, which is exactly the asymmetry that identified it. The
	 * launcher fades up from black, so black is the state it is about to
	 * assume anyway. */
	diatom_port_content_fps(0.0);
	diatom_port_present_stop(DIATOM_PARK_BLANK);

	/* The game ran and stopped, which is EXIT rather than ERROR whatever the
	 * reason. The launcher may take the display back now.
	 *
	 * Always `user`, and that is not a placeholder. Every way of arriving here
	 * is someone deciding to stop: STOP or QUIT from the launcher, MENU when
	 * standalone, a closed window, or SIGTERM - which on the Brick is the power
	 * button, so still the player. The other two reasons ADR-0009 lists are
	 * produced elsewhere: `crash` by the handler above, since a crash never
	 * reaches this line, and `error` by nothing yet - there is no post-RUNNING
	 * failure Diatom can currently detect that is not a crash. */
	diatom_proto_send("EXIT\treason=user");
	return 0;
}

/* The phase belongs out here, not inside, so that an early return added later
 * cannot forget to clear it and leave the crash handler reporting on a game
 * that is no longer in flight. There are six such returns already. */
#ifdef DIATOM_RECYCLE_ANON_KB
/* plorpos-f1p.45. A resident never unloads a core (ADR-0006), and a core's
 * .bss pages stay resident after its game ends: snes9x2010 keeps 10 MB of
 * them, which no malloc_trim can return. The next big core (PS1, 24 MB) then
 * lands on top and the resident is OOM-killed on a 101 MB device. Cores run
 * retro_init once and are never deinitialised, so zeroing that bss is not
 * safe either; a fresh process is. Checked between games, after EXIT, so it
 * costs the player nothing: the launcher reconnects to the new resident on
 * its next launch, as it does after any restart. */
static long self_anon_kb(void)
{
	char line[128];
	long kb = -1;
	FILE *f = fopen("/proc/self/status", "r");

	if (!f) return -1;
	while (fgets(line, sizeof line, f))
		if (sscanf(line, "RssAnon: %ld kB", &kb) == 1) break;
	fclose(f);
	return kb;
}
static bool g_recycle;
#endif

static int run_session(const diatom_session *sn)
{
	int rc;

	g_phase = PHASE_LOADING;
	rc = run_session_inner(sn);
	g_phase = PHASE_IDLE;
#ifdef __GLIBC__
	/* Hand the session's freed memory - the rewind ring above all - back to
	 * the system. Resident, Diatom would otherwise keep a large ring's worth
	 * of free heap between games: once glibc has raised its mmap threshold,
	 * snapshots land on the heap, and a hole in the middle of it is never
	 * returned. Only free pages go; the cores stay loaded (ADR-0006). Here,
	 * after EXIT, the launcher already has the screen, so it costs the
	 * player nothing. */
	malloc_trim(0);
#endif
	return rc;
}

int main(int argc, char **argv)
{
	const char *core_path = NULL, *rom_path = NULL, *shot_path = NULL;
	/* ADR-0014: stretch by default, judged on the panel. A handheld's screen
	 * is its whole interface, and full use of it beat both the letterbox and
	 * the crop. nearest because sharp earned nothing visible at these factors
	 * and is the only thing that has made this loop miss a frame. */
	const char *display = "stretch", *filter = "nearest";
	const char *state_load = NULL, *state_exit = NULL, *firmware = NULL, *tap = NULL;
	const char *shots = NULL;
	const char *preview_path = NULL, *cheevos_path = NULL;
	const char *sock = getenv("DIATOM_SOCKET");
	const char *cores_dir = NULL, *shader = NULL;
	bool list_options = false;
	diatom_filter start_filter;
	long limit = 0;
	int i, start_mode = -1, console = 0, disc = -1;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--core") && i + 1 < argc) core_path = argv[++i];
		else if (!strcmp(argv[i], "--rom") && i + 1 < argc) rom_path = argv[++i];
		else if (!strcmp(argv[i], "--system") && i + 1 < argc) g_policy.system_dir = argv[++i];
		else if (!strcmp(argv[i], "--save") && i + 1 < argc) g_policy.save_dir = argv[++i];
		else if (!strcmp(argv[i], "--frames") && i + 1 < argc) limit = strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--shot") && i + 1 < argc) shot_path = argv[++i];
		else if (!strcmp(argv[i], "--display") && i + 1 < argc) display = argv[++i];
		else if (!strcmp(argv[i], "--filter") && i + 1 < argc) filter = argv[++i];
		else if (!strcmp(argv[i], "--shader") && i + 1 < argc) shader = argv[++i];
		else if (!strcmp(argv[i], "--load-state") && i + 1 < argc) state_load = argv[++i];
		else if (!strcmp(argv[i], "--state-on-exit") && i + 1 < argc) state_exit = argv[++i];
		else if (!strcmp(argv[i], "--preview-on-exit") && i + 1 < argc) preview_path = argv[++i];
		else if (!strcmp(argv[i], "--shots") && i + 1 < argc) shots = argv[++i];
		else if (!strcmp(argv[i], "--firmware") && i + 1 < argc) firmware = argv[++i];
		/* ADR-0026. Present on the command line as well as the protocol so a
		 * set can be exercised on the desktop with no launcher at all, which
		 * is how anything here gets debugged. */
		else if (!strcmp(argv[i], "--cheevos") && i + 1 < argc) cheevos_path = argv[++i];
		else if (!strcmp(argv[i], "--console") && i + 1 < argc)
			console = (int)strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--disc") && i + 1 < argc)
			disc = (int)strtol(argv[++i], NULL, 10);
		else if (!strcmp(argv[i], "--tap-audio") && i + 1 < argc) tap = argv[++i];
		else if (!strcmp(argv[i], "--socket") && i + 1 < argc) sock = argv[++i];
		else if (!strcmp(argv[i], "--cores") && i + 1 < argc) cores_dir = argv[++i];
		else if (!strcmp(argv[i], "--list-options")) list_options = true;
		else if (!strcmp(argv[i], "--host-menu")) g_host_menu = true;
		else if (!strcmp(argv[i], "--core-option") && i + 1 < argc) {
			/* Recorded now, applied when the core declares its options - the
			 * command line is parsed long before retro_set_environment runs. */
			char *kv = argv[++i], *eq = strchr(kv, '=');
			if (!eq) { fprintf(stderr, "diatom: --core-option wants key=value\n"); return 1; }
			*eq = '\0';
			diatom_options_set(kv, eq + 1);
			*eq = '=';
		}
		else { usage(); return 1; }
	}
	/* A core is required standalone, but under the protocol it arrives with
	 * each RUN, so its absence is not an error at startup. */
	if (!core_path && !sock) { usage(); return 1; }

	for (i = 0; i < diatom_mode_count; i++)
		if (!strcmp(display, diatom_modes[i].name)) start_mode = i;
	if (start_mode < 0) {
		fprintf(stderr, "diatom: unknown display mode '%s'\n", display);
		usage();
		return 1;
	}
	if (!filter_parse(filter, &start_filter)) {
		fprintf(stderr, "diatom: unknown filter '%s'\n", filter);
		usage();
		return 1;
	}

	/* Reflect the process default in the live state, AFTER both are parsed.
	 *
	 * g_mode is a static and defaults to 0, which is diatom_modes[0] -
	 * `integer`. The real default is `stretch`, and it was only ever applied
	 * once a session started. Harmless while nothing could ask; ADR-0022 lets
	 * a launcher query DISPLAY on an idle Diatom, and it answered
	 * `mode=integer` for a frontend that would have used `stretch`. Caught on
	 * hardware 2026-08-26 by asking with no game loaded. */
	g_mode   = start_mode;
	g_filter = start_filter;

	if (!g_policy.system_dir) g_policy.system_dir = ".";
	if (!g_policy.save_dir)   g_policy.save_dir   = ".";
	g_save_default = g_policy.save_dir;
	g_policy.pixfmt = DIATOM_PIX_RGB565;   /* libretro's default is 0RGB1555,
	                                          which Diatom refuses; every core
	                                          measured picked RGB565 anyway */

	/* Line-buffered, so a crash cannot swallow the log that explains it.
	 * Redirected to a file stdout is block-buffered, and the crash runs on
	 * 2026-08-25 lost everything since the last 4 KB boundary - including the
	 * warmup line, which made a session look like it had never got that far.
	 * Costs one write per line, and Diatom prints tens of lines per session,
	 * not per frame. */
	setvbuf(stdout, NULL, _IOLBF, 0);

	if (!diatom_port_init(&g_caps)) {
		fprintf(stderr, "diatom: port init failed\n");
		return 2;
	}
	if (shader) {
		char err[512] = "";

		if (!shader_apply(shader, "nearest", err, sizeof err)) {
			fprintf(stderr, "diatom: --shader: %s\n", err);
			return 2;
		}
	}

	/* Once for the life of the process, not per session: the first thing a
	 * session does is dlopen and start a core, and a core that dies there is
	 * exactly the case worth reporting. */
	install_crash_handlers();

	if (tap) {
		char a[512], b[512];
		snprintf(a, sizeof a, "%s.in.raw",  tap);
		snprintf(b, sizeof b, "%s.out.raw", tap);
		diatom_audio_tap(a, b);
	}

	/* Two modes, and standalone is the primary one - designing for a program
	 * that stands alone is a stricter test than designing for one embedder.
	 *
	 * The socket mode is what makes launches fast: the process outlives the
	 * game, so SDL init and every core dlopen are paid once at boot rather
	 * than per launch. Measured: ~35 ms warm against 625-750 ms cold. */
	if (sock) {
		if (!diatom_proto_listen(sock)) return 5;
		/* AFTER listening, not before. Mapping first delayed the socket by
		 * the best part of 400ms, and the launcher probes early: it found no
		 * socket, fell back to running the game standalone, and every launch
		 * paid a dlopen the premap existed to avoid.
		 *
		 * And on a thread, not in line. A connection arriving during the
		 * mapping waited in the backlog, which was thought to cost the
		 * launcher nothing - but its connect waits for READY, and READY only
		 * went out once every core was mapped. Measured on the GKD Pixel 2
		 * 2026-10-02: the launcher's first frame waited about 280 ms on it,
		 * hidden until then behind a 350 ms input grace of its own. */
#if !defined(DIATOM_NO_PREMAP)
		if (cores_dir) {
			pthread_t premap;

			if (pthread_create(&premap, NULL, premap_cores, (void *)cores_dir) == 0)
				pthread_detach(premap);
			else
				premap_cores((void *)cores_dir);
		}
#else
		(void)cores_dir;
#endif
		/* DIATOM_NO_PREMAP (the Miyoo Flip, 101 MB): cores map on their first
		 * RUN instead - the first launch of each pays its dlopen, and memory
		 * holds only the cores actually played (TortOS plorpos-f1p.14). */
		terminate_init();

		while (!g_quit_requested && !g_terminate
#ifdef DIATOM_RECYCLE_ANON_KB
		       && !g_recycle
#endif
		       ) {
			diatom_msg m;
			diatom_session sn;

			/* Idle: block. Nothing is on screen, so there is nothing to
			 * pace and no reason to spin. */
			switch (diatom_proto_poll(&m, -1, false)) {
			case DIATOM_MSG_RUN:     break;
			case DIATOM_MSG_OPTIONS: diatom_options_emit(); continue;
			case DIATOM_MSG_SETOPT:  diatom_options_set(m.key, m.value); continue;
			/* QUIT was falling through to `continue` here, so an IDLE Diatom
			 * ignored it and only a running one could be shut down - the exact
			 * opposite of what a launcher needs, since between games is when it
			 * would ask. Found 2026-08-25 while testing the crash paths: every
			 * run ended on the watchdog's SIGKILL rather than on QUIT. */
			case DIATOM_MSG_QUIT:    g_quit_requested = true; continue;
			case DIATOM_MSG_FLUSH:   diatom_proto_send("FLUSHED"); continue;
			default:                 state_plane_msg(&m); continue;
			}
			if (!m.core[0]) {
				diatom_proto_send("ERROR\tcode=core_missing\tmsg=no core given");
				continue;
			}

			memset(&sn, 0, sizeof sn);
			sn.core     = m.core;
			sn.rom      = m.rom[0] ? m.rom : NULL;
			sn.firmware = m.firmware[0] ? m.firmware : NULL;
			/* ADR-0024: the launcher owns where things persist and says so
			 * per game. resume is load-if-exists - a missing state is a
			 * fresh start, not an error, which is what makes it safe to
			 * pass unconditionally. */
			sn.state_load = m.resume[0]     ? m.resume     : NULL;
			sn.state_exit = m.exit_state[0] ? m.exit_state : NULL;
			/* The save dir too, per game - the .srm and what a core is told
			 * by GET_SAVE_DIRECTORY - so a launcher can keep each system's
			 * saves apart (plorpos-aev). Absent, it is --save, as before. */
			snprintf(g_run_save, sizeof g_run_save, "%s",
			         m.save[0] ? m.save : g_save_default);
			g_policy.save_dir = g_run_save;
			sn.preview    = m.preview[0]    ? m.preview    : NULL;
			sn.exit_preview = m.exit_preview[0] ? m.exit_preview : NULL;
			sn.shots      = m.shots[0]      ? m.shots      : NULL;
			sn.cheevos    = m.cheevos[0]    ? m.cheevos    : NULL;
			sn.console    = m.console;
			sn.disc       = m.disc;
			sn.mode   = start_mode;
			sn.filter = start_filter;
			/* The game's own mode from its first frame. Sent after RUN, as
			 * SETDISPLAY, it arrived only after the warmup had put three
			 * frames on the panel in this one - a GBA set to Aspect or a
			 * DS layout flashed full-screen on every launch (TortOS,
			 * 2026-10-25). Unknown or absent: the start mode, as before. */
			for (int k = 0; m.dmode[0] && k < diatom_mode_count; k++)
				if (!strcmp(diatom_modes[k].name, m.dmode)) { sn.mode = k; break; }
			/* Its filter too (ADR-9001); unknown or absent, the start filter. */
			if (m.dfilter[0]) filter_parse(m.dfilter, &sn.filter);
			/* Its fill the same way, for the same first frames; unknown or
			 * absent keeps the last. */
			{
				diatom_fill f;

				if (fill_parse(m.dfill, &f)) set_fill(f);
			}
			run_session(&sn);   /* its own ERROR/EXIT is the report */

			/* The options the launcher sent were for THAT game. Cores are
			 * resident and several systems share one, so a value left
			 * standing reaches the next game through the same core. */
			diatom_options_clear_pending();
#ifdef DIATOM_RECYCLE_ANON_KB
			{
				long kb = self_anon_kb();

				if (kb > DIATOM_RECYCLE_ANON_KB) {
					fprintf(stderr, "diatom: recycle, %ld kB anon retained after the game\n", kb);
					g_recycle = true;
				}
			}
#endif
		}
		diatom_proto_close();
	} else {
		/* Named, not positional. A positional list mis-assigns silently the
		 * moment a field is added in the middle, and this one has grown
		 * three times. */
		diatom_session sn = {
			.core = core_path, .rom = rom_path, .shot = shot_path,
			.state_load = state_load, .state_exit = state_exit,
			.preview = preview_path, .firmware = firmware, .shots = shots,
			.cheevos = cheevos_path, .console = console, .disc = disc,
			.limit = limit, .mode = start_mode, .filter = start_filter,
			.list_only = list_options,
		};
		int rc = run_session(&sn);
		if (rc) return rc;
	}
	diatom_state_wait();   /* a deferred exit state is on the card before we go */
	diatom_audio_tap_close();
	diatom_port_shutdown();
	free(g_frame);
#ifdef DIATOM_RECYCLE_ANON_KB
	if (g_recycle) {
		/* The resolved path, not /proc/self/exe: exec'd through that link the
		 * process is named "exe", and `pidof diatom` (launch.sh) loses it. */
		char exe[1024];
		ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);

		if (n > 0) {
			exe[n] = '\0';
			execv(exe, argv);
		}
		fprintf(stderr, "diatom: recycle exec failed: %s\n", strerror(errno));
	}
#endif
	return 0;
}
