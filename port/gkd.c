/* SPDX-License-Identifier: MIT */
/* GKD 350H Ultra (RK3576S) port, on vendor ROCKNIX.
 *
 * Started from port/desktop.c rather than port/brick.c: ROCKNIX runs a sway
 * session, so the display path is an SDL2 Wayland window like any desktop,
 * not raw fbdev. SDL2 is the device's own 2.32.6 (a GLES-only build) via
 * sysroot/gkd - tools/fetch-gkd-sysroot.sh. Audio is SDL's pulseaudio driver
 * talking to PipeWire.
 *
 * Input is read from evdev directly, NOT through SDL's joystick layer:
 *
 *   - the map below is then the codes measured on the device, with no SDL
 *     index derivation in between (the Brick's table had to be verified
 *     press by press for exactly that reason);
 *   - the volume keys live on a separate device (gpio-keys), which under
 *     Wayland SDL would only see as keyboard events while focused.
 *
 * Needs the session's environment to run standalone:
 *
 *   XDG_RUNTIME_DIR=/var/run/0-runtime-dir WAYLAND_DISPLAY=wayland-1 \
 *     ./diatom --core X.so --rom game
 *
 * PORT=rotate builds this file too (DIATOM_PORT_ROTATE): the Anbernic RG
 * Rotate under Armbian runs the same kind of session - sway, PipeWire - so
 * only its input names, button map, Menu-as-modifier and backlight ladder
 * differ, and those are marked. sway turns the output with the swivel, so
 * nothing here rotates (TortOS sd/rotate/sway.conf).
 *
 * This file does not include libretro.h and must never need to.
 */
#include <SDL.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#if defined(DIATOM_PORT_ROTATE)
#include <alsa/asoundlib.h>
#endif
#include <pthread.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <spawn.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

#include "diatom_port.h"
#include "gkd_gl.h"
#include "port_clock.h"
#include "port_ff.h"     /* the vibration motor (TortOS plorpos-5tm.4) */

#define AUDIO_RATE 48000
/* Capacity in FRAMES (one frame = two int16 samples). 4096 at 48kHz is ~85ms,
 * with rate control aiming to hold it near half that. */
#define AUDIO_BUFFER_FRAMES 4096
#define AUDIO_FRAME_BYTES   (2 * (int)sizeof(int16_t))

static SDL_Window   *g_window;
/* Our own GLES context rather than SDL_Renderer, which was GLES2 under the
 * hood anyway but cannot run a shader (plorpos-gkd.72). gkd_gl.c draws. */
static SDL_GLContext g_gl;
static int           g_sw, g_sh;
/* The last frame's size and where it went, for the log and for capture. */
static int           g_tex_w, g_tex_h;
static diatom_pixfmt g_tex_fmt;
static diatom_rect   g_last_dst;
static bool          g_last_linear;
static SDL_AudioDeviceID g_audio;
static bool          g_quit;
static uint32_t      g_buttons;
static int           g_pad_fd = -1, g_keys_fd = -1;
/* Home held, from the pad: it turns the volume keys into brightness keys. */
static bool          g_home;   /* the brightness modifier held: Home, the Rotate's Menu */
#if defined(DIATOM_PORT_ROTATE)
#define PAD_NAME  "gpio-keys-gamepad"
#define KEYS_NAME "gpio-keys-system"   /* volume, POWER, the swivel */
#define HOME_CODE BTN_MODE
static bool g_menu_sent, g_menu_spent, g_menu_pulse;
/* When Menu went down, and a hold of DIATOM_SWITCHER_HOLD_US waiting to be
 * taken - the Rotate's Menu is the modifier, so alone it is otherwise only
 * a tap on release. */
static uint64_t g_menu_t0_us;
static bool g_switcher;
#elif defined(DIATOM_PORT_RGDS)
/* The Anbernic RG DS on ROCKNIX (TortOS plorpos-rgds): the GKD's session, so
 * this file. Its buttons and sticks are held by ROCKNIX's InputPlumber, which
 * shows them as one virtual DualSense - the GKD's button codes, the d-pad as
 * a hat, the stick 0..255 around 128 (pad_read). The volume keys are their
 * own node. L2 and R2 come as its analog triggers. */
#define PAD_NAME  "Sony Interactive Entertainment DualSense Wireless Controller"
#define KEYS_NAME "gpio-keys-volume"
#define HOME_CODE BTN_TRIGGER_HAPPY1
/* Home/Back is not on the pad: InputPlumber's map sends it as F1 on its
 * virtual keyboard (home_read). The Anbernic key is the pad's BTN_MODE. */
#define HOME_NAME "InputPlumber Keyboard"
static int g_home_fd = -1;
/* The Anbernic key (the pad's BTN_MODE) is Menu and, held, the top panel's
 * brightness modifier with the volume keys (Home is the bottom's, TortOS
 * plorpos-rgds.27) - so it is held back as on the Rotate: see pad_read. */
static bool g_anb;
static bool g_menu_sent, g_menu_spent, g_menu_pulse;
#else
#define PAD_NAME  "gkd_atom_joypad"
#define KEYS_NAME "gpio-keys"
#define HOME_CODE BTN_TRIGGER_HAPPY1
#endif

static int evdev_open(const char *want);
static bool g_hidden;
static void draw_osd(void);
static void bright_apply(void);
static void draw_osd_on(int win, int sw, int sh);
static void draw_cursor(void);
static void levels_init(void);

/* ---------- the audio sink (ADR-0029) ------------------------------------- */

/* Empty means the default device. */
static char g_audio_dev[128];

/* Closing an SDL audio device JOINS its audio thread, and that thread can be
 * blocked writing to a sink that has stopped draining. So this call can fail to
 * return, and on 2026-09-05 a stalled A2DP sink did exactly that.
 *
 * The obvious fix - close on a detached thread - was tried and REVERTED the
 * same day. SDL is not safe against opening a device while a close of another
 * is in flight: test/port_test.c fails three ways with it, the first being that
 * the fallback open after a refused device stops working. A frontend that
 * cannot reopen its audio is worse than one that can hang on a dead headset.
 *
 * The hang is also not really here. The frame loop calls SDL_QueueAudio and
 * SDL_GetQueuedAudioSize every frame, and those take the same device lock the
 * audio thread holds while it writes - so a stalled sink stops the loop whether
 * or not anything closes. Fixing that means not letting the write stall, which
 * is the sink question, not the teardown question.
 */
static bool audio_open(const char *name)
{
	SDL_AudioSpec want, have;

	if (g_audio) { SDL_CloseAudioDevice(g_audio); g_audio = 0; }

	SDL_memset(&want, 0, sizeof want);
	want.freq     = AUDIO_RATE;
	want.format   = AUDIO_S16SYS;
	want.channels = 2;
	want.samples  = 1024;

	if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		return false;
	/* allowed_changes 0: SDL converts behind this spec, so caps.audio_rate
	 * stays true across a reopen. */
	g_audio = SDL_OpenAudioDevice(name && *name ? name : NULL, 0,
	                              &want, &have, 0);
	if (!g_audio) return false;
	SDL_PauseAudioDevice(g_audio, 0);
	/* What SDL actually negotiated, not what was asked for. A device can open
	 * cleanly and then carry no sound - that is exactly what a bluealsa sink
	 * did on 2026-09-05 - and without this there is no way to tell from
	 * outside whether SDL agreed to something the device cannot service. */
	{
		char msg[192];

		snprintf(msg, sizeof msg,
		         "audio: opened %s at %d Hz, %d ch, %d frames/period, %u byte buffer",
		         name && *name ? name : "the default device",
		         have.freq, have.channels, have.samples, have.size);
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}
	return true;
}

#if defined(DIATOM_PORT_ROTATE)
/* Let go of the sink between games and while the menu is up, and take it
 * back at the next write - the h700's claim/release (audio_claim there).
 * An open SDL device is never idle: paused, SDL 2.32 still feeds PipeWire
 * silence, so the speaker sink stays RUNNING and the codec analog and the
 * amp stay powered on the shelf and through system suspend - ~8.5 mA of
 * the Rotate's sleep current (TortOS plorpos-3yv.74.19). Closed, PipeWire
 * suspends the sink and the codec powers down. g_audio_dev is kept, so the
 * claim reopens what the launcher last chose. */
static bool g_audio_released;

static void audio_release(void)
{
	uint64_t t0 = diatom_port_now_us();
	char msg[96];

	if (!g_audio) return;
	SDL_CloseAudioDevice(g_audio);
	g_audio = 0;
	g_audio_released = true;
	snprintf(msg, sizeof msg, "audio: released the sink (%llu us)",
	         (unsigned long long)(diatom_port_now_us() - t0));
	diatom_port_log(DIATOM_LOG_INFO, msg);
}

static void audio_claim(void)
{
	uint64_t t0 = diatom_port_now_us();
	char msg[96];

	if (!g_audio_released) return;
	g_audio_released = false;
	if (!audio_open(g_audio_dev[0] ? g_audio_dev : NULL) && g_audio_dev[0] &&
	    audio_open(NULL))
		g_audio_dev[0] = '\0';
	snprintf(msg, sizeof msg, "audio: claimed the sink (%llu us)",
	         (unsigned long long)(diatom_port_now_us() - t0));
	diatom_port_log(DIATOM_LOG_INFO, msg);
}

/* ---------- the microphone (TortOS plorpos-3yv.75) ------------------------ */

/* The default PipeWire source, the internal mic: a stereo node whose LEFT
 * channel is an unfed ADC sitting at the rail and whose RIGHT channel is the
 * mic (main mic -> ADCL -> slot R, seq 138). So capture both and keep the
 * right one, rather than let a mono request average the mic with the rail.
 *
 * On a thread of its own, through PipeWire's ALSA plugin rather than SDL:
 * opening the source costs 40-285 ms (measured, cold), and done in the frame
 * that first read the mic it was a visible stutter. SDL is no help there - it
 * is not safe opening a device while another is opened or closed (see
 * audio_open). The thread opens, reads and closes; the frame only copies out
 * of a ring, and never waits. The first reads after a game starts listening
 * come back empty while the source wakes, which a game hears as silence. */
#define MIC_PCM      "pipewire"
#define MIC_CHANNEL  1
#define MIC_CHANNELS 2
#define MIC_RING     16384           /* samples; > 100 ms at any rate a core asks */

static pthread_mutex_t g_mic_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_mic_cond = PTHREAD_COND_INITIALIZER;
static bool     g_mic_thread_up;
static bool     g_mic_want;         /* the thread should hold the device */
static bool     g_mic_on;           /* the core has it running (main only) */
static unsigned g_mic_rate;         /* what the core asked for; ALSA converts */
static int16_t  g_mic_ring[MIC_RING];
static size_t   g_mic_r, g_mic_n;   /* oldest sample, how many */

