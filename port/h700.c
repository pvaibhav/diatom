/* SPDX-License-Identifier: MIT */
/* Anbernic H700 port, under BaseOS (plorpos-7ny.4): the RG SP first.
 *
 * Made from port/brick.c, because the two are the same kind of machine: one
 * fbdev panel, an Allwinner disp2 backlight, a Mali that diatom never needs,
 * and SDL2 only for audio, joystick and the clock. What differs:
 *
 *   - the codec: `lineout volume` is the level (0-31, 31 = 0 dB, 0 = mute),
 *     on the launcher's ladder (TortOS src/platform_h700.c); the jack is the
 *     PMIC's spk_state, not an input switch;
 *   - the pad: ANBERNIC-keys, which our SDL2 (TortOS mk/patches/
 *     sdl2-h700.patch) calls a joystick; L2/R2 are buttons, and there are no
 *     brightness keys - Menu held turns the volume keys into them;
 *   - fb0's virtual height is two pages; the mailbox wants three, so init asks
 *     for them (the memory holds five);
 *   - shaders: the Brick's GL window, a second EGL client beside the
 *     launcher's, which this Mali survives. But it is made on two pages, and
 *     its first frames after a handover are marked - see gl_te_mark.
 */
#include <SDL.h>

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "diatom_port.h"
#include "gkd_gl.h"
#include "port_clock.h"
#include "port_ff.h"     /* the vibration motor (TortOS plorpos-5tm.4) */
#include "port_signals.h"

/* SDL numbers a pad's buttons by evdev code: BTN_JOYSTICK up first, then
 * everything below it. The RG SP's pad has the 13 face buttons and the two
 * volume keys, so Menu is 8 and the volume keys 13 and 14. The RG35XX H's
 * has two more codes (KEY_OK above and KEY_ESC below), which moved the volume
 * keys to 15 and 16 - and left Vol+ and Vol- doing nothing in a game. They are
 * worked out from the pad's own key list at init; these are the SP's. */
static int g_joy_menu   = 8;
static int g_joy_vol_dn = 13;
static int g_joy_vol_up = 14;
#define JOY_MENU   g_joy_menu
#define JOY_VOL_DN g_joy_vol_dn
#define JOY_VOL_UP g_joy_vol_up

/* SDL joystick button index -> Diatom button; the indexes are the SP's until
 * joy_codes_init works them out (see the table's notes further down). */
static struct { int code; int idx; int btn; } joymap[] = {
	{ 304, 0, DIATOM_BTN_A },      { 305, 1, DIATOM_BTN_B },
	{ 306, 2, DIATOM_BTN_Y },      { 307, 3, DIATOM_BTN_X },
	{ 308, 4, DIATOM_BTN_L1 },     { 309, 5, DIATOM_BTN_R1 },
	{ 310, 6, DIATOM_BTN_SELECT }, { 311, 7, DIATOM_BTN_START },
	{ 314, 9, DIATOM_BTN_L2 },     { 315, 10, DIATOM_BTN_R2 },
	/* The RG35XX H's stick clicks (codes 313 and 316): hotkey choices, never
	 * core inputs (ADR-0044). No such index on the SP. */
	{ 313, -1, DIATOM_BTN_L3 },    { 316, -1, DIATOM_BTN_R3 },
};

/* SDL axis indexes of the RG35XX H's sticks; -1 where there are none. */
static int g_axis_lx = -1, g_axis_ly = -1, g_axis_rx = -1, g_axis_ry = -1;

static void joy_codes_init(SDL_Joystick *j)
{
	unsigned char bits[KEY_MAX / 8 + 1] = { 0 };
	const char *path = SDL_JoystickPath(j);
	int fd, n = 0, c, pass;

	if (!path || (fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0) return;
	if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof bits), bits) < 0) { close(fd); return; }
	for (pass = 0; pass < 2; pass++)
		for (c = pass ? 0 : BTN_JOYSTICK; c < (pass ? BTN_JOYSTICK : KEY_MAX); c++) {
			size_t k;

			if (!(bits[c / 8] & (1 << (c % 8)))) continue;
			if (c == BTN_TL2)       g_joy_menu   = n;
			if (c == KEY_VOLUMEDOWN) g_joy_vol_dn = n;
			if (c == KEY_VOLUMEUP)   g_joy_vol_up = n;
			for (k = 0; k < sizeof joymap / sizeof joymap[0]; k++)
				if (joymap[k].code == c) joymap[k].idx = n;
			n++;
		}
	/* The sticks: ABS_Z..ABS_RZ present means the RG35XX H. SDL numbers axes
	 * in ascending code order with the hats left out. */
	{
		unsigned char abits[ABS_MAX / 8 + 1] = { 0 };

		if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof abits), abits) >= 0) {
			int have = 0;

			n = 0;
			for (c = 0; c < ABS_HAT0X; c++) {
				if (!(abits[c / 8] & (1 << (c % 8)))) continue;
				if (c == ABS_Z)  g_axis_lx = n;
				if (c == ABS_RX) g_axis_ly = n;
				if (c == ABS_RY) g_axis_rx = n;
				if (c == ABS_RZ) g_axis_ry = n;
				if (c >= ABS_Z && c <= ABS_RZ) have++;
				n++;
			}
			if (have < 4) g_axis_lx = g_axis_ly = g_axis_rx = g_axis_ry = -1;
		}
	}
	close(fd);
}

#define AUDIO_RATE 48000
/* Capacity in FRAMES (one frame = two int16 samples), as the host is told:
 * rate control aims at half, so this sets the latency. 4096 at 48kHz is ~85ms,
 * held near ~43ms. Same figure as desktop. */
#define AUDIO_BUFFER_FRAMES 4096
/* What diatom_port_audio_write really accepts, above that. The codec takes a
 * 2048-frame period at a time (see audio_open_id), so the queue swings ~2900
 * frames between its pulls, and around a 2048 target the sawtooth's peaks
 * reached ~3500-4900: clamped at 4096, Advance Wars dropped 97-227 frames after
 * a Continue (plorpos-7ny.23). Raising the capacity itself to 6144 fixed it but
 * moved the target, +21 ms the user would not take; only the guard moves. */
#define AUDIO_QUEUE_LIMIT 6144
#define AUDIO_FRAME_BYTES   (2 * (int)sizeof(int16_t))

#define FB_PAGES 3

/* How long after a pan returns the next one may be issued (plorpos-7ny.25).
 *
 * The H700's disp2 takes a new scanout address at any point of the vertical
 * blanking, not once at its start. The flip thread nearly always has the next
 * page waiting, so it used to pan ~0.03 ms after the previous pan's vsync -
 * inside that blanking (53 of 533 lines, ~1.7 ms) - and the new address
 * replaced the one just latched before a line of it was scanned out: a frame
 * skipped, the next held twice. Visible as micro-stutter and "tearing" in any
 * scroll (Super Ghouls, 2026-10-06), while every software probe - the pan
 * register, the page contents, the pan intervals - read perfect, because none
 * of them sees the glass. The Mali GL path pans after its render, mid-frame,
 * and was smooth on the same game; so is the Brick, whose disp2 makes a
 * mid-frame pan wait a vsync more (port/brick.c header).
 *
 * Held to 4 ms, safely past the blanking. A pan issued mid-frame here still
 * latches at the next vsync (1799 of 1799 one interval apart, 59.60 fps), so
 * the hold costs no latency. */
#define PAN_GUARD_US 4000

static int                       g_fb_fd = -1;
static uint8_t                  *g_fb;
static size_t                    g_fb_size;
/* The picture's own geometry. A portrait panel shown landscape (the RG28XX's
 * 480x640, TortOS plorpos-7ny.44; launch_frontend.sh sets SDL_PANEL_CCW=90)
 * is drawn as a 640x480 shadow page and turned onto its fb page as that page
 * is handed to the flip thread (rot_commit): logical (x, y) is panel pixel
 * (y, yres - 1 - x). Unturned, these are fb0's own and page_base is fb0. */
static int                       g_lw, g_lh;
static size_t                    g_lstride;
static bool                      g_rot;
static uint8_t                  *g_shadow;
static struct fb_var_screeninfo  g_vinfo;
static struct fb_fix_screeninfo  g_finfo;
static int                       g_pages;      /* usable pages, up to FB_PAGES */
static bool                      g_pan_broken; /* pan failed; draw to front */

/* Flip mailbox. All page-role fields are guarded by g_flip_mx:
 *   g_front    on glass (last pan that completed)
 *   g_inflight being panned right now, -1 if none
 *   g_pending  published by present(), waiting for the thread, -1 if none
 * present() draws into any page holding none of those roles; when all three
 * are taken it steals g_pending back, which is safe precisely because the
 * thread only takes pending under the same lock. Latest wins, nothing waits -
 * unless the host asks for pacing (diatom_port_pace): then present waits for
 * the thread to take the pending page, so every frame is shown and the panel,
 * not the core, sets the rate. */
static pthread_t        g_flip_thread;
static pthread_mutex_t  g_flip_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_flip_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t   g_flip_idle = PTHREAD_COND_INITIALIZER;
static bool             g_pace;        /* diatom_port_pace: wait, don't steal */
/* The launcher has drawn since we last presented (a pause, a game's end):
 * which page is on glass is its doing, and pages 0 and 1 hold its menu. */
static bool             g_handed_over;
static bool             g_page_stale[FB_PAGES];
static int              g_front;
static int              g_inflight = -1;
static int              g_pending  = -1;
static bool             g_flip_stop;
static bool             g_flip_running;

/* Has anything been presented since the last present_stop? A handover only
 * gets to choose what is on glass if it is the one putting it there. */
static bool             g_presented;

static SDL_AudioDeviceID g_audio;
static void audio_release(void);   /* the codec handover, at diatom_port_audio_set */
/* The host's quiet (ADR-0032), read here because a quiet game lets go of the
 * codec on h700 rather than playing silence into it. */
bool diatom_audio_quiet_get(void);
static SDL_Joystick     *g_joy;
static bool              g_quit;
static uint32_t          g_buttons;
static bool              g_input_debug;
static bool              g_present_debug;
/* DIATOM_AUDIO_DEBUG: every 5 s, the loop's real frame rate and the codec's
 * real consumption, read from SDL's queue rather than assumed - the summary's
 * fps includes the exit saves, and drift alone cannot say which clock is off
 * (plorpos-7ny.17). */
static bool              g_audio_debug;
static uint64_t          g_ad_t0, g_ad_written;
static long              g_ad_frames;
static size_t            g_ad_q0;

/* Opaque value for the framebuffer's alpha channel, zero if it has none.
 * The disp2 engine composites the fb layer in PER-PIXEL alpha mode: pixels
 * with a zero alpha byte are invisible, composited over black. Measured the
 * hard way 2026-08-24 - a pipeline that paced and captured perfectly while
 * the panel showed nothing, because capture reads memory and the panel reads
 * alpha. */
static uint32_t g_opaque;

/* Resampling maps, one entry per destination pixel on each axis, rebuilt only
 * when the source size, the destination rect or the filter changes.
 *
 * `w` is the weight of source pixel idx+1, in 1/256 units. Zero means the
 * destination pixel sits wholly inside one source pixel, which is the case for
 * every pixel at an integer factor and for most of them otherwise - so it is
 * the fast path, not an optimization for a rare case. */
typedef struct { int idx; int w; } diatom_tap;
typedef struct { int r, g, b; }    diatom_rgb;

static diatom_tap  *g_colmap, *g_rowmap;
static int          g_map_src_w = -1, g_map_src_h = -1;
static diatom_rect  g_map_dst;
static diatom_filter g_map_filter;
static bool          g_map_valid;

/* Output gain, by ioctl on /dev/snd/controlC0.
 *
 * No alsa-lib or tinyalsa in the sysroot, and forking `tinymix` per keypress
 * means a process spawn in the input path plus a dependency on a firmware
 * binary. So: a raw ioctl on a device node, which is what this port already
 * does for /dev/fb0. The struct layout is vendored from the kernel UAPI rather
 * than depended on, and its SIZE is baked into the request number by _IOWR -
 * validated against the running kernel by tools/mixprobe.c before it was
 * written here (sizeof 1224, read agreed with tinymix to the digit).
 *
 * `digital volume` is 0-63 and **INVERTED**: 0 is loudest, 63 is silence. The
 * driver advertises `dBscale-min=-74.24dB, step=+1.16dB`, i.e. that higher is
 * louder. That metadata is wrong. Proven by diffing the mixer across a
 * volume-up press in the device UI: 37 -> 15 when turned UP.
 *
 * `Headphone Volume` is 0-7 at 6 dB a step and is **INVERTED** too: 0 is
 * loudest, 7 is near silence, and its TLV lies about the direction exactly the
 * way `digital volume`'s does. Nothing on this codec's metadata can be trusted.
 *
 * This comment used to say the opposite - that the control was not a speaker
 * level, and that raising it rerouted output to the headphone JACK and muted
 * the speakers. That was wrong, and it was wrong in the most expensive way
 * available: `HpSpeaker Switch` drives the speaker off the headphone stage, so
 * this control gates everything the device plays. Whoever wrote the note
 * raised it, heard the speaker fall away, and reached for routing to explain
 * an attenuation. Settled by ear on 2026-08-31 with no plug in the jack - at 7
 * the speaker is barely audible, at 0 it is loud. It had sat at 3 since the
 * project began, so every sound Diatom has ever made was 18 dB down.
 */
struct dm_ctl_elem_id {
	unsigned int numid; int iface; unsigned int device, subdevice;
	unsigned char name[44]; unsigned int index;
};
struct dm_aes_iec958 {
	unsigned char status[24], subcode[147], pad, dig_subframe[4];
};
struct dm_ctl_elem_value {
	struct dm_ctl_elem_id id;
	unsigned int indirect: 1;
	union {
		union { long value[128]; long *value_ptr; } integer;
		union { long long value[64]; long long *value_ptr; } integer64;
		union { unsigned int item[128]; unsigned int *item_ptr; } enumerated;
		union { unsigned char data[512]; unsigned char *data_ptr; } bytes;
		struct dm_aes_iec958 iec958;
	} value;
	unsigned char reserved[128];
};
#define DM_CTL_ELEM_READ   _IOWR('U', 0x12, struct dm_ctl_elem_value)
#define DM_CTL_ELEM_WRITE  _IOWR('U', 0x13, struct dm_ctl_elem_value)

#define GAIN_CTL       "lineout volume"   /* 0-31 at 1.5 dB a step, 0 a mute */
#define GAIN_RAW_TOP   31
/* Position 1. MUST equal VOL_RAW_FLOOR in TortOS src/platform_h700.c: the
 * two sides share one ladder so a level crossing the socket needs no
 * conversion. Provisional, to be set by ear (plorpos-7ny.6). */
#define GAIN_RAW_FLOOR 3
#define GAIN_LEVELS    20       /* what the USER moves in: 20 steps of 5% */
static bool g_muted;

/* Backlight. This device has no /sys/class/backlight; the panel is driven by
 * the Allwinner disp2 engine, and the firmware's own settings library goes
 * through /dev/disp. These are plain command numbers with an unsigned long[4]
 * argument block rather than _IOWR-encoded requests, so there is no struct size
 * to get wrong - validated against the running kernel by tools/dispprobe.c
 * before it was written here.
 *
 * Not inverted, unlike the mixer: 0 is dark, 255 is full. */
