/* SPDX-License-Identifier: MIT */
/* Diatom port interface - ADR-0007.
 *
 * THIS HEADER MUST NOT INCLUDE libretro.h, AND NEITHER MAY ANY PORT.
 * That is the mechanical test for whether the seam holds: a port that needs a
 * core to build cannot be developed on the desktop, which destroys the
 * iteration loop the desktop backend exists to provide.
 *
 * The port deals in pixels, samples, buttons and time. Nothing else. If a
 * function name here grows a domain noun - game, save, core, menu - it is in
 * the wrong layer.
 *
 * Port selection is compile-time: one binary per device, no plugin mechanism.
 * Nobody swaps a device backend at runtime on a handheld.
 */
#ifndef DIATOM_PORT_H
#define DIATOM_PORT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Cores may emit 0RGB1555 too; Diatom refuses it. Measured 2026-08-23: all six
 * cores tested chose RGB565 when offered both. The XRGB8888 path is accepted
 * because it costs nothing, but it is currently untested - see the spike. */
typedef enum {
	DIATOM_PIX_RGB565,
	DIATOM_PIX_XRGB8888
} diatom_pixfmt;

typedef enum {
	DIATOM_LOG_DEBUG,
	DIATOM_LOG_INFO,
	DIATOM_LOG_WARN,
	DIATOM_LOG_ERROR
} diatom_log_level;

/* How to sample when the destination rect is not an exact integer multiple of
 * the source. Choosing is policy (host); sampling is hardware (port), the same
 * split ADR-0007 applies to the rect itself.
 *
 * SHARP is sharp-bilinear: interpolate only across the one destination pixel
 * that straddles a source-pixel boundary, leaving every interior pixel exact.
 * At an integer factor it is identical to NEAREST by construction.
 *
 * LINEAR is plain bilinear (ADR-9001). The host asks for NEAREST in an
 * integer mode, whatever the filter setting, so that mode stays pixel exact.
 *
 * Passed per frame rather than set once, so the port holds no policy state and
 * cannot be asked to present before it has been told how. */
typedef enum {
	DIATOM_FILTER_NEAREST,
	DIATOM_FILTER_SHARP,
	DIATOM_FILTER_LINEAR
} diatom_filter;

typedef struct { int x, y, w, h; } diatom_rect;

typedef struct {
	/* Logical and ALWAYS landscape. A port whose panel is physically rotated
	 * - the Miniloong's framebuffer is 720x960 portrait - hides that here.
	 * Nothing above the port may learn the panel's true orientation. */
	int  surface_w, surface_h;

	int  audio_rate;            /* what the device actually runs at */
	int  audio_buffer_frames;   /* capacity; DRC needs this, not just queued */
	bool present_blocks;        /* does present() wait for vblank? */
	bool mic;                   /* has a microphone: diatom_port_mic_* work */
	bool split;                 /* draws a DS split itself (diatom_port_split) */
} diatom_port_caps;

/* Canonical Diatom buttons. Digital only - ADR-0003, no analog axes anywhere.
 * Bit positions within diatom_port_input_state(). Deliberately NOT libretro's
 * RETRO_DEVICE_ID_JOYPAD_*: the near-identity mapping is what keeps libretro.h
 * out of the port. Device quirks - the Brick reporting its front keys as
 * L3/R3, say - are resolved here and never travel upward. */