static void *mic_main(void *arg)
{
	(void)arg;
	pthread_mutex_lock(&g_mic_lock);
	for (;;) {
		snd_pcm_t *pcm = NULL;
		unsigned rate;
		uint64_t t0, got = 0, dropped = 0;
		double sq = 0;
		int peak = 0, err;
		char msg[192];

		while (!g_mic_want) pthread_cond_wait(&g_mic_cond, &g_mic_lock);
		rate = g_mic_rate;
		g_mic_r = g_mic_n = 0;
		pthread_mutex_unlock(&g_mic_lock);

		t0 = diatom_port_now_us();
		if ((err = snd_pcm_open(&pcm, MIC_PCM, SND_PCM_STREAM_CAPTURE, 0)) < 0 ||
		    (err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16, SND_PCM_ACCESS_RW_INTERLEAVED,
		                              MIC_CHANNELS, rate, 1, 20000)) < 0) {
			snprintf(msg, sizeof msg, "mic: could not open %s: %s", MIC_PCM, snd_strerror(err));
			diatom_port_log(DIATOM_LOG_WARN, msg);
			if (pcm) snd_pcm_close(pcm);
			pthread_mutex_lock(&g_mic_lock);
			g_mic_want = false;          /* not again until the next read asks */
			continue;
		}
		snprintf(msg, sizeof msg, "mic: capturing at %u Hz (%llu us, off the frame)",
		         rate, (unsigned long long)(diatom_port_now_us() - t0));
		diatom_port_log(DIATOM_LOG_INFO, msg);

		pthread_mutex_lock(&g_mic_lock);
		while (g_mic_want) {
			int16_t buf[MIC_CHANNELS * 256];
			snd_pcm_sframes_t n;
			size_t keep = rate / 10, i;

			pthread_mutex_unlock(&g_mic_lock);
			n = snd_pcm_readi(pcm, buf, 256);
			if (n < 0) n = snd_pcm_recover(pcm, (int)n, 1) < 0 ? -1 : 0;
			pthread_mutex_lock(&g_mic_lock);
			if (n < 0) break;
			/* Only the last ~100 ms: older input is a backlog, not the
			 * present - a game that stopped reading (a pause) gets now. */
			for (i = 0; i < (size_t)n; i++) {
				int v = buf[i * MIC_CHANNELS + MIC_CHANNEL];

				g_mic_ring[(g_mic_r + g_mic_n) % MIC_RING] = (int16_t)v;
				if (g_mic_n < keep) g_mic_n++;
				else { g_mic_r = (g_mic_r + 1) % MIC_RING; dropped++; }
				if (abs(v) > peak) peak = abs(v);
				sq += (double)v * v;
			}
			got += (uint64_t)n;
		}
		g_mic_want = false;
		pthread_mutex_unlock(&g_mic_lock);
		snd_pcm_close(pcm);
		snprintf(msg, sizeof msg,
		         "mic: released after %llu samples (%llu dropped), peak %d, rms %.0f",
		         (unsigned long long)got, (unsigned long long)dropped, peak,
		         got ? sqrt(sq / (double)got) : 0.0);
		diatom_port_log(DIATOM_LOG_INFO, msg);
		pthread_mutex_lock(&g_mic_lock);
	}
	return NULL;
}

/* Let go of the device: the thread closes it on its own time. Nothing here
 * waits - this runs at a pause and the end of a game. */
static void mic_release(void)
{
	pthread_mutex_lock(&g_mic_lock);
	g_mic_want = false;
	pthread_mutex_unlock(&g_mic_lock);
}

bool diatom_port_mic_open(unsigned rate)
{
	g_mic_rate = rate ? rate : AUDIO_RATE;
	g_mic_on = false;
	return true;
}

void diatom_port_mic_close(void)
{
	g_mic_on = false;
	mic_release();
}

/* Opened at the first read, not here. melonDS DS turns the mic on as a game
 * starts and then reads only while the game listens - Pokemon Pearl's title
 * read 0 samples in 25 s - so opening here would hold the codec's ADC up
 * through every DS game. */
void diatom_port_mic_run(bool on)
{
	g_mic_on = on;
	if (!on) mic_release();
}

size_t diatom_port_mic_read(int16_t *mono, size_t max)
{
	size_t got = 0;

	if (!g_mic_on || !mono || !max) return 0;
	pthread_mutex_lock(&g_mic_lock);
	if (!g_mic_want) {
		if (!g_mic_thread_up) {
			pthread_t t;

			if (pthread_create(&t, NULL, mic_main, NULL) == 0) {
				pthread_detach(t);
				g_mic_thread_up = true;
			}
		}
		g_mic_want = g_mic_thread_up;
		pthread_cond_signal(&g_mic_cond);
	}
	while (got < max && g_mic_n) {
		mono[got++] = g_mic_ring[g_mic_r];
		g_mic_r = (g_mic_r + 1) % MIC_RING;
		g_mic_n--;
	}
	pthread_mutex_unlock(&g_mic_lock);
	return got;
}
#endif

bool diatom_port_audio_set(const char *name, char *actual, size_t cap)
{
	const char *want = name ? name : "";
	bool ok;

	/* Already there. A write on the state plane is idempotent, so re-stating
	 * the current device must not close and reopen a working sink: that drops
	 * whatever is queued and costs a fresh A2DP stream setup. Repeated writes
	 * are not hypothetical - a launcher that recomputes its routing on a timer
	 * sends one whenever it thinks the answer might have moved. */
	if (g_audio && !strcmp(want, g_audio_dev)) {
		diatom_port_audio_get(actual, cap);
		return true;
	}
#if defined(DIATOM_PORT_ROTATE)
	/* Not holding the sink: remembered for the next claim, not opened. */
	if (g_audio_released) {
		snprintf(g_audio_dev, sizeof g_audio_dev, "%s", want);
		diatom_port_audio_get(actual, cap);
		return true;
	}
#endif

	ok = audio_open(name);

	if (!ok) {
		char msg[192];

		snprintf(msg, sizeof msg, "audio: %s unavailable (%s); using the default",
		         name && *name ? name : "the default device", SDL_GetError());
		diatom_port_log(DIATOM_LOG_WARN, msg);
		if (audio_open(NULL)) g_audio_dev[0] = '\0';
	} else {
		snprintf(g_audio_dev, sizeof g_audio_dev, "%s", name ? name : "");
	}
	diatom_port_audio_get(actual, cap);
	return ok;
}

void diatom_port_audio_get(char *out, size_t cap)
{
	if (out && cap) snprintf(out, cap, "%s", g_audio_dev);
}

bool diatom_port_init(diatom_port_caps *out)
{
	int sw = 0, sh = 0;

	/* Audio is initialised SEPARATELY and is allowed to fail. A subsystem that
	 * will not come up must not take the rest of the port with it - see the
	 * open below for why silence beats refusing to start. Rolled into one
	 * SDL_Init, a missing or busy audio device is indistinguishable from a
	 * missing display and kills both. */
	/* Without this the Mali driver hands sway AFBC-compressed buffers and the
	 * window composites as solid black while the game runs and plays sound
	 * (seen 2026-09-29). ROCKNIX sets it for its own frontends; set here so
	 * the port does not depend on its launcher's environment. Not overwritten
	 * if the caller chose otherwise. */
	setenv("MALI_WAYLAND_AFBC", "0", 0);

	if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS) != 0) {
		fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
		return false;
	}

	/* FULLSCREEN_DESKTOP at the output's own size. Asking for 0x0 instead
	 * leaves SDL's Wayland backend at a 1x1 window that fullscreen never
	 * grows (seen 2026-09-29). The size is still read back below rather than
	 * assumed: sway rotates the portrait panel (transform 270) to 1600x1440. */
	{
		SDL_DisplayMode dm = { 0 };

		if (SDL_GetDesktopDisplayMode(0, &dm) != 0) { dm.w = 0; dm.h = 0; }
		/* GLES 3.0 - the shaders are compiled as 300 es (gkd_gl.c) - and NO
		 * alpha channel: an opaque surface is what keeps the window from
		 * compositing see-through, i.e. black, whatever a shader writes. */
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
		SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
		SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
		SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
		g_window = SDL_CreateWindow("diatom",
			SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, dm.w, dm.h,
			SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_SHOWN);
	}
	if (!g_window) { fprintf(stderr, "SDL_CreateWindow: %s\n", SDL_GetError()); return false; }

	/* No fallback to SDL_Renderer: one path to test, on a device whose GL
	 * stack is fixed by its image. Failing here is loud - diatom exits and
	 * this line says why. */
	g_gl = SDL_GL_CreateContext(g_window);
	if (!g_gl) { fprintf(stderr, "SDL_GL_CreateContext: %s\n", SDL_GetError()); return false; }
	if (!gkdgl_init()) { fprintf(stderr, "display: GL setup failed\n"); return false; }
	SDL_ShowCursor(SDL_DISABLE);

	/* Wayland sizes a fullscreen window in the compositor's first configure,
	 * which arrives after SDL_CreateWindow returns: read straight away, the
	 * output can still read small. So pump until sway has answered, bounded
	 * so a compositor that never does fails visibly instead of hanging. */
	for (int i = 0; i < 100; i++) {
		SDL_PumpEvents();
		SDL_GL_GetDrawableSize(g_window, &sw, &sh);
		if (sw > 1 && sh > 1) break;
		SDL_Delay(10);
	}
	g_sw = sw;
	g_sh = sh;
	{
		char msg[64];
		snprintf(msg, sizeof msg, "display: surface %dx%d (GLES)", sw, sh);
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}

	/* Unmapped until the first frame, now the size is known. A resident that
	 * is only waiting would otherwise hold a black fullscreen window over the
	 * launcher's, and sway picks between the two unreliably (2026-09-29). The
	 * first present maps it again, standalone included. */
	SDL_HideWindow(g_window);
	SDL_PumpEvents();
	g_hidden = true;

	g_pad_fd = evdev_open(PAD_NAME);
	g_keys_fd = evdev_open(KEYS_NAME);
#if defined(DIATOM_PORT_RGDS)
	g_home_fd = evdev_open(HOME_NAME);
