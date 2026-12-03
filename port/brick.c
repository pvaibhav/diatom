/* SPDX-License-Identifier: MIT */
/* TrimUI Brick (TG3040) port.
 *
 * Presentation is raw fbdev with a flip thread; SDL2 (the firmware's own
 * library, via the sysroot - ADR-0012) provides audio, joystick input and the
 * monotonic clock.
 *
 * fbdev is not a fallback, it is the device's native display path. Measured
 * 2026-08-24 on firmware 1.1.1: scanout is the Allwinner disp2 engine
 * (/dev/fb0 -> the "disp" platform driver), while /dev/dri/card0 is only the
 * PowerVR render node (pvrsrvkm) with no display capability. The firmware's
 * SDL2 has exactly one real video driver, "mali", whose EGL swap blocks
 * ~30ms - two vblank intervals - regardless of swap interval, which quantized
 * the frame loop to 30fps.
 *
 * FBIOPAN_DISPLAY is itself a blocking vsync'd flip. Measured: a pan issued
 * right after vblank returns in one interval (a tight pan loop sustains
 * 60fps), but one issued mid-interval misses the latch deadline and waits for
 * the vsync after next (~25ms). A self-paced loop always lands mid-interval,
 * so calling pan inline halved the frame rate exactly as the EGL swap did.
 *
 * Hence the flip thread. present() only blits and publishes the page in a
 * latest-wins mailbox, never blocking, which is the seam's contract; the
 * thread pans at the panel's own rate and eats the blocking wait. Flips latch
 * at vblank, so no tearing; three pages mean the page being drawn is never
 * the one on glass or in flight. The frame loop keeps its own absolute clock,
 * exactly as on desktop - no console runs at the panel's rate.
 *
 * The firmware keeps its SDL2 outside the default linker path, so run with:
 *
 *   LD_LIBRARY_PATH=/usr/trimui/lib ./diatom --core X.so --rom game
 *
 * This file does not include libretro.h and must never need to.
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
#include "port_signals.h"

#define AUDIO_RATE 48000
/* Capacity in FRAMES (one frame = two int16 samples). 4096 at 48kHz is ~85ms,
 * with rate control aiming to hold it near half that. Same figure as desktop:
 * nothing about the device argues for a different one yet. */
#define AUDIO_BUFFER_FRAMES 4096
#define AUDIO_FRAME_BYTES   (2 * (int)sizeof(int16_t))

#define FB_PAGES 3

static int                       g_fb_fd = -1;
static uint8_t                  *g_fb;
static size_t                    g_fb_size;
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
 * thread only takes pending under the same lock. Latest wins, nothing waits. */
static pthread_t        g_flip_thread;
static pthread_mutex_t  g_flip_mx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t   g_flip_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t   g_flip_idle = PTHREAD_COND_INITIALIZER;
static int              g_front;
static int              g_inflight = -1;
static int              g_pending  = -1;
static bool             g_flip_stop;
static bool             g_flip_running;

/* Has anything been presented since the last present_stop? A handover only
 * gets to choose what is on glass if it is the one putting it there. */
static bool             g_presented;

static SDL_AudioDeviceID g_audio;
static SDL_Joystick     *g_joy;
static bool              g_quit;
static uint32_t          g_buttons;
static bool              g_input_debug;
static bool              g_present_debug;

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

#define GAIN_CTL     "digital volume"
#define GAIN_RAW_MAX 63         /* control range; 0 is loudest, 63 silent */
/* The part of that range you can actually hear.
 *
 * The register goes to 63 and stops being useful long before it: measured on
 * the speaker against a room baseline of 33 rms, raw 26 is 173 rms - five times
 * the room, quiet but unmistakably there - and by raw 34 it is 55, which is 1.6
 * times the room and indistinguishable from nothing. Spreading twenty levels
 * across the whole 63 therefore spends more than half the slider below the
 * floor: level 10 of 20 landed on raw 31, about two and a half times the room,
 * which is what "50% and very quiet" is.
 *
 * TortOS's launcher already had this number - the sweep was done there and the
 * constant is GAIN_RAW_USABLE in its src/platform.c. The port carries its own
 * copy of the mapping because it owns the level while a game runs, and only one
 * of the two was corrected. Same measurement, same ceiling, so the bar means
 * the same thing on the shelf and in a game.
 *
 * Those rms figures were taken with HP_CTL already at 0 - the sweep script sets
 * it before measuring - so they describe the chain as it behaves now, and the
 * 18 dB mixer_defaults() restored was never inside them. A note here briefly
 * claimed otherwise; it was inferred instead of read off the script that made
 * the table. The gap was between the SWEEP and gameplay, not inside the sweep,
 * which is why the table looked sane while the device sounded quiet.
 *
 * The weakness is the instrument. Those readings came from a microphone across
 * the room, where raw 26 is 5.2x the room and raw 34 is indistinguishable from
 * it - but a handheld sits at arm's length, and what reads as silence over
 * there is plainly audible in your hands. The floor is therefore set by ear,
 * not by this table.
 *
 * That session had ONE WORKING SPEAKER, unknown at the time. The quiet channel
 * turned out on 2026-09-02 to be a loose connection on the PCB; resoldered, and
 * both now play evenly. So 39 was originally judged against roughly half this
 * device's output - and it stood anyway, re-heard on the repaired hardware the
 * same day across the quiet end, the balance and the general sound. Two
 * independent confirmations now, not one lucky derivation.
 *
 * 39, chosen on the device on 2026-08-31 with a game playing, stepping the
 * register down until Eric called it: raw 37 is barely audible and is where he
 * wanted position 1. 39 is the constant that lands position 1 on 37 in both
 * this ladder and the launcher's, which round differently; 26 put it on 25.
 * Position 20 still lands on raw 0, so maximum is unchanged.
 *
 * The cost is resolution: about 2.3 dB a press rather than 1.5, in exchange for
 * 45 dB of range rather than 30. Worth it - 30 dB down is not quiet in a quiet
 * room, which is the thing a microphone across the room could not tell us. */
#define GAIN_RAW_USABLE 39

/* The jack wants a different window, not the same one moved.
 *
 * Set by ear on 2026-09-02 with a game playing and a plug in, the same method
 * that produced 39. The ceiling first: above raw 8 it is uncomfortable, so 8 is
 * where level 20 belongs. Then the floor, stepping down - 37, 45, 49, 53 and 57
 * were each still too loud to be a minimum, and 61 was called right.
 *
 * So the jack spends 53 register steps where the speaker spends 39, which an
 * offset cannot express: offsetting from the ceiling would put level 1 on 47,
 * and 45 was rejected on the way past. Headphones are far more efficient than
 * this speaker, so the same twenty steps have to cover more ground - 61 dB
 * against 45, about 3.1 dB a step rather than 2.3.
 *
 * The launcher carries the same four numbers in its src/platform.c, for the
 * same reason it carries GAIN_RAW_USABLE: this port owns the level while a game
 * runs and the shelf owns it otherwise, so a level that crosses the socket has
 * to mean the same thing on both sides. Change one, change the other. */
#define SPK_RAW_TOP     0
#define SPK_RAW_BOTTOM  GAIN_RAW_USABLE
#define HP_RAW_TOP      8
#define HP_RAW_BOTTOM   61

#define GAIN_LEVELS  20         /* what the USER moves in: 20 steps of 5% */
#define SPEAKER_CTL  "HpSpeaker Switch"   /* the speaker's only true mute */

/* Set by the launcher over the state plane, never read from hardware here:
 * what the switch is and what it means are the launcher's, ADR-0031. */
static bool g_muted;
#define HP_CTL       "Headphone Volume"   /* 0-7, 6 dB a step, INVERTED */
#define HP_CTL_QUIET 7                    /* its quiet end, for the cut */
#define SWAP_CTL     "DAC Swap"           /* 1 crosses left and right */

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
/* Raw backlight values go to and from the driver as they are, the Zero 40
 * included: its image (the hybrid, lcd_pwm_pol 0) is not inverted, and the
 * inversion of TortOS plorpos-auv.15 ran it backwards there (plorpos-auv.22). */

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
#define BITS_PER_LONG   (8 * (int)sizeof(long))
#define SW_NLONGS       ((SW_MAX + BITS_PER_LONG) / BITS_PER_LONG)
#define BIT_IS_SET(a,b) (((a)[(b) / BITS_PER_LONG] >> ((b) % BITS_PER_LONG)) & 1UL)