#define DISP_LCD_SET_BRIGHTNESS 0x102
#define DISP_LCD_GET_BRIGHTNESS 0x103

/* Brightness is perceived proportionally, not linearly. Measured 2026-08-26:
 * eight successive halvings of duty were all still visible, so equal *ratios*
 * are what read as equal steps. The 20-step linear ramp this replaces put nine
 * of its twenty steps above raw 128, where consecutive ones cannot be told
 * apart, and left raw 1-12 unreachable at any setting.
 *
 * The rungs are the launcher's own, read off TortOS's brightness keys, with two
 * added below. Matching them is not deference: every value here except the
 * bottom two is one the launcher also has a level for, so a brightness set in a
 * game means the same thing on the other side of the exit instead of snapping
 * to whatever is nearest. The step COUNT is launcher policy and belongs in the
 * protocol eventually; this is the standalone default.
 *
 * The first rung is the panel's measured floor - 0 and 1 are black, and the
 * driver clamps neither. TortOS's own bottom level is raw 1 and is deliberately
 * not copied. This table is also the only clamp there is: no arithmetic here
 * can produce a value off its ends. See docs/spikes/2026-08-26-backlight-floor.md */
static const unsigned char bright_ladder[] = {
	2, 4, 8, 16, 32, 48, 72, 96, 128, 160, 192, 255
};
#define BRIGHT_LEVELS ((int)(sizeof bright_ladder / sizeof bright_ladder[0]) - 1)

static int g_disp_fd = -1;
static int g_bright = -1;       /* index into bright_ladder, or -1 unread */

static int g_mixer_fd = -1;
static int g_level = -1;        /* 0..GAIN_LEVELS, or -1 before first read */
static uint64_t g_osd_until;    /* show the bar until this time */

/* The overlay from diatom_port_overlay: a borrowed pointer, not a copy. See
 * diatom_port.h for the lifetime the host guarantees. */
static const uint8_t *g_ov;
static int            g_ov_w, g_ov_h;
static uint64_t       g_ov_until;
static int      g_osd_level;    /* what the bar shows - volume OR brightness */
static int      g_osd_max = GAIN_LEVELS;   /* out of what: the two differ now */
static int      g_osd_kind;     /* 0 volume, 1 brightness - only the tint differs */
/* Which pages still carry a bar outside the picture.
 *
 * blit only writes inside dst, so in any mode that does not fill the panel the
 * band above the picture is never written again and the bar stays there for
 * good - as two stubs in the pillarbox margins, appearing and disappearing as
 * the pages rotate. Recorded per page because a page is only safe to touch
 * when it is the one being prepared. */
static bool     g_osd_painted[FB_PAGES];

/* Is there a plug in the headphone jack?
 *
 * SW_HEADPHONE_INSERT on the codec's own input node. The state is nowhere else
 * on this device - no ALSA jack control among its seventeen, nothing in sysfs -
 * so EVIOCGSW is the only way to ask, which is why this opens an input device
 * rather than reading a file.
 *
 * Found by capability, not by number. It is /dev/input/event2 today, but that
 * is an enumeration order rather than a promise, and being wrong would mean a
 * ladder calibrated for the wrong output with no sign that anything is off. */
/* The jack: the PMIC's speaker state, 0 while a plug is in (extcon0's
 * HEADPHONE never moves on the SP; measured 2026-10-06). */
#define JACK_STATE "/sys/class/power_supply/axp2202-battery/spk_state"
static int g_jack_fd = -1;

static void jack_open(void)
{
	g_jack_fd = open(JACK_STATE, O_RDONLY | O_CLOEXEC);
	if (g_jack_fd < 0)
		fprintf(stderr, "diatom: no %s; the jack is not watched\n", JACK_STATE);
}

static int jack_present(void)
{
	char st[32];
	ssize_t n;

	if (g_jack_fd < 0) return 0;
	n = pread(g_jack_fd, st, sizeof st - 1, 0);
	if (n <= 0) return 0;
	st[n] = '\0';
	return st[0] == '0';
}

/* The launcher's apply_volume, exactly: 0 is the register's mute, 1..20
 * spread FLOOR..TOP. Rounded both ways so a read-back lands where it came
 * from (the step is ~1.6 raw, so every position has its own register value). */
static int level_to_raw(int lv)
{
	if (lv <= 0) return 0;
	return GAIN_RAW_FLOOR + ((lv - 1) * (GAIN_RAW_TOP - GAIN_RAW_FLOOR) +
	                         (GAIN_LEVELS - 1) / 2) / (GAIN_LEVELS - 1);
}
static int raw_to_level(int raw)
{
	if (raw <= 0) return 0;
	if (raw <= GAIN_RAW_FLOOR) return 1;
	if (raw >= GAIN_RAW_TOP) return GAIN_LEVELS;
	return 1 + ((raw - GAIN_RAW_FLOOR) * (GAIN_LEVELS - 1) +
	            (GAIN_RAW_TOP - GAIN_RAW_FLOOR) / 2) / (GAIN_RAW_TOP - GAIN_RAW_FLOOR);
}

static int ctl_io(const char *name, long *val, int write)
{
	struct dm_ctl_elem_value v;

	if (g_mixer_fd < 0) return -1;
	memset(&v, 0, sizeof v);
	v.id.iface = 2;                                 /* SNDRV_CTL_ELEM_IFACE_MIXER */
	snprintf((char *)v.id.name, sizeof v.id.name, "%s", name);
	if (write) {
		v.value.integer.value[0] = *val;
		return ioctl(g_mixer_fd, DM_CTL_ELEM_WRITE, &v);
	}
	if (ioctl(g_mixer_fd, DM_CTL_ELEM_READ, &v) < 0) return -1;
	*val = v.value.integer.value[0];
	return 0;
}

static int gain_io(long *val, int write) { return ctl_io(GAIN_CTL, val, write); }

/* Split from the key handler so the level can be read without one being
 * pressed: the host polls these to report levels upward (ADR-0020). */
static void gain_ensure(void)
{
	long v;

	if (g_level >= 0) return;
	if (gain_io(&v, 0) < 0) return;
	g_level = raw_to_level((int)v);
}

/* Re-apply if the plug went in or came out since the last write.
 *
 * Without this the level only moves to the right window at the next volume
 * press, so plugging in mid-game leaves the old register in place - which is
 * the exact moment the difference is 9 dB and being worn on your head. One
 * ioctl on an already-open fd, and it writes nothing unless the state moved.
 *
 * The launcher does the same on its side, from plat_input_poll. Whichever
 * process is pumping input owns the level, so the two never write over each
 * other: the launcher stops polling while a game runs, and this stops when the
 * game ends. */
static int g_jack_was = -1;                /* last state written; -1 = never */
static void gain_apply(void);

static void gain_jack_poll(void)
{
	if (jack_present() == g_jack_was || g_level < 0) return;
	gain_apply();
}

static void gain_apply(void)
{
	/* Zero and the mute both cut by the register's own mute (raw 0). The
	 * line-out and speaker switches are BaseOS's asound.conf's, locked on
	 * while a stream is open, and stay untouched. */
	long v = (g_level <= 0 || g_muted) ? 0 : level_to_raw(g_level);

	g_jack_was = jack_present();
	gain_io(&v, 1);
}

static void osd_show(int kind, int level, int max)
{
	/* Feedback lives here too: the launcher owns UI, but it is not drawing
	 * while a game runs, so nothing else can show this. 1.5s from the last
	 * press, so holding a key keeps the bar up. */
	g_osd_kind  = kind;
	g_osd_level = level;
	g_osd_max   = max;
	g_osd_until = diatom_port_now_us() + 1500000ull;
}

/* `dir` is +1 for louder. One step is 5% of the range. */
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

static void bright_ensure(void)
{
	unsigned long a[4] = { 0, 0, 0, 0 };
	int raw, i;

	if (g_bright >= 0 || g_disp_fd < 0) return;
	raw = ioctl(g_disp_fd, DISP_LCD_GET_BRIGHTNESS, a);
	if (raw < 0) return;

	/* Nearest rung, so the first press moves one step from where the launcher
	 * left the panel rather than jumping. Exact for every level the launcher
	 * can set except its black one. */
	g_bright = 0;
	for (i = 1; i <= BRIGHT_LEVELS; i++)
		if (abs(bright_ladder[i] - raw) < abs(bright_ladder[g_bright] - raw))
			g_bright = i;
}

static void bright_apply(void)
{
	unsigned long a[4] = { 0, 0, 0, 0 };

	a[1] = bright_ladder[g_bright];
	ioctl(g_disp_fd, DISP_LCD_SET_BRIGHTNESS, a);
}

static void bright_nudge(int dir)
{
	if (g_disp_fd < 0) return;
	bright_ensure();
	if (g_bright < 0) return;

	g_bright += dir;
	if (g_bright < 0)             g_bright = 0;
	if (g_bright > BRIGHT_LEVELS) g_bright = BRIGHT_LEVELS;
	bright_apply();
	osd_show(1, g_bright, BRIGHT_LEVELS);
}

/* The one indicator, matching what the device UI draws so volume reads the same
 * in a game as on the shelf: a scrim across the very top with a 6px bar in it.
 * No glyph, no number - you know which button you just pressed.
 *
 * Drawn straight into the page after the blit and before publish, so it rides
 * the same flip and costs one pass over 12 rows. */
static void draw_gain_bar(uint8_t *base)
{
	const unsigned ro = g_vinfo.red.offset, go = g_vinfo.green.offset;
	const unsigned bo = g_vinfo.blue.offset;
	const int pad = 3, bar = 6;
	const int W = g_lw;
	/* The launcher's two, so the bar means the same thing on the shelf and in
	 * a game: UI_OSD_VOLUME and UI_OSD_BRIGHT in TortOS's src/ui.h. This was
	 * one hardcoded off-white for both, which made the in-game bar the only
	 * place the color did not say which key you had pressed. */
	const unsigned tint_r = g_osd_kind ? 255u :  61u;
	const unsigned tint_g = g_osd_kind ? 206u : 214u;
	const unsigned tint_b = g_osd_kind ? 128u : 255u;
	int fill = g_osd_level < 0 || g_osd_max <= 0 ? 0
	         : (W * g_osd_level) / g_osd_max;
	int y, x;

	for (y = 0; y < pad * 2 + bar; y++) {
		uint32_t *row = (uint32_t *)(base + (size_t)y * g_lstride);
		for (x = 0; x < W; x++) {
			uint32_t p = row[x];
			if (y < pad || y >= pad + bar) {
				/* Scrim: halve what is already there. */
				uint32_t r = ((p >> ro) & 0xff) >> 1;
				uint32_t g = ((p >> go) & 0xff) >> 1;
				uint32_t b = ((p >> bo) & 0xff) >> 1;
				row[x] = (r << ro) | (g << go) | (b << bo) | g_opaque;
			} else if (x < fill) {
				row[x] = ((uint32_t)tint_r << ro) | ((uint32_t)tint_g << go)
				       | ((uint32_t)tint_b << bo) | g_opaque;
			} else {
				row[x] = (60u << ro) | (62u << go) | (72u << bo) | g_opaque;
			}
		}
	}
}

/* Put back what the bar covered, for the part of the band the picture does not
 * reach. Inside dst the blit has already redrawn it this frame; outside dst
 * nothing ever will, which is the whole bug. Black, because that is what the
 * margin around a picture is. */
static void clear_gain_bar(uint8_t *base, diatom_rect dst)
{
	const int pad = 3, bar = 6, band = pad * 2 + bar;
	const int W = g_lw;
	int x0 = dst.x > 0 ? dst.x : 0;
	int x1 = dst.x + dst.w < W ? dst.x + dst.w : W;
	int y, x;

	for (y = 0; y < band; y++) {
		uint32_t *row = (uint32_t *)(base + (size_t)y * g_lstride);
		bool covered = y >= dst.y && y < dst.y + dst.h;

		for (x = 0; x < W; x++) {
			if (covered && x >= x0 && x < x1) continue;   /* the blit's */
			row[x] = g_opaque;
		}
	}
}

/* The picture under the notice, in ordinary memory.
 *
 * Blending needs what is underneath, and reading it back out of the page was
 * the whole cost of a notice: framebuffer memory is slow to READ, and a notice
 * is almost all part-transparent pixels - 25,543 of 28,884 in an achievements
 * notice. Measured 2026-09-30 in Aladdin: 5.85 ms a frame to draw the notice
 * over a 4.14 ms picture, and in Sonic, whose picture costs 6.6 ms, enough to
 * miss frames. So while a notice is up, blit puts the rows it covers here as
 * it draws them, and the blend reads this instead of the page. */
static uint32_t *g_ov_under;
static size_t    g_ov_under_cap;     /* in pixels */
static bool      g_ov_live;          /* drawn this frame: decided once, in present */

static bool g_gl_ov_dirty;           /* a new notice the GL path has not uploaded */

static int ov_x0(void) { return (g_lw - g_ov_w) / 2; }
/* Shaders (plorpos-reo.4). None is today's fbdev path, untouched. A chain
 * draws through an EGL window instead - gkd_gl, as on the GKD - which exists
 * only while a chain is set.
 *
 * Here the chain is only RECORDED. The switch happens at the next present,
 * because this is called while the launcher's menu is on glass and the
 * launcher waits for the answer: building a GL context now would put a second
 * process on the GPU and, for a moment, on the panel - the two-presenter wedge
 * (ADR-0013, the display-handoff spike). At the next present Diatom owns the
 * display again and does the whole handover in one thread, never both at once:
 * the flip thread drained, then the window up; the window down, then pans.
 * Measured with tools/glswitch: window up 99-159 ms, down 104-181 ms.
 *
 * So the files are checked here and the compile happens later. A chain that
 * then fails to compile draws None and says so in the log - the launcher's
 * list is fixed and tested, so that is a bug to find, not a player's mistake. */
static char               g_sh_path[DIATOM_SHADER_MAX_PASSES][1024];
static diatom_shader_pass g_sh_pass[DIATOM_SHADER_MAX_PASSES];
static int                g_sh_n;          /* wanted; 0 is None */
static bool               g_sh_final_linear;
static bool               g_sh_dirty;      /* wanted is not what is drawing */

bool diatom_port_shader_set(const diatom_shader_pass *p, int n, bool final_linear,
                            char *err, size_t cap)
{
	int i;

	if (n < 0 || n > DIATOM_SHADER_MAX_PASSES) {
		snprintf(err, cap, "%d passes", n);
		return false;
	}
	for (i = 0; i < n; i++) {
		if (strlen(p[i].path) >= sizeof g_sh_path[i]) {
			snprintf(err, cap, "path too long: %s", p[i].path);
			return false;
		}
		if (access(p[i].path, R_OK) != 0) {
			snprintf(err, cap, "%s: %s", p[i].path, strerror(errno));
			return false;
		}
	}
	for (i = 0; i < n; i++) {
		snprintf(g_sh_path[i], sizeof g_sh_path[i], "%s", p[i].path);
		g_sh_pass[i] = p[i];
		g_sh_pass[i].path = g_sh_path[i];
	}
	g_sh_n = n;
	g_sh_final_linear = final_linear;
	g_sh_dirty = true;
	return true;
}