#endif
	if (g_pad_fd < 0)
		diatom_port_log(DIATOM_LOG_WARN, "input: " PAD_NAME " not found; no buttons");
	levels_init();

	/* Vsync OFF, deliberately.
	 *
	 * No console runs at the panel's rate - measured 50.0070, 59.7275, 59.8200,
	 * 60.0000 across six cores. Blocking on a 60Hz vblank while trying to hold
	 * 59.7275 leaves 0.07ms of slack per frame, so any jitter misses a vblank
	 * and costs a whole 16.67ms. That measured as a consistent 1.4% deficit.
	 *
	 * The host paces against a monotonic clock instead, and audio drift is
	 * absorbed by rate control rather than by hoping the panel agrees. */
	if (SDL_GL_SetSwapInterval(0) != 0)
		fprintf(stderr, "note: could not disable vsync: %s\n", SDL_GetError());

	/* NOT fatal. A port that cannot open a sound device can still put pixels
	 * where the device wants them, and refusing to start costs far more than
	 * silence does: Diatom is resident, so a failed open here leaves the
	 * launcher with no emulator at all and every launch then pays the cold
	 * cost (~1100 ms) instead of the warm one (~15 ms). That is the worst
	 * outcome available and it happened by accident - see ADR-0029, which
	 * needs this to be true before a sink can be chosen at runtime, since
	 * anything settable while a game runs can fail while a game runs.
	 *
	 * capacity 0 is how the silence is reported rather than hidden: it turns
	 * off dynamic rate control, which would otherwise read a permanently empty
	 * queue as a permanent deficit and hold the resampler at its deviation
	 * limit forever, correcting for a buffer that does not exist. */
	if (!audio_open(NULL))
		fprintf(stderr, "audio unavailable (%s); continuing without sound\n",
		        SDL_GetError());

	out->surface_w          = sw;
	out->surface_h          = sh;
	/* `have` is untouched when the open failed, so the rate comes from what
	 * was asked for: the resampler still needs a target to convert into,
	 * and a zero here would divide. */
	out->audio_rate         = AUDIO_RATE;
	out->audio_buffer_frames = g_audio ? AUDIO_BUFFER_FRAMES : 0;
	out->present_blocks     = false;
	out->split              = true;
#if defined(DIATOM_PORT_ROTATE)
	out->mic                = true;
	/* Opened above only to find out whether there is sound at all - the caps
	 * say so. The shelf comes next; the first game's first write claims it. */
	audio_release();
#endif
	return true;
}

void diatom_port_shutdown(void)
{
	if (g_audio)    SDL_CloseAudioDevice(g_audio);
#if defined(DIATOM_PORT_ROTATE)
	mic_release();
#endif
	if (g_gl) {
		gkdgl_shutdown();
		SDL_GL_DeleteContext(g_gl);
	}
	if (g_window)   SDL_DestroyWindow(g_window);
	if (g_pad_fd >= 0)  close(g_pad_fd);
	if (g_keys_fd >= 0) close(g_keys_fd);
#if defined(DIATOM_PORT_RGDS)
	if (g_home_fd >= 0) close(g_home_fd);
#endif
	SDL_Quit();
}

/* The overlay from diatom_port_overlay, uploaded once when it is set: for a
 * notice on a timer that is once. */
static int            g_ov_w, g_ov_h;
/* Straight through: gkd_gl already builds a chain all or nothing. Called
 * from the message loop, on the thread that owns the context. ADR-0041. */
bool diatom_port_shader_set(const diatom_shader_pass *p, int n, bool final_linear,
                            char *err, size_t cap)
{
	return gkdgl_set_chain(p, n, final_linear, err, cap);
}

static uint64_t       g_ov_until;

void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms)
{
	int sw = 0, sh = 0;

	gkdgl_overlay_set(NULL, 0, 0);
	g_ov_until = 0;
	if (!bgra || ms == 0 || w <= 0 || h <= 0) return;

	sw = g_sw; sh = g_sh;
	/* Refused, not clipped - see diatom_port.h. */
	if ((sw && w > sw) || (sh && h > sh)) {
		diatom_port_log(DIATOM_LOG_WARN, "overlay larger than the window; ignored");
		return;
	}

	gkdgl_overlay_set(bgra, w, h);
	g_ov_w = w;
	g_ov_h = h;
	g_ov_until = diatom_port_now_us() + (uint64_t)ms * 1000ull;
}

static void draw_overlay(void)
{
	diatom_rect r;

	if (!g_ov_until || diatom_port_now_us() >= g_ov_until) return;
	r.w = g_ov_w;
	r.h = g_ov_h;
	r.x = (g_sw - g_ov_w) / 2;
	r.y = g_sh - g_ov_h - g_sh / 24;
	gkdgl_overlay_draw(g_sw, g_sh, r);
}

/* A DS layout's two rects (diatom_port_split, plorpos-3yv.47). */
static bool        g_split;
static diatom_rect g_split_top, g_split_bot;

#if defined(DIATOM_PORT_RGDS)
/* BOTH DS SCREENS ON BOTH PANELS (TortOS plorpos-rgds.17, prototype). While a
 * DS layout is up, the top screen fills the top panel (DSI-2, this window)
 * and the bottom screen fills the bottom panel in a second window. Its title
 * is one ROCKNIX's sway config already sends to DSI-1 and powers that panel
 * on for ("Bottom"); turning it off again is this file's job, when the
 * layout goes or the game ends. Both windows share the one GL context. A
 * finger on the bottom panel is the libretro pointer (dual_touch). */
static SDL_Window *g_win2;
static int         g_w2, g_h2;
static bool        g_dual;                /* window 2 mapped, panel on */

static void dual_panel(bool on)
{
	/* Background: swaymsg is a few ms, and this is a frame path. */
	if (system(on ? "swaymsg output DSI-1 power on > /dev/null 2>&1 &"
	              : "swaymsg output DSI-1 power off > /dev/null 2>&1 &") != 0)
		diatom_port_log(DIATOM_LOG_WARN, "dual: swaymsg did not start");
}

static bool dual_show(void)
{
	if (g_dual) return true;
	if (!g_win2) {
		g_win2 = SDL_CreateWindow("diatom Bottom",
			SDL_WINDOWPOS_UNDEFINED_DISPLAY(1), SDL_WINDOWPOS_UNDEFINED_DISPLAY(1), 640, 480,
			SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN_DESKTOP | SDL_WINDOW_SHOWN);
		if (!g_win2) {
			char msg[160];
			snprintf(msg, sizeof msg, "dual: no second window: %s", SDL_GetError());
			diatom_port_log(DIATOM_LOG_WARN, msg);
			return false;
		}
		if (SDL_GL_MakeCurrent(g_win2, g_gl) == 0) {
			SDL_GL_SetSwapInterval(0);
			SDL_GL_MakeCurrent(g_window, g_gl);
		}
	} else {
		SDL_ShowWindow(g_win2);
	}
	for (int i = 0; i < 100; i++) {          /* sway's first configure, as for window 1 */
		SDL_PumpEvents();
		SDL_GL_GetDrawableSize(g_win2, &g_w2, &g_h2);
		if (g_w2 > 1 && g_h2 > 1) break;
		SDL_Delay(10);
	}
	dual_panel(true);
	g_dual = true;
	bright_apply();                      /* a dark secondary lit for the DS game */
	{
		char msg[64];
		snprintf(msg, sizeof msg, "dual: bottom window %dx%d", g_w2, g_h2);
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}
	return true;
}

static void dual_hide(void)
{
	if (!g_dual) return;
	SDL_HideWindow(g_win2);
	SDL_PumpEvents();
	dual_panel(false);
	g_dual = false;
	bright_apply();                      /* and its own level back */
}

/* The bottom screen, whole, on window 2; window 1's context back after. */
static void dual_present(bool linear)
{
	const diatom_rect none = { 0, 0, 0, 0 };

	if (SDL_GL_MakeCurrent(g_win2, g_gl) != 0) return;
	gkdgl_draw_split(g_w2, g_h2, none, (diatom_rect){ 0, 0, g_w2, g_h2 }, linear);
	draw_osd_on(2, g_w2, g_h2);          /* Home + volume: the bottom panel's level */
	SDL_GL_SwapWindow(g_win2);
	SDL_GL_MakeCurrent(g_window, g_gl);
}

/* A finger on the bottom panel, in window 2's pixels. */
static bool  g_t_down;
static float g_tx, g_ty;

static void dual_touch(const SDL_Event *e)
{
	if (e->type != SDL_FINGERDOWN && e->type != SDL_FINGERMOTION && e->type != SDL_FINGERUP) return;
	if (!g_dual || e->tfinger.windowID != SDL_GetWindowID(g_win2)) return;
	g_tx = e->tfinger.x * g_w2;
	g_ty = e->tfinger.y * g_h2;
	g_t_down = e->type != SDL_FINGERUP;
}
#endif

void diatom_port_split(bool on, diatom_rect top, diatom_rect bot)
{
	g_split = on;
	g_split_top = top;
	g_split_bot = bot;
#if defined(DIATOM_PORT_RGDS)
	if (!on) dual_hide();
#endif
}

void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst,
                         diatom_filter filter)
{
	/* Back from a handover (present_stop): map again before drawing. */
	if (g_hidden) {
		SDL_ShowWindow(g_window);
		g_hidden = false;
	}
	if (src && w > 0 && h > 0) {
		if (w != g_tex_w || h != g_tex_h || fmt != g_tex_fmt) {
			char msg[96];
			snprintf(msg, sizeof msg, "display: texture %dx%d %s", w, h,
			         fmt == DIATOM_PIX_RGB565 ? "RGB565" : "XRGB8888");
			diatom_port_log(DIATOM_LOG_INFO, msg);
			g_tex_w = w; g_tex_h = h; g_tex_fmt = fmt;
		}
		gkdgl_upload(src, w, h, pitch, fmt);
	}
	/* SHARP and LINEAR are both plain bilinear here, as SHARP was under
	 * SDL_Renderer; the GKD build offers neither (plorpos-gkd.73), shaders
	 * replace them. */
	g_last_dst = dst;
	g_last_linear = filter != DIATOM_FILTER_NEAREST;
#if defined(DIATOM_PORT_RGDS)
	if (g_split && dual_show()) {
		gkdgl_draw_split(g_sw, g_sh, (diatom_rect){ 0, 0, g_sw, g_sh }, (diatom_rect){ 0, 0, 0, 0 },
		                 g_last_linear);
		draw_overlay();
		draw_osd();
		SDL_GL_SwapWindow(g_window);
		dual_present(g_last_linear);
		return;
	}
#endif
	if (g_split) gkdgl_draw_split(g_sw, g_sh, g_split_top, g_split_bot, g_last_linear);
	else         gkdgl_draw(g_sw, g_sh, dst, g_last_linear);
	draw_cursor();
	draw_overlay();
	draw_osd();
	SDL_GL_SwapWindow(g_window);
}