static int g_jack_fd = -1;

static void jack_open(void)
{
	unsigned long bits[SW_NLONGS];
	char path[32];
	int i, fd;

	for (i = 0; i < 32; i++) {
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK)) < 0) continue;
		memset(bits, 0, sizeof bits);
		if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof bits), bits) >= 0 &&
		    BIT_IS_SET(bits, SW_HEADPHONE_INSERT)) {
			g_jack_fd = fd;
			return;
		}
		close(fd);
	}
	fprintf(stderr, "diatom: no headphone jack input node; "
	                "volume will use the speaker ladder\n");
}

static int jack_present(void)
{
	unsigned long bits[SW_NLONGS];

	if (g_jack_fd < 0) return 0;
	memset(bits, 0, sizeof bits);
	if (ioctl(g_jack_fd, EVIOCGSW(sizeof bits), bits) < 0) return 0;
	return BIT_IS_SET(bits, SW_HEADPHONE_INSERT) ? 1 : 0;
}

/* Which window the level maps into. See HP_RAW_TOP above: headphones and the
 * speaker want different ceilings AND different floors, so both ends move. */
static int gain_top(void)  { return jack_present() ? HP_RAW_TOP    : SPK_RAW_TOP; }
static int gain_bot(void)  { return jack_present() ? HP_RAW_BOTTOM : SPK_RAW_BOTTOM; }

/* The port thinks in percent and converts; the inverted register never leaves
 * this file. Rounded both ways so a read-back lands on the level it came from. */