static int ov_y0(void) { return g_lh - g_ov_h - g_lh / 24; }

void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms)
{
	if (!bgra || ms == 0 || w <= 0 || h <= 0) {
		g_ov = NULL;
		g_ov_until = 0;
		return;
	}
	/* Refused, not clipped. Half a notice off the edge of the panel looks
	 * deliberate and is not. */
	if (w > g_lw || h > g_lh) {
		diatom_port_log(DIATOM_LOG_WARN, "overlay larger than the panel; ignored");
		return;
	}
	if ((size_t)w * (size_t)h > g_ov_under_cap) {
		uint32_t *u = realloc(g_ov_under, (size_t)w * (size_t)h * sizeof *u);

		/* Without it the notice still draws, by reading the page back -
		 * slowly, which is the cost this buffer exists to avoid. */
		if (u) { g_ov_under = u; g_ov_under_cap = (size_t)w * (size_t)h; }
	}
	g_ov = bgra;
	g_ov_w = w;
	g_ov_h = h;
	g_ov_until = diatom_port_now_us() + (uint64_t)ms * 1000ull;
	g_gl_ov_dirty = true;
}

/* Straight into the page after the blit and before publish, riding the same
 * flip as the picture - the level bar's arrangement, for the level bar's
 * reason: a second present would be a second presenter. */
static void draw_overlay(uint8_t *base)
{
	const unsigned ro = g_vinfo.red.offset, go = g_vinfo.green.offset;
	const unsigned bo = g_vinfo.blue.offset;
	const int x0 = ov_x0();
	const int y0 = ov_y0();
	int y, x;

	if (!g_ov || y0 < 0 || x0 < 0) return;

	for (y = 0; y < g_ov_h; y++) {
		uint32_t *row = (uint32_t *)(base + (size_t)(y0 + y) * g_lstride);
		const uint8_t *src = g_ov + (size_t)y * (size_t)g_ov_w * 4;
		const uint32_t *under = g_ov_under ? g_ov_under + (size_t)y * (size_t)g_ov_w
		                                   : NULL;

		for (x = 0; x < g_ov_w; x++) {
			const unsigned a = src[x * 4 + 3];
			uint32_t p;
			unsigned r, g, b;

			if (a == 0) continue;
			p = under ? under[x] : row[x0 + x];
			if (a == 255) {
				r = src[x * 4 + 2];
				g = src[x * 4 + 1];
				b = src[x * 4 + 0];
			} else {
				/* Straight alpha, rounded. The source is not premultiplied
				 * because the launcher renders it with SDL, which is not. */
				r = (src[x * 4 + 2] * a + ((p >> ro) & 0xff) * (255 - a) + 127) / 255;
				g = (src[x * 4 + 1] * a + ((p >> go) & 0xff) * (255 - a) + 127) / 255;
				b = (src[x * 4 + 0] * a + ((p >> bo) & 0xff) * (255 - a) + 127) / 255;
			}
			row[x0 + x] = (r << ro) | (g << go) | (b << bo) | g_opaque;
		}
	}
}

/* Where a notice was last drawn on each page, so it can be taken off again.
 *
 * The picture is redrawn every frame; the letterbox bars are not - they are
 * painted once, when the mode changes. So the part of a notice that falls on
 * a bar stays there after it comes down, which Eric saw in integer mode on
 * 2026-09-30: clear_gain_bar's bug, for the notice. Per page, because each of
 * the three carries its own copy, and per rect, because the next notice may
 * be a different size. */
static diatom_rect g_ov_painted[FB_PAGES];

/* Black wherever `r` lies outside the picture. Inside it, the next blit has
 * already redrawn it. Writes only - the page is never read. */
static void clear_overlay(uint8_t *base, diatom_rect r, diatom_rect dst)
{
	int y, x;

	for (y = r.y; y < r.y + r.h; y++) {
		uint32_t *row = (uint32_t *)(base + (size_t)y * g_lstride);
		bool covered = y >= dst.y && y < dst.y + dst.h;

		for (x = r.x; x < r.x + r.w; x++) {
			if (covered && x >= dst.x && x < dst.x + dst.w) continue;
			row[x] = g_opaque;
		}
	}
}

/* The notice's part of one page's present: draw it, or take off what an
 * earlier one left. */
static void overlay_page(uint8_t *base, int page, diatom_rect dst)
{
	diatom_rect now = { ov_x0(), ov_y0(), g_ov_w, g_ov_h };
	diatom_rect *was = &g_ov_painted[page];

	if (was->w > 0 && (!g_ov_live || memcmp(was, &now, sizeof now) != 0)) {
		clear_overlay(base, *was, dst);
		was->w = 0;
	}
	if (g_ov_live && now.x >= 0 && now.y >= 0) {
		draw_overlay(base);
		*was = now;
	}
}

/* Wait until the mailbox is empty and no pan is in flight, and report the page
 * left on glass. The flip thread keeps running - callers want quiescence, not
 * teardown.
 *
 * Two callers, for the same underlying reason. A capture must read the page
 * that is actually displayed rather than whichever one the thread last got to,
 * or the same run at the same frame count yields different images. And a
 * handover must leave nothing in flight before another process starts panning
 * the same framebuffer, or the display switches between their page and ours
 * mid-refresh. */
static int flip_drain(void)
{
	int front;

	pthread_mutex_lock(&g_flip_mx);
	while (g_flip_running && (g_pending >= 0 || g_inflight >= 0))
		pthread_cond_wait(&g_flip_idle, &g_flip_mx);
	front = g_front;
	pthread_mutex_unlock(&g_flip_mx);
	return front;
}

/* Where a page is drawn: its shadow when turned, else fb0 itself. */
static uint8_t *page_base(int page)
{
	if (g_rot) return g_shadow + (size_t)page * (size_t)g_lh * g_lstride;
	return g_fb + (size_t)page * g_vinfo.yres * g_finfo.line_length;
}

/* The page as fb0 scans it out. */
static uint8_t *fb_page(int page)
{
	return g_fb + (size_t)page * g_vinfo.yres * g_finfo.line_length;
}

/* The shadow page turned onto its fb page, in 16x16 tiles so both sides stay
 * in cache: logical (x, y) is panel (y, yres - 1 - x). */
static void rot_commit(int page)
{
	const uint8_t *src = page_base(page);
	uint8_t *dst = fb_page(page);
	const size_t ll = g_finfo.line_length;
	int bx, by, x, y;

	if (!g_rot) return;
	for (by = 0; by < g_lh; by += 16)
		for (bx = 0; bx < g_lw; bx += 16) {
			int ye = by + 16 < g_lh ? by + 16 : g_lh;
			int xe = bx + 16 < g_lw ? bx + 16 : g_lw;
			for (x = bx; x < xe; x++) {
				uint32_t *d = (uint32_t *)(dst + (size_t)(g_lw - 1 - x) * ll);
				for (y = by; y < ye; y++)
					d[y] = ((const uint32_t *)(src + (size_t)y * g_lstride))[x];
			}
		}
}

static void clear_pages(void);

/* ---- The GL window, while a shader is set ---- */
static SDL_Window   *g_win;
static SDL_GLContext g_glc;
static bool          g_gl_ok;          /* gkdgl_init succeeded */
static int           g_gl_w, g_gl_h;
static diatom_rect   g_gl_dst;         /* the last frame's, for a grab */
static int           g_te_mark;        /* frames still to mark (gl_te_mark) */
static unsigned      g_te_prog;        /* its program; 0 = cannot mark */
/* Unpaced (fast-forward, or a core slower than the panel), a frame that comes
 * sooner than this after the last swap returned is not drawn (plorpos-7ny.19).
 * The Mali swap waits for the next vsync whatever the swap interval, so every
 * swap capped FF at the panel's rate; now the core runs ahead between swaps and
 * the next one waits only the rest of the interval, as None's mailbox does.
 * Three quarters of the panel's ~16.8 ms: a slower core's frames are >= 20 ms
 * apart and never skip. */
#define GL_SKIP_US 12600
static bool          g_gl_unpaced;     /* the host's last diatom_port_pace */
static uint64_t      g_gl_swapped;     /* when the last swap returned */

/* What gkdgl_set_chain last compiled. The launcher sends the chain before
 * every RUN, and a compile in the first frames, with the codec already
 * draining, cost 70-150 ms of warmup and an underrun now and then. */
static char g_drawn_path[DIATOM_SHADER_MAX_PASSES][1024];
static diatom_shader_pass g_drawn_pass[DIATOM_SHADER_MAX_PASSES];
static int  g_drawn_n;
static bool g_drawn_final_linear;
static void (*g_glUseProgram)(unsigned);
static void (*g_glDrawArrays)(unsigned, int, int);
static void (*g_glViewport)(int, int, int, int);
static void (*g_glBindFramebuffer)(unsigned, unsigned);

/* Whichever page the window left on glass becomes our front: the window pans
 * fb0 itself, in its own pages 0 and 1 (glswitch's layer log), and present and
 * park must not draw into the page being scanned out. */
static void gl_sync_front(void)
{
	struct fb_var_screeninfo v;

	if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) != 0) return;
	if (v.yoffset / g_vinfo.yres >= (unsigned)g_pages) return;
	pthread_mutex_lock(&g_flip_mx);
	g_front = (int)(v.yoffset / g_vinfo.yres);
	pthread_mutex_unlock(&g_flip_mx);
}

/* Mali transaction elimination: the GPU skips writing a 16x16 tile whose
 * content matches what it last wrote to that buffer. The launcher draws into
 * the same two pages while we are paused, so a tile we re-render unchanged
 * after Continue would keep the launcher's pixels (2026-10-06, egltest3: CPU
 * red survived in whole tiles). One pixel per tile in a near-black no frame
 * of ours would put there, on one frame per buffer, makes every tile differ;
 * the next frame writes them all. Meant to be invisible: 1/256 of the pixels,
 * near-black, for two frames.
 *
 * One draw of gkd_gl's quad (attribute 0, vertices 0-3, already bound) with
 * every other pixel discarded. 1350 scissored clears did the same job at
 * ~55 ms a frame - a 110 ms hitch at every Continue. Its own program, here
 * and not in gkd_gl.c, so the GKD's diatom stays as it is. */
static unsigned gl_te_program(void)
{
	static const char *vs =
		"#version 300 es\n"
		"in vec4 VertexCoord;\n"
		"void main() { gl_Position = VertexCoord; }\n";
	static const char *fs =
		"#version 300 es\n"
		"precision mediump float;\n"
		"out vec4 FragColor;\n"
		"void main() {\n"
		"\tivec2 p = ivec2(gl_FragCoord.xy);\n"
		"\tif (((p.x | p.y) & 15) != 0) discard;\n"
		"\tFragColor = vec4(0.0, 0.0, 1.0 / 255.0, 1.0);\n"
		"}\n";
	unsigned (*create_shader)(unsigned) = (unsigned (*)(unsigned))SDL_GL_GetProcAddress("glCreateShader");
	void (*source)(unsigned, int, const char *const *, const int *) =
		(void (*)(unsigned, int, const char *const *, const int *))SDL_GL_GetProcAddress("glShaderSource");
	void (*compile)(unsigned) = (void (*)(unsigned))SDL_GL_GetProcAddress("glCompileShader");
	unsigned (*create_program)(void) = (unsigned (*)(void))SDL_GL_GetProcAddress("glCreateProgram");
	void (*attach)(unsigned, unsigned) = (void (*)(unsigned, unsigned))SDL_GL_GetProcAddress("glAttachShader");
	void (*bind_attrib)(unsigned, unsigned, const char *) =
		(void (*)(unsigned, unsigned, const char *))SDL_GL_GetProcAddress("glBindAttribLocation");
	void (*link)(unsigned) = (void (*)(unsigned))SDL_GL_GetProcAddress("glLinkProgram");
	void (*get_programiv)(unsigned, unsigned, int *) =
		(void (*)(unsigned, unsigned, int *))SDL_GL_GetProcAddress("glGetProgramiv");
	void (*delete_shader)(unsigned) = (void (*)(unsigned))SDL_GL_GetProcAddress("glDeleteShader");
	unsigned v, f, p;
	int ok = 0;

	g_glUseProgram       = (void (*)(unsigned))SDL_GL_GetProcAddress("glUseProgram");
	g_glDrawArrays       = (void (*)(unsigned, int, int))SDL_GL_GetProcAddress("glDrawArrays");
	g_glViewport         = (void (*)(int, int, int, int))SDL_GL_GetProcAddress("glViewport");
	g_glBindFramebuffer  = (void (*)(unsigned, unsigned))SDL_GL_GetProcAddress("glBindFramebuffer");
	if (!create_shader || !source || !compile || !create_program || !attach ||
	    !bind_attrib || !link || !get_programiv || !delete_shader ||
	    !g_glUseProgram || !g_glDrawArrays || !g_glViewport || !g_glBindFramebuffer)
		return 0;
	v = create_shader(0x8B31);              /* GL_VERTEX_SHADER */
	f = create_shader(0x8B30);              /* GL_FRAGMENT_SHADER */
	source(v, 1, &vs, NULL);
	source(f, 1, &fs, NULL);
	compile(v);
	compile(f);
	p = create_program();
	attach(p, v);
	attach(p, f);
	bind_attrib(p, 0, "VertexCoord");       /* gkd_gl's A_VERTEX */
	link(p);
	delete_shader(v);
	delete_shader(f);
	get_programiv(p, 0x8B82, &ok);          /* GL_LINK_STATUS */
	return ok ? p : 0;
}

static void gl_te_mark(void)
{
	if (g_te_mark <= 0 || !g_te_prog) return;
	g_te_mark--;
	g_glBindFramebuffer(0x8D40, 0);         /* GL_FRAMEBUFFER */
	if (g_rot) g_glViewport(0, 0, g_gl_h, g_gl_w);   /* the whole panel */
	else       g_glViewport(0, 0, g_gl_w, g_gl_h);
	g_glUseProgram(g_te_prog);
	g_glDrawArrays(0x0005, 0, 4);           /* GL_TRIANGLE_STRIP */
}

static void gl_down(void)
{
	if (!g_win) return;
	if (g_gl_ok) gkdgl_shutdown();
	if (g_glc) SDL_GL_DeleteContext(g_glc);
	SDL_DestroyWindow(g_win);
	SDL_QuitSubSystem(SDL_INIT_VIDEO);
	g_win = NULL;
	g_glc = NULL;
	g_gl_ok = false;
	g_te_prog = 0;
	g_drawn_n = 0;
	gl_sync_front();
	/* The window drew into pages 0 and 1: wipe them before fbdev uses them,
	 * as a mode change does. */
	g_map_valid = false;
}