size_t diatom_port_audio_write(const int16_t *frames, size_t n)
{
	size_t queued, room;

	/* Never blocks; drops on overflow. A blocking write would pace the whole
	 * program off the audio clock, which rules out dynamic rate control.
	 *
	 * Take only what fits. The previous test was `queued >= capacity`, which
	 * refuses only an ALREADY FULL queue and then admits a whole batch: at 4095
	 * queued a 832-frame batch landed entire, and the queue reached a measured
	 * **4927 against a stated 4096**. That mattered beyond the extra latency,
	 * because rate control clamps its error term at +1.0 - reached at exactly
	 * capacity - so everything above capacity was invisible to the controller
	 * that was supposed to be preventing it.
	 *
	 * Clamping rather than refusing the batch outright loses less: the frames
	 * that do not fit are dropped either way, and there is no reason to discard
	 * the ones that would have. */
	/* A sink can die under the port - a headset switched off, or carried out
	 * of range. SDL reports the device STOPPED; falling back happens here
	 * rather than in a poll of its own because this already runs every frame,
	 * and the host finds out through diatom_port_audio_get, which is the only
	 * way it can (ADR-0007: the port cannot announce anything).
	 *
	 * Only when a name was asked for. If the DEFAULT device dies there is
	 * nowhere better to go, and retrying it every frame would be a reopen
	 * storm in place of silence. */
#if defined(DIATOM_PORT_ROTATE)
	if (frames && n) audio_claim();
#endif
	if (g_audio && g_audio_dev[0] &&
	    SDL_GetAudioDeviceStatus(g_audio) == SDL_AUDIO_STOPPED) {
		diatom_port_log(DIATOM_LOG_WARN,
		                "audio: the sink went away; falling back to the default");
		g_audio_dev[0] = '\0';
		audio_open(NULL);
	}
	if (!g_audio || !frames || !n) return 0;
	queued = diatom_port_audio_queued();
	room   = queued >= (size_t)AUDIO_BUFFER_FRAMES
	       ? 0 : (size_t)AUDIO_BUFFER_FRAMES - queued;
	if (n > room) n = room;
	if (!n) return 0;

	SDL_QueueAudio(g_audio, frames, (Uint32)(n * AUDIO_FRAME_BYTES));
	return n;
}

size_t diatom_port_audio_queued(void)
{
	if (!g_audio) return 0;
	return SDL_GetQueuedAudioSize(g_audio) / AUDIO_FRAME_BYTES;
}

/* Measured 2026-09-29: every cap pressed once in a known order under evtest,
 * vendor ROCKNIX, kernel 6.1.118. X and Y are positional here (top = X =
 * NORTH), unlike the Brick, where they are crossed. The dpad is four real
 * buttons, not a hat. Menu is BTN_MODE, the Brick's MENU code too.
 *
 * Home (BTN_TRIGGER_HAPPY1, 704) and the stick click (BTN_THUMBL) are
 * reported as Diatom's own HOTKEY and L3: hotkey-modifier choices, never
 * core inputs (ADR-0037, ADR-0038). */
#if defined(DIATOM_PORT_ROTATE)
/* The Rotate (mainline gpio-keys, measured 2026-10-17): A is BTN_SOUTH and B
 * BTN_EAST, X and Y positional as here. Menu (BTN_MODE) is also the
 * brightness modifier - there is no Home - so it is held back as on the
 * H700 (port/h700.c): see pad_read. The side key (BTN_THUMBR) is the
 * launcher's media key, never a core's. */
static const struct { int code; int btn; } padmap[] = {
	{ BTN_SOUTH,      DIATOM_BTN_A      },
	{ BTN_EAST,       DIATOM_BTN_B      },
	{ BTN_NORTH,      DIATOM_BTN_X      },
	{ BTN_WEST,       DIATOM_BTN_Y      },
	{ BTN_DPAD_UP,    DIATOM_BTN_UP     },
	{ BTN_DPAD_DOWN,  DIATOM_BTN_DOWN   },
	{ BTN_DPAD_LEFT,  DIATOM_BTN_LEFT   },
	{ BTN_DPAD_RIGHT, DIATOM_BTN_RIGHT  },
	{ BTN_TL,         DIATOM_BTN_L1     },
	{ BTN_TR,         DIATOM_BTN_R1     },
	{ BTN_TL2,        DIATOM_BTN_L2     },
	{ BTN_TR2,        DIATOM_BTN_R2     },
	{ BTN_SELECT,     DIATOM_BTN_SELECT },
	{ BTN_START,      DIATOM_BTN_START  },
};
#else
static const struct { int code; int btn; } padmap[] = {
	{ BTN_EAST,       DIATOM_BTN_A      },
	{ BTN_SOUTH,      DIATOM_BTN_B      },
	{ BTN_NORTH,      DIATOM_BTN_X      },
	{ BTN_WEST,       DIATOM_BTN_Y      },
	{ BTN_DPAD_UP,    DIATOM_BTN_UP     },
	{ BTN_DPAD_DOWN,  DIATOM_BTN_DOWN   },
	{ BTN_DPAD_LEFT,  DIATOM_BTN_LEFT   },
	{ BTN_DPAD_RIGHT, DIATOM_BTN_RIGHT  },
	{ BTN_TL,         DIATOM_BTN_L1     },
	{ BTN_TR,         DIATOM_BTN_R1     },
	{ BTN_TL2,        DIATOM_BTN_L2     },
	{ BTN_TR2,        DIATOM_BTN_R2     },
	{ BTN_SELECT,     DIATOM_BTN_SELECT },
	{ BTN_START,      DIATOM_BTN_START  },
	{ BTN_MODE,       DIATOM_BTN_MENU   },
	/* Home: a hotkey-modifier choice (ADR-0037, 0038), and also - port-side,
	 * via g_home - what turns the volume keys into brightness keys. */
	{ BTN_TRIGGER_HAPPY1, DIATOM_BTN_HOTKEY },
	{ BTN_THUMBL,     DIATOM_BTN_L3     },
};
#endif

/* The stick: its own four bits, which the host folds onto the d-pad for the
 * core (ADR-0039; as on the Brick Pro). Range -900..899, right
 * = +X, up = -Y; half travel is the threshold, well clear of the 32 flat. */
#define STICK_THRESHOLD 450

static uint32_t g_pad_buttons;
static int g_stick_x, g_stick_y;

#if defined(DIATOM_PORT_RGDS)
/* The RG DS's stick, 0..255 around 128, onto the GKD's -900..899. */
#define STICK_RAW(v) (((v) - 128) * 7)
/* Its d-pad, one hat axis at a time: x is ABS_HAT0X (left/right) or not
 * (up/down); negative is left and up. */
static void hat_set(bool x, int v)
{
	uint32_t neg = DIATOM_BIT(x ? DIATOM_BTN_LEFT  : DIATOM_BTN_UP);
	uint32_t pos = DIATOM_BIT(x ? DIATOM_BTN_RIGHT : DIATOM_BTN_DOWN);

	g_pad_buttons &= ~(neg | pos);
	if (v < 0) g_pad_buttons |= neg;
	if (v > 0) g_pad_buttons |= pos;
}
/* L2 and R2, the DualSense's analog triggers: 0..255, down from half. */
static void trigger_set(int btn, int v)
{
	if (v >= 128) g_pad_buttons |=  DIATOM_BIT(btn);
	else          g_pad_buttons &= ~DIATOM_BIT(btn);
}
/* Home, the GKD's BTN_TRIGGER_HAPPY1: the brightness modifier and the hotkey
 * button. */
static void home_read(void)
{
	struct input_event ev[8];
	ssize_t n;
	size_t i;

	while ((n = read(g_home_fd, ev, sizeof ev)) > 0)
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			if (ev[i].type != EV_KEY || ev[i].code != KEY_F1 || ev[i].value == 2) continue;
			g_home = ev[i].value;
			/* Anbernic + Home swaps the screens (TortOS plorpos-rgds.33.2,
			 * the launcher does it): Anbernic's release is no Menu then. */
			if (g_home && g_anb && !g_menu_sent) g_menu_spent = true;
			if (g_home) g_pad_buttons |=  DIATOM_BIT(DIATOM_BTN_HOTKEY);
			else        g_pad_buttons &= ~DIATOM_BIT(DIATOM_BTN_HOTKEY);
		}
}
#else
#define STICK_RAW(v) (v)
#endif

/* The GKD's one stick, scaled from its +-900 to the libretro range, for a core
 * that reads it (diatom_port_sticks). The Rotate has none to offer. */
bool diatom_port_sticks(int16_t *lx, int16_t *ly, int16_t *rx, int16_t *ry)
{
#if defined(DIATOM_PORT_ROTATE)
	(void)lx; (void)ly; (void)rx; (void)ry;
	return false;
#else
	int x = g_stick_x * 32767 / 900, y = g_stick_y * 32767 / 900;

	*lx = (int16_t)(x < -32768 ? -32768 : x > 32767 ? 32767 : x);
	*ly = (int16_t)(y < -32768 ? -32768 : y > 32767 ? 32767 : y);
	*rx = *ry = 0;
	return true;
#endif
}

/* Found by name, not by event number: the numbering is probe order, and a
 * Bluetooth pad connecting first would shift it. */
static int evdev_open(const char *want)
{
	char path[32], name[64];
	int i, fd;

	for (i = 0; i < 32; i++) {
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		if (ioctl(fd, EVIOCGNAME(sizeof name), name) >= 0 && !strcmp(name, want))
			return fd;
		close(fd);
	}
	return -1;
}

static bool bit_set(const unsigned long *bits, unsigned n)
{
	return (bits[n / (8 * sizeof *bits)] >> (n % (8 * sizeof *bits))) & 1;
}

/* Rebuild the pad from the kernel's own state after it dropped events. Drain
 * first, then ask: an event landing in between is then applied twice, which
 * is harmless, instead of lost. */
static void pad_resync(void)
{
	struct input_event ev[32];
	unsigned long keys[KEY_CNT / (8 * sizeof(long)) + 1] = { 0 };
	struct input_absinfo abs;
	size_t k;

	while (read(g_pad_fd, ev, sizeof ev) > 0) { }
	if (ioctl(g_pad_fd, EVIOCGKEY(sizeof keys), keys) < 0) return;
	g_pad_buttons = 0;
	for (k = 0; k < sizeof padmap / sizeof padmap[0]; k++)
		if (bit_set(keys, padmap[k].code)) g_pad_buttons |= DIATOM_BIT(padmap[k].btn);
#if !defined(DIATOM_PORT_RGDS)   /* its Home is another node's (home_read) */
	g_home = bit_set(keys, HOME_CODE);
#endif
#if defined(DIATOM_PORT_ROTATE)
	/* A Menu held through the drop is a modifier, not yet a tap. */
	g_pad_buttons &= ~DIATOM_BIT(DIATOM_BTN_MENU);
	g_menu_sent = false;
	g_menu_spent = g_home;
#elif defined(DIATOM_PORT_RGDS)
	g_anb = bit_set(keys, BTN_MODE);
	g_pad_buttons &= ~DIATOM_BIT(DIATOM_BTN_MENU);
	g_menu_sent = false;
	g_menu_spent = g_anb;
#endif
	if (ioctl(g_pad_fd, EVIOCGABS(ABS_X), &abs) >= 0) g_stick_x = STICK_RAW(abs.value);
	if (ioctl(g_pad_fd, EVIOCGABS(ABS_Y), &abs) >= 0) g_stick_y = STICK_RAW(abs.value);
#if defined(DIATOM_PORT_RGDS)
	if (ioctl(g_pad_fd, EVIOCGABS(ABS_HAT0X), &abs) >= 0) hat_set(true, abs.value);
	if (ioctl(g_pad_fd, EVIOCGABS(ABS_HAT0Y), &abs) >= 0) hat_set(false, abs.value);
	if (ioctl(g_pad_fd, EVIOCGABS(ABS_Z), &abs) >= 0)  trigger_set(DIATOM_BTN_L2, abs.value);
	if (ioctl(g_pad_fd, EVIOCGABS(ABS_RZ), &abs) >= 0) trigger_set(DIATOM_BTN_R2, abs.value);
	if (g_home) g_pad_buttons |= DIATOM_BIT(DIATOM_BTN_HOTKEY);   /* held on its own node */
#endif
}