enum {
	DIATOM_BTN_UP = 0, DIATOM_BTN_DOWN, DIATOM_BTN_LEFT, DIATOM_BTN_RIGHT,
	DIATOM_BTN_A, DIATOM_BTN_B, DIATOM_BTN_X, DIATOM_BTN_Y,
	DIATOM_BTN_L1, DIATOM_BTN_R1, DIATOM_BTN_L2, DIATOM_BTN_R2,
	DIATOM_BTN_SELECT, DIATOM_BTN_START,
	/* Diatom's own key: never forwarded to a core. The port REPORTS it like
	 * any other button and does not act on it - what MENU means is host
	 * policy, and it differs by mode. Standalone it ends the session; under
	 * the launcher protocol it hands the display over for a menu. A port that
	 * decided this itself would make that impossible. */
	DIATOM_BTN_MENU,
	/* Diatom's own too: a second frontend modifier, held like SELECT for the
	 * display and hotkey chords (ADR-0037). Never forwarded to a core and
	 * unmappable, like MENU. A port reports it only if the device has a spare
	 * key for it (the GKD's Home); on the Brick it simply never appears. */
	DIATOM_BTN_HOTKEY,
	/* A stick click, where the device has a stick (Brick Pro, GKD). Diatom's
	 * own like MENU: never forwarded to a core (no shipped core wants L3) and
	 * unmappable; it exists to be chosen as the hotkey modifier
	 * (plorpos-gkd.43.1). */
	DIATOM_BTN_L3,
	/* The stick's directions, where the device has one (Brick Pro, GKD) -
	 * reported apart from the d-pad so that each can be a hotkey trigger of
	 * its own (plorpos-gkd.43.2, ADR-0039). A core never sees these: the host
	 * folds them onto UP/DOWN/LEFT/RIGHT after the suppress mask, so to a game
	 * the stick is still the d-pad. Same order as UP/DOWN/LEFT/RIGHT. */
	DIATOM_BTN_SUP, DIATOM_BTN_SDOWN, DIATOM_BTN_SLEFT, DIATOM_BTN_SRIGHT,
	/* The Brick Pro's second stick: its click and its four directions.
	 * Diatom's own like L3, and NOT folded onto anything - no shipped core
	 * wants a second stick, so these exist only to be hotkeys (a modifier
	 * choice, and triggers on either layer; ADR-0044). */
	DIATOM_BTN_R3,
	DIATOM_BTN_RSUP, DIATOM_BTN_RSDOWN, DIATOM_BTN_RSLEFT, DIATOM_BTN_RSRIGHT,
	/* The Bricks' two function keys, Fn1 the left and Fn2 the right, freed
	 * when brightness moved to MENU + Volume (TortOS plorpos-reo.22): Diatom's
	 * own like R3, hotkey triggers and nothing else. */
	DIATOM_BTN_FN1, DIATOM_BTN_FN2,
	/* Held by a port while a level key acts under MENU, so that MENU press is
	 * a chord and not a menu tap. Never a core's, never a trigger. */
	DIATOM_BTN_LEVEL,
	DIATOM_BTN_COUNT
};
#define DIATOM_BIT(b) (1u << (b))

bool diatom_port_init(diatom_port_caps *out);
void diatom_port_shutdown(void);

/* Called AFTER retro_run returns, never from inside the core's video callback.
 * The host owns `src` and has already computed `dst`; the port blits.
 * src == NULL means "repeat the previous frame" (the core signaled a dupe).
 *
 * `dst` may extend past the surface: a fill or overscale mode deliberately
 * crops. Ports clip; they never refuse the frame.
 *
 * Seven parameters is at the edge of reasonable. If this list grows again it
 * wants a struct, not an eighth argument. */
void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst,
                         diatom_filter filter);

#ifdef DIATOM_PORT_PACED
/* For a panel slower than the core (the H700's ~59.6 Hz). The host asks for
 * pacing only for a core faster than the panel's refresh, and not while
 * fast-forwarding; it feeds the audio resampler the rate such a core really
 * runs at, so rate control keeps its usual small job. Asked once a frame,
 * before present: true means present holds the loop to the panel, and the
 * host keeps no schedule of its own. */
double diatom_port_refresh_hz(void);
bool   diatom_port_pace(bool want);
/* Paced ports only: CPU time of the last present without the panel wait, for
 * the frame-skip rule (0 = unknown). */
uint64_t diatom_port_blit_us(void);
#endif