static bool gl_up(void)
{
	SDL_DisplayMode dm = { 0 };
	uint64_t t0 = diatom_port_now_us();
	char msg[96];
	struct sigaction sigs[DIATOM_FATAL_SIGNALS];
	int vok;

	/* Nothing of ours in flight before the window pans. */
	flip_drain();
	diatom_signals_save(sigs);
	vok = SDL_InitSubSystem(SDL_INIT_VIDEO);
	diatom_signals_restore(sigs);   /* plorpos-6ei.10, port_signals.h */
	if (vok != 0) {
		snprintf(msg, sizeof msg, "shader: no video: %s", SDL_GetError());
		diatom_port_log(DIATOM_LOG_WARN, msg);
		return false;
	}
	if (SDL_GetDesktopDisplayMode(0, &dm) != 0) {
		dm.w = (int)g_vinfo.xres;
		dm.h = (int)g_vinfo.yres;
	}
	/* As port/gkd.c and glswitch: GLES 3.0 for gkd_gl's 300 es shaders, and
	 * no alpha - a zero alpha byte is invisible on this panel. */
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
	SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
	SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
	SDL_GL_SetAttribute(SDL_GL_ALPHA_SIZE, 0);
	/* On pages 0 and 1, as the launcher's (TortOS plat_video_init): Mali's
	 * fbdev window takes every page the virtual height offers, fixed when it
	 * is made, and page 2 is the park page. Height put back afterwards. */
	{
		struct fb_var_screeninfo two = g_vinfo, back = g_vinfo;

		two.yres_virtual = 2 * g_vinfo.yres;
		two.yoffset = 0;
		if (g_pages > 2 && ioctl(g_fb_fd, FBIOPUT_VSCREENINFO, &two) == 0) {
			g_win = SDL_CreateWindow("diatom", 0, 0, dm.w, dm.h,
			                         SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
			back.yoffset = 0;
			if (ioctl(g_fb_fd, FBIOPUT_VSCREENINFO, &back) != 0)
				diatom_port_log(DIATOM_LOG_WARN, "shader: fb height not restored");
			gl_sync_front();
		}
	}
	if (!g_win)
		g_win = SDL_CreateWindow("diatom", 0, 0, dm.w, dm.h,
		                         SDL_WINDOW_OPENGL | SDL_WINDOW_FULLSCREEN | SDL_WINDOW_SHOWN);
	if (!g_win) {
		snprintf(msg, sizeof msg, "shader: no window: %s", SDL_GetError());
		diatom_port_log(DIATOM_LOG_WARN, msg);
		SDL_QuitSubSystem(SDL_INIT_VIDEO);
		return false;
	}
	g_glc = SDL_GL_CreateContext(g_win);
	g_gl_ok = g_glc && gkdgl_init();
	if (!g_gl_ok) {
		snprintf(msg, sizeof msg, "shader: no GL: %s", SDL_GetError());
		diatom_port_log(DIATOM_LOG_WARN, msg);
		gl_down();
		return false;
	}
	/* Interval 0: the swap returns at once (~1.2 ms) and the frame loop keeps
	 * its own clock, as the flip thread lets it. No tearing measured. */
	SDL_GL_SetSwapInterval(0);
	SDL_GL_GetDrawableSize(g_win, &g_gl_w, &g_gl_h);
	/* Turned (g_rot): every gkdgl call takes the picture's size, which our
	 * SDL's mali driver already makes the window's. */
	if (g_rot && g_gl_w < g_gl_h) { int t = g_gl_w; g_gl_w = g_gl_h; g_gl_h = t; }
	gkdgl_set_rot90(g_rot);
	g_gl_ov_dirty = true;
	g_te_prog = gl_te_program();
	if (!g_te_prog) diatom_port_log(DIATOM_LOG_WARN, "shader: no TE mark program");
	g_te_mark = 2;
	snprintf(msg, sizeof msg, "shader: GL window %dx%d up in %llu ms", g_gl_w, g_gl_h,
	         (unsigned long long)((diatom_port_now_us() - t0) / 1000));
	diatom_port_log(DIATOM_LOG_INFO, msg);
	return true;
}

static bool chain_is_drawn(void)
{
	int i;

	if (!g_win || g_sh_n != g_drawn_n || g_sh_final_linear != g_drawn_final_linear)
		return false;
	for (i = 0; i < g_sh_n; i++)
		if (g_sh_pass[i].linear != g_drawn_pass[i].linear ||
		    g_sh_pass[i].scale != g_drawn_pass[i].scale ||
		    strcmp(g_sh_path[i], g_drawn_path[i]) != 0)
			return false;
	return true;
}

/* Make what was asked for what is drawing. */
static void shader_reconcile(void)
{
	char err[512], *c;
	int i;

	g_sh_dirty = false;
	if (chain_is_drawn()) return;
	if (g_sh_n == 0) {
		if (g_win) {
			gl_down();
			diatom_port_log(DIATOM_LOG_INFO, "shader: None, GL window down");
		}
		return;
	}
	if (!g_win && !gl_up()) { g_sh_n = 0; return; }
	g_drawn_n = 0;
	if (gkdgl_set_chain(g_sh_pass, g_sh_n, g_sh_final_linear, err, sizeof err)) {
		for (i = 0; i < g_sh_n; i++) {
			memcpy(g_drawn_path[i], g_sh_path[i], sizeof g_drawn_path[i]);
			g_drawn_pass[i] = g_sh_pass[i];
		}
		g_drawn_n = g_sh_n;
		g_drawn_final_linear = g_sh_final_linear;
	} else {
		char msg[600];

		for (c = err; *c; c++) if (*c == '\n' || *c == '\t' || *c == '\r') *c = ' ';
		snprintf(msg, sizeof msg, "shader: %s; drawing None", err);
		diatom_port_log(DIATOM_LOG_WARN, msg);
		g_sh_n = 0;
		gl_down();
	}
}

/* Before a handover with the window up: the GPU done, and the window's last
 * flip landed - its swap returns before the pan does - so the park below is
 * the only pan in flight. Two refreshes, not a teardown: the window stays,
 * idle, as the launcher's own does while a game runs (glswitch peer), and
 * Continue costs nothing. */
static void gl_quiesce(void)
{
	void (*finish)(void) = (void (*)(void))SDL_GL_GetProcAddress("glFinish");

	if (finish) finish();
	usleep(34000);
	gl_sync_front();
}

/* The GKD's level bar (port/gkd.c draw_osd) at this panel's size, which is the
 * fbdev bar's (draw_gain_bar): same rows, same tints. */
static void gl_osd(void)
{
	const int pad = 3, bar = 6;
	diatom_rect r;

	if (diatom_port_now_us() >= g_osd_until) return;
	r.x = 0; r.y = 0; r.w = g_gl_w; r.h = pad * 2 + bar;
	gkdgl_fill(g_gl_w, g_gl_h, r, 0, 0, 0, 128);
	r.y = pad; r.h = bar;
	gkdgl_fill(g_gl_w, g_gl_h, r, 60, 62, 72, 255);
	r.w = g_osd_level < 0 || g_osd_max <= 0 ? 0 : g_gl_w * g_osd_level / g_osd_max;
	if (g_osd_kind) gkdgl_fill(g_gl_w, g_gl_h, r, 255, 206, 128, 255);
	else            gkdgl_fill(g_gl_w, g_gl_h, r,  61, 214, 255, 255);
}

static void gl_present(const void *src, int w, int h, size_t pitch,
                       diatom_pixfmt fmt, diatom_rect dst)
{
	gkdgl_upload(src, w, h, pitch, fmt);
	g_gl_dst = dst;
	gkdgl_draw(g_gl_w, g_gl_h, dst, false);
	if (g_ov && diatom_port_now_us() < g_ov_until) {
		diatom_rect r = { ov_x0(), ov_y0(), g_ov_w, g_ov_h };

		if (g_gl_ov_dirty) {
			gkdgl_overlay_set(g_ov, g_ov_w, g_ov_h);
			g_gl_ov_dirty = false;
		}
		gkdgl_overlay_draw(g_gl_w, g_gl_h, r);
	}
	gl_osd();
	gl_te_mark();
	SDL_GL_SwapWindow(g_win);
	g_gl_swapped = diatom_port_now_us();
	pthread_mutex_lock(&g_flip_mx);
	g_presented = true;
	pthread_mutex_unlock(&g_flip_mx);
}

void diatom_port_present_stop(diatom_park park_mode)
{
	int front, park;
	struct fb_var_screeninfo v;
	bool was_presenting;

	audio_release();   /* a pause or the end of a game: see audio_claim */

	if (!g_fb) return;
	if (g_win && g_presented) gl_quiesce();   /* else not ours on glass */
	if (g_win) g_te_mark = 2;                 /* the launcher draws next */
	front = flip_drain();

	was_presenting = g_presented;
	if (was_presenting) g_handed_over = true;
	g_presented = false;

	/* Nothing presented since the last stop means somebody else has the
	 * display, and parking would TAKE it - which is what happens when a
	 * player quits from the launcher's in-game menu. Diatom paused at MENU,
	 * the launcher has been drawing its menu ever since, and a park here
	 * seized the panel to show a black page for 150ms before the launcher
	 * got it back. Measured: a pan to the park page landing between two of
	 * the launcher's own, with nothing of Diatom's on screen either side.
	 *
	 * Draining still matters - it is cheap and it costs nothing to be sure
	 * the flip thread is idle - but the pan does not happen. */
	if (!was_presenting) return;

	/* Quiescent is necessary and not sufficient.
	 *
	 * The launcher renders into the SAME framebuffer - measured from its side,
	 * the shelf lands in fb0 with every pixel opaque, so there is one buffer
	 * and not two composited layers. This port uses three pages; a launcher
	 * double-buffering through GL uses two, from yoffset 0 upward. Those
	 * overlap. So a handover that stops on page 0 or 1 leaves the panel
	 * scanning out a page the launcher is about to draw its shelf into, and
	 * the result is interleaved bands of game and shelf - which is what the
	 * 240fps capture showed, rather than the single sweeping boundary two
	 * panners would make.
	 *
	 * Park on the TOP page, which a two-page consumer does not reach. This is
	 * a mitigation with a stated assumption, not a guarantee: nothing here can
	 * stop another process rendering into whatever page it likes. What it does
	 * is make the common case - a fresh consumer taking the low pages - safe,
	 * for the cost of one pan.
	 *
	 * The content parked is up to two frames old in a three-page rotation. At
	 * a handover the last frames are a paused or ending game, so that is
	 * imperceptible, and a stale frame for 30ms is a better trade than a torn
	 * one. */
	if (g_pages < 2 || g_fb_fd < 0) return;
	park = g_pages - 1;

	if (park_mode == DIATOM_PARK_BLANK) {
		/* Opaque black, never a memset to zero: a zero alpha byte makes the
		 * pixel invisible on this panel rather than black, which is the trap
		 * documented at g_opaque and cost a day in 2026-08-24. */
		uint32_t *q = (uint32_t *)fb_page(park);
		size_t n = (size_t)g_vinfo.yres * g_finfo.line_length / sizeof *q, i;

		for (i = 0; i < n; i++) q[i] = g_opaque;
		if (g_rot) {
			q = (uint32_t *)page_base(park);
			n = (size_t)g_lh * g_lstride / sizeof *q;
			for (i = 0; i < n; i++) q[i] = g_opaque;
		}
	} else {
		if (front == park) return;
		memcpy(fb_page(park), fb_page(front),
		       (size_t)g_vinfo.yres * g_finfo.line_length);
		if (g_rot) memcpy(page_base(park), page_base(front), (size_t)g_lh * g_lstride);
	}

	v = g_vinfo;
	v.yoffset  = (uint32_t)park * v.yres;
	v.activate = FB_ACTIVATE_VBL;
	if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &v) != 0) {
		diatom_port_log(DIATOM_LOG_WARN, "pan to park page failed");
		return;
	}
	pthread_mutex_lock(&g_flip_mx);
	g_front = park;
	pthread_mutex_unlock(&g_flip_mx);
}


static void *flip_worker(void *arg)
{
	struct fb_var_screeninfo v = g_vinfo;
	uint64_t returned = 0;   /* when the last pan came back from its vsync */

	pthread_mutex_lock(&g_flip_mx);
	while (!g_flip_stop) {
		int page;
		uint64_t now;

		if (g_pending < 0) {
			pthread_cond_wait(&g_flip_cv, &g_flip_mx);
			continue;
		}
		page = g_pending;
		g_pending  = -1;
		g_inflight = page;
		pthread_cond_broadcast(&g_flip_idle);   /* a paced present waits on this */
		pthread_mutex_unlock(&g_flip_mx);

		/* Out of the blanking first: see PAN_GUARD_US. */
		now = diatom_port_now_us();
		if (returned && now < returned + PAN_GUARD_US)
			usleep((useconds_t)(returned + PAN_GUARD_US - now));

		/* Blocks until the address latches at a vsync - the whole reason
		 * this thread exists. */
		v.yoffset  = (uint32_t)page * v.yres;
		v.activate = FB_ACTIVATE_VBL;
		if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &v) != 0)
			diatom_port_log(DIATOM_LOG_WARN, "pan failed in flip thread");
		returned = diatom_port_now_us();

		pthread_mutex_lock(&g_flip_mx);
		g_front    = page;
		g_inflight = -1;
		pthread_cond_broadcast(&g_flip_idle);
	}
	pthread_mutex_unlock(&g_flip_mx);
	return arg;
}

/* ---------- the audio sink (ADR-0029) ------------------------------------- */

/* What is open now. Empty means the default device; it is also what the host
 * is told, so "" reads as "wherever this device sends sound by default" rather
 * than as a name nobody recognizes. */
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
static SDL_AudioDeviceID audio_open_id(const char *name)
{
	SDL_AudioSpec want, have;
	SDL_AudioDeviceID id;

	if (name && *name) setenv("AUDIODEV", name, 1);
	else               unsetenv("AUDIODEV");

	SDL_memset(&want, 0, sizeof want);
	want.freq     = AUDIO_RATE;
	want.format   = AUDIO_S16SYS;
	want.channels = 2;
	/* 2048, not the Brick's 1024: at 1024 the RG SP's codec underran about
	 * once a minute in play (ActRaiser and Adventure Island IV, 60 s each,
	 * one "underrun occurred" apiece, the NES one 19 s in); at 2048 none in
	 * the same runs nor in Advance Wars. Costs ~21 ms of latency
	 * (plorpos-7ny.12, 2026-10-06). */
	want.samples  = 2048;

	if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		return 0;
	/* allowed_changes 0: SDL hands back exactly this spec and converts behind
	 * it, so a sink running at another rate never reaches the resampler and
	 * caps.audio_rate stays true across a reopen. */
	id = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	if (!id) return 0;
	SDL_PauseAudioDevice(id, 0);
	/* What SDL actually negotiated, not what was asked for. A sink can open
	 * cleanly and then not carry sound, and when that happened on 2026-09-05
	 * there was no way to tell from outside whether SDL had agreed to
	 * something the device could not service. */
	{
		char msg[192];

		snprintf(msg, sizeof msg,
		         "audio: opened %s at %d Hz, %d ch, %d frames/period, %u byte buffer",
		         name && *name ? name : "the default device",
		         have.freq, have.channels, have.samples, have.size);
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}
	return id;
}

/* Synchronous, for the rare paths that switch a held sink (audio_set, a sink
 * that died); a claim and a release go through the handover thread below. */
static bool audio_open(const char *name)
{
	if (g_audio) { SDL_CloseAudioDevice(g_audio); g_audio = 0; }
	g_audio = audio_open_id(name);
	return g_audio != 0;
}