static void pad_read(void)
{
	struct input_event ev[32];
	ssize_t n;
	size_t i, k;

	while ((n = read(g_pad_fd, ev, sizeof ev)) > 0) {
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			/* Nothing reads this fd while the launcher has the screen, and
			 * the kernel's queue holds 256 events, about 64 taps: past that
			 * it throws the queue away, and with it the release of the MENU
			 * that opened the menu. MENU then stayed down and the next press
			 * made no edge - "the first MENU does nothing" (plorpos-gkd.44). */
			if (ev[i].type == EV_SYN && ev[i].code == SYN_DROPPED) {
				pad_resync();
				return;
			}
			if (ev[i].type == EV_ABS) {
				if (ev[i].code == ABS_X) g_stick_x = STICK_RAW(ev[i].value);
				if (ev[i].code == ABS_Y) g_stick_y = STICK_RAW(ev[i].value);
#if defined(DIATOM_PORT_RGDS)
				if (ev[i].code == ABS_HAT0X) hat_set(true, ev[i].value);
				if (ev[i].code == ABS_HAT0Y) hat_set(false, ev[i].value);
				if (ev[i].code == ABS_Z)  trigger_set(DIATOM_BTN_L2, ev[i].value);
				if (ev[i].code == ABS_RZ) trigger_set(DIATOM_BTN_R2, ev[i].value);
#endif
				continue;
			}
			if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
#if defined(DIATOM_PORT_ROTATE) || defined(DIATOM_PORT_RGDS)
			/* Menu goes down only with a game button (a hotkey chord), is
			 * spent by a volume key, and is otherwise a one-poll tap on
			 * release: port/h700.c's rule, for the same reason. */
			if (ev[i].code == BTN_MODE) {
				bool down = ev[i].value;
#if defined(DIATOM_PORT_ROTATE)
				g_home = down;
#else
				g_anb = down;
#endif
				if (down) {
					g_menu_sent = g_menu_spent = false;
#if defined(DIATOM_PORT_ROTATE)
					g_menu_t0_us = diatom_port_now_us();
#else
					g_menu_spent = g_home;   /* Home first: the screens' swap */
#endif
					continue;
				}
				if (g_menu_sent) g_pad_buttons &= ~DIATOM_BIT(DIATOM_BTN_MENU);
				else if (!g_menu_spent) {
					g_pad_buttons |= DIATOM_BIT(DIATOM_BTN_MENU);
					g_menu_pulse = true;
				}
				g_menu_sent = false;
				continue;
			}
#if defined(DIATOM_PORT_ROTATE)
			if (ev[i].value && g_home && !g_menu_sent && !g_menu_spent) {
#else
			if (ev[i].value && g_anb && !g_menu_sent && !g_menu_spent) {
#endif
				g_pad_buttons |= DIATOM_BIT(DIATOM_BTN_MENU);
				g_menu_sent = true;
			}
#else
			if (ev[i].code == BTN_TRIGGER_HAPPY1) g_home = ev[i].value;
#endif
			for (k = 0; k < sizeof padmap / sizeof padmap[0]; k++) {
				if (padmap[k].code != ev[i].code) continue;
				if (ev[i].value) g_pad_buttons |=  DIATOM_BIT(padmap[k].btn);
				else             g_pad_buttons &= ~DIATOM_BIT(padmap[k].btn);
			}
		}
	}
}

static void gain_nudge(int dir);
static void bright_nudge(int dir, bool top);

/* Holding a volume key repeats it at the launcher's pace - TortOS's
 * REPEAT_DELAY_MS and REPEAT_RATE_MS, 300 and 90 - as on the Brick (upstream
 * 15dbfec, plorpos-xpt.1.1). A hold keeps the kind its press had, brightness
 * under HOME or volume, and the kernel is asked before each repeat whether
 * the key is still down, so a release this loop never saw cannot leave a
 * level climbing. [0] is Vol+, [1] Vol-. */
#define LEVEL_REPEAT_DELAY_US 300000ull
#define LEVEL_REPEAT_RATE_US   90000ull
static uint64_t g_level_next_us[2];   /* when it next repeats; 0 is not held */
static bool     g_level_bright[2];
#if defined(DIATOM_PORT_RGDS)
static bool     g_level_top[2];       /* brightness for the top panel (Anbernic held) */
#define LEVEL_MOD (g_home || g_anb)
#else
#define LEVEL_MOD g_home
#endif
/* Quiet at the press (Muse plays) and not brightness: the hold is a track skip
 * at DIATOM_SKIP_HOLD_US, not a repeat. moved: the press's step changed the
 * level, so a skip can take it back (plorpos-7wu.3). */
static bool     g_level_skip[2];
static bool     g_level_moved[2];
static int      g_skip_pending;

static int volume_index(void)
{
	int i = -1, c;

	return diatom_port_level_get(DIATOM_LEVEL_VOLUME, &i, &c) ? i : -1;
}

static void level_step(int k)
{
	int dir = k == 0 ? +1 : -1;

	if (g_level_bright[k]) {
#if defined(DIATOM_PORT_ROTATE)
		g_menu_spent = true;   /* brightness spends the Menu press */
		bright_nudge(dir, true);
#elif defined(DIATOM_PORT_RGDS)
		if (g_level_top[k]) g_menu_spent = true;   /* it spends the Anbernic press */
		bright_nudge(dir, g_level_top[k]);
#else
		bright_nudge(dir, true);
#endif
	} else
		gain_nudge(dir);
}

static void levels_repeat(void)
{
	static const int code[2] = { KEY_VOLUMEUP, KEY_VOLUMEDOWN };
	uint8_t keys[KEY_MAX / 8 + 1];
	uint64_t now = diatom_port_now_us();
	bool read = false;
	int k;

	for (k = 0; k < 2; k++) {
		if (!g_level_next_us[k] || now < g_level_next_us[k]) continue;
		if (!read) {
			memset(keys, 0, sizeof keys);
			if (ioctl(g_keys_fd, EVIOCGKEY(sizeof keys), keys) < 0) {
				g_level_next_us[0] = g_level_next_us[1] = 0;
				return;
			}
			read = true;
		}
		if (!(keys[code[k] / 8] & (1u << (code[k] % 8)))) {
			g_level_next_us[k] = 0;
			continue;
		}
		if (g_level_skip[k]) {   /* held long enough: a skip, once */
			g_level_skip[k]    = false;
			g_level_next_us[k] = 0;
			if (g_level_moved[k]) gain_nudge(k == 0 ? -1 : +1);
			g_skip_pending = k == 0 ? +1 : -1;
			continue;
		}
		g_level_next_us[k] = now + LEVEL_REPEAT_RATE_US;
		level_step(k);
	}
}

/* The volume keys are the port's and stop here - never reported upward, never
 * a core's - because nothing else is watching them while a game runs. */
static void keys_read(void)
{
	struct input_event ev[16];
	ssize_t n;
	size_t i;

	while ((n = read(g_keys_fd, ev, sizeof ev)) > 0) {
		for (i = 0; i < (size_t)n / sizeof ev[0]; i++) {
			int k;

			/* value 2 is the kernel's own autorepeat: the hold is timed
			 * here, at the launcher's pace, instead. */
			if (ev[i].type != EV_KEY || ev[i].value == 2) continue;
			if      (ev[i].code == KEY_VOLUMEUP)   k = 0;
			else if (ev[i].code == KEY_VOLUMEDOWN) k = 1;
			else continue;
			if (!ev[i].value) { g_level_next_us[k] = 0; continue; }
			if (!LEVEL_MOD && g_level_next_us[1 - k] && !g_level_bright[1 - k]) {
				/* The other key is held: both are Muse's pause/play. */
				if (g_level_moved[1 - k]) gain_nudge(k == 0 ? +1 : -1);
				g_level_next_us[0] = g_level_next_us[1] = 0;
				g_level_skip[0] = g_level_skip[1] = false;
				g_skip_pending = DIATOM_SKIP_TOGGLE;
				continue;
			}
			g_level_bright[k]  = LEVEL_MOD;
#if defined(DIATOM_PORT_RGDS)
			g_level_top[k]     = g_anb;
#endif
			g_level_skip[k]    = !LEVEL_MOD && diatom_skip_hold_get(k);
			g_level_next_us[k] = diatom_port_now_us() +
			                     (g_level_skip[k] ? DIATOM_SKIP_HOLD_US : LEVEL_REPEAT_DELAY_US);
			{
				int before = volume_index();

				level_step(k);
				g_level_moved[k] = volume_index() != before;
			}
		}
	}
}

#if defined(DIATOM_PORT_ROTATE)
/* Touch never reaches the core (the user's rule, plorpos-3yv.10) - except a
 * DS's, whose bottom screen IS touch (plorpos-3yv.47): with a split up, the
 * first finger is the libretro pointer (diatom_port_pointer) and there is no
 * hold-for-Menu, which a stylus held on the screen would set off.
 *
 * Otherwise one finger held still for TOUCH_HOLD_MS is Menu: closed, the
 * swivel hides every face button, and this is how the in-game menu is still
 * reached. */
#define TOUCH_HOLD_MS 600
#define TOUCH_STILL   0.08f   /* of the surface: farther is not a hold */
static int      g_fingers;
static float    g_tx0, g_ty0, g_tx, g_ty;
static uint64_t g_t0_us;
static bool     g_touch_spent;

/* The pointer, in surface pixels. A touch that starts in the launcher's edge
 * band is held back up to TOUCH_TIGHT_MS: if it goes TOUCH_IN_PX inward it
 * was the launcher's swipe (Muse, the switcher) and the game never sees it;
 * otherwise it is delivered, late. The launcher decides with the same numbers
 * (TortOS platform.h GESTURE_TIGHT_*). */
#define TOUCH_BAND_PX  12
#define TOUCH_IN_PX    30
#define TOUCH_TIGHT_MS 100
static SDL_FingerID g_ptr_id;
static float    g_px, g_py, g_py0;
static int      g_ptr_edge;             /* +1 top band, -1 bottom, 0 none */
static bool     g_ptr_on, g_ptr_down, g_ptr_pending, g_ptr_tap, g_ptr_release;
static uint64_t g_ptr_t0_us;
static bool     g_touch_core;           /* PokeDaisy: the finger over the whole picture (diatom_port_touch_core) */