/* An image composited over the presented frame for a while, in SCREEN space -
 * the same job the port already does for its own level bar, which is why it
 * lives here rather than in the host: the OSD is drawn after scaling, and a
 * host that wanted to draw it would have to copy and scale the frame itself.
 *
 * Pixels and a duration. The port is not told what the image means, and it
 * must not care: `overlay` is a pixel word, and a parameter named for an
 * achievement or a message would be this header's own rule being broken.
 *
 * `bgra` is 8-bit BGRA, straight (not premultiplied), `w * 4` bytes per row.
 * THE POINTER IS BORROWED, not copied: the host guarantees it stays valid and
 * unchanged until the next call or until the duration elapses. That keeps the
 * buffer in one place instead of one per port, which matters on a device where
 * a notice is 150KB and the whole process is meant to hold 8MB.
 *
 * ms == 0, or bgra == NULL, clears it. An image larger than the surface is
 * refused rather than clipped: something drawn half off the screen is a bug
 * that looks like a design choice. */
void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms);

/* A shader chain, ADR-0041: up to three GLSL passes between the frame and the
 * display rect. The launcher owns the list and its names; this is only the
 * mechanism, so a pass is a file and two numbers. */
#define DIATOM_SHADER_MAX_PASSES 3

typedef struct {
	const char *path;   /* a .glsl file: VERTEX and FRAGMENT in one */
	bool linear;        /* how this pass samples its input */
	int  scale;         /* output = input x scale; 0 = the display rect */
} diatom_shader_pass;

/* All or nothing: false leaves the previous chain drawing, and `err` says
 * why. n == 0 is None, which every port accepts. `final_linear` is how the
 * last copy scales when there is one (a last pass with a nonzero scale). A
 * port with no GPU path refuses any n > 0. */
bool diatom_port_shader_set(const diatom_shader_pass *p, int n, bool final_linear,
                            char *err, size_t cap);

/* Stop presenting, without tearing down. Returns when nothing is pending and
 * nothing is in flight, so a SECOND presenter may take the display safely.
 * The port stays initialized and must serve the next diatom_port_present.
 *
 * This exists because presenting lifetime and process lifetime came apart.
 * init/shutdown bracket the process and present() is per frame; nothing
 * bracketed one GAME's presenting, which was fine while a frontend ran one
 * game and exited. ADR-0008 made the process long-lived and ADR-0016 handed
 * the display to the launcher per game, and the seam was never grown to
 * match - so `EXIT` and `PAUSED` were sent while this port was still panning,
 * and for a few milliseconds two processes drove the same framebuffer.
 * Measured from the launcher side as a boundary sweeping down the panel
 * across several frames: a tear, not a composite.
 *
 * `park` says what to LEAVE on glass, because the port cannot know and the
 * answer differs by handover:
 *
 *   KEEP  - the last frame. Right for a pause, where the launcher draws its
 *           menu over the frame the player stopped on and wants continuity.
 *   BLANK - opaque black. Right for an exit, where the launcher's first act
 *           is to fade the shelf up from black, so black is the state it is
 *           about to assume anyway.
 *
 * Getting that backwards is visible. Parking KEEP at exit replaces whatever
 * was on screen - the launcher's own menu, if the player quit from it - with
 * a bare game frame for the few tens of milliseconds before the fade starts,
 * which reads as a flash. It is not a tear: it is the wrong picture, shown
 * cleanly.
 *
 * Not diatom_port_shutdown - that joins the flip thread, and the thread has
 * to survive to serve the next game. */
typedef enum {
	DIATOM_PARK_KEEP,
	DIATOM_PARK_BLANK
} diatom_park;

void diatom_port_present_stop(diatom_park park);

/* A Nintendo DS layout (TortOS plorpos-3yv.47): from here on present draws
 * the frame's top half into `top` and its bottom half into `bot` rather than
 * the whole frame into dst; off goes back. A port that cannot keeps drawing
 * the whole frame. The bottom rect is also where touches land: see
 * diatom_port_pointer. */