/* THE CODEC IS HANDED OVER, NOT SHARED (plorpos-7ny.10). BaseOS's `default`
 * is the codec itself, one opener at a time, and no dmix can be put in front
 * of it: the kernel has no SysV IPC, which dmix needs for its semaphore
 * ("unable to create IPC semaphore: Function not implemented", 2026-10-06).
 * Held from boot as on the Brick, it kept Muse ("open default: Device or
 * resource busy") and native PICO-8 (no sound at all) off the speaker.
 *
 * So it is held only while a game is running and not quieted: claimed by the
 * first frames that arrive, let go at every present_stop (a pause or the end
 * of a game) and while the launcher has the game quiet because Muse plays.
 * A claim that finds it busy - Muse still letting go - is retried once a
 * second; until then the frames are taken and go nowhere, as a quiet game's
 * do. */
static uint64_t g_audio_retry_us;
static bool     g_audio_refused;

/* And handed over OFF the frame loop. Through BaseOS's `default` an open costs
 * ~250 ms and a close ~250 ms - its hooks switch the speaker and line-out amp
 * (2026-10-06, pcmtime: hw:0,0 opens and closes in 0 ms) - and SDL adds two
 * periods' sleep to a close. Done inline that was 415 ms between Menu and the
 * menu, and a 250 ms freeze at every Continue and game start. So a thread does
 * both, one at a time and in the order asked; the loop only says what it wants
 * and adopts a device once it is open. Until then frames go nowhere, as above:
 * the picture resumes at once and the sound ~0.3 s later. */
static pthread_t         g_hand_thread;
static bool              g_hand_running;
static pthread_mutex_t   g_hand_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t    g_hand_cv = PTHREAD_COND_INITIALIZER;
static bool              g_hand_stop;
static bool              g_hand_want;        /* the loop wants the codec */
static bool              g_hand_open_req;    /* ...and the thread has not started on it */
static bool              g_hand_inflight;    /* the thread is opening */
static char              g_hand_dev[128];
static SDL_AudioDeviceID g_hand_close_id;    /* to close next */
static SDL_AudioDeviceID g_hand_opened;      /* open, not yet adopted */
static bool              g_hand_failed;
static char              g_hand_err[128];

static void *hand_worker(void *arg)
{
	pthread_mutex_lock(&g_hand_mx);
	for (;;) {
		if (g_hand_close_id) {
			SDL_AudioDeviceID id = g_hand_close_id;

			g_hand_close_id = 0;
			pthread_mutex_unlock(&g_hand_mx);
			SDL_CloseAudioDevice(id);
			pthread_mutex_lock(&g_hand_mx);
		} else if (g_hand_open_req && !g_hand_stop) {
			char dev[sizeof g_hand_dev];
			SDL_AudioDeviceID id;

			g_hand_open_req = false;
			g_hand_inflight = true;
			memcpy(dev, g_hand_dev, sizeof dev);
			pthread_mutex_unlock(&g_hand_mx);
			id = audio_open_id(dev);
			pthread_mutex_lock(&g_hand_mx);
			g_hand_inflight = false;
			if (!g_hand_want) {
				if (id) g_hand_close_id = id;   /* let go while it opened */
			} else if (id) {
				g_hand_opened = id;
			} else {
				g_hand_failed = true;
				snprintf(g_hand_err, sizeof g_hand_err, "%s", SDL_GetError());
			}
		} else if (g_hand_stop) {
			break;
		} else {
			pthread_cond_wait(&g_hand_cv, &g_hand_mx);
		}
	}
	pthread_mutex_unlock(&g_hand_mx);
	return arg;
}

static void audio_release(void)
{
	SDL_AudioDeviceID id = g_audio;

	g_audio = 0;
	g_audio_retry_us = 0;
	g_ad_t0 = 0;
	if (id) {
		/* Silent now, closed when the thread gets to it. */
		SDL_PauseAudioDevice(id, 1);
		SDL_ClearQueuedAudio(id);
	}
	if (!g_hand_running) {
		if (id) SDL_CloseAudioDevice(id);
		return;
	}
	pthread_mutex_lock(&g_hand_mx);
	g_hand_want = false;
	g_hand_open_req = false;
	g_hand_failed = false;
	/* Opened but not adopted yet: never at once with g_audio, which adoption
	 * clears it for. */
	if (!id) id = g_hand_opened;
	g_hand_opened = 0;
	if (id) {
		if (g_hand_close_id) SDL_CloseAudioDevice(g_hand_close_id);   /* not expected */
		g_hand_close_id = id;
		pthread_cond_signal(&g_hand_cv);
	}
	pthread_mutex_unlock(&g_hand_mx);
}

static void audio_debug_tick(void)
{
	uint64_t now;
	size_t q;

	if (!g_audio_debug) return;
	if (!g_audio) { g_ad_t0 = 0; return; }
	now = diatom_port_now_us();
	q = diatom_port_audio_queued();
	g_ad_frames++;
	if (!g_ad_t0) {
		g_ad_t0 = now; g_ad_written = 0; g_ad_frames = 0; g_ad_q0 = q;
		return;
	}
	if (now - g_ad_t0 >= 5000000ull) {
		double secs = (double)(now - g_ad_t0) / 1e6;
		char msg[192];

		snprintf(msg, sizeof msg,
		         "audio debug: %.3f fps, wrote %.1f/s, codec took %.1f/s, queued %zu",
		         g_ad_frames / secs, g_ad_written / secs,
		         ((double)g_ad_written + (double)g_ad_q0 - (double)q) / secs, q);
		diatom_port_log(DIATOM_LOG_INFO, msg);
		g_ad_t0 = now; g_ad_written = 0; g_ad_frames = 0; g_ad_q0 = q;
	}
}

/* Adopted from the handover thread, the codec has been playing SDL's own
 * silence and holds nothing of ours: start the queue at rate control's target,
 * in silence. Started empty, it only ever refilled at the controller's 0.5% -
 * seconds below target, winding the integral to -0.45 - and the overshoot that
 * followed put the 2048-frame sawtooth's peaks over capacity: Advance Wars
 * dropped 97-227 frames after each Continue (plorpos-7ny.23). Queued when the
 * thread opens instead, it was played out before the loop adopted it. The
 * latency is the target's, as in steady play. */
static void audio_prime(void)
{
	static const int16_t silence[AUDIO_BUFFER_FRAMES / 2 * 2];

	SDL_QueueAudio(g_audio, silence, sizeof silence);
}

static bool audio_claim(void)
{
	uint64_t now;

	char err[128];

	if (g_audio) return true;
	now = diatom_port_now_us();
	if (!g_hand_running) {
		if (now < g_audio_retry_us) return false;
		if (audio_open(g_audio_dev[0] ? g_audio_dev : NULL)) {
			g_audio_refused = false;
			return true;
		}
		snprintf(err, sizeof err, "%s", SDL_GetError());
	} else {
		pthread_mutex_lock(&g_hand_mx);
		if (g_hand_opened) {
			g_audio = g_hand_opened;
			g_hand_opened = 0;
			pthread_mutex_unlock(&g_hand_mx);
			g_audio_refused = false;
			audio_prime();
			return true;
		}
		if (!g_hand_failed) {
			/* Asked for already, or ask now: the answer comes frames later.
			 * An open still running from before a release is wanted again
			 * rather than asked for twice. */
			if (!g_hand_want && now >= g_audio_retry_us) {
				g_hand_want = true;
				if (!g_hand_inflight) {
					g_hand_open_req = true;
					snprintf(g_hand_dev, sizeof g_hand_dev, "%s", g_audio_dev);
					pthread_cond_signal(&g_hand_cv);
				}
			}
			pthread_mutex_unlock(&g_hand_mx);
			return false;
		}
		g_hand_failed = false;
		g_hand_want = false;
		snprintf(err, sizeof err, "%s", g_hand_err);
		pthread_mutex_unlock(&g_hand_mx);
	}
	if (!g_audio_refused) {      /* once per refusal, not once a second */
		char msg[192];

		snprintf(msg, sizeof msg, "audio: codec busy (%s); retrying each second", err);
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}
	g_audio_refused = true;
	g_audio_retry_us = now + 1000000ull;
	return false;
}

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
	/* Not holding the codec: remembered for the next claim, not opened. */
	if (!g_audio) {
		snprintf(g_audio_dev, sizeof g_audio_dev, "%s", want);
		diatom_port_audio_get(actual, cap);
		return true;
	}

	ok = audio_open(name);

	if (!ok) {
		char msg[192];

		snprintf(msg, sizeof msg, "audio: %s unavailable (%s); using the default",
		         name && *name ? name : "the default device", SDL_GetError());
		diatom_port_log(DIATOM_LOG_WARN, msg);
		/* The default, and if even that will not open, silence - which the
		 * write path already handles. Never a reason to stop. */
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

	g_mixer_fd = open("/dev/snd/controlC0", O_RDWR);
	g_disp_fd  = open("/dev/disp", O_RDWR);
	jack_open();
	g_input_debug   = getenv("DIATOM_INPUT_DEBUG") != NULL;
	g_present_debug = getenv("DIATOM_PRESENT_DEBUG") != NULL;
	g_audio_debug   = getenv("DIATOM_AUDIO_DEBUG") != NULL;

	/* No SDL_INIT_VIDEO: presentation does not go through SDL at all, and the
	 * mali video driver would otherwise claim the display. */
	/* Audio is initialised SEPARATELY and is allowed to fail. A subsystem that
	 * will not come up must not take the rest of the port with it - see the
	 * open below for why silence beats refusing to start. Rolled into one
	 * SDL_Init, a missing or busy audio device is indistinguishable from a
	 * missing display and kills both. */
	if (SDL_Init(SDL_INIT_EVENTS | SDL_INIT_JOYSTICK) != 0) {
		fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
		return false;
	}

	g_fb_fd = open("/dev/fb0", O_RDWR);
	if (g_fb_fd < 0) { perror("open /dev/fb0"); return false; }
	if (ioctl(g_fb_fd, FBIOGET_FSCREENINFO, &g_finfo) != 0 ||
	    ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &g_vinfo) != 0) {
		perror("FBIOGET_SCREENINFO");
		return false;
	}
	if (g_vinfo.bits_per_pixel != 32) {
		/* The panel runs 32bpp (measured); anything else means the display
		 * setup changed and this port needs to learn the new format, not
		 * guess at it. */
		fprintf(stderr, "fb0 is %ubpp, port expects 32\n", g_vinfo.bits_per_pixel);
		return false;
	}

	/* The panel's memory holds five pages but fb0 is set up as two tall,
	 * and a pan past the virtual height is refused. Asked for FB_PAGES -
	 * measured 2026-10-06: accepted, and the launcher's EGL window, which
	 * shares fb0, carries on flipping its own two. */
	if (g_vinfo.yres_virtual < FB_PAGES * g_vinfo.yres &&
	    g_finfo.smem_len >= (size_t)FB_PAGES * g_vinfo.yres * g_finfo.line_length) {
		struct fb_var_screeninfo v = g_vinfo;
		v.yres_virtual = FB_PAGES * g_vinfo.yres;
		if (ioctl(g_fb_fd, FBIOPUT_VSCREENINFO, &v) != 0 ||
		    ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &g_vinfo) != 0)
			diatom_port_log(DIATOM_LOG_WARN, "fb0: could not grow the virtual height");
	}
	g_pages = (int)(g_vinfo.yres_virtual / g_vinfo.yres);
	if ((size_t)g_pages * g_vinfo.yres * g_finfo.line_length > g_finfo.smem_len)
		g_pages = (int)(g_finfo.smem_len / ((size_t)g_vinfo.yres * g_finfo.line_length));
	if (g_pages > FB_PAGES) g_pages = FB_PAGES;
	if (g_pages < 1) { fprintf(stderr, "fb0 too small for one page\n"); return false; }

	g_fb_size = (size_t)g_pages * g_vinfo.yres * g_finfo.line_length;
	g_fb = mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
	if (g_fb == MAP_FAILED) { perror("mmap fb0"); g_fb = NULL; return false; }

	g_lw = (int)g_vinfo.xres;
	g_lh = (int)g_vinfo.yres;
	g_lstride = g_finfo.line_length;
	{
		const char *ccw = getenv("SDL_PANEL_CCW");

		if (ccw && atoi(ccw) == 90 && g_vinfo.yres > g_vinfo.xres) {
			g_lw = (int)g_vinfo.yres;
			g_lh = (int)g_vinfo.xres;
			g_lstride = (size_t)g_lw * 4;
			g_shadow = malloc((size_t)g_pages * (size_t)g_lh * g_lstride);
			g_rot = g_shadow != NULL;
			if (!g_rot) {
				g_lw = (int)g_vinfo.xres;
				g_lh = (int)g_vinfo.yres;
				g_lstride = g_finfo.line_length;
				diatom_port_log(DIATOM_LOG_WARN, "fb0: no memory for the turned pages");
			}
		}
	}

	if (g_vinfo.transp.length > 0)
		g_opaque = ((1u << g_vinfo.transp.length) - 1) << g_vinfo.transp.offset;

	/* Opaque black, not memset zero: zero alpha is invisible, see g_opaque. */
	clear_pages();

	/* Start from a known page. The mailbox needs three pages - front, in
	 * flight, drawing; fewer, or a refused pan, means single-buffered
	 * drawing straight to glass: can tear, still works. */
	g_vinfo.yoffset = 0;
	if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &g_vinfo) != 0 || g_pages < 3) {
		g_pan_broken = true;
		diatom_port_log(DIATOM_LOG_WARN, "fb0 pan or pages unavailable; single-buffered");
	} else if (pthread_create(&g_flip_thread, NULL, flip_worker, NULL) != 0) {
		g_pan_broken = true;
		diatom_port_log(DIATOM_LOG_WARN, "no flip thread; single-buffered");
	} else {
		g_flip_running = true;
	}
	g_front = 0;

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
	/* Only the subsystem here: the codec itself is claimed by the first
	 * frames of a game and let go between games (audio_claim, below). */
	if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		fprintf(stderr, "audio unavailable (%s); continuing without sound\n",
		        SDL_GetError());
	else if (pthread_create(&g_hand_thread, NULL, hand_worker, NULL) == 0)
		g_hand_running = true;
	else   /* the handover inline, slow but sound */
		diatom_port_log(DIATOM_LOG_WARN, "audio: no handover thread; handing over inline");

	/* Every button, the d-pad and the volume keys are one joystick,
	 * "ANBERNIC-keys"; the power key is the PMIC's and the launcher's. */
	if (SDL_NumJoysticks() > 0)
		g_joy = SDL_JoystickOpen(0);
	if (g_joy) joy_codes_init(g_joy);
	if (!g_joy)
		diatom_port_log(DIATOM_LOG_WARN, "no joystick found; no game input");

	{
		char msg[160];
		snprintf(msg, sizeof msg,
		         "h700: fb %ux%u stride %u, %d page(s), rgba at %u/%u/%u/%u+%u, audio %d Hz, joystick %s",
		         g_vinfo.xres, g_vinfo.yres, g_finfo.line_length, g_pages,
		         g_vinfo.red.offset, g_vinfo.green.offset, g_vinfo.blue.offset,
		         g_vinfo.transp.offset, g_vinfo.transp.length,
		         AUDIO_RATE, g_joy ? SDL_JoystickName(g_joy) : "none");
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}

	out->surface_w           = g_lw;
	out->surface_h           = g_lh;
	/* `have` is untouched when the open failed, so the rate comes from what
	 * was asked for: the resampler still needs a target to convert into,
	 * and a zero here would divide. */
	out->audio_rate          = AUDIO_RATE;
	out->audio_buffer_frames = SDL_WasInit(SDL_INIT_AUDIO) ? AUDIO_BUFFER_FRAMES : 0;
	out->present_blocks      = false;
	return true;
}