static void pointer_event(const SDL_Event *e)
{
	float x = e->tfinger.x * g_sw, y = e->tfinger.y * g_sh;

	if (e->type == SDL_FINGERDOWN && !g_ptr_on) {
		g_ptr_on = true;
		g_ptr_id = e->tfinger.fingerId;
		g_px = x; g_py = g_py0 = y;
		g_ptr_edge = x < TOUCH_BAND_PX || x > g_sw - TOUCH_BAND_PX ? 0
		           : y < TOUCH_BAND_PX ? 1 : y > g_sh - TOUCH_BAND_PX ? -1 : 0;
		g_ptr_pending = g_ptr_edge != 0;
		g_ptr_down = !g_ptr_pending;
		g_ptr_t0_us = diatom_port_now_us();
		return;
	}
	if (!g_ptr_on || e->tfinger.fingerId != g_ptr_id) return;
	if (e->type == SDL_FINGERMOTION) {
		g_px = x; g_py = y;
		if (g_ptr_pending && (y - g_py0) * g_ptr_edge >= TOUCH_IN_PX) {
			g_ptr_pending = false;         /* the launcher's swipe */
			g_ptr_on = false;
		}
	} else if (e->type == SDL_FINGERUP) {
		g_ptr_on = false;
		if (g_ptr_pending) {               /* a tap at the very edge: late */
			g_ptr_pending = false;
			g_ptr_down = true;
			g_ptr_tap = true;
		} else if (!g_ptr_tap) g_ptr_down = false;
	}
}

/* Once a frame: a held-back touch whose window ran out goes through; a late
 * tap is down for one frame, then up. */
static void pointer_tick(void)
{
	if (g_ptr_release) { g_ptr_down = false; g_ptr_release = false; }
	if (g_ptr_tap) { g_ptr_tap = false; g_ptr_release = true; }
	if (g_ptr_pending &&
	    diatom_port_now_us() - g_ptr_t0_us >= TOUCH_TIGHT_MS * 1000ull) {
		g_ptr_pending = false;
		g_ptr_down = true;
	}
}

bool diatom_port_pointer(int16_t *x, int16_t *y)
{
	const diatom_rect b = g_split_bot;
	float fx, fy;

	if (!g_split && g_touch_core) {     /* the whole picture is the pointer's -1..1 both ways */
		const diatom_rect d = g_last_dst;
		if (!g_ptr_down || d.w <= 0 || d.h <= 0) return false;
		fx = (g_px - d.x) / d.w;
		fy = (g_py - d.y) / d.h;
		if (fx < 0 || fx > 1 || fy < 0 || fy > 1) return false;
		*x = (int16_t)((fx * 2 - 1) * 0x7fff);
		*y = (int16_t)((fy * 2 - 1) * 0x7fff);
		return true;
	}
	if (!g_split || !g_ptr_down || b.w <= 0 || b.h <= 0) return false;
	/* Bottom Overlay: the top screen drawn over the bottom one's corner is
	 * not the bottom screen (plorpos-6ei.5). */
	if (g_split_top.w < b.w && g_px >= g_split_top.x && g_px < g_split_top.x + g_split_top.w
	    && g_py >= g_split_top.y && g_py < g_split_top.y + g_split_top.h) return false;
	fx = (g_px - b.x) / b.w;
	fy = (g_py - b.y) / b.h;
	if (fx < 0 || fx > 1 || fy < 0 || fy > 1) return false;   /* the other screen */
	/* The frame is the two screens stacked: the bottom one is y 0..1 of
	 * the pointer's -1..1. */
	*x = (int16_t)((fx * 2 - 1) * 0x7fff);
	*y = (int16_t)(fy * 0x7fff);
	return true;
}

/* The panel is the stylus: no cursor, no stylus hotkey. */
void diatom_port_stylus(bool down) { (void)down; }
static void draw_cursor(void) {}

/* PokeDaisy reads the finger over its whole picture (its companion, HUD and quick menu: TortOS plorpos-oe0.41): as a DS's
 * bottom screen, the first finger is the pointer, the launcher's edge swipes are held back the same way, and there is no
 * hold-for-Menu. */
void diatom_port_touch_core(bool on) { g_touch_core = on; }

static void touch_event(const SDL_Event *e)
{
	if (g_split || g_touch_core) { pointer_event(e); return; }
	if (e->type == SDL_FINGERDOWN) {
		if (g_fingers++ == 0) {
			g_tx0 = g_tx = e->tfinger.x;
			g_ty0 = g_ty = e->tfinger.y;
			g_t0_us = diatom_port_now_us();
			g_touch_spent = false;
		} else
			g_touch_spent = true;   /* more than one finger: not a hold */
	} else if (e->type == SDL_FINGERMOTION) {
		g_tx = e->tfinger.x;
		g_ty = e->tfinger.y;
	} else if (e->type == SDL_FINGERUP && g_fingers > 0)
		g_fingers--;
}

static void touch_hold(void)
{
	float dx = g_tx - g_tx0, dy = g_ty - g_ty0;

	if (g_split || g_touch_core) { pointer_tick(); return; }
	if (g_fingers != 1 || g_touch_spent) return;
	if (dx * dx + dy * dy > TOUCH_STILL * TOUCH_STILL) { g_touch_spent = true; return; }
	if (diatom_port_now_us() - g_t0_us < TOUCH_HOLD_MS * 1000ull) return;
	g_touch_spent = true;
	g_pad_buttons |= DIATOM_BIT(DIATOM_BTN_MENU);
	g_menu_pulse = true;
}
#endif

#if !defined(DIATOM_PORT_ROTATE)
/* THE DS STYLUS WITHOUT A PANEL (TortOS plorpos-46o.4). While a DS layout is
 * up the stick is a cursor over the bottom screen - not its four bits, which
 * the DS has no use for - and the stylus hotkey (HK_STYLUS, R2 out of the
 * box, remappable in Hotkeys) holds it down where it is. Relative, not
 * absolute: a stick let go leaves the cursor where it was, as a stylus
 * lifted off the screen would. Full travel crosses the screen's width in
 * CURSOR_CROSS_S; squared under that, so half travel is a quarter of the
 * speed, fine enough to aim at a menu item. */
#define CURSOR_DEAD    80      /* of 900: clear of the stick's 32 flat */
#define CURSOR_CROSS_S 0.8f
/* Still this long - stick centred, stylus up - and the cross is not drawn,
 * as src/stylus.c's HIDE_S on the Brick and H700 (TortOS plorpos-6ei.16). */
#define CURSOR_HIDE_S  2.0f
static float    g_cx = -1, g_cy;          /* surface px; -1 = not placed */
static float    g_cur_idle;
static bool     g_stylus;
static uint64_t g_cur_us;

void diatom_port_stylus(bool down) { g_stylus = down; }

static float stick_speed(int v)
{
	float n = (float)((v < 0 ? -v : v) - CURSOR_DEAD) / (900 - CURSOR_DEAD);

	if (n <= 0) return 0;
	if (n > 1) n = 1;
	return v < 0 ? -n * n : n * n;
}

static void cursor_tick(void)
{
	const diatom_rect b = g_split_bot;
	uint64_t now = diatom_port_now_us();
	float dt = g_cur_us ? (now - g_cur_us) / 1e6f : 0, v;

	g_cur_us = now;
	if (!g_split || b.w <= 0 || b.h <= 0) { g_cx = -1; return; }
	if (g_cx < b.x || g_cx > b.x + b.w - 1 || g_cy < b.y || g_cy > b.y + b.h - 1) {
		g_cx = b.x + b.w / 2.0f;            /* a new layout: the middle */
		g_cy = b.y + b.h / 2.0f;
	}
	if (dt > 0.05f) dt = 0.05f;             /* back from a pause: no jump */
	g_cur_idle = stick_speed(g_stick_x) || stick_speed(g_stick_y) || g_stylus ? 0 : g_cur_idle + dt;
	v = b.w / CURSOR_CROSS_S;
	g_cx += stick_speed(g_stick_x) * v * dt;
	g_cy += stick_speed(g_stick_y) * v * dt;
	if (g_cx < b.x) g_cx = b.x;
	if (g_cx > b.x + b.w - 1) g_cx = b.x + b.w - 1;
	if (g_cy < b.y) g_cy = b.y;
	if (g_cy > b.y + b.h - 1) g_cy = b.y + b.h - 1;
}

/* Where the cursor is, pressed or not: a core that draws its own cursor can
 * follow the hover, and a press lands where the player was aiming. */
bool diatom_port_pointer(int16_t *x, int16_t *y)
{
	const diatom_rect b = g_split_bot;

#if defined(DIATOM_PORT_RGDS)
	if (g_dual) {                       /* the panel is the stylus */
		if (!g_t_down || g_w2 <= 0 || g_h2 <= 0) return false;
		*x = (int16_t)((g_tx / g_w2 * 2 - 1) * 0x7fff);
		*y = (int16_t)(g_ty / g_h2 * 0x7fff);
		return true;
	}
#endif
	if (!g_split || g_cx < 0 || b.w <= 0 || b.h <= 0) return false;
	*x = (int16_t)(((g_cx - b.x) / b.w * 2 - 1) * 0x7fff);
	*y = (int16_t)((g_cy - b.y) / b.h * 0x7fff);
	return g_stylus;
}

/* A cross, dark-edged so it reads on any picture; filled while pressed. */
static void draw_cursor(void)
{
	const diatom_rect b = g_split_bot;
	int arm = b.w / 36, th = arm / 4 + 1, cx = (int)g_cx, cy = (int)g_cy, e = 2;
	uint8_t c = g_stylus ? 0 : 255;

	if (!g_split || g_cx < 0 || arm < 4 || g_cur_idle >= CURSOR_HIDE_S) return;
	gkdgl_fill(g_sw, g_sh, (diatom_rect){ cx - arm - e, cy - th / 2 - e, 2 * arm + 2 * e, th + 2 * e }, 0, 0, 0, 200);
	gkdgl_fill(g_sw, g_sh, (diatom_rect){ cx - th / 2 - e, cy - arm - e, th + 2 * e, 2 * arm + 2 * e }, 0, 0, 0, 200);
	gkdgl_fill(g_sw, g_sh, (diatom_rect){ cx - arm, cy - th / 2, 2 * arm, th }, 255, 255, c, 255);
	gkdgl_fill(g_sw, g_sh, (diatom_rect){ cx - th / 2, cy - arm, th, 2 * arm }, 255, 255, c, 255);
}
#endif