void diatom_port_split(bool on, diatom_rect top, diatom_rect bot);

/* The libretro pointer for a touch panel: where a finger is on the split's
 * bottom screen, in the whole frame's -0x7fff..0x7fff (top half is screen 1,
 * bottom half screen 2). True while pressed. A port with no panel: false. */
bool diatom_port_pointer(int16_t *x, int16_t *y);
/* The core reads the finger over its whole picture (PokeDaisy, TortOS plorpos-oe0.41): a port with a panel passes its
 * first finger as the pointer (-1..1 over the game's picture both ways), without its own touch gestures. */
void diatom_port_touch_core(bool on);

/* The stylus hotkey (HK_STYLUS), every frame: held or not. A port with no
 * panel but a stick (the GKD, TortOS plorpos-46o.4) moves a cursor over the
 * split's bottom screen with the stick and has diatom_port_pointer press it
 * while this is held. Anywhere else it does nothing. */
void diatom_port_stylus(bool down);

/* The microphone, for the libretro microphone interface (TortOS
 * plorpos-3yv.75). One mic, mono S16 at the rate asked for at open - the port
 * converts. Opened stopped; run(true) starts capture, run(false) stops it and
 * lets the device go. read returns what has arrived since the last read, at
 * most `max` samples and never more than ~100 ms behind: a game that did not
 * read for a while (a pause) gets the present, not a backlog. NEVER blocks.
 *
 * The port lets the device go by itself at a pause or the end of a game, as
 * it does the sink, and takes it back at the next read while running: a
 * capture held across a system suspend stalls on the Rotate (.75.1), and an
 * open capture device keeps the codec's ADC powered.
 *
 * A port without one (caps.mic false): open returns false, the rest do
 * nothing and read returns 0. */
bool   diatom_port_mic_open(unsigned rate);
void   diatom_port_mic_close(void);
void   diatom_port_mic_run(bool on);
size_t diatom_port_mic_read(int16_t *mono, size_t max);

/* Interleaved stereo S16 at caps.audio_rate. NEVER blocks; drops on overflow.
 * A blocking write is a legitimate sync strategy but is incompatible with
 * dynamic rate control, which the measured spread of core rates makes
 * mandatory: 32040 / 32768 / 44100 / 48000 / 65536 Hz across six cores.
 *
 * RETURNS the number of frames accepted, which may be fewer than `n` and may
 * be zero. Returning void made "drops on overflow" unobservable: the host
 * could not tell a dropped frame from a written one, so the only evidence of
 * trouble was the queue depth - and the queue was allowed to exceed the
 * capacity reported in caps, which hid it there too. A port must never accept
 * more than caps.audio_buffer_frames; partial acceptance is how it says no. */
size_t diatom_port_audio_write(const int16_t *frames, size_t n);
size_t diatom_port_audio_queued(void);

/* WHERE the sound goes, named the way this port's audio system names a device -
 * an ALSA device string on the Brick, an SDL device name on the desktop.
 *
 * ADR-0029: the host says WHICH, the port knows HOW. The string crosses here
 * exactly as a core path does, and the port never learns what kind of thing it
 * names. "bluetooth" is not a word this interface knows, for the same reason
 * Diatom keeps no core list - which output to use is the host application's
 * decision, and a port that answered it would be holding a device list.
 *
 * NULL or empty is the default device.
 *
 * FALLS BACK rather than failing. A named device that will not open leaves the
 * port on the default and still running, because a sink that can be set while a
 * game runs can fail while a game runs, and ending the game is never the better
 * answer. Returns true when it opened what was asked for and false when it fell
 * back, filling `actual` either way - the host reports where the sound IS, not
 * where it asked for it to be.
 *
 * Reopening does not change caps.audio_rate: the port asks SDL for a fixed rate
 * and lets it convert, so a sink that runs at another rate is the port's problem
 * and never the resampler's. */