void diatom_port_shutdown(void)
{
	gl_down();
	if (g_flip_running) {
		pthread_mutex_lock(&g_flip_mx);
		g_flip_stop = true;
		pthread_cond_signal(&g_flip_cv);
		pthread_mutex_unlock(&g_flip_mx);
		pthread_join(g_flip_thread, NULL);
	}
	free(g_colmap);
	free(g_rowmap);
	free(g_ov_under);
	g_ov_under = NULL;
	g_ov_under_cap = 0;
	/* The level stays where the player left it: a user setting, and the
	 * register's mute (raw 0) strands nothing - the launcher's next level
	 * write lifts it. */
	if (g_mixer_fd >= 0) { close(g_mixer_fd); g_mixer_fd = -1; }
	/* Brightness is NOT restored: it is a user setting and the launcher
	 * re-applies its own on resume anyway. Unlike the speaker switch, leaving
	 * it strands nothing - the launcher's own control can always move it. */
	if (g_disp_fd >= 0) { close(g_disp_fd); g_disp_fd = -1; }
	if (g_fb)         munmap(g_fb, g_fb_size);
	if (g_fb_fd >= 0) close(g_fb_fd);
	if (g_joy)        SDL_JoystickClose(g_joy);
	audio_release();
	if (g_hand_running) {
		pthread_mutex_lock(&g_hand_mx);
		g_hand_stop = true;
		pthread_cond_signal(&g_hand_cv);
		pthread_mutex_unlock(&g_hand_mx);
		pthread_join(g_hand_thread, NULL);   /* after the close it was given */
		g_hand_running = false;
		if (g_hand_opened) SDL_CloseAudioDevice(g_hand_opened);
	}
	SDL_Quit();
}

/* One axis of the resampling map.
 *
 * Sharp-bilinear: take the bilinear weight, then steepen the ramp by the scale
 * factor so the blend spans one DESTINATION pixel rather than one source
 * pixel. Interior pixels come out exact and only the pixel straddling a source
 * boundary is mixed, which is why it looks like integer scaling with the
 * unevenness taken out rather than like a blur.
 *
 * At an integer factor the steepened weight lands on 0 or 1 for every pixel,
 * so the output is identical to nearest by construction - the `integer-sharp`
 * preset exists to demonstrate exactly that.
 *
 * Doubles here are free: this runs once per geometry or filter change, and the
 * per-pixel work uses only the integers it produces. */
static diatom_tap *build_map(int src, int dst, diatom_filter filter)
{
	diatom_tap *m;
	double scale;
	int i;

	if (src <= 0 || dst <= 0) return NULL;
	m = malloc((size_t)dst * sizeof *m);
	if (!m) return NULL;
	scale = (double)dst / (double)src;

	for (i = 0; i < dst; i++) {
		double c  = ((double)i + 0.5) / scale - 0.5;   /* source coordinate */
		int    p  = (int)floor(c);
		double fr = c - (double)p;

		if (filter == DIATOM_FILTER_SHARP) {   /* LINEAR keeps the plain weight */
			fr = (fr - 0.5) * scale + 0.5;
			if (fr < 0.0) fr = 0.0;
			if (fr > 1.0) fr = 1.0;
		}

		/* Clamp at the edges: no pixel outside the source to blend towards. */
		if (p < 0)        { p = 0;       fr = 0.0; }
		if (p >= src - 1) { p = src - 1; fr = 0.0; }

		if (filter == DIATOM_FILTER_NEAREST) {
			if (fr >= 0.5 && p + 1 < src) p++;
			fr = 0.0;
		}

		m[i].idx = p;
		m[i].w   = (int)(fr * 256.0 + 0.5);
		if (m[i].w > 256) m[i].w = 256;
	}

	/* Collapse a map whose every weight is 0 or 256 onto the fast path. At a
	 * whole factor sharp-bilinear is a no-op by construction, and this makes it
	 * a no-op in cost too: measured, sharp on an integer rect was paying 2.4 ms
	 * a frame to compute the same pixels. */
	for (i = 0; i < dst; i++)
		if (m[i].w != 0 && m[i].w != 256) return m;
	for (i = 0; i < dst; i++)
		if (m[i].w == 256) { m[i].idx++; m[i].w = 0; }
	return m;
}

static bool ensure_maps(int src_w, int src_h, diatom_rect dst,
                        diatom_filter filter)
{
	if (g_map_valid && src_w == g_map_src_w && src_h == g_map_src_h &&
	    filter == g_map_filter && !memcmp(&dst, &g_map_dst, sizeof dst))
		return true;

	free(g_colmap);
	free(g_rowmap);
	g_colmap = build_map(src_w, dst.w, filter);
	g_rowmap = build_map(src_h, dst.h, filter);
	g_map_valid = g_colmap && g_rowmap;
	if (!g_map_valid) return false;

	g_map_src_w = src_w;
	g_map_src_h = src_h;
	g_map_dst   = dst;
	g_map_filter = filter;
	return true;
}

static inline diatom_rgb un565(uint16_t c)
{
	diatom_rgb v;
	int r = (c >> 11) & 0x1f, g = (c >> 5) & 0x3f, b = c & 0x1f;
	v.r = (int)((r << 3) | (r >> 2));
	v.g = (int)((g << 2) | (g >> 4));
	v.b = (int)((b << 3) | (b >> 2));
	return v;
}

static inline diatom_rgb un8888(uint32_t c)
{
	diatom_rgb v;
	v.r = (int)((c >> 16) & 0xff);
	v.g = (int)((c >>  8) & 0xff);
	v.b = (int)( c        & 0xff);
	return v;
}

/* Converted source rows, so a source pixel is converted ONCE rather than once
 * per destination pixel that samples it.
 *
 * Measured 2026-08-25: at 256x224 into 1024x768 the naive loop costs 7.52 ms
 * and this costs 3.37 ms, a 2.23x saving, because 4x horizontal and 3.4x
 * vertical scaling meant roughly thirteen redundant conversions of every source
 * pixel. The same measurement showed framebuffer memory is exactly as fast as
 * ordinary heap - 418 MB/s either way - so the cost was never the write, and
 * the disp2 hardware scaler would have been solving the wrong problem.
 *
 * Two slots because a blended row needs the source row above and below. Rows
 * are looked up by index, so consecutive destination rows sampling the same
 * source row convert nothing at all. */
#define ROWCACHE_MAX 2048     /* widest source in the matrix is 512 (SNES hires) */
static uint32_t g_rc[2][ROWCACHE_MAX];
static int      g_rc_row[2] = { -1, -1 };

static const uint32_t *cache_row(const void *src, size_t pitch, diatom_pixfmt fmt,
                                 int row, int src_w)
{
	const unsigned ro = g_vinfo.red.offset;
	const unsigned go = g_vinfo.green.offset;
	const unsigned bo = g_vinfo.blue.offset;
	const uint32_t opaque = g_opaque;
	uint32_t *dst;
	int slot, x;

	if (g_rc_row[0] == row) return g_rc[0];
	if (g_rc_row[1] == row) return g_rc[1];

	/* Evict the older row. Destination rows advance monotonically, so the
	 * lower index is the one that will not be wanted again. */
	slot = (g_rc_row[0] <= g_rc_row[1]) ? 0 : 1;
	dst  = g_rc[slot];

	if (fmt == DIATOM_PIX_RGB565) {
		const uint16_t *in = (const uint16_t *)((const uint8_t *)src + (size_t)row * pitch);
		for (x = 0; x < src_w; x++) {
			const uint16_t c = in[x];
			const uint32_t r = (c >> 11) & 0x1f, g = (c >> 5) & 0x3f, b = c & 0x1f;
			dst[x] = opaque
			       | (((r << 3) | (r >> 2)) << ro)
			       | (((g << 2) | (g >> 4)) << go)
			       | (((b << 3) | (b >> 2)) << bo);
		}
	} else {
		const uint32_t *in = (const uint32_t *)((const uint8_t *)src + (size_t)row * pitch);
		for (x = 0; x < src_w; x++) {
			const uint32_t c = in[x];
			dst[x] = opaque
			       | (((c >> 16) & 0xff) << ro)
			       | (((c >>  8) & 0xff) << go)
			       | (( c        & 0xff) << bo);
		}
	}
	g_rc_row[slot] = row;
	return dst;
}

static inline diatom_rgb unpack(uint32_t p)
{
	diatom_rgb v;
	v.r = (int)((p >> g_vinfo.red.offset)   & 0xff);
	v.g = (int)((p >> g_vinfo.green.offset) & 0xff);
	v.b = (int)((p >> g_vinfo.blue.offset)  & 0xff);
	return v;
}

static inline diatom_rgb mix(diatom_rgb a, diatom_rgb b, int w)
{
	diatom_rgb v;
	v.r = a.r + (((b.r - a.r) * w) >> 8);
	v.g = a.g + (((b.g - a.g) * w) >> 8);
	v.b = a.b + (((b.b - a.b) * w) >> 8);
	return v;
}

/* One panel row in ordinary memory, for the rows under a notice. */
#define UNDER_ROW_MAX 4096
static uint32_t g_under_row[UNDER_ROW_MAX];

/* Scale-blit src into the destination rect of one page, converting to the
 * framebuffer's own channel order (offsets read from the driver, not assumed).
 *
 * CLIPS rather than refuses: integer shows a source larger than the panel 1:1
 * (SNES hires), and dropping the frame would be the wrong answer to that. */
static void blit(uint8_t *page, const void *src, int w, int h, size_t pitch,
                 diatom_pixfmt fmt, diatom_rect dst)
{
	const unsigned ro = g_vinfo.red.offset;
	const unsigned go = g_vinfo.green.offset;
	const unsigned bo = g_vinfo.blue.offset;
	const uint32_t opaque = g_opaque;
	int x0, x1, y0, y1, y, uy0 = 0, ux0 = 0;
	bool under;

#define PACK(c) (opaque | ((uint32_t)(c).r << ro) \
                        | ((uint32_t)(c).g << go) \
                        | ((uint32_t)(c).b << bo))

/* Two loops, not one with a branch: the vertical weight is constant across a
 * row, so testing it per pixel would be 1024 redundant branches per row.
 *
 * Both source from the converted row cache, so the nearest path - the default,
 * and every pixel at a whole factor - is a pure indexed copy with no arithmetic
 * at all. */
#define BLIT_ROW_NEAREST() do {                                              \
	int x;                                                                   \
	for (x = x0; x < x1; x++) {                                              \
		diatom_tap tx = g_colmap[x - dst.x];                                 \
		if (!tx.w) out[x] = c0[tx.idx];                                      \
		else       out[x] = PACK(mix(unpack(c0[tx.idx]),                     \
		                             unpack(c0[tx.idx + 1]), tx.w));         \
	}                                                                        \
} while (0)

#define BLIT_ROW_BLEND() do {                                                \
	int x;                                                                   \
	for (x = x0; x < x1; x++) {                                              \
		diatom_tap tx = g_colmap[x - dst.x];                                 \
		diatom_rgb a = unpack(c0[tx.idx]);                                   \
		diatom_rgb b = unpack(c1[tx.idx]);                                   \
		if (tx.w) {                                                          \
			a = mix(a, unpack(c0[tx.idx + 1]), tx.w);                        \
			b = mix(b, unpack(c1[tx.idx + 1]), tx.w);                        \
		}                                                                    \
		out[x] = PACK(mix(a, b, ty.w));                                      \
	}                                                                        \
} while (0)

	if (!g_map_valid || w > ROWCACHE_MAX) {
		static bool said;

		/* Once. A source wider than the row cache draws NOTHING, and doing
		 * that sixty times a second in silence is how a blank or stale panel
		 * gets blamed on the core. */
		if (!said) {
			char m[96];

			said = true;
			snprintf(m, sizeof m, "blit refused: source %d wide, cache holds %d",
			         w, ROWCACHE_MAX);
			diatom_port_log(DIATOM_LOG_WARN, m);
		}
		return;
	}

	y0 = dst.y > 0 ? dst.y : 0;
	x0 = dst.x > 0 ? dst.x : 0;
	y1 = dst.y + dst.h < g_lh ? dst.y + dst.h : g_lh;
	x1 = dst.x + dst.w < g_lw ? dst.x + dst.w : g_lw;
	if (x1 <= x0 || y1 <= y0) return;

	/* The cache is per-frame: the source buffer is rewritten every time. */
	g_rc_row[0] = g_rc_row[1] = -1;

	/* Under a notice, keep what is drawn: see g_ov_under. Black where the
	 * picture does not reach, as the page is there. */
	under = g_ov_live && g_ov_under && g_ov && ov_x0() >= 0 && ov_y0() >= 0 &&
	        g_lw <= UNDER_ROW_MAX;
	if (under) {
		size_t i, n = (size_t)g_ov_w * (size_t)g_ov_h;

		uy0 = ov_y0();
		ux0 = ov_x0();
		for (i = 0; i < n; i++) g_ov_under[i] = opaque;
	}

	for (y = y0; y < y1; y++) {
		diatom_tap ty = g_rowmap[y - dst.y];
		uint32_t *row = (uint32_t *)(page + (size_t)y * g_lstride);
		bool band = under && y >= uy0 && y < uy0 + g_ov_h;
		uint32_t *out = band ? g_under_row : row;
		const uint32_t *c0 = cache_row(src, pitch, fmt, ty.idx, w);
		const uint32_t *c1 = ty.w ? cache_row(src, pitch, fmt, ty.idx + 1, w) : NULL;

		if (ty.w) BLIT_ROW_BLEND();
		else      BLIT_ROW_NEAREST();

		/* Drawn in ordinary memory, then copied to the page and to the
		 * notice's slice of it - two writes, and never a read of the page. */
		if (band) {
			int a = x0 > ux0 ? x0 : ux0;
			int b = x1 < ux0 + g_ov_w ? x1 : ux0 + g_ov_w;

			memcpy(row + x0, g_under_row + x0, (size_t)(x1 - x0) * sizeof *row);
			if (b > a)
				memcpy(g_ov_under + (size_t)(y - uy0) * (size_t)g_ov_w + (a - ux0),
				       g_under_row + a, (size_t)(b - a) * sizeof *row);
		}
	}

	/* Letterbox bars are not repainted per frame: pages start opaque black and
	 * the rect only shrinks when the user changes mode, which clears them. */
#undef BLIT_ROW_NEAREST
#undef BLIT_ROW_BLEND
#undef PACK
}

/* Wipe every page to opaque black. Needed when the rect shrinks, or the
 * previous mode's picture stays framing the new one. */
static void clear_pages(void)
{
	uint32_t *p = (uint32_t *)g_fb;
	size_t n = g_fb_size / sizeof *p, i;
	for (i = 0; i < n; i++) p[i] = g_opaque;
	if (g_rot) {
		p = (uint32_t *)g_shadow;
		n = (size_t)g_pages * (size_t)g_lh * g_lstride / sizeof *p;
		for (i = 0; i < n; i++) p[i] = g_opaque;
	}
}