void diatom_port_input_poll(void)
{
	SDL_Event ev;
	uint32_t s;

#if defined(DIATOM_PORT_ROTATE) || defined(DIATOM_PORT_RGDS)
	if (g_menu_pulse) { g_pad_buttons &= ~DIATOM_BIT(DIATOM_BTN_MENU); g_menu_pulse = false; }
#endif
	while (SDL_PollEvent(&ev)) {
		if (ev.type == SDL_QUIT) g_quit = true;
#if defined(DIATOM_PORT_ROTATE)
		touch_event(&ev);
#elif defined(DIATOM_PORT_RGDS)
		dual_touch(&ev);
#endif
	}
#if defined(DIATOM_PORT_ROTATE)
	touch_hold();
#endif
	if (g_pad_fd >= 0)  pad_read();
#if defined(DIATOM_PORT_RGDS)
	if (g_home_fd >= 0) home_read();
#endif
	if (g_keys_fd >= 0) { keys_read(); levels_repeat(); }
#if !defined(DIATOM_PORT_ROTATE)
	cursor_tick();
#endif
#if defined(DIATOM_PORT_ROTATE)
	if (g_home && !g_menu_sent && !g_menu_spent &&
	    diatom_port_now_us() - g_menu_t0_us >= DIATOM_SWITCHER_HOLD_US) {
		g_menu_spent = true;      /* and its release is nothing */
		g_switcher = true;
	}
#endif

	s = g_pad_buttons;
#if !defined(DIATOM_PORT_ROTATE)
	if (!g_split)                       /* a DS's: the stylus cursor's */
#endif
	{
		if (g_stick_x >=  STICK_THRESHOLD) s |= DIATOM_BIT(DIATOM_BTN_SRIGHT);
		if (g_stick_x <= -STICK_THRESHOLD) s |= DIATOM_BIT(DIATOM_BTN_SLEFT);
		if (g_stick_y >=  STICK_THRESHOLD) s |= DIATOM_BIT(DIATOM_BTN_SDOWN);
		if (g_stick_y <= -STICK_THRESHOLD) s |= DIATOM_BIT(DIATOM_BTN_SUP);
	}
	g_buttons = s;
}

uint32_t diatom_port_input_state(void) { return g_buttons; }
bool     diatom_port_should_quit(void) { return g_quit; }

int diatom_port_take_skip(void)
{
	int v = g_skip_pending;

	g_skip_pending = 0;
	return v;
}

bool diatom_port_take_switcher(void)
{
#if defined(DIATOM_PORT_ROTATE)
	bool v = g_switcher;

	g_switcher = false;
	return v;
#else
	return false;   /* the GKD's Menu is a press: TortOS plorpos-gl5.4 */
#endif
}

bool diatom_port_grab(uint8_t **rgb, int *w_out, int *h_out)
{
	int w = g_sw, h = g_sh;
	uint8_t *px;
	size_t i, n;

	if (!g_gl || w <= 0 || h <= 0) return false;
	n = (size_t)w * (size_t)h;
	px = malloc(n * 4);
	if (!px) return false;

	/* The last frame drawn again into the back buffer and read from there -
	 * after a swap the back buffer's contents are undefined - so the grab
	 * shows the real scaling, letterboxing and shader, not the core's raw
	 * framebuffer. Without the overlay and level bars, which are not the
	 * game. GL reads R,G,B,A; packed down to R,G,B in place. */
	gkdgl_draw(w, h, g_last_dst, g_last_linear);
	if (!gkdgl_read(w, h, px)) { free(px); return false; }
	for (i = 0; i < n; i++) {
		px[i * 3 + 0] = px[i * 4 + 0];
		px[i * 3 + 1] = px[i * 4 + 1];
		px[i * 3 + 2] = px[i * 4 + 2];
	}
	*rgb = px; *w_out = w; *h_out = h;
	return true;
}

uint64_t diatom_port_now_us(void)
{
	return diatom_ticks_to_us(SDL_GetPerformanceCounter(),
	                          SDL_GetPerformanceFrequency());
}

void diatom_port_log(diatom_log_level lvl, const char *msg)
{
	static const char *tag[] = { "debug", "info", "warn", "error" };
	fprintf(stderr, "[%s] %s\n", tag[lvl], msg);
}

/* ---------- levels: volume and brightness (ADR-0020) ---------------------- */

/* Volume is the default PipeWire sink's, in the same 5% steps ROCKNIX's own
 * /usr/bin/volume uses and the Brick's GAIN_LEVELS: 21 positions. The ALSA
 * DAC stays at 100% underneath (design: PipeWire owns the level). */
#define GAIN_LEVELS 20

/* NOT the Brick's ratio ladder. This backlight reports scale=non-linear: the
 * driver already curves raw values toward perceptual, so the Brick's ladder
 * put five of its twelve rungs where they could not be told apart. Measured
 * 2026-09-29 with a test ladder stepped by hand: raw 24, 32 and 40 look
 * identical, 48 is the first visibly brighter, and every 8-unit step above it
 * is visible. So: evenly spaced from the floor (40) to 255, keeping the
 * Brick's twelve positions. The launcher's GKD ladder must match (gkd.3). */
#if defined(DIATOM_PORT_ROTATE)
/* The Rotate's PWM, 0-2499: black to 80, one dimmest level from 90 to at
 * least 170, visible steps from 200 (by eye 2026-10-17, plorpos-3yv.24).
 * TortOS src/platform_rotate.c's ladder, which must match. */
static const unsigned short bright_ladder[] = {
	100, 200, 270, 360, 470, 600, 760, 960, 1250, 1570, 1880, 2499
};
#elif defined(DIATOM_PORT_RGDS)
/* The RG DS's backlights run 0..1666: the GKD's rungs, scaled, under an
 * off rung 0 - the secondary panel's dark (TortOS plorpos-rgds.27; the
 * primary never goes below 1). TortOS src/platform_gkd.c's RG DS ladder,
 * which must match. */
static const unsigned short bright_ladder[] = {
	0, 261, 392, 516, 647, 771, 902, 1026, 1156, 1281, 1411, 1535, 1666
};
#else
static const unsigned char bright_ladder[] = {
	40, 60, 79, 99, 118, 138, 157, 177, 196, 216, 235, 255
};
#endif
#define BRIGHT_LEVELS ((int)(sizeof bright_ladder / sizeof bright_ladder[0]) - 1)

static int  g_level  = -1;      /* 0..GAIN_LEVELS, -1 unread */
static int  g_bright = -1;      /* index into bright_ladder, -1 unread */
static char g_bl_path[300];     /* .../brightness, empty if none */
#if defined(DIATOM_PORT_RGDS)
/* Two panels, two levels, kept by role as TortOS keeps them: g_bright is the
 * primary's (where a one-screen game is), g_bright2 the secondary's. Which
 * panel is primary the launcher writes to RGDS_PRIMARY before each game. A
 * DS game uses both panels, so then neither goes below rung 1. */
#define RGDS_PRIMARY "/run/plorpos-primary"
#define RGDS_BL_TOP  "/sys/class/backlight/backlight1/brightness"
#define RGDS_BL_BOT  "/sys/class/backlight/backlight0/brightness"
static int  g_bright2 = -1;
static bool rgds_prim_bottom(void)
{
	char s[16] = { 0 };
	FILE *f = fopen(RGDS_PRIMARY, "r");

	if (!f) return false;
	if (!fgets(s, sizeof s, f)) s[0] = 0;
	fclose(f);
	return !strncmp(s, "bottom", 6);
}
static int bl_read(const char *path)
{
	FILE *f = fopen(path, "r");
	int raw = -1;

	if (!f) return -1;
	if (fscanf(f, "%d", &raw) != 1) raw = -1;
	fclose(f);
	return raw;
}
static void bl_write(const char *path, int raw)
{
	FILE *f = fopen(path, "w");

	if (!f) return;
	fprintf(f, "%d\n", raw);
	fclose(f);
}
#endif

/* wpctl is a process, ~tens of ms: far too slow for the frame loop, so sets go
 * to a worker. Latest wins - a burst of presses is one write of where they
 * ended, not a queue of stale ones. */
static pthread_t       g_vol_thread;
static pthread_mutex_t g_vol_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_vol_cv = PTHREAD_COND_INITIALIZER;
static int             g_vol_want = -1;

static void run_wait(char *const argv[])
{
	extern char **environ;
	pid_t pid;
	int st;

	if (posix_spawnp(&pid, argv[0], NULL, NULL, argv, environ) == 0)
		waitpid(pid, &st, 0);
}

static void *vol_worker(void *arg)
{
	(void)arg;
	for (;;) {
		char pct[16];
		char *argv[] = { "wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", pct, NULL };
		int want;

		pthread_mutex_lock(&g_vol_mu);
		while (g_vol_want < 0) pthread_cond_wait(&g_vol_cv, &g_vol_mu);
		want = g_vol_want;
		g_vol_want = -1;
		pthread_mutex_unlock(&g_vol_mu);

		snprintf(pct, sizeof pct, "%d%%", want * 100 / GAIN_LEVELS);
		run_wait(argv);
	}
	return NULL;
}

/* Read synchronously, but only at start and after a handover (invalidate),
 * never per frame: the one wpctl run lands where a menu is already up. */
static void gain_ensure(void)
{
	FILE *f;
	float v;

	if (g_level >= 0) return;
	f = popen("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", "r");
	if (!f) return;
	if (fscanf(f, "Volume: %f", &v) == 1) {
		int lv = (int)(v * GAIN_LEVELS + 0.5f);
		g_level = lv < 0 ? 0 : lv > GAIN_LEVELS ? GAIN_LEVELS : lv;
	}
	pclose(f);
}

static void gain_apply(void)
{
	pthread_mutex_lock(&g_vol_mu);
	g_vol_want = g_level;
	pthread_cond_signal(&g_vol_cv);
	pthread_mutex_unlock(&g_vol_mu);
}

static int bright_nearest(int raw)
{
	int i, b = 0;

	for (i = 1; i <= BRIGHT_LEVELS; i++)
		if (abs(bright_ladder[i] - raw) < abs(bright_ladder[b] - raw)) b = i;
	return b;
}

static void bright_ensure(void)
{
	int raw;

#if defined(DIATOM_PORT_RGDS)
	/* From the panels as the launcher left them, by role. */
	if (g_bright < 0 && (raw = bl_read(rgds_prim_bottom() ? RGDS_BL_BOT : RGDS_BL_TOP)) >= 0) {
		g_bright = bright_nearest(raw);
		if (g_bright < 1) g_bright = 1;
	}
	if (g_bright2 < 0 && (raw = bl_read(rgds_prim_bottom() ? RGDS_BL_TOP : RGDS_BL_BOT)) >= 0)
		g_bright2 = bright_nearest(raw);
#else
	FILE *f;

	if (g_bright >= 0 || !g_bl_path[0]) return;
	f = fopen(g_bl_path, "r");
	if (!f) return;
	/* Nearest rung, so the first press steps from where the launcher left
	 * the panel rather than jumping. */
	if (fscanf(f, "%d", &raw) == 1) g_bright = bright_nearest(raw);
	fclose(f);
#endif
}

static void bright_apply(void)
{
#if defined(DIATOM_PORT_RGDS)
	/* Each panel its own level (TortOS plorpos-rgds.27). The primary never
	 * below rung 1, and in a DS game the secondary neither - kept as set,
	 * only lit higher, so it is dark again after the game. */
	bool pb = rgds_prim_bottom();
	int p, q;

	if (g_bright < 0) return;
	p = g_bright < 1 ? 1 : g_bright;
	q = g_bright2 < 0 ? p : g_bright2;
	if (g_dual && q < 1) q = 1;
	bl_write(pb ? RGDS_BL_BOT : RGDS_BL_TOP, bright_ladder[p]);
	bl_write(pb ? RGDS_BL_TOP : RGDS_BL_BOT, bright_ladder[q]);
#else
	FILE *f = fopen(g_bl_path, "w");

	if (!f) return;
	fprintf(f, "%d\n", bright_ladder[g_bright]);
	fclose(f);
#endif
}