bool diatom_port_audio_set(const char *name, char *actual, size_t cap);

/* MUTE, which this port OBEYS rather than owns - ADR-0031.
 *
 * The launcher reads a hardware switch and cuts the analog stage, which sits
 * below the mixer and silences every producer at once. Nothing about the pin,
 * the polarity, or what the switch MEANS belongs here.
 *
 * What the port must do is narrow: while this is set, never turn the output
 * back ON. It may still cut the path for its OWN silence - on this codec the
 * gain control's minimum is about -74 dB rather than nothing, so level 0 has
 * to switch the stage off as well - and that stays the port's business.
 *
 * The fault this exists for was demonstrated, not guessed: with the launcher
 * muted and a game running, a volume press brought the sound straight back,
 * because applying a level writes the same control. A port with no such stage
 * implements this as a no-op and is correct. */
void diatom_port_mute_set(bool on);
bool diatom_port_mute_get(void);

/* Where the sound actually is now.
 *
 * Polled, like the level pair below and for the same reason: the port must not
 * know the launcher protocol exists (ADR-0007), so it cannot announce anything.
 * A sink that dies under the port - a headset switched off, or walking out of
 * range - is noticed here, because the port falls back on its own and the answer
 * changes. The host reads it beside the input bitfield it already polls. */
void diatom_port_audio_get(char *out, size_t cap);

void     diatom_port_input_poll(void);
uint32_t diatom_port_input_state(void);

/* Raw stick positions, -32768..32767 (up and left negative), for a core that
 * reads analog sticks itself (DSperate's CPAD patches, TortOS plorpos-l07.3):
 * the left stick, then the right. A port with sticks fills them in and returns
 * true; the default (weak) says there are none, and the core sees zeroes. */
bool diatom_port_sticks(int16_t *lx, int16_t *ly, int16_t *rx, int16_t *ry);

/* The device's vibration motor, for a core that rumbles (DSperate's Rumble Pak).
 * has_rumble says whether there is one at all - a core may add accessories only
 * where it is - and rumble sets the strength, 0 (off) to 65535. The default
 * (weak) has neither. A port turns the motor off itself when a game ends. */
bool diatom_port_has_rumble(void);
void diatom_port_rumble(uint16_t strength);

/* Levels the user can change with the device's own keys while a game runs -
 * volume and brightness on the Brick, nothing at all on the desktop.
 *
 * Polled rather than pushed. The port must not know the launcher protocol
 * exists (ADR-0007), so it cannot report anything itself; the host reads these
 * alongside the input bitfield it already polls every frame and emits a
 * protocol event when a value moves. No callback into the host, no work in the
 * port's key handler beyond what it already does.
 *
 * `index` is 0-based over `0 .. *count - 1`, and `*count` is the number of
 * distinct positions rather than a maximum index - the two differ by one, and
 * ADR-0020 pins it here because a shared scale that is off by one produces a
 * silent disagreement instead of an error. Raw device units (mixer registers,
 * backlight duty) never leave the port.
 *
 * Returns false for a kind this port has no control over. */
typedef enum {
	DIATOM_LEVEL_VOLUME = 0,
	DIATOM_LEVEL_BRIGHTNESS,
	/* A second panel's backlight, where a device has two that are set apart
	 * (the RG DS's secondary screen, TortOS plorpos-rgds.27). BRIGHTNESS is
	 * then the primary's. */
	DIATOM_LEVEL_BRIGHTNESS2,
	DIATOM_LEVEL_COUNT
} diatom_level_kind;