/* The SP's panel scans out at ~59.6 Hz (596 vsync interrupts in 10.0 s), below
 * the 60.0985 of an SNES or NES. Either a frame is dropped now and then, or the
 * game runs ~0.8% slow with every frame shown: the user chose the second. The
 * GL window paces by itself - its swap waits for a free buffer whatever the
 * swap interval - and fbdev does once present waits rather than steals. */
/* Read at most every 2 s: callers ask every frame, and a wake can reset it. */
static double portrait_hz(void)
{
	static double hz = 57.73;
	static struct timespec last;
	struct timespec now;
	volatile uint32_t *t;
	int fd;

	clock_gettime(CLOCK_MONOTONIC, &now);
	if (last.tv_sec && now.tv_sec - last.tv_sec < 2) return hz;
	last = now;
	fd = open("/dev/mem", O_RDONLY | O_SYNC | O_CLOEXEC);
	if (fd < 0) return hz;
	t = mmap(NULL, 0x1000, PROT_READ, MAP_SHARED, fd, 0x06511000);
	close(fd);
	if (t == MAP_FAILED) return hz;
	{
		uint32_t ht = (t[0x4c / 4] >> 16) + 1, vt = (t[0x50 / 4] >> 16) / 2;
		if (ht > 480 && vt > 640 && ht < 2048 && vt < 2048)
			hz = 24000000.0 / ((double)ht * vt);
	}
	munmap((void *)t, 0x1000);
	return hz;
}

double diatom_port_refresh_hz(void)
{
	/* Measured on the RG SP: the flip thread's pans, 59.57-59.67 per second
	 * over 600-pan windows. fb0's own timings say 59.156 and disp2's status
	 * 60.2; neither is what the panel does. Rate control covers the rest.
	 * The RG28XX's portrait panel: what TCON LCD0 is set to, at its exact
	 * 24 MHz - 57.73 Hz on the vendor timing (57.75 by disp's vsync count),
	 * 59.99 once the launcher or BaseOS sets 60 Hz (TortOS plorpos-7ny.44.11). */
	if (g_vinfo.yres > g_vinfo.xres) return portrait_hz();
	return 59.57;
}

bool diatom_port_pace(bool want)
{
	g_pace = want && !g_pan_broken;
	g_gl_unpaced = !want;
	return g_pace || (want && g_win);
}

/* What the last present cost on the CPU: blit, overlay and publish, without
 * the wait for the panel above them. 0 when the last frame took the GL path. */
static uint64_t g_blit_t0, g_blit_us;
uint64_t diatom_port_blit_us(void) { return g_blit_us; }

void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst,
                         diatom_filter filter)
{
	uint64_t t0 = 0, t1 = 0;
	bool rect_changed;
	int page;

	audio_debug_tick();
	/* Dupe frame: the front page already shows it. Nothing to draw, nothing
	 * to flip. */
	if (!src || w <= 0 || h <= 0) return;

	if (g_sh_dirty) shader_reconcile();

	rect_changed = !g_map_valid || memcmp(&dst, &g_map_dst, sizeof dst) != 0;

	/* What the PORT was handed, which is not the same claim as what the host
	 * computed and logged. A game came up filling only the left half of the
	 * panel while the host's own line said 1024x768 at 0,0, and there was no
	 * way to tell which of the two was wrong. Only on a change, so it is one
	 * line per mode rather than one per frame.
	 *
	 * The SOURCE side counts as a change too, and used to not.
	 *
	 * ensure_maps rebuilds on src w/h and filter as well as dst, so a core that
	 * alters its geometry mid-run - which they do, and the host counts them -
	 * silently threw the maps away and built new ones with nothing written
	 * down. That is precisely the case this line exists for: the half-panel
	 * picture, and a report of a GBA game drawn twice side by side while the
	 * display mode was being cycled. Whatever that turns out to be, the log now
	 * says what the port was handed at the moment it changed, including the
	 * pitch - a stride that disagrees with the width is what draws an image
	 * twice across a row. */
	if (rect_changed || w != g_map_src_w || h != g_map_src_h ||
	    filter != g_map_filter) {
		char m[192];

		size_t bpp  = (fmt == DIATOM_PIX_RGB565) ? 2 : 4;
		size_t span = pitch / (bpp ? bpp : 1);

		/* The stride in PIXELS beside the width in pixels. A core is entitled
		 * to pad - mGBA hands over 240 visible pixels in a 256-wide buffer, so
		 * pitch 512 against width 240 is correct and normal, and calling that
		 * a mismatch cries wolf on every GBA frame. What is not survivable is
		 * a stride SHORTER than the width: that reads the next row's pixels
		 * into this one, which is what draws an image twice across a row. */
		snprintf(m, sizeof m,
		         "present: src %dx%d pitch %zu (%zu px) fmt %d -> dst %dx%d "
		         "at %d,%d (panel %ux%u)%s",
		         w, h, pitch, span, (int)fmt, dst.w, dst.h, dst.x, dst.y,
		         g_vinfo.xres, g_vinfo.yres,
		         span >= (size_t)w ? "" : "  <-- STRIDE SHORTER THAN WIDTH");
		diatom_port_log(DIATOM_LOG_INFO, m);
	}

	if (!ensure_maps(w, h, dst, filter)) {
		/* Silent until now: a failed map means present draws nothing at all
		 * and the panel holds whatever was there, which looks like the game
		 * having frozen rather than like an allocation having failed. */
		diatom_port_log(DIATOM_LOG_WARN, "present: no scale map; frame dropped");
		return;
	}
	/* After the log and the maps, which keep that log line to one per change
	 * on this path too. */
	if (g_win) {
		if (!g_gl_unpaced
		    || diatom_port_now_us() - g_gl_swapped >= GL_SKIP_US)
			gl_present(src, w, h, pitch, fmt, dst);
		return;
	}
	/* A smaller rect leaves the old picture around the new one. Only on a mode
	 * change, so the cost of wiping every page does not matter. */
	if (rect_changed) {
		clear_pages();
		memset(g_osd_painted, 0, sizeof g_osd_painted);
		memset(g_ov_painted, 0, sizeof g_ov_painted);
	}

	g_ov_live = g_ov && diatom_port_now_us() < g_ov_until;

	if (g_pan_broken) {
		blit(page_base(g_front), src, w, h, pitch, fmt, dst);
		if (diatom_port_now_us() < g_osd_until) {
			draw_gain_bar(page_base(g_front));
			g_osd_painted[g_front] = true;
		} else if (g_osd_painted[g_front]) {
			clear_gain_bar(page_base(g_front), dst);
			g_osd_painted[g_front] = false;
		}
		overlay_page(page_base(g_front), g_front, dst);
		rot_commit(g_front);
		return;
	}

	/* Back from the launcher. It no longer clears its pages before RESUME on
	 * this port (TortOS main.c): two black frames through its GL window ended
	 * in page flips that landed after ours, putting its menu back on glass
	 * for a frame about every other Continue (2026-10-06). So the page really
	 * on glass is read, never drawn into, and every page is wiped before its
	 * first use - what the black frames were for: Diatom writes only its
	 * rect, and around it the menu would show. */
	if (g_handed_over) {
		struct fb_var_screeninfo v;
		int i;

		g_handed_over = false;
		if (ioctl(g_fb_fd, FBIOGET_VSCREENINFO, &v) == 0 &&
		    v.yoffset / g_vinfo.yres < (unsigned)g_pages) {
			pthread_mutex_lock(&g_flip_mx);
			g_front = (int)(v.yoffset / g_vinfo.yres);
			pthread_mutex_unlock(&g_flip_mx);
		}
		for (i = 0; i < g_pages; i++) g_page_stale[i] = true;
	}

	/* Pick a page holding no role. If every page is spoken for - the panel is
	 * consuming slower than the core produces - steal the pending one: the
	 * thread has not started panning it, so overwriting it just replaces a
	 * frame nobody saw with a newer one. Latest wins. */
	pthread_mutex_lock(&g_flip_mx);
	while (g_pace && g_flip_running && g_pending >= 0)
		pthread_cond_wait(&g_flip_idle, &g_flip_mx);
	for (page = 0; page < g_pages; page++)
		if (page != g_front && page != g_inflight && page != g_pending)
			break;
	if (page == g_pages) {
		page      = g_pending;
		g_pending = -1;
	}
	pthread_mutex_unlock(&g_flip_mx);

	if (g_present_debug) t0 = diatom_port_now_us();

	if (g_page_stale[page]) {
		uint32_t *q = (uint32_t *)page_base(page);
		size_t n = (size_t)g_lh * g_lstride / sizeof *q, i;

		for (i = 0; i < n; i++) q[i] = g_opaque;
		g_osd_painted[page] = false;
		memset(&g_ov_painted[page], 0, sizeof g_ov_painted[page]);
		g_page_stale[page] = false;
	}
	g_blit_t0 = diatom_port_now_us();
	blit(page_base(page), src, w, h, pitch, fmt, dst);
	/* Painted, or unpainted. A page keeps whatever was last written outside
	 * dst, so the bar has to be taken off the same page it was put on - and
	 * only here, where this page is the one being prepared and no one is
	 * scanning it out. */
	if (diatom_port_now_us() < g_osd_until) {
		draw_gain_bar(page_base(page));
		g_osd_painted[page] = true;
	} else if (g_osd_painted[page]) {
		clear_gain_bar(page_base(page), dst);
		g_osd_painted[page] = false;
	}
	overlay_page(page_base(page), page, dst);
	rot_commit(page);

	pthread_mutex_lock(&g_flip_mx);
	g_presented = true;
	g_pending = page;
	pthread_cond_signal(&g_flip_cv);
	pthread_mutex_unlock(&g_flip_mx);
	g_blit_us = diatom_port_now_us() - g_blit_t0;

	if (g_present_debug) {
		static int n;
		t1 = diatom_port_now_us();
		if (++n >= 60) {
			char msg[96];
			n = 0;
			snprintf(msg, sizeof msg, "present: blit+publish %llu us",
			         (unsigned long long)(t1 - t0));
			diatom_port_log(DIATOM_LOG_DEBUG, msg);
		}
	}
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
	if (g_audio && g_audio_dev[0] &&
	    SDL_GetAudioDeviceStatus(g_audio) == SDL_AUDIO_STOPPED) {
		diatom_port_log(DIATOM_LOG_WARN,
		                "audio: the sink went away; falling back to the default");
		g_audio_dev[0] = '\0';
		audio_open(NULL);
	}
	if (!frames || !n) return 0;
	if (diatom_audio_quiet_get()) { audio_release(); return n; }
	/* A chain to compile is compiled before the codec is ours, so its stall
	 * drains nothing: present would do it a moment later anyway. */
	if (g_sh_dirty) shader_reconcile();
	if (!audio_claim()) return n;
	queued = diatom_port_audio_queued();
	room   = queued >= (size_t)AUDIO_QUEUE_LIMIT
	       ? 0 : (size_t)AUDIO_QUEUE_LIMIT - queued;
	if (n > room) n = room;
	if (!n) return 0;

	SDL_QueueAudio(g_audio, frames, (Uint32)(n * AUDIO_FRAME_BYTES));
	g_ad_written += n;
	return n;
}

size_t diatom_port_audio_queued(void)
{
	if (!g_audio) return 0;
	return SDL_GetQueuedAudioSize(g_audio) / AUDIO_FRAME_BYTES;
}

/* SDL joystick button index -> Diatom button, for the RG SP's "ANBERNIC-keys".
 *
 * SDL numbers buttons in ascending evdev-code order, and the codes were
 * pressed and logged on the device (2026-10-06, plorpos-7ny):
 *
 *   0  304 A        4  308 L1       8  312 Menu     12   1 (KEY_ESC, unused)
 *   1  305 B        5  309 R1       9  314 L2       13 114 VOL_DN
 *   2  306 Y        6  310 Select  10  315 R2       14 115 VOL_UP
 *   3  307 X        7  311 Start   11  354 (unused)
 *
 * The RG35XX H has two more codes in the middle (313 and 316, its stick
 * clicks), which move L2/R2 up by one - so the indexes are worked out from the
 * pad's own key list at init (joy_codes_init), these being the SP's.
 * The d-pad is hat 0. Menu is not in the table: see menu_* below. */

#define DPAD_BITS (DIATOM_BIT(DIATOM_BTN_UP) | DIATOM_BIT(DIATOM_BTN_DOWN) \
                 | DIATOM_BIT(DIATOM_BTN_LEFT) | DIATOM_BIT(DIATOM_BTN_RIGHT))

/* The sticks as the Brick Pro's port reports them (port/brick.c): the stick's
 * own four bits, which the host folds onto the d-pad, and the right stick's,
 * which are hotkeys only (ADR-0044). Half travel to press, a third to let go. */
#define STICK_PRESS   16384
#define STICK_RELEASE 10923
#define STICK_BITS (DIATOM_BIT(DIATOM_BTN_SUP) | DIATOM_BIT(DIATOM_BTN_SDOWN) \
                  | DIATOM_BIT(DIATOM_BTN_SLEFT) | DIATOM_BIT(DIATOM_BTN_SRIGHT) \
                  | DIATOM_BIT(DIATOM_BTN_RSUP) | DIATOM_BIT(DIATOM_BTN_RSDOWN) \
                  | DIATOM_BIT(DIATOM_BTN_RSLEFT) | DIATOM_BIT(DIATOM_BTN_RSRIGHT))
static uint32_t g_stick_bits;

/* Raw stick positions for a core that reads them (diatom_port_sticks): present
 * where the SDL axes were found at start (the RG35XX H). */
static int16_t g_raw_stick[4];
bool diatom_port_sticks(int16_t *lx, int16_t *ly, int16_t *rx, int16_t *ry)
{
	if (g_axis_lx < 0) return false;
	*lx = g_raw_stick[0]; *ly = g_raw_stick[1]; *rx = g_raw_stick[2]; *ry = g_raw_stick[3];
	return true;
}

static void stick_axis(int value, int neg_btn, int pos_btn)
{
	uint32_t neg = DIATOM_BIT(neg_btn), pos = DIATOM_BIT(pos_btn);
	bool n = value < -((g_stick_bits & neg) ? STICK_RELEASE : STICK_PRESS);
	bool p = value >  ((g_stick_bits & pos) ? STICK_RELEASE : STICK_PRESS);
	g_stick_bits = (g_stick_bits & ~(neg | pos)) | (n ? neg : 0) | (p ? pos : 0);
}

/* No brightness keys, so Menu held turns the volume keys into them - and a
 * Menu that did that must not then open the menu. src/main.c opens it on a
 * release with no OTHER button pressed meanwhile, and the volume keys never
 * reach g_buttons, so the port holds Menu back: it goes down only when a game
 * button joins it (a hotkey chord, which needs it held), is spent by a volume
 * key, and otherwise is a one-poll tap on release. The launcher does the same
 * on its side (TortOS src/platform_h700.c, pad_read). */
static bool g_menu_down, g_menu_sent, g_menu_spent, g_menu_pulse;
/* When Menu went down, and a hold of DIATOM_SWITCHER_HOLD_US waiting to be
 * taken (TortOS plorpos-gl5.3). */
static uint64_t g_menu_t0_us;
static bool g_switcher;

static void debug_event(const char *what, int a, int b)
{
	char msg[96];
	if (!g_input_debug) return;
	snprintf(msg, sizeof msg, "%s %d -> %d", what, a, b);
	diatom_port_log(DIATOM_LOG_DEBUG, msg);
}