/* The bar: shown 1.5s from the last press, so holding the keys keeps it up. */
static uint64_t g_osd_until;
static int      g_osd_kind;     /* 0 volume, 1 brightness */
static int      g_osd_level, g_osd_max;
/* Which window shows it: 1 the game's, 2 a DS game's bottom one, 0 none -
 * the RG DS's secondary beside a one-screen game is the launcher's, which
 * draws its own when it hears the level (plorpos-rgds.27). */
static int      g_osd_win = 1;

static void osd_show(int kind, int level, int max)
{
	g_osd_win   = 1;
	g_osd_kind  = kind;
	g_osd_level = level;
	g_osd_max   = max;
	g_osd_until = diatom_port_now_us() + 1500000ull;
}

static void gain_nudge(int dir)
{
	int top = diatom_volume_top(GAIN_LEVELS + 1);   /* TortOS plorpos-bn9.20 */

	gain_ensure();
	if (g_level < 0) return;
	g_level += dir;
	if (g_level < 0)           g_level = 0;
	if (g_level > GAIN_LEVELS) g_level = GAIN_LEVELS;
	if (g_level > top) g_level = top;   /* the launcher's Volume Limiter */
	gain_apply();
	osd_show(0, g_level, GAIN_LEVELS);
}

static void bright_nudge(int dir, bool top)
{
#if defined(DIATOM_PORT_RGDS)
	/* Anbernic + volume is the top panel, Home + volume the bottom. A DS game
	 * has the top screen on top whatever the primary; otherwise the game is
	 * on the primary. */
	bool pb = rgds_prim_bottom(), prim = top != pb;
	int *lv, lo;

	bright_ensure();
	if (g_bright < 0 || g_bright2 < 0) return;
	lv = prim ? &g_bright : &g_bright2;
	/* The secondary's level goes down to dark even in a DS game: there it
	 * is only shown at rung 1 (bright_apply), and dark again after. */
	lo = prim ? 1 : 0;
	*lv += dir;
	if (*lv < lo)            *lv = lo;
	if (*lv > BRIGHT_LEVELS) *lv = BRIGHT_LEVELS;
	bright_apply();
	osd_show(1, *lv, BRIGHT_LEVELS);
	g_osd_win = g_dual ? (top ? 1 : 2) : (prim ? 1 : 0);
#else
	(void)top;
	bright_ensure();
	if (g_bright < 0) return;
	g_bright += dir;
	if (g_bright < 0)             g_bright = 0;
	if (g_bright > BRIGHT_LEVELS) g_bright = BRIGHT_LEVELS;
	bright_apply();
	osd_show(1, g_bright, BRIGHT_LEVELS);
#endif
}

/* The Brick's indicator (port/brick.c draw_gain_bar), scaled from its 768
 * rows to this panel's: a scrim across the top with a bar in it, in the
 * launcher's two colors, so the tint says which key was pressed. */
static void draw_osd_on(int win, int sw, int sh)
{
	int pad, bar, fill;
	diatom_rect r;

	if (diatom_port_now_us() >= g_osd_until || win != g_osd_win) return;
	pad = 3 * sh / 768;
	bar = 6 * sh / 768;
	fill = g_osd_max > 0 ? sw * g_osd_level / g_osd_max : 0;

	r.x = 0; r.y = 0; r.w = sw; r.h = pad * 2 + bar;
	gkdgl_fill(sw, sh, r, 0, 0, 0, 128);
	r.y = pad; r.h = bar;
	gkdgl_fill(sw, sh, r, 60, 62, 72, 255);
	r.w = fill;
	if (g_osd_kind) gkdgl_fill(sw, sh, r, 255, 206, 128, 255);
	else            gkdgl_fill(sw, sh, r,  61, 214, 255, 255);
}

static void draw_osd(void) { draw_osd_on(1, g_sw, g_sh); }

static void levels_init(void)
{
	DIR *d = opendir("/sys/class/backlight");
	struct dirent *e;

#if defined(DIATOM_PORT_RGDS)
	/* Two panels: backlight1 is the top one, where the game is. */
	if (d) closedir(d);
	d = NULL;
	snprintf(g_bl_path, sizeof g_bl_path, "/sys/class/backlight/backlight1/brightness");
#endif
	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.') {
			snprintf(g_bl_path, sizeof g_bl_path,
			         "/sys/class/backlight/%s/brightness", e->d_name);
			break;
		}
	if (d) closedir(d);
	if (pthread_create(&g_vol_thread, NULL, vol_worker, NULL) == 0)
		pthread_detach(g_vol_thread);
}

/* ADR-0020's rescale: round-to-nearest, endpoints exact. */
static int rescale(int index, int from, int to)
{
	if (from <= 1 || to <= 1) return 0;
	if (index < 0)        index = 0;
	if (index > from - 1) index = from - 1;
	return (index * (to - 1) + (from - 1) / 2) / (from - 1);
}

bool diatom_port_level_get(diatom_level_kind kind, int *index, int *count)
{
	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		gain_ensure();
		if (g_level < 0) return false;
		*index = g_level;
		*count = GAIN_LEVELS + 1;
		return true;
	case DIATOM_LEVEL_BRIGHTNESS:
		bright_ensure();
		if (g_bright < 0) return false;
		*index = g_bright;
		*count = BRIGHT_LEVELS + 1;
		return true;
#if defined(DIATOM_PORT_RGDS)
	case DIATOM_LEVEL_BRIGHTNESS2:
		bright_ensure();
		if (g_bright2 < 0) return false;
		*index = g_bright2;
		*count = BRIGHT_LEVELS + 1;
		return true;
#endif
	default:
		return false;
	}
}

bool diatom_port_level_set(diatom_level_kind kind, int index, int count)
{
	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		g_level = rescale(index, count, GAIN_LEVELS + 1);
		gain_apply();
		return true;
	case DIATOM_LEVEL_BRIGHTNESS:
		if (!g_bl_path[0]) return false;
		g_bright = rescale(index, count, BRIGHT_LEVELS + 1);
#if defined(DIATOM_PORT_RGDS)
		if (g_bright < 1) g_bright = 1;
		if (g_bright2 < 0) bright_ensure();
#endif
		bright_apply();
		return true;
#if defined(DIATOM_PORT_RGDS)
	case DIATOM_LEVEL_BRIGHTNESS2:
		g_bright2 = rescale(index, count, BRIGHT_LEVELS + 1);
		if (g_bright < 0) bright_ensure();
		bright_apply();
		return true;
#endif
	default:
		return false;
	}
}

/* The launcher owns levels while Diatom is not presenting; forget ours. */
void diatom_port_level_invalidate(void)
{
	struct input_event ev[16];

	g_level  = -1;
	g_bright = -1;
#if defined(DIATOM_PORT_RGDS)
	g_bright2 = -1;
#endif

	/* Called at every handover back to a game, so it is also where the volume
	 * keys pressed while the launcher had the screen - on the shelf, in its
	 * menu - are thrown away. Nothing reads this fd meanwhile, and keys_read
	 * acts on every press it finds: a Vol+ on the shelf replayed as a volume
	 * step and a bar at the next game's start (seen 2026-09-29). The pad fd is
	 * left alone - pad_read tracks held buttons, which draining would lose;
	 * when it overflows meanwhile, pad_read resyncs from the kernel. */
	if (g_keys_fd >= 0)
		while (read(g_keys_fd, ev, sizeof ev) > 0) { }
#if defined(DIATOM_PORT_RGDS)
	/* The RG DS's Menu is held back to its release as the Rotate's (below):
	 * one pressed and let go on the launcher's screens would replay here as
	 * a tap and open this game's menu. What is still held survives. */
	if (g_pad_fd >= 0) {
		while (read(g_pad_fd, ev, sizeof ev) > 0) { }
		pad_resync();
	}
#endif
#if defined(DIATOM_PORT_ROTATE)
	/* And the pad's, then what is held now asked of the kernel: a Menu held
	 * for the launcher's switcher, or pressed and released on its screens,
	 * replayed here as a tap or a hold of this game's - the switcher came
	 * straight back over the game it had just started (plorpos-gl5.3). A
	 * button still down survives the resync; a Menu still down is spent. */
	if (g_pad_fd >= 0) {
		while (read(g_pad_fd, ev, sizeof ev) > 0) { }
		pad_resync();
	}
	g_switcher = false;
	/* And the DS pointer: its finger lifted while the launcher had the
	 * screen, unseen. */
	g_ptr_on = g_ptr_down = g_ptr_pending = g_ptr_tap = g_ptr_release = false;
#endif
	/* And no hold repeats on from before: one held into the menu would
	 * step on after Continue; a new press starts a new hold. */
	g_level_next_us[0] = g_level_next_us[1] = 0;
}

/* Keep the paused game's last frame mapped until the launcher has drawn its
 * replacement. Only an exit unmaps; pumping flushes that to sway before EXIT.
 * Design: plorpos design.md "Display"; plorpos-f5d. */

void diatom_port_present_stop(diatom_park park)
{
#if defined(DIATOM_PORT_ROTATE)
	audio_release();   /* a pause or the end of a game: see audio_claim */
	mic_release();     /* and the mic: the next read takes it back */
#endif
	/* A pause keeps the window mapped with its last frame: the launcher
	 * draws its menu first and then has sway move this window off, and on
	 * resume brings it back before its own goes - so neither hand-over shows
	 * sway's black background (TortOS platform_rotate.c / platform_gkd.c
	 * screen_yield, plorpos-3yv.25, plorpos-f5d). An exit (BLANK) still
	 * unmaps: nothing is coming back. */
	if (park == DIATOM_PARK_KEEP) return;
	(void)park;
#if defined(DIATOM_PORT_RGDS)
	dual_hide();
#endif
	if (!g_window || g_hidden) return;
	SDL_HideWindow(g_window);
	SDL_PumpEvents();
	g_hidden = true;
}

/* No mute switch and no analog stage to hold off on the GKD (ADR-0031): the
 * port answers what it was told, as the desktop port does. */
static bool g_muted;
void diatom_port_mute_set(bool on) { g_muted = on; }
bool diatom_port_mute_get(void) { return g_muted; }

#if !defined(DIATOM_PORT_ROTATE)
/* No microphone on the GKD (diatom_port.h). */
bool   diatom_port_mic_open(unsigned rate) { (void)rate; return false; }
void   diatom_port_mic_close(void) {}
void   diatom_port_mic_run(bool on) { (void)on; }
size_t diatom_port_mic_read(int16_t *mono, size_t max) { (void)mono; (void)max; return 0; }
#endif