static int level_to_raw(int lv)
{
	int top = gain_top(), span = gain_bot() - top;

	return top + ((GAIN_LEVELS - lv) * span + GAIN_LEVELS / 2) / GAIN_LEVELS;
}
static int raw_to_level(int raw)
{
	int top = gain_top(), bot = gain_bot(), span = bot - top;

	/* A register left past this window by another program reads as an end of
	 * the scale rather than as a level outside it. Both ends need clamping now
	 * that the top is not always 0: with a plug in, anything louder than raw 8
	 * was set by something that was not us. */
	if (raw >= bot) return 0;
	if (raw <= top) return GAIN_LEVELS;
	return ((bot - raw) * GAIN_LEVELS + span / 2) / span;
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

/* Write a control and complain if it does not land. The launcher had this same
 * write spelled "Headphone", a control this codec does not have; the ioctl
 * matches names exactly and the return was discarded, so it silently did
 * nothing for the life of the project while the source read as though it had
 * worked. Nothing here writes a control without checking again. */
static void ctl_set(const char *name, long val)
{
	if (ctl_io(name, &val, 1) < 0)
		fprintf(stderr, "brick: mixer rejected '%s' = %ld\n", name, val);
}

/* Codec-wide state that the volume level does not own, set once at init.
 *
 * Diatom sets this itself rather than inheriting it from the launcher because
 * it runs standalone as well as under one, and a frontend that is quiet only
 * when started the wrong way is worse than one that is simply quiet.
 * Idempotent, so both doing it costs nothing.
 *
 * HP_CTL: see the header comment above - 0 is the loud end.
 * SWAP_CTL at 1 crosses the channels. The stock hook clears it
 * (runtrimui-original.sh: `tinymix set 1 0`) and so does NextUI; we never did,
 * so left and right have been backwards the whole time. It is enumerated
 * rather than integer, but the value union overlaps and we only ever write
 * item 0, so the integer path reaches it. */
static void mixer_defaults(void)
{
	if (g_mixer_fd < 0) return;
	ctl_set(HP_CTL, 0);
	ctl_set(SWAP_CTL, 0);
}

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
	bool cut = g_level <= 0 || g_muted;
	long v = cut ? GAIN_RAW_MAX : level_to_raw(g_level);
	long quiet = cut ? HP_CTL_QUIET : 0;

	g_jack_was = jack_present();
	if (gain_io(&v, 1) < 0) return;
	ctl_io(HP_CTL, &quiet, 1);

	/* Zero has to cut the path, not just attenuate it. The control advertises
	 * `mute=0`, meaning its minimum is maximum attenuation - about -74 dB -
	 * and not silence. Measured: with an ear against the speaker, level 0 is
	 * still audible, and a mic across the room cannot tell it from the room.
	 * So the speaker switch carries the last step.
	 *
	 * AND NEVER BACK ON WHILE MUTED - ADR-0031. This line is where the
	 * launcher's mute used to die: with the switch down and a game muted, one
	 * volume press re-enabled the stage and the sound returned. The cut for
	 * level 0 is still ours; turning it on again is not, while somebody else
	 * is holding it off. */
	v = !cut;
	ctl_io(SPEAKER_CTL, &v, 1);
	/* The switch cuts the speaker only, so with headphones in neither the
	 * mute nor level 0 silenced them until 2026-09-30. They are cut by level
	 * instead: GAIN_CTL and HP_CTL both at their quiet ends, silent by ear
	 * that day. Not "Headphone Switch", tried the same day: with it and
	 * SPEAKER_CTL both off the codec stops taking samples, and the audio
	 * thread waits on it - a game froze switching to a headset until the
	 * mute came off. */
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
	const int W = (int)g_vinfo.xres;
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
		uint32_t *row = (uint32_t *)(base + (size_t)y * g_finfo.line_length);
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
	const int W = (int)g_vinfo.xres;
	int x0 = dst.x > 0 ? dst.x : 0;
	int x1 = dst.x + dst.w < W ? dst.x + dst.w : W;
	int y, x;

	for (y = 0; y < band; y++) {
		uint32_t *row = (uint32_t *)(base + (size_t)y * g_finfo.line_length);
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

static int ov_x0(void) { return ((int)g_vinfo.xres - g_ov_w) / 2; }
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

static int ov_y0(void) { return (int)g_vinfo.yres - g_ov_h - (int)g_vinfo.yres / 24; }

void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms)
{
	if (!bgra || ms == 0 || w <= 0 || h <= 0) {
		g_ov = NULL;
		g_ov_until = 0;
		return;
	}
	/* Refused, not clipped. Half a notice off the edge of the panel looks
	 * deliberate and is not. */
	if (w > (int)g_vinfo.xres || h > (int)g_vinfo.yres) {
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
		uint32_t *row = (uint32_t *)(base + (size_t)(y0 + y) * g_finfo.line_length);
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
		uint32_t *row = (uint32_t *)(base + (size_t)y * g_finfo.line_length);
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

static uint8_t *page_base(int page)
{
	return g_fb + (size_t)page * g_vinfo.yres * g_finfo.line_length;
}

static void clear_pages(void);

/* ---- The GL window, while a shader is set ---- */
static SDL_Window   *g_win;
/* The Mali swap waits for the next vsync despite SDL_GL_SetSwapInterval(0): in
 * fast-forward the host presents only the frames it will show (main.c,
 * DIATOM_FF_SHOW_US), so no swap caps FF at the panel's rate. */
static SDL_GLContext g_glc;
static bool          g_gl_ok;          /* gkdgl_init succeeded */
static int           g_gl_w, g_gl_h;
static diatom_rect   g_gl_dst;         /* the last frame's, for a grab */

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
	g_gl_ov_dirty = true;
	snprintf(msg, sizeof msg, "shader: GL window %dx%d up in %llu ms", g_gl_w, g_gl_h,
	         (unsigned long long)((diatom_port_now_us() - t0) / 1000));
	diatom_port_log(DIATOM_LOG_INFO, msg);
	return true;
}

/* Make what was asked for what is drawing. */
static void shader_reconcile(void)
{
	char err[512], *c;

	g_sh_dirty = false;
	if (g_sh_n == 0) {
		if (g_win) {
			gl_down();
			diatom_port_log(DIATOM_LOG_INFO, "shader: None, GL window down");
		}
		return;
	}
	if (!g_win && !gl_up()) { g_sh_n = 0; return; }
	if (!gkdgl_set_chain(g_sh_pass, g_sh_n, g_sh_final_linear, err, sizeof err)) {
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
	SDL_GL_SwapWindow(g_win);
	pthread_mutex_lock(&g_flip_mx);
	g_presented = true;
	pthread_mutex_unlock(&g_flip_mx);
}

void diatom_port_present_stop(diatom_park park_mode)
{
	int front, park;
	struct fb_var_screeninfo v;
	bool was_presenting;

	if (!g_fb) return;
	/* The run is over, and the launcher draws its shelf into these pages
	 * next. A game that then starts at the rect the last one had saw no
	 * change and wiped nothing: the shelf stayed on the letterbox bars of
	 * two pages of three and flickered there, and opening the menu copied
	 * it to the third (TortOS plorpos-5tm.1). So the next run's first frame
	 * wipes, as a mode change does. Before the early returns below: a quit
	 * from the launcher's menu takes that way out. */
	if (park_mode == DIATOM_PARK_BLANK) g_map_valid = false;
	if (g_win && g_presented) gl_quiesce();   /* else not ours on glass */
	front = flip_drain();

	was_presenting = g_presented;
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
		uint32_t *q = (uint32_t *)page_base(park);
		size_t n = (size_t)g_vinfo.yres * g_finfo.line_length / sizeof *q, i;

		for (i = 0; i < n; i++) q[i] = g_opaque;
	} else {
		if (front == park) return;
		memcpy(page_base(park), page_base(front),
		       (size_t)g_vinfo.yres * g_finfo.line_length);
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


static volatile double g_panel_us;   /* 0 until measured */
double diatom_port_panel_hz(void) { return g_panel_us > 0 ? 1000000.0 / g_panel_us : 0.0; }
static uint64_t g_flast;
/* VSYNC LOCK (on by default for PokeDaisy; opt-in elsewhere): present waits until its page has latched, so the frame loop runs in step with the panel instead
 * of beating against it (a free-running 59.73 Hz clock against a 59.57 Hz panel slips a vsync every ~6 s, and the frames
 * near each slip land on either side of it: a repeat and a skip, in bursts). On with DIATOM_VSYNC=1 or the marker file. */
static bool g_vlock;
static unsigned g_lk_frames, g_lk_miss, g_lk_backoff = 600, g_lk_off;
static uint64_t g_lk_last;
/* While the lock waits for the panel the CPU idles a couple of ms per frame, which lets the `interactive` governor ramp
 * down and the next frame run 15-25% slower (measured: frames of 13-20 ms against 11). Held at `performance` while
 * locked, put back after. */
#define GOV_PATH "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor"
#define GOV_OD "/sys/devices/system/cpu/cpufreq/ondemand/"
/* Kept as "name" or, for ondemand, "ondemand <sampling_rate> <up_threshold>": a switch resets ondemand's tunables, and
 * TortOS tunes them once per governor change (plorpos-4ikp), so they go back with it. */
static char g_gov_saved[64];
static void gov_write(const char *path, const char *v)
{
	FILE *f = fopen(path, "w");

	if (f) { fputs(v, f); fclose(f); }
}
static void gov_read(const char *path, char *v, size_t n)
{
	FILE *f = fopen(path, "r");

	v[0] = '\0';
	if (f) { if (!fgets(v, (int)n, f)) v[0] = '\0'; fclose(f); }
	v[strcspn(v, "\n")] = '\0';
}
static void gov_put(const char *saved)
{
	char g[64], *sr, *ut = NULL;

	snprintf(g, sizeof g, "%s", saved);
	if ((sr = strchr(g, ' '))) { *sr++ = '\0'; if ((ut = strchr(sr, ' '))) *ut++ = '\0'; }
	gov_write(GOV_PATH, g);
	if (sr && ut) { gov_write(GOV_OD "sampling_rate", sr); gov_write(GOV_OD "up_threshold", ut); }
}
/* The governor to give back is also kept in a file (tmpfs), so a presenter that dies while locked (killed, crashed)
 * cannot strand the CPU on `performance`: the next one to start puts it back. */
#define GOV_KEEP "/tmp/diatom.governor"
static void gov_recover(void)
{
	char g[64];

	gov_read(GOV_KEEP, g, sizeof g);
	unlink(GOV_KEEP);
	if (g[0] && strcmp(g, "performance")) gov_put(g);
}
static void gov_set(bool perf)
{
	if (perf && !g_gov_saved[0]) {
		gov_read(GOV_PATH, g_gov_saved, sizeof g_gov_saved);
		if (!g_gov_saved[0] || !strcmp(g_gov_saved, "performance")) { g_gov_saved[0] = '\0'; return; }
		if (!strcmp(g_gov_saved, "ondemand")) {
			char sr[16], ut[16];

			gov_read(GOV_OD "sampling_rate", sr, sizeof sr);
			gov_read(GOV_OD "up_threshold", ut, sizeof ut);
			if (sr[0] && ut[0]) snprintf(g_gov_saved, sizeof g_gov_saved, "ondemand %s %s", sr, ut);
		}
		gov_write(GOV_KEEP, g_gov_saved);
		gov_write(GOV_PATH, "performance");
	} else if (!perf && g_gov_saved[0]) {
		gov_put(g_gov_saved);
		g_gov_saved[0] = '\0';
		unlink(GOV_KEEP);
	}
}
static bool g_vlock_default;   /* the core in this session locks unless opted out (diatom_port_vsync_default) */
void diatom_port_vsync_default(bool on) { g_vlock_default = on; }
bool diatom_port_vsync_lock(bool want)
{
	static int on = -1;
	static unsigned calls;

	if (!(calls++ & 63) || on < 0) {
		const char *e = getenv("DIATOM_VSYNC");

		/* Forced on for every core: DIATOM_VSYNC=1 or plorpOS/diatom.vsync. Forced off: DIATOM_VSYNC=0 or
		 * plorpOS/diatom.novsync. Otherwise the core's default. */
		if ((e && *e == '0') || access("/mnt/SDCARD/plorpOS/diatom.novsync", F_OK) == 0) on = 0;
		else on = (e && *e == '1') || access("/mnt/SDCARD/plorpOS/diatom.vsync", F_OK) == 0 || g_vlock_default;
	}
	if ((calls & 63) == 1 && !g_gov_saved[0] && !(on > 0 && want)) gov_recover();   /* a dead presenter's pin, if one is left */
	if (g_lk_off) { g_lk_off--; want = false; g_lk_last = 0; g_lk_frames = g_lk_miss = 0; }
	g_vlock = on > 0 && want && g_flip_running && !g_win;
	gov_set(g_vlock);
	return g_vlock;
}

/* Called at the end of each locked iteration: wait (50 ms at most) for the page just published to latch. The time
 * between two returns is one panel period when the frame made it and two when it just missed the vsync: if more than
 * 1 frame in 12 misses over 120, the lock cannot hold at this load and stands down (the clock paces instead) - slower
 * than the panel is worse than beating against it - then tries again, waiting twice as long each time (10 s .. 5 min). */
void diatom_port_vsync_wait(void)
{
	struct timespec to;
	uint64_t t;

	if (!g_vlock) return;
	pthread_mutex_lock(&g_flip_mx);
	clock_gettime(CLOCK_REALTIME, &to);
	to.tv_nsec += 50 * 1000000L;
	if (to.tv_nsec >= 1000000000L) { to.tv_sec++; to.tv_nsec -= 1000000000L; }
	while (g_flip_running && (g_pending >= 0 || g_inflight >= 0))
		if (pthread_cond_timedwait(&g_flip_idle, &g_flip_mx, &to) != 0) break;
	pthread_mutex_unlock(&g_flip_mx);
	t = diatom_port_now_us();
	if (g_lk_last && g_panel_us > 0) {
		if ((double)(t - g_lk_last) > g_panel_us * 1.5) g_lk_miss++;
		if (++g_lk_frames >= 120) {
			if (g_lk_miss > 10) {
				g_lk_off = g_lk_backoff;
				g_lk_backoff = g_lk_backoff < 18000 ? g_lk_backoff * 2 : g_lk_backoff;
			} else {
				g_lk_backoff = 600;
			}
			g_lk_frames = g_lk_miss = 0;
		}
	}
	g_lk_last = t;
}

static void *flip_worker(void *arg)
{
	struct fb_var_screeninfo v = g_vinfo;

	pthread_mutex_lock(&g_flip_mx);
	while (!g_flip_stop) {
		int page;

		if (g_pending < 0) {
			pthread_cond_wait(&g_flip_cv, &g_flip_mx);
			continue;
		}
		page = g_pending;
		g_pending  = -1;
		g_inflight = page;
		pthread_mutex_unlock(&g_flip_mx);

		/* Blocks until the address latches at a vsync - the whole reason
		 * this thread exists. */
		v.yoffset  = (uint32_t)page * v.yres;
		v.activate = FB_ACTIVATE_VBL;
		/* Locked: hold the pan until 78% of a panel period after the previous latch (13 ms of 16.6). Measured on the
		 * Brick (45 s runs, rewind on): a pan issued at once (about 10.5 ms after the latch) slips a whole vsync on 1.5% of
		 * frames; at 13-15 ms 0.5%; from ~15.8 ms it starts missing the vsync it was aimed at (50% at 16.3). The picture
		 * still goes out at the same vsync, so this costs no latency. */
		if (g_vlock && g_panel_us > 0 && g_flast) {
			int64_t w = (int64_t)(g_flast + (uint64_t)(g_panel_us * 0.78)) - (int64_t)diatom_port_now_us();
			if (w > 0 && w < 20000) { struct timespec ts = {0, (long)w * 1000}; nanosleep(&ts, NULL); }
		}
		if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &v) != 0)
			diatom_port_log(DIATOM_LOG_WARN, "pan failed in flip thread");

		{
			uint64_t t = diatom_port_now_us();
			if (g_flast) {
				double g = (double)(t - g_flast) / 1000.0;
				/* The panel's own period: the gaps of one vsync each (a repeated frame is a gap of two, not the panel
				 * slowing), averaged over a few hundred of them. */
				if (g > 15.0 && g < 18.5) g_panel_us = g_panel_us > 0 ? g_panel_us + (g * 1000.0 - g_panel_us) / 256.0 : g * 1000.0;
			}
			g_flast = t;
		}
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
static bool audio_open(const char *name)
{
	SDL_AudioSpec want, have;

	if (g_audio) { SDL_CloseAudioDevice(g_audio); g_audio = 0; }
	if (name && *name) setenv("AUDIODEV", name, 1);
	else               unsetenv("AUDIODEV");

	SDL_memset(&want, 0, sizeof want);
	want.freq     = AUDIO_RATE;
	want.format   = AUDIO_S16SYS;
	want.channels = 2;
	want.samples  = 1024;

	if (SDL_WasInit(SDL_INIT_AUDIO) == 0 && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
		return false;
	/* allowed_changes 0: SDL hands back exactly this spec and converts behind
	 * it, so a sink running at another rate never reaches the resampler and
	 * caps.audio_rate stays true across a reopen. */
	g_audio = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
	if (!g_audio) return false;
	SDL_PauseAudioDevice(g_audio, 0);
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
	return true;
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
	gov_recover();

	g_mixer_fd = open("/dev/snd/controlC0", O_RDWR);
	g_disp_fd  = open("/dev/disp", O_RDWR);
	mixer_defaults();
	jack_open();
	g_input_debug   = getenv("DIATOM_INPUT_DEBUG") != NULL;
	g_present_debug = getenv("DIATOM_PRESENT_DEBUG") != NULL;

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

	g_pages = (int)(g_finfo.smem_len / ((size_t)g_vinfo.yres * g_finfo.line_length));
	if (g_pages > FB_PAGES) g_pages = FB_PAGES;
	if (g_pages < 1) { fprintf(stderr, "fb0 too small for one page\n"); return false; }

	g_fb_size = (size_t)g_pages * g_vinfo.yres * g_finfo.line_length;
	g_fb = mmap(NULL, g_fb_size, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb_fd, 0);
	if (g_fb == MAP_FAILED) { perror("mmap fb0"); g_fb = NULL; return false; }

	if (g_vinfo.transp.length > 0)
		g_opaque = ((1u << g_vinfo.transp.length) - 1) << g_vinfo.transp.offset;

	/* Opaque black, not memset zero: zero alpha is invisible, see g_opaque. */
	clear_pages();

	/* Start from a known page. The mailbox needs three pages - front, in
	 * flight, drawing; fewer, or a refused pan, means single-buffered
	 * drawing straight to glass: can tear, still works. */
	g_vinfo.yoffset = 0;
	/* Two pages (the Zero 40's fb0, TortOS plorpos-auv.4) flip too: present
	 * waits for the flip in flight instead (see diatom_port_present). */
	if (ioctl(g_fb_fd, FBIOPAN_DISPLAY, &g_vinfo) != 0 || g_pages < 2) {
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
	if (!audio_open(NULL))
		fprintf(stderr, "audio unavailable (%s); continuing without sound\n",
		        SDL_GetError());

	/* The Brick's buttons arrive as one joystick (kernel name "TRIMUI
	 * Player1"; the firmware's SDL reports it as "Xbox 360 Controller").
	 * The keyboard-class devices carry only volume and power keys - measured
	 * from the kernel capability bitmasks, see the mapping tables below. */
	if (SDL_NumJoysticks() > 0)
		g_joy = SDL_JoystickOpen(0);
	if (!g_joy)
		diatom_port_log(DIATOM_LOG_WARN, "no joystick found; no game input");

	{
		char msg[160];
		snprintf(msg, sizeof msg,
		         "brick: fb %ux%u stride %u, %d page(s), rgba at %u/%u/%u/%u+%u, audio %d Hz, joystick %s",
		         g_vinfo.xres, g_vinfo.yres, g_finfo.line_length, g_pages,
		         g_vinfo.red.offset, g_vinfo.green.offset, g_vinfo.blue.offset,
		         g_vinfo.transp.offset, g_vinfo.transp.length,
		         AUDIO_RATE, g_joy ? SDL_JoystickName(g_joy) : "none");
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}

	out->surface_w           = (int)g_vinfo.xres;
	out->surface_h           = (int)g_vinfo.yres;
	/* `have` is untouched when the open failed, so the rate comes from what
	 * was asked for: the resampler still needs a target to convert into,
	 * and a zero here would divide. */
	out->audio_rate          = AUDIO_RATE;
	out->audio_buffer_frames = g_audio ? AUDIO_BUFFER_FRAMES : 0;
	out->present_blocks      = false;
	return true;
}

/* The vibration motor: GPIO 227, high is on (the launcher parks it low at
 * boot). It is not variable in strength here; any strength above 0 is on. */
#define MOTOR_PATH "/sys/class/gpio/gpio227/value"
static int g_motor_fd = -1;
bool diatom_port_has_rumble(void) { return access(MOTOR_PATH, W_OK) == 0; }
void diatom_port_rumble(uint16_t strength)
{
	if (g_motor_fd < 0 && (g_motor_fd = open(MOTOR_PATH, O_WRONLY | O_CLOEXEC)) < 0) return;
	if (write(g_motor_fd, strength ? "1" : "0", 1) < 0) { /* a motor that will not move is not worth a message */ }
}

void diatom_port_shutdown(void)
{
	if (g_motor_fd >= 0) diatom_port_rumble(0);
	gov_set(false);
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
	/* Hand the speaker back on, unless somebody is holding it off.
	 *
	 * Muting at level 0 switches HpSpeaker off, and that is device state which
	 * outlives this process. Leaving it off used to strand the device, because
	 * nothing else drove this switch - the launcher drove `digital volume` and
	 * turning the volume up there could not undo it, so the machine simply
	 * appeared to have lost its speaker.
	 *
	 * THAT REASONING EXPIRED on 2026-09-16. TortOS reads a hardware mute switch
	 * and drives this control itself (ADR-0031), so the device is no longer
	 * stranded by an off speaker - and handing it back unconditionally would
	 * un-mute a device whose switch is still down, at the exact moment a game
	 * ends and the launcher's shelf comes back.
	 *
	 * The volume LEVEL is still deliberately not restored - that is a user
	 * setting and belongs wherever they left it. */
	if (g_mixer_fd >= 0) {
		long on = !g_muted;
		ctl_io(SPEAKER_CTL, &on, 1);
		close(g_mixer_fd);
		g_mixer_fd = -1;
	}
	/* Brightness is NOT restored: it is a user setting and the launcher
	 * re-applies its own on resume anyway. Unlike the speaker switch, leaving
	 * it strands nothing - the launcher's own control can always move it. */
	if (g_disp_fd >= 0) { close(g_disp_fd); g_disp_fd = -1; }
	if (g_fb)         munmap(g_fb, g_fb_size);
	if (g_fb_fd >= 0) close(g_fb_fd);
	if (g_joy)        SDL_JoystickClose(g_joy);
	if (g_audio)      SDL_CloseAudioDevice(g_audio);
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

		if (ro == 16 && go == 8 && bo == 0) {   /* the panel's own order: no repacking */
			for (x = 0; x < src_w; x++) dst[x] = opaque | (in[x] & 0x00ffffffu);
			g_rc_row[slot] = row;
			return dst;
		}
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
	y1 = dst.y + dst.h < (int)g_vinfo.yres ? dst.y + dst.h : (int)g_vinfo.yres;
	x1 = dst.x + dst.w < (int)g_vinfo.xres ? dst.x + dst.w : (int)g_vinfo.xres;
	if (x1 <= x0 || y1 <= y0) return;

	/* The cache is per-frame: the source buffer is rewritten every time. */
	g_rc_row[0] = g_rc_row[1] = -1;

	/* Under a notice, keep what is drawn: see g_ov_under. Black where the
	 * picture does not reach, as the page is there. */
	under = g_ov_live && g_ov_under && g_ov && ov_x0() >= 0 && ov_y0() >= 0 &&
	        (int)g_vinfo.xres <= UNDER_ROW_MAX;
	if (under) {
		size_t i, n = (size_t)g_ov_w * (size_t)g_ov_h;

		uy0 = ov_y0();
		ux0 = ov_x0();
		for (i = 0; i < n; i++) g_ov_under[i] = opaque;
	}

	/* A whole-factor upscale maps several output rows to one source row. That row is built once in ordinary memory
	 * (the page is not: a write per pixel into it is slow) and written to the page as a burst per output row. */
	static uint32_t nrow[UNDER_ROW_MAX];
	int nrow_idx = -1;
	const bool nrow_ok = (int)g_vinfo.xres <= UNDER_ROW_MAX && w != dst.w;

	for (y = y0; y < y1; y++) {
		diatom_tap ty = g_rowmap[y - dst.y];
		uint32_t *row = (uint32_t *)(page + (size_t)y * g_finfo.line_length);
		bool band = under && y >= uy0 && y < uy0 + g_ov_h;

		if (nrow_ok && !band && !ty.w) {
			if (ty.idx != nrow_idx) {
				uint32_t *out = nrow;
				const uint32_t *c0 = cache_row(src, pitch, fmt, ty.idx, w);

				BLIT_ROW_NEAREST();
				nrow_idx = ty.idx;
			}
			memcpy(row + x0, nrow + x0, (size_t)(x1 - x0) * sizeof *row);
			continue;
		}
		nrow_idx = -1;
		{
		uint32_t *out = band ? g_under_row : row;
		const uint32_t *c0 = cache_row(src, pitch, fmt, ty.idx, w);
		const uint32_t *c1 = ty.w ? cache_row(src, pitch, fmt, ty.idx + 1, w) : NULL;

		if (ty.w) BLIT_ROW_BLEND();
		else if (w == dst.w)   /* 1:1 across: the cache row IS the output row */
			memcpy(out + x0, c0 + (x0 - dst.x), (size_t)(x1 - x0) * sizeof *out);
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
}

void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst,
                         diatom_filter filter)
{
	uint64_t t0 = 0, t1 = 0;
	bool rect_changed;
	int page;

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
		return;
	}

	/* Pick a page holding no role. If every page is spoken for - the panel is
	 * consuming slower than the core produces - steal the pending one: the
	 * thread has not started panning it, so overwriting it just replaces a
	 * frame nobody saw with a newer one. Latest wins. */
	pthread_mutex_lock(&g_flip_mx);
	for (;;) {
		for (page = 0; page < g_pages; page++)
			if (page != g_front && page != g_inflight && page != g_pending)
				break;
		if (page < g_pages) break;
		if (g_pending >= 0) {           /* latest wins: redraw the queued one */
			page      = g_pending;
			g_pending = -1;
			break;
		}
		/* Two pages, one on glass and one in flight: none to draw into until
		 * the pan latches - at most a vblank. Never with three. */
		if (!g_flip_running) { page = g_front; break; }
		pthread_cond_wait(&g_flip_idle, &g_flip_mx);
	}
	pthread_mutex_unlock(&g_flip_mx);

	if (g_present_debug) t0 = diatom_port_now_us();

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

	pthread_mutex_lock(&g_flip_mx);
	g_presented = true;
	g_pending = page;
	pthread_cond_signal(&g_flip_cv);
	pthread_mutex_unlock(&g_flip_mx);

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

/* SDL joystick button index -> Diatom button.
 *
 * The index side is DERIVED: the kernel capability bitmask for "TRIMUI
 * Player1" (/proc/bus/input/devices, B: KEY=) decodes to exactly these
 * codes, and SDL's Linux joystick driver assigns indices in ascending code
 * order, gamepad range before low keycodes:
 *
 *   0  304 BTN_SOUTH    4  310 BTN_TL      8  316 BTN_MODE    12  60 KEY_F2
 *   1  305 BTN_EAST     5  311 BTN_TR      9  317 BTN_THUMBL  13 114 VOL_DN
 *   2  307 BTN_NORTH    6  314 BTN_SELECT 10  318 BTN_THUMBR  14 115 VOL_UP
 *   3  308 BTN_WEST     7  315 BTN_START  11   59 KEY_F1
 *
 * The label side is MEASURED: every cap pressed in a known order under
 * DIATOM_INPUT_DEBUG, twice, 2026-08-24, firmware 1.1.1. A and B follow the
 * positional reading (EAST = right cap = A, SOUTH = bottom = B), but X and Y
 * are the other way around from position: the top cap (X) emits BTN_WEST and
 * the left cap (Y) emits BTN_NORTH. Positional reasoning got exactly those
 * two wrong, which is why this table is measured and not argued.
 *
 * The dpad is ABS_HAT0 - hat values are semantic, no attribution needed.
 * THUMBL/THUMBR/F1/F2 exist in the mask because the same driver serves
 * stick-bearing siblings; volume is the host OS's business. All unmapped. */
#ifdef DIATOM_PORT_ZERO40
/* The MagicX Zero 40's "magicx-input" (oakMOSS simplepad), measured on the
 * device 2026-11-17 by pairing raw codes with SDL's indices (TortOS
 * plorpos-auv.1):
 *
 *   0 304 B (bottom)   4 310 L1   8 314 SELECT   12 105 LEFT    16 115 VOL_UP
 *   1 305 A (right)    5 311 R1   9 315 START    13 106 RIGHT   17 158 MENU
 *   2 307 Y (left)     6 312 L2  10 317 L3       14 108 DOWN
 *   3 308 X (top)      7 313 R2  11 103 UP       15 114 VOL_DN
 *
 * The d-pad and L2/R2 are buttons here, not a hat and axes; MENU is KEY_BACK
 * on this kernel. L3 is a hotkey choice, never a core input (ADR-0044). */
static const struct { int idx; int btn; } joymap[] = {
	{ 0, DIATOM_BTN_B },      { 1, DIATOM_BTN_A },
	{ 2, DIATOM_BTN_Y },      { 3, DIATOM_BTN_X },
	{ 4, DIATOM_BTN_L1 },     { 5, DIATOM_BTN_R1 },
	{ 6, DIATOM_BTN_L2 },     { 7, DIATOM_BTN_R2 },
	{ 8, DIATOM_BTN_SELECT }, { 9, DIATOM_BTN_START },
	{ 10, DIATOM_BTN_L3 },
	{ 11, DIATOM_BTN_UP },    { 12, DIATOM_BTN_LEFT },
	{ 13, DIATOM_BTN_RIGHT }, { 14, DIATOM_BTN_DOWN },
	{ 17, DIATOM_BTN_MENU },
};
#define JOY_VOL_DN 15
#define JOY_VOL_UP 16
#define JOY_FN_L   (-1)    /* no function keys */
#define JOY_FN_R   (-1)
#define JOY_PRO_FN_L (-1)
#define JOY_PRO_FN_R (-1)
#elif defined(DIATOM_PORT_ZERO28)
/* The MagicX Zero 28's "magicx-input" (oakMOSS simplepad, TortOS
 * plorpos-08c): the Zero 40's codes plus R3 (318), which SDL numbers after
 * L3, so everything from the d-pad on sits one higher:
 *
 *   0 304 B   4 310 L1   8 314 SELECT  12 103 UP     16 114 VOL_DN
 *   1 305 A   5 311 R1   9 315 START   13 105 LEFT   17 115 VOL_UP
 *   2 307 Y   6 312 L2  10 317 L3      14 106 RIGHT  18 158 MENU
 *   3 308 X   7 313 R2  11 318 R3      15 108 DOWN
 *
 * L3/R3 are hotkey choices, never core inputs (ADR-0044), as on the Pro. */
static const struct { int idx; int btn; } joymap[] = {
	{ 0, DIATOM_BTN_B },      { 1, DIATOM_BTN_A },
	{ 2, DIATOM_BTN_Y },      { 3, DIATOM_BTN_X },
	{ 4, DIATOM_BTN_L1 },     { 5, DIATOM_BTN_R1 },
	{ 6, DIATOM_BTN_L2 },     { 7, DIATOM_BTN_R2 },
	{ 8, DIATOM_BTN_SELECT }, { 9, DIATOM_BTN_START },
	{ 10, DIATOM_BTN_L3 },    { 11, DIATOM_BTN_R3 },
	{ 12, DIATOM_BTN_UP },    { 13, DIATOM_BTN_LEFT },
	{ 14, DIATOM_BTN_RIGHT }, { 15, DIATOM_BTN_DOWN },
	{ 18, DIATOM_BTN_MENU },
};
#define JOY_VOL_DN 16
#define JOY_VOL_UP 17
#define JOY_FN_L   (-1)    /* no function keys */
#define JOY_FN_R   (-1)
#define JOY_PRO_FN_L (-1)
#define JOY_PRO_FN_R (-1)
#else
static const struct { int idx; int btn; } joymap[] = {
	{ 0, DIATOM_BTN_B },      { 1, DIATOM_BTN_A },
	{ 2, DIATOM_BTN_Y },      { 3, DIATOM_BTN_X },
	{ 4, DIATOM_BTN_L1 },     { 5, DIATOM_BTN_R1 },
	{ 6, DIATOM_BTN_SELECT }, { 7, DIATOM_BTN_START },
	{ 8, DIATOM_BTN_MENU },
};

/* L2/R2 are digital switches surfaced as axes (the KEY mask has no
 * BTN_TL2/TR2, the ABS mask advertises X Y Z RX RY RZ). Measured 2026-08-24:
 * L2 is SDL axis 2 (ABS_Z), R2 is axis 5 (ABS_RZ), resting at -32768 and
 * slamming to +32767 when pressed - a digital switch in axis clothing, so
 * half travel is a comfortable threshold. The other four axes are the Brick
 * Pro's sticks; the left one is read below as a dpad. */
/* Volume, from the same measured table: SDL indices 13 and 14 are VOL_DN and
 * VOL_UP. Absent from joymap[] on purpose - they are not game inputs. */
#define JOY_VOL_DN 13
#define JOY_VOL_UP 14

/* The two front keys, reported as BTN_THUMBL/THUMBR - SDL indices 9 and 10,
 * which minarch calls L3/R3. Not game inputs: Fn1 (left) and Fn2, hotkey
 * triggers since brightness moved to MENU + Volume (TortOS plorpos-reo.22).
 * Absent from joymap[] on purpose - a core never sees them. */
#define JOY_FN_L   9
#define JOY_FN_R   10

/* The Brick Pro (TG4040) is this machine with two sticks. There 9/10 are the
 * stick clicks - 9 reports DIATOM_BTN_L3 and 10 DIATOM_BTN_R3 (hotkey
 * choices, never core inputs; ADR-0044) - and its function keys
 * are KEY_F1/KEY_F2, indices 11 and 12 in the table above. Pressed and logged
 * on the device 2026-09-28. */
#define JOY_PRO_FN_L 11
#define JOY_PRO_FN_R 12
#endif

#ifdef DIATOM_PORT_ZERO40
/* The Zero 40 image boots Dedicated OS's chain, whose device tree numbers the pad its own way
 * (TortOS launch.sh sets MAGICX_PAD=dedicated, plorpos-d98.19): A 304 and also 353, B 305, X 307,
 * Y 308. SDL sorts the 353 in after L3, so from the d-pad on every index is one higher. This
 * turns the chain's SDL index into the table's above; -1 is the 353, A's second code. */
static const signed char dedicated_idx[] = { 1, 0, 3, 2, 4, 5, 6, 7, 8, 9, 10, -1, 11, 12, 13, 14, 15, 16, 17 };

static bool pad_dedicated(void)
{
	static int v = -1;

	if (v < 0) {
		const char *e = getenv("MAGICX_PAD");

		v = e && !strcmp(e, "dedicated");
	}
	return v;
}

static int joy_index(int sdl)
{
	if (!pad_dedicated()) return sdl;
	return sdl >= 0 && sdl < (int)sizeof dedicated_idx ? dedicated_idx[sdl] : -1;
}

static int joy_sdl(int ours)
{
	if (!pad_dedicated()) return ours;
	for (int i = 0; i < (int)sizeof dedicated_idx; i++)
		if (dedicated_idx[i] == ours) return i;
	return -1;
}
#else
static inline int joy_index(int sdl) { return sdl; }
static inline int joy_sdl(int ours) { return ours; }
#endif

/* Which one, from cpuinfo's hwserial - the line the boot script checks. */
static bool is_brick_pro(void)
{
#ifdef DIATOM_PORT_OAKMOSS
	return false;
#endif
	static int pro = -1;
	if (pro < 0) {
		char line[256];
		FILE *f = fopen("/proc/cpuinfo", "r");
		pro = 0;
		while (f && fgets(line, sizeof line, f))
			if (strncmp(line, "hwserial", 8) == 0 && strstr(line, "TG4040"))
				pro = 1;
		if (f) fclose(f);
	}
	return pro;
}

/* The Pro's left stick: reported as the stick's own four bits, which the host
 * folds onto the d-pad for the core (all the shipped cores are digital) - kept
 * apart so each can be a hotkey trigger of its own (ADR-0039). The right
 * stick's four bits are hotkeys only and fold onto nothing (ADR-0044). Half
 * travel to press, a third to let go, so a stick resting near the line cannot
 * chatter. */
#ifdef DIATOM_PORT_ZERO40
/* Its one stick: the vertical on axis 0, the horizontal on axis 1 negated
 * (oakMOSS hardware-notes; Dedicated OS's table agrees). No right stick. */
#define AXIS_LX 1
#define AXIS_LY 0
#define AXIS_RX 252        /* none: an axis number SDL never sends */
#define AXIS_RY 253
#elif defined(DIATOM_PORT_ZERO28)
/* Two plain sticks: left ABS_X/Y, right ABS_Z/RZ - SDL axes 0-3. */
#define AXIS_LX 0
#define AXIS_LY 1
#define AXIS_RX 2
#define AXIS_RY 3
#else
#define AXIS_LX 0
#define AXIS_LY 1
#define AXIS_RX 3
#define AXIS_RY 4
#endif
#define STICK_PRESS   16384
#define STICK_RELEASE 10923
#define DPAD_BITS (DIATOM_BIT(DIATOM_BTN_UP) | DIATOM_BIT(DIATOM_BTN_DOWN) \
                 | DIATOM_BIT(DIATOM_BTN_LEFT) | DIATOM_BIT(DIATOM_BTN_RIGHT))
#define STICK_BITS (DIATOM_BIT(DIATOM_BTN_SUP) | DIATOM_BIT(DIATOM_BTN_SDOWN) \
                  | DIATOM_BIT(DIATOM_BTN_SLEFT) | DIATOM_BIT(DIATOM_BTN_SRIGHT) \
                  | DIATOM_BIT(DIATOM_BTN_RSUP) | DIATOM_BIT(DIATOM_BTN_RSDOWN) \
                  | DIATOM_BIT(DIATOM_BTN_RSLEFT) | DIATOM_BIT(DIATOM_BTN_RSRIGHT))
static uint32_t g_stick_bits;
/* The sticks' raw positions, for a core that reads them (diatom_port_sticks).
 * Only the Brick Pro has sticks: they count as present once an axis has moved. */
static int16_t g_raw_stick[4];
static bool    g_stick_seen;
bool diatom_port_sticks(int16_t *lx, int16_t *ly, int16_t *rx, int16_t *ry)
{
	if (!g_stick_seen) return false;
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

#ifdef DIATOM_PORT_OAKMOSS
#define AXIS_L2 250        /* buttons 6 and 7 there */
#define AXIS_R2 251
#else
#define AXIS_L2 2
#define AXIS_R2 5
#endif
#define AXIS_PRESSED 16384

/* The four level buttons, and holding one repeats it at the launcher's pace -
 * TortOS's REPEAT_DELAY_MS and REPEAT_RATE_MS, 300 and 90 - so a hold does the
 * same thing in a game as at the shelf. Until 2026-10-02 a hold was one step
 * here and a run there. Before each repeat the button is asked about directly,
 * so a release this loop never saw cannot leave a level climbing. */
#define LEVEL_REPEAT_DELAY_US 300000ull
#define LEVEL_REPEAT_RATE_US   90000ull
/* Volume, or with MENU held brightness, as on every other device (TortOS
 * plorpos-reo.22). A hold keeps the kind its press had. */
static const struct { int idx; int dir; } level_buttons[] = {
	{ JOY_VOL_UP, +1 }, { JOY_VOL_DN, -1 },
};
#define LEVEL_BUTTONS (sizeof level_buttons / sizeof level_buttons[0])
static uint64_t g_level_next_us[LEVEL_BUTTONS];   /* when it next repeats; 0 is not held */
static bool     g_level_bright[LEVEL_BUTTONS];
/* Quiet at the press (Muse plays) and not brightness: the hold is a track skip
 * at DIATOM_SKIP_HOLD_US, not a repeat. moved: the press's step changed the
 * level, so a skip can take it back (plorpos-7wu.3). */
static bool     g_level_skip[LEVEL_BUTTONS];
static bool     g_level_moved[LEVEL_BUTTONS];
static int      g_skip_pending;

static void level_step(size_t k)
{
	if (g_level_bright[k]) bright_nudge(level_buttons[k].dir);
	else                   gain_nudge(level_buttons[k].dir);
}

static int volume_index(void)
{
	int i = -1, c;

	return diatom_port_level_get(DIATOM_LEVEL_VOLUME, &i, &c) ? i : -1;
}

/* While a brightness key is held under MENU: LEVEL makes that MENU a chord
 * for the host, so its release opens no menu. */
static void level_chord(void)
{
	size_t k;
	bool any = false;

	for (k = 0; k < LEVEL_BUTTONS; k++) any |= g_level_next_us[k] && g_level_bright[k];
	if (any) g_buttons |=  DIATOM_BIT(DIATOM_BTN_LEVEL);
	else     g_buttons &= ~DIATOM_BIT(DIATOM_BTN_LEVEL);
}

/* Whether `button` is a level button, handled here if so. */
static bool level_button(int button, bool down)
{
	size_t k;

	for (k = 0; k < LEVEL_BUTTONS; k++) {
		if (level_buttons[k].idx != button) continue;
		if (down) g_level_bright[k] = (g_buttons & DIATOM_BIT(DIATOM_BTN_MENU)) != 0;
		if (down && !g_level_bright[k] && g_level_next_us[1 - k] && !g_level_bright[1 - k]) {
			/* The other key is held: both are Muse's pause/play. */
			if (g_level_moved[1 - k]) gain_nudge(-level_buttons[1 - k].dir);
			g_level_next_us[0] = g_level_next_us[1] = 0;
			g_level_skip[0] = g_level_skip[1] = false;
			g_skip_pending = DIATOM_SKIP_TOGGLE;
			return true;
		}
		g_level_skip[k]    = down && !g_level_bright[k] && diatom_skip_hold_get((int)k);
		g_level_next_us[k] = down ? diatom_port_now_us() +
		                     (g_level_skip[k] ? DIATOM_SKIP_HOLD_US : LEVEL_REPEAT_DELAY_US) : 0;
		level_chord();
		if (down) {
			int before = volume_index();

			level_step(k);
			g_level_moved[k] = volume_index() != before;
		}
		return true;
	}
	return false;
}

static void levels_repeat(void)
{
	uint64_t now = diatom_port_now_us();
	size_t k;

	for (k = 0; k < LEVEL_BUTTONS; k++) {
		if (!g_level_next_us[k] || now < g_level_next_us[k]) continue;
		if (!g_joy || !SDL_JoystickGetButton(g_joy, joy_sdl(level_buttons[k].idx))) {
			g_level_next_us[k] = 0;
			level_chord();
			continue;
		}
		if (g_level_skip[k]) {   /* held long enough: a skip, once */
			g_level_skip[k]    = false;
			g_level_next_us[k] = 0;
			if (g_level_moved[k]) gain_nudge(-level_buttons[k].dir);
			g_skip_pending = level_buttons[k].dir;
			continue;
		}
		g_level_next_us[k] = now + LEVEL_REPEAT_RATE_US;
		level_step(k);
	}
}

static void debug_event(const char *what, int a, int b)
{
	char msg[96];
	if (!g_input_debug) return;
	snprintf(msg, sizeof msg, "%s %d -> %d", what, a, b);
	diatom_port_log(DIATOM_LOG_DEBUG, msg);
}

#ifdef DIATOM_PORT_ZERO40
static void ts_read(void);   /* the touch panel, below with the pointer */
#endif

void diatom_port_input_poll(void)
{
#ifdef DIATOM_PORT_ZERO40
	ts_read();
#endif
	SDL_Event ev;
	size_t i;

	/* The jack, checked once a frame here for the same reason the launcher
	 * checks it in plat_input_poll: whoever is pumping input owns the level,
	 * and this stops being called the moment the game ends. */
	gain_jack_poll();

	while (SDL_PollEvent(&ev)) {
		switch (ev.type) {
		case SDL_QUIT:
			g_quit = true;
			break;

		case SDL_JOYBUTTONDOWN:
		case SDL_JOYBUTTONUP: {
			bool down = (ev.type == SDL_JOYBUTTONDOWN);
			int jb = joy_index(ev.jbutton.button);

			debug_event("joy button", ev.jbutton.button, down);
			if (jb < 0) break;
			ev.jbutton.button = (Uint8)jb;   /* this table's index from here on */

			/* Volume and brightness are the port's, and stop here.
			 * Whoever owns the input loop during a game has to handle
			 * these, because nothing else sees them - the device UI is
			 * not running. They are never reported upward and never
			 * reach a core. */
			if (level_button(ev.jbutton.button, down)) break;

			/* The Pro's stick clicks: L3 and R3, hotkey choices
			 * (plorpos-gkd.43.1, ADR-0044). The same indexes are the plain
			 * Brick's function keys, Fn1 and Fn2; the Pro's are 11 and 12. */
			{
				int b = ev.jbutton.button, btn = -1;

				if (is_brick_pro()) {
					if (b == JOY_FN_L)          btn = DIATOM_BTN_L3;
					else if (b == JOY_FN_R)     btn = DIATOM_BTN_R3;
					else if (b == JOY_PRO_FN_L) btn = DIATOM_BTN_FN1;
					else if (b == JOY_PRO_FN_R) btn = DIATOM_BTN_FN2;
				} else {
					if (b == JOY_FN_L)          btn = DIATOM_BTN_FN1;
					else if (b == JOY_FN_R)     btn = DIATOM_BTN_FN2;
				}
				if (btn >= 0) {
					if (down) g_buttons |=  DIATOM_BIT(btn);
					else      g_buttons &= ~DIATOM_BIT(btn);
					break;
				}
			}

			for (i = 0; i < sizeof joymap / sizeof joymap[0]; i++) {
				if (joymap[i].idx != ev.jbutton.button) continue;
				if (down) g_buttons |=  DIATOM_BIT(joymap[i].btn);
				else      g_buttons &= ~DIATOM_BIT(joymap[i].btn);
			}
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
			bool pressed = ev.jaxis.value > AXIS_PRESSED;
			debug_event("joy axis", ev.jaxis.axis, ev.jaxis.value);
#ifdef DIATOM_PORT_ZERO40
			if (ev.jaxis.axis == AXIS_LX)   /* negated, and -32768 has no int16 opposite */
				ev.jaxis.value = ev.jaxis.value == -32768 ? 32767 : (Sint16)-ev.jaxis.value;
#endif
			if (ev.jaxis.axis == AXIS_L2) {
				if (pressed) g_buttons |=  DIATOM_BIT(DIATOM_BTN_L2);
				else         g_buttons &= ~DIATOM_BIT(DIATOM_BTN_L2);
			} else if (ev.jaxis.axis == AXIS_R2) {
				if (pressed) g_buttons |=  DIATOM_BIT(DIATOM_BTN_R2);
				else         g_buttons &= ~DIATOM_BIT(DIATOM_BTN_R2);
			} else {
				switch (ev.jaxis.axis) {
				case AXIS_LX: g_raw_stick[0] = ev.jaxis.value; g_stick_seen = true; stick_axis(ev.jaxis.value, DIATOM_BTN_SLEFT,  DIATOM_BTN_SRIGHT);  break;
				case AXIS_LY: g_raw_stick[1] = ev.jaxis.value; g_stick_seen = true; stick_axis(ev.jaxis.value, DIATOM_BTN_SUP,    DIATOM_BTN_SDOWN);   break;
				case AXIS_RX: g_raw_stick[2] = ev.jaxis.value; g_stick_seen = true; stick_axis(ev.jaxis.value, DIATOM_BTN_RSLEFT, DIATOM_BTN_RSRIGHT); break;
				case AXIS_RY: g_raw_stick[3] = ev.jaxis.value; g_stick_seen = true; stick_axis(ev.jaxis.value, DIATOM_BTN_RSUP,   DIATOM_BTN_RSDOWN);  break;
				default: break;
				}
				g_buttons = (g_buttons & ~STICK_BITS) | g_stick_bits;
			}
			break;
		}
		}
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
	int b;

	(void)u;
	if (e->type != SDL_JOYBUTTONDOWN) return 1;
	b = joy_index(e->jbutton.button);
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

	/* And the level keys pressed meanwhile - on the shelf, in the launcher's
	 * menu. Nothing pumped SDL's queue then, so they are all still in it, and
	 * the first poll acted on each: a Vol+ on the shelf came back as a volume
	 * step and a bar at the next game's start (seen 2026-09-29). Only those
	 * presses go; the pad's releases stay, or a button would be left held. */
	SDL_PumpEvents();
	SDL_FilterEvents(not_level_press, NULL);
	/* And no level key repeats on from before: one held into the menu
	 * would step on after Continue (plorpos-gkd.50.26's bug, in the
	 * launcher); a new press starts a new hold. */
	memset(g_level_next_us, 0, sizeof g_level_next_us);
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
	case DIATOM_LEVEL_VOLUME:
		if (g_mixer_fd < 0) return false;
		g_level = rescale(index, count, GAIN_LEVELS + 1);
		gain_apply();
		return true;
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
	int w = (int)g_vinfo.xres, h = (int)g_vinfo.yres, front, x, y;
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
		                                       + (size_t)y * g_finfo.line_length);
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

/* No hold on the Brick yet: its Menu is a press, not a tap on release
 * (TortOS plorpos-gl5.4). */
bool diatom_port_take_switcher(void) { return false; }
int  diatom_port_take_skip(void)
{
	int v = g_skip_pending;

	g_skip_pending = 0;
	return v;
}

/* No DS layouts or touch panel here (TortOS plorpos-3yv.47). */
void diatom_port_split(bool on, diatom_rect top, diatom_rect bot) { (void)on; (void)top; (void)bot; }
#ifdef DIATOM_PORT_ZERO40
/* The Zero 40's touch panel (axs_ts, five type-B slots in panel pixels) as the
 * libretro pointer: the first finger, over the picture as drawn - for the DS
 * frame shown whole (Even Split there), the bottom screen is its lower half,
 * which reads 0..0x7fff down, as the split ports' bottom screen does. The
 * firmware SDL delivers no fingers, so evdev directly (TortOS plorpos-auv.4). */
#define TS_SLOTS 5
static int  g_ts_fd = -1;
static uint64_t g_ts_tried;
static int  g_ts_slot, g_ts_max_x = 480, g_ts_max_y = 800;
static struct { bool down, was, moved; int x, y; } g_ts[TS_SLOTS];

static void ts_open(void)
{
	char path[32], name[64];
	uint64_t now = diatom_port_now_us();
	int i, fd;

	if (g_ts_fd >= 0 || (g_ts_tried && now - g_ts_tried < 1000000ull)) return;
	g_ts_tried = now | 1;
	for (i = 0; i < 16; i++) {
		snprintf(path, sizeof path, "/dev/input/event%d", i);
		if ((fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0) continue;
		name[0] = '\0';
		if (ioctl(fd, EVIOCGNAME(sizeof name), name) >= 0 && !strcmp(name, "axs_ts")) {
			struct input_absinfo a;

			if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &a) == 0 && a.maximum > 0) g_ts_max_x = a.maximum;
			if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &a) == 0 && a.maximum > 0) g_ts_max_y = a.maximum;
			g_ts_fd = fd;
			return;
		}
		close(fd);
	}
}

static void ts_read(void)
{
	struct input_event ev;

	ts_open();
	while (g_ts_fd >= 0 && read(g_ts_fd, &ev, sizeof ev) == (ssize_t)sizeof ev) {
		if (ev.type == EV_ABS) {
			if (ev.code == ABS_MT_SLOT) g_ts_slot = ev.value >= 0 && ev.value < TS_SLOTS ? ev.value : 0;
			else if (ev.code == ABS_MT_TRACKING_ID) g_ts[g_ts_slot].down = ev.value >= 0;
			else if (ev.code == ABS_MT_POSITION_X) { g_ts[g_ts_slot].x = ev.value; g_ts[g_ts_slot].moved = true; }
			else if (ev.code == ABS_MT_POSITION_Y) { g_ts[g_ts_slot].y = ev.value; g_ts[g_ts_slot].moved = true; }
		} else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
			/* A finger on the last one's column or row brings no position of
			 * its own (the kernel drops repeats): the slot's, asked. */
			if (g_ts[g_ts_slot].down && !g_ts[g_ts_slot].was && !g_ts[g_ts_slot].moved) {
				struct { __u32 code; __s32 v[TS_SLOTS]; } q;

				q.code = ABS_MT_POSITION_X;
				if (ioctl(g_ts_fd, EVIOCGMTSLOTS(sizeof q), &q) == 0) g_ts[g_ts_slot].x = q.v[g_ts_slot];
				q.code = ABS_MT_POSITION_Y;
				if (ioctl(g_ts_fd, EVIOCGMTSLOTS(sizeof q), &q) == 0) g_ts[g_ts_slot].y = q.v[g_ts_slot];
			}
			for (int i = 0; i < TS_SLOTS; i++) { g_ts[i].was = g_ts[i].down; g_ts[i].moved = false; }
		}
	}
}

bool diatom_port_pointer(int16_t *x, int16_t *y)
{
	const diatom_rect d = g_map_dst;
	float px, py, fx, fy;

	if (!g_ts[0].down || !g_map_valid || d.w <= 0 || d.h <= 0) return false;
	px = (float)g_ts[0].x * (float)g_vinfo.xres / (float)g_ts_max_x;
	py = (float)g_ts[0].y * (float)g_vinfo.yres / (float)g_ts_max_y;
	fx = (px - d.x) / d.w;
	fy = (py - d.y) / d.h;
	if (fx < 0 || fx > 1 || fy < 0 || fy > 1) return false;
	*x = (int16_t)((fx * 2 - 1) * 0x7fff);
	*y = (int16_t)((fy * 2 - 1) * 0x7fff);
	return true;
}
#else
bool diatom_port_pointer(int16_t *x, int16_t *y) { (void)x; (void)y; return false; }
#endif
void diatom_port_stylus(bool down) { (void)down; }

/* No microphone on this port (diatom_port.h). */
bool   diatom_port_mic_open(unsigned rate) { (void)rate; return false; }
void   diatom_port_mic_close(void) {}
void   diatom_port_mic_run(bool on) { (void)on; }
size_t diatom_port_mic_read(int16_t *mono, size_t max) { (void)mono; (void)max; return 0; }