static void set_bit(int btn, bool down)
{
	if (down) g_buttons |=  DIATOM_BIT(btn);
	else      g_buttons &= ~DIATOM_BIT(btn);
}

/* Holding a volume key repeats it at the launcher's pace - TortOS's
 * REPEAT_DELAY_MS and REPEAT_RATE_MS, 300 and 90 - as on the Brick (upstream
 * 15dbfec, plorpos-xpt.1.1). A hold keeps the kind its press had, brightness
 * with Menu held or volume, and SDL is asked before each repeat whether the
 * button is still down, so a release this loop never saw cannot leave a level
 * climbing. [0] is Vol+, [1] Vol-. */
#define LEVEL_REPEAT_DELAY_US 300000ull
#define LEVEL_REPEAT_RATE_US   90000ull
static uint64_t g_level_next_us[2];   /* when it next repeats; 0 is not held */
static bool     g_level_bright[2];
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

	/* Brightness spends the Menu press: its release is no tap. */
	if (g_level_bright[k]) { g_menu_spent = true; bright_nudge(dir); }
	else                   gain_nudge(dir);
}

static void levels_repeat(void)
{
	const int idx[2] = { JOY_VOL_UP, JOY_VOL_DN };
	uint64_t now = diatom_port_now_us();
	int k;

	for (k = 0; k < 2; k++) {
		if (!g_level_next_us[k] || now < g_level_next_us[k]) continue;
		if (!g_joy || !SDL_JoystickGetButton(g_joy, idx[k])) {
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

void diatom_port_input_poll(void)
{
	SDL_Event ev;
	size_t i;

	/* The jack, checked once a frame here for the same reason the launcher
	 * checks it in plat_input_poll: whoever is pumping input owns the level,
	 * and this stops being called the moment the game ends. */
	gain_jack_poll();

	if (g_menu_pulse) { set_bit(DIATOM_BTN_MENU, false); g_menu_pulse = false; }
	while (SDL_PollEvent(&ev)) {
		switch (ev.type) {
		case SDL_QUIT:
			g_quit = true;
			break;

		case SDL_JOYBUTTONDOWN:
		case SDL_JOYBUTTONUP: {
			bool down = (ev.type == SDL_JOYBUTTONDOWN);
			int b = ev.jbutton.button;
			debug_event("joy button", b, down);

			if (b == JOY_MENU) {
				g_menu_down = down;
				if (down) {
					g_menu_sent = g_menu_spent = false;
					g_menu_t0_us = diatom_port_now_us();
					break;
				}
				if (g_menu_sent) set_bit(DIATOM_BTN_MENU, false);
				else if (!g_menu_spent) {
					set_bit(DIATOM_BTN_MENU, true);
					g_menu_pulse = true;
				}
				g_menu_sent = false;
				break;
			}
			/* Volume, or brightness with Menu held: the port's, never a
			 * core's. Whoever owns the input loop during a game has to
			 * handle these, because nothing else sees them. */
			if (b == JOY_VOL_UP || b == JOY_VOL_DN) {
				int k = b == JOY_VOL_UP ? 0 : 1;

				if (!down) { g_level_next_us[k] = 0; break; }
				if (!g_menu_down && g_level_next_us[1 - k] && !g_level_bright[1 - k]) {
					/* The other key is held: both are Muse's pause/play. */
					if (g_level_moved[1 - k]) gain_nudge(k == 0 ? +1 : -1);
					g_level_next_us[0] = g_level_next_us[1] = 0;
					g_level_skip[0] = g_level_skip[1] = false;
					g_skip_pending = DIATOM_SKIP_TOGGLE;
					break;
				}
				g_level_bright[k]  = g_menu_down;
				g_level_skip[k]    = !g_menu_down && diatom_skip_hold_get(k);
				g_level_next_us[k] = diatom_port_now_us() +
				                     (g_level_skip[k] ? DIATOM_SKIP_HOLD_US : LEVEL_REPEAT_DELAY_US);
				{
					int before = volume_index();

					level_step(k);
					g_level_moved[k] = volume_index() != before;
				}
				break;
			}
			if (down && g_menu_down && !g_menu_sent && !g_menu_spent) {
				set_bit(DIATOM_BTN_MENU, true);
				g_menu_sent = true;
			}
			for (i = 0; i < sizeof joymap / sizeof joymap[0]; i++)
				if (joymap[i].idx == b) set_bit(joymap[i].btn, down);
			break;
		}

		case SDL_JOYHATMOTION: {
			uint32_t dpad = 0;
			debug_event("joy hat", ev.jhat.hat, ev.jhat.value);
			if (ev.jhat.value & SDL_HAT_UP)    dpad |= DIATOM_BIT(DIATOM_BTN_UP);
			if (ev.jhat.value & SDL_HAT_DOWN)  dpad |= DIATOM_BIT(DIATOM_BTN_DOWN);
			if (ev.jhat.value & SDL_HAT_LEFT)  dpad |= DIATOM_BIT(DIATOM_BTN_LEFT);
			if (ev.jhat.value & SDL_HAT_RIGHT) dpad |= DIATOM_BIT(DIATOM_BTN_RIGHT);
			g_buttons = (g_buttons & ~DPAD_BITS) | dpad;
			break;
		}

		case SDL_JOYAXISMOTION: {
			int a = ev.jaxis.axis, v = ev.jaxis.value;
			uint32_t was = g_stick_bits;

			debug_event("joy axis", a, v);
			if (a < 0) break;
			if (a == g_axis_lx)      { g_raw_stick[0] = v; stick_axis(v, DIATOM_BTN_SLEFT,  DIATOM_BTN_SRIGHT); }
			else if (a == g_axis_ly) { g_raw_stick[1] = v; stick_axis(v, DIATOM_BTN_SUP,    DIATOM_BTN_SDOWN); }
			else if (a == g_axis_rx) { g_raw_stick[2] = v; stick_axis(v, DIATOM_BTN_RSLEFT, DIATOM_BTN_RSRIGHT); }
			else if (a == g_axis_ry) { g_raw_stick[3] = v; stick_axis(v, DIATOM_BTN_RSUP,   DIATOM_BTN_RSDOWN); }
			else break;
			g_buttons = (g_buttons & ~STICK_BITS) | g_stick_bits;
			/* A direction pushed with Menu held is a chord, like a button. */
			if ((g_stick_bits & ~was) && g_menu_down && !g_menu_sent && !g_menu_spent) {
				set_bit(DIATOM_BTN_MENU, true);
				g_menu_sent = true;
			}
			break;
		}
		}
	}
	if (g_menu_down && !g_menu_sent && !g_menu_spent &&
	    diatom_port_now_us() - g_menu_t0_us >= DIATOM_SWITCHER_HOLD_US) {
		g_menu_spent = true;      /* and its release is nothing */
		g_switcher = true;
	}
	levels_repeat();
}

uint32_t diatom_port_input_state(void) { return g_buttons; }

/* ADR-0020's rescale: round-to-nearest, endpoints exact. The endpoints matter
 * most - they are where a user is most likely to sit, and a minimum that drifts
 * off silence after a few round trips is the bug this whole design exists to
 * prevent. */
static int rescale(int index, int from, int to)
{
	if (from <= 1 || to <= 1) return 0;
	if (index < 0)        index = 0;
	if (index > from - 1) index = from - 1;
	return (index * (to - 1) + (from - 1) / 2) / (from - 1);
}

/* A level-key press, for dropping the ones queued while the launcher drove. */
static int not_level_press(void *u, SDL_Event *e)
{
	int b = e->jbutton.button;

	(void)u;
	if (e->type != SDL_JOYBUTTONDOWN) return 1;
	return !(b == JOY_VOL_UP || b == JOY_VOL_DN);
}

void diatom_port_level_invalidate(void)
{
	g_level  = -1;
	g_bright = -1;
	/* And the jack, for the reason in the header: a transition that happened
	 * while the launcher was driving is invisible here, so the remembered
	 * state is a memory of a world this process was not watching. */
	g_jack_was = -1;
	g_menu_sent = g_menu_pulse = g_switcher = false;
	/* A Menu still held across the handover - the hold that opened the
	 * switcher, say - is spent: its release is not a tap (plorpos-gl5.3). */
	g_menu_down = g_joy && SDL_JoystickGetButton(g_joy, JOY_MENU);
	g_menu_spent = g_menu_down;
	/* And the bit the pulse was holding: a pause can land while the pulse
	 * still holds MENU (measured 2026-10-06), and forgetting the pulse
	 * left MENU down for good - so the next tap had no press to show and the
	 * first Menu after every Continue did nothing (plorpos-7ny.32). */
	set_bit(DIATOM_BTN_MENU, false);

	/* And the level keys pressed meanwhile - on the shelf, in the launcher's
	 * menu. Nothing pumped SDL's queue then, so they are all still in it, and
	 * the first poll acted on each: a Vol+ on the shelf came back as a volume
	 * step and a bar at the next game's start (seen 2026-09-29). Only those
	 * presses go; the pad's releases stay, or a button would be left held. */
	SDL_PumpEvents();
	SDL_FilterEvents(not_level_press, NULL);
	/* And no hold repeats on from before: one held into the menu would
	 * step on after Continue; a new press starts a new hold. */
	g_level_next_us[0] = g_level_next_us[1] = 0;

	/* The level read and written now, not by the first frames: those also
	 * start the codec open (audio_claim) - at a game's start, in its warmup,
	 * before any input poll - whose amp switch holds the card's controls
	 * ~250 ms, and a read or the jack check's write behind it froze the game
	 * for as long after every Continue and at every start (2026-10-06). Now
	 * nothing holds them. The write is the one the jack check would make. */
	if (g_mixer_fd >= 0) {
		gain_ensure();
		if (g_level >= 0) gain_apply();
	}
}

/* `*count` is positions, not a maximum index, so it is one MORE than the
 * internal level ceiling. That off-by-one is the whole reason ADR-0020 pins the
 * word. */
bool diatom_port_level_get(diatom_level_kind kind, int *index, int *count)
{
	switch (kind) {
	case DIATOM_LEVEL_VOLUME:
		if (g_mixer_fd < 0) return false;
		gain_ensure();
		if (g_level < 0) return false;
		*index = g_level;
		*count = GAIN_LEVELS + 1;
		return true;
	case DIATOM_LEVEL_BRIGHTNESS:
		if (g_disp_fd < 0) return false;
		bright_ensure();
		if (g_bright < 0) return false;
		*index = g_bright;
		*count = BRIGHT_LEVELS + 1;
		return true;
	default:
		return false;
	}
}

bool diatom_port_level_set(diatom_level_kind kind, int index, int count)
{
	switch (kind) {
	case DIATOM_LEVEL_VOLUME: {
		int level = rescale(index, count, GAIN_LEVELS + 1);

		if (g_mixer_fd < 0) return false;
		/* The launcher states its level as a game starts, while the codec
		 * open behind it holds the card's controls (audio_claim): a write
		 * of what the register already says would wait ~180 ms for nothing. */
		if (level == g_level && g_jack_was == jack_present()) return true;
		g_level = level;
		gain_apply();
		return true;
	}
	case DIATOM_LEVEL_BRIGHTNESS:
		if (g_disp_fd < 0) return false;
		g_bright = rescale(index, count, BRIGHT_LEVELS + 1);
		bright_apply();
		return true;
	default:
		return false;
	}
}
bool     diatom_port_should_quit(void) { return g_quit; }

bool diatom_port_grab(uint8_t **rgb, int *w_out, int *h_out)
{
	int w = g_lw, h = g_lh, front, x, y;
	uint8_t *px, *d;

	if (!g_fb || w <= 0 || h <= 0) return false;
	if (g_win) {
		/* The last frame drawn again and read back, as port/gkd.c does: the
		 * shader included, the notice and level bar not. */
		size_t i, n = (size_t)g_gl_w * (size_t)g_gl_h;

		px = malloc(n * 4);
		if (!px) return false;
		gkdgl_draw(g_gl_w, g_gl_h, g_gl_dst, false);
		if (!gkdgl_read(g_gl_w, g_gl_h, px)) { free(px); return false; }
		for (i = 0; i < n; i++) {
			px[i * 3 + 0] = px[i * 4 + 0];
			px[i * 3 + 1] = px[i * 4 + 1];
			px[i * 3 + 2] = px[i * 4 + 2];
		}
		*rgb = px; *w_out = g_gl_w; *h_out = g_gl_h;
		return true;
	}
	px = malloc((size_t)w * (size_t)h * 3);
	if (!px) return false;

	/* Wait for the mailbox to drain before reading the front page.
	 *
	 * Without this, a capture reads whichever page the flip thread last got to,
	 * which depends on how long the blit took - so the same run captured at the
	 * same frame count could yield the frame before. Found 2026-08-25 while
	 * checking a blit optimization for correctness: old and new binaries
	 * produced captures differing in one 24-row band, and only at some frame
	 * counts, which is a blinking sprite one frame apart rather than a blit
	 * defect. An instrument that is not deterministic cannot verify anything. */
	front = flip_drain();

	/* Read back the page on glass, channels where the driver says they are,
	 * the same offsets the blit writes. */
	d = px;
	for (y = 0; y < h; y++) {
		const uint32_t *s = (const uint32_t *)((const uint8_t *)page_base(front)
		                                       + (size_t)y * g_lstride);
		for (x = 0; x < w; x++) {
			uint32_t v = s[x];
			*d++ = (uint8_t)(v >> g_vinfo.red.offset);
			*d++ = (uint8_t)(v >> g_vinfo.green.offset);
			*d++ = (uint8_t)(v >> g_vinfo.blue.offset);
		}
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

void diatom_port_mute_set(bool on)
{
	if (on == g_muted) return;
	g_muted = on;
	/* Straight away rather than at the next level change: the whole point is
	 * that a player flipping a switch hears it now. gain_apply writes the
	 * gain too, which is now part of the cut.
	 *
	 * Not with no level, though. Out of a game the level is -1 and the codec
	 * is the launcher's; applying -1 switched the speaker off under it and,
	 * with headphones in, wrote a gain past the register's end that wrapped
	 * around to full volume. Found 2026-09-30. */
	if (g_mixer_fd >= 0 && g_level >= 0) gain_apply();
}

bool diatom_port_mute_get(void) { return g_muted; }

int diatom_port_take_skip(void)
{
	int v = g_skip_pending;

	g_skip_pending = 0;
	return v;
}

bool diatom_port_take_switcher(void)
{
	bool v = g_switcher;

	g_switcher = false;
	return v;
}

/* No DS layouts or touch panel here (TortOS plorpos-3yv.47). */
void diatom_port_split(bool on, diatom_rect top, diatom_rect bot) { (void)on; (void)top; (void)bot; }
bool diatom_port_pointer(int16_t *x, int16_t *y) { (void)x; (void)y; return false; }
void diatom_port_stylus(bool down) { (void)down; }

/* No microphone on this port (diatom_port.h). */
bool   diatom_port_mic_open(unsigned rate) { (void)rate; return false; }
void   diatom_port_mic_close(void) {}
void   diatom_port_mic_run(bool on) { (void)on; }
size_t diatom_port_mic_read(int16_t *mono, size_t max) { (void)mono; (void)max; return 0; }