/* Forget everything the port remembers about the output state, and re-read the
 * hardware on the next get.
 *
 * Needed because Diatom is RESIDENT: the port caches its level to avoid an
 * ioctl per frame, and the launcher owns levels whenever Diatom is not
 * presenting (ADR-0020). So between games, and across a menu, the value in the
 * port can be overwritten underneath it. Without this the first press after a
 * handover steps from a level nobody is at.
 *
 * That includes the LAST HEADPHONE JACK STATE the port acted on, and forgetting
 * it is not an extra: a port re-maps the level between the speaker and
 * headphone windows on a transition IT observes, and it observes none while the
 * launcher is driving. A cable pulled out between games therefore leaves a
 * headphone-window value in the register that neither side re-maps, because
 * each sees its own remembered state already agreeing with the hardware. On
 * this device that reads as a working speaker at almost no volume. Measured
 * 2026-09-05: the register held 29 with a speaker window whose quiet end is 39.
 *
 * So this is called at every handover, and the next poll re-applies rather than
 * trusting a memory formed while something else was driving. */
void diatom_port_level_invalidate(void);

bool diatom_port_level_get(diatom_level_kind kind, int *index, int *count);
bool diatom_port_level_set(diatom_level_kind kind, int index, int count);

/* True once the port's surface has gone away - a closed window on desktop.
 * Not anticipated by ADR-0007; surfaced during implementation. It concerns the
 * port's own viability, not anything about games, so it belongs here. */
bool diatom_port_should_quit(void);

/* True once when Menu has been held DIATOM_SWITCHER_HOLD_US with nothing else
 * pressed: the launcher's game switcher (TortOS plorpos-gl5.3), the same hold
 * the launcher reads on its own screens. The port knows - it is what turns
 * a lone Menu into a tap on release, so the main loop never sees a held one.
 * A port without the hold returns false. */
#define DIATOM_SWITCHER_HOLD_US 700000ull
bool diatom_port_take_switcher(void);

/* A volume key held DIATOM_SKIP_HOLD_US while the game is quiet - the
 * launcher's Muse is playing (diatom_audio_quiet_get, the core's) - is the
 * launcher's next track (Vol+) or previous track (Vol-), as it is on the
 * launcher's own screens (TortOS plorpos-7wu.2). Returns +1 or -1 once per
 * hold, else 0. The press itself stepped the volume at once, so the port takes
 * that step back when the hold turns out to be a skip. A game that is not quiet
 * keeps the repeating volume key, and a port without the hold returns 0. */
#define DIATOM_SKIP_HOLD_US 500000ull
/* Both volume keys together are the launcher's Muse pause/play, quiet or not
 * (plorpos-7wu.5): DIATOM_SKIP_TOGGLE, with the first key's step taken back. */
#define DIATOM_SKIP_TOGGLE 2
int  diatom_port_take_skip(void);
bool diatom_audio_quiet_get(void);
/* The highest volume level on a ladder of `positions` that the launcher allows
 * (SETLEVEL max=, TortOS plorpos-bn9.20): a volume key stops there, and the
 * bar never shows above it. positions - 1 when there is no ceiling. The
 * host's; a port with volume keys asks it at each step. */
int  diatom_volume_top(int positions);
/* Whether a hold of volume key `key` (0 Vol+, 1 Vol-) is a skip now: quiet,
 * and the launcher has not given that hold back to the volume (SETSKIP). */
bool diatom_skip_hold_get(int key);

/* What was last presented, as pixels: no domain nouns, and every backend
 * wants it - on desktop to see what happened, on device because a screenshot
 * is otherwise unobtainable. Also not in ADR-0007: that interface specified
 * ten functions and implementation has made it twelve within a day, which is
 * worth noticing even though both additions look justified. A grab rather
 * than a file since plorpos-gkd.86.2: the screenshot hotkey writes PNG off
 * the main thread and --shot BMP, and neither writer needs a port
 * (src/shot.c). *rgb is malloc'd, w * h * 3 bytes of R,G,B, top row first,
 * for the caller to free. */
bool diatom_port_grab(uint8_t **rgb, int *w, int *h);

uint64_t diatom_port_now_us(void);
void     diatom_port_log(diatom_log_level lvl, const char *msg);

#endif /* DIATOM_PORT_H */
