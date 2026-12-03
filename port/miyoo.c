/* SPDX-License-Identifier: MIT */
/* Miyoo Mini Flip port (TortOS plorpos-f1p): SigmaStar SSD202D, no GPU.
 *
 * Video: the core's frame is scaled and turned 180 degrees into the back page
 * of fb0 (752x560, 32-bit xRGB, three pages) and panned onto glass. The
 * vendor's blitter scales Soft and Crisp, after a CPU upscale for Crisp; the
 * CPU draws Integer (ADR-9001, choose_path below). No shaders - there is
 * nothing to run them on; ADR-0041's chain carries the scanline filter
 * instead (plorpos-f1p.75), which the blitter draws, and the Look of a Game
 * Boy, Color or Advance screen and its bezel, which the CPU draws (ADR-9002).
 *
 * Audio: the vendor's MI_AO, reached with dlopen so the build needs none of
 * the vendor's libraries or headers. ALSA hw:0,0 and OSS /dev/dsp both play
 * at HALF rate on this device - measured and heard (TortOS plorpos-f1p.3) -
 * so SDL audio is not an option; MI_AO with the attributes steward-fu's SDL
 * uses (I2S master, 16-bit stereo, 48 kHz, 512-sample frames) plays true.
 * A writer thread drains a ring the frame loop fills without blocking.
 *
 * Input: "soc:gpio_keys" (event0), a keyboard, in Miyoo's map.
 *
 * G2 scope (TortOS plorpos-f1p.6): enough to measure memory and speed.
 * Levels, mute handover and the lid are plorpos-f1p.8/.9. */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <dirent.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include "diatom_port.h"
#include "miyoo_look.h"
#include "miyoo_scale.h"
#define STBI_NO_STDIO
#define STBI_ONLY_PNG
#include "stb_image.h"

#define AUDIO_RATE          48000
#define AUDIO_CHUNK         512     /* frames per MI_AO frame */
#define AUDIO_BUFFER_FRAMES 4096    /* the ring; rate control holds ~half */

/* ---------- MI_AO, ABI-compatible with the vendor's mi_aio_datatype.h ---- */

typedef struct {
	int eFmt, eMclk;
	unsigned char bSyncClock;
} mi_i2s_cfg;
typedef struct {
	int eSamplerate, eBitwidth, eWorkmode, eSoundmode;
	unsigned u32FrmNum, u32PtNumPerFrm, u32CodecChnCnt, u32ChnCnt;
	union { mi_i2s_cfg i2s; } work;
} mi_audio_attr;
typedef struct {
	int eBitwidth, eSoundmode;
	void *apVirAddr[16];
	unsigned long long u64TimeStamp;
	unsigned u32Seq, u32Len, au32PoolId[2];
	void *apSrcPcmVirAddr[16];
	unsigned u32SrcPcmLen;
} mi_audio_frame;

/* MI_GFX, ABI-compatible with the vendor's mi_gfx_datatype.h. */
typedef struct { int x, y; unsigned w, h; } mi_gfx_rect;
typedef struct {
	unsigned long long phy;
	int fmt;                        /* 6 RGB565, 11 ARGB8888 */
	unsigned w, h, stride;
} mi_gfx_surface;
typedef struct {
	unsigned char enable; int op, fmt; unsigned start, end;
} mi_gfx_ckey;
typedef struct {
	mi_gfx_rect clip;
	mi_gfx_ckey src_key, dst_key;
	int src_bld, dst_bld;           /* 1 ONE, 0 ZERO */
	int mirror, rotate;             /* rotate 2 = 180 degrees */
	int blend_flags;
	unsigned src_const, dst_const;
} mi_gfx_opt;
#define MI_GFX_RGB565   6
#define MI_GFX_ARGB8888 11
#define MI_GFX_ROT180   2

static struct {
	int (*sys_init)(void);
	int (*mma_alloc)(unsigned char *heap, unsigned size, unsigned long long *phy);
	int (*mma_free)(unsigned long long phy);
	int (*mmap)(unsigned long long phy, unsigned size, void **virt, unsigned char cache);
	int (*munmap)(void *virt, unsigned size);
	int (*flush)(void *virt, unsigned len);
	int (*gfx_open)(void);
	int (*gfx_blit)(mi_gfx_surface *s, mi_gfx_rect *sr, mi_gfx_surface *d, mi_gfx_rect *dr,
	                mi_gfx_opt *o, unsigned short *fence);
	int (*gfx_wait)(unsigned char all, unsigned short fence);
	int (*set_attr)(int dev, mi_audio_attr *a);
	int (*enable)(int dev);
	int (*disable)(int dev);
	int (*enable_chn)(int dev, int chn);
	int (*disable_chn)(int dev, int chn);
	int (*send)(int dev, int chn, mi_audio_frame *f, int ms);
	int (*set_volume)(int dev, int db);
} mi;

static bool mi_load(void)
{
	/* The vendor's libraries declare none of what they need (no DT_NEEDED):
	 * the CamOs* helpers come first, globally, or libmi_ao.so fails to load
	 * on CamOsGetTimeOfDay (seen on the Flip, 2026-11-04). */
	dlopen("libcam_os_wrapper.so", RTLD_NOW | RTLD_GLOBAL);
	dlopen("libmi_common.so", RTLD_NOW | RTLD_GLOBAL);
	void *sys = dlopen("libmi_sys.so", RTLD_NOW | RTLD_GLOBAL);
	void *ao = sys ? dlopen("libmi_ao.so", RTLD_NOW | RTLD_GLOBAL) : NULL;

	if (!ao) {
		fprintf(stderr, "[warn] audio: no MI_AO (%s)\n", dlerror());
		return false;
	}
	mi.sys_init    = (int (*)(void))dlsym(sys, "MI_SYS_Init");
	mi.set_attr    = (int (*)(int, mi_audio_attr *))dlsym(ao, "MI_AO_SetPubAttr");
	mi.enable      = (int (*)(int))dlsym(ao, "MI_AO_Enable");
	mi.disable     = (int (*)(int))dlsym(ao, "MI_AO_Disable");
	mi.enable_chn  = (int (*)(int, int))dlsym(ao, "MI_AO_EnableChn");
	mi.disable_chn = (int (*)(int, int))dlsym(ao, "MI_AO_DisableChn");
	mi.send        = (int (*)(int, int, mi_audio_frame *, int))dlsym(ao, "MI_AO_SendFrame");
	mi.set_volume  = (int (*)(int, int))dlsym(ao, "MI_AO_SetVolume");
	mi.mma_alloc = (int (*)(unsigned char *, unsigned, unsigned long long *))dlsym(sys, "MI_SYS_MMA_Alloc");
	mi.mma_free  = (int (*)(unsigned long long))dlsym(sys, "MI_SYS_MMA_Free");
	mi.mmap      = (int (*)(unsigned long long, unsigned, void **, unsigned char))dlsym(sys, "MI_SYS_Mmap");
	mi.munmap    = (int (*)(void *, unsigned))dlsym(sys, "MI_SYS_Munmap");
	mi.flush     = (int (*)(void *, unsigned))dlsym(sys, "MI_SYS_FlushInvCache");
	{
		void *gfx = dlopen("libmi_gfx.so", RTLD_NOW | RTLD_GLOBAL);
		if (!gfx) fprintf(stderr, "[warn] video: libmi_gfx.so: %s\n", dlerror());
		if (gfx) {
			mi.gfx_open = (int (*)(void))dlsym(gfx, "MI_GFX_Open");
			mi.gfx_blit = (int (*)(mi_gfx_surface *, mi_gfx_rect *, mi_gfx_surface *,
			                       mi_gfx_rect *, mi_gfx_opt *, unsigned short *))dlsym(gfx, "MI_GFX_BitBlit");
			mi.gfx_wait = (int (*)(unsigned char, unsigned short))dlsym(gfx, "MI_GFX_WaitAllDone");
		}
	}
	return mi.sys_init && mi.set_attr && mi.enable && mi.disable &&
	       mi.enable_chn && mi.disable_chn && mi.send;
}

/* ---------- audio: a ring the frame loop fills, a thread drains ---------- */

static int16_t         g_ring[AUDIO_BUFFER_FRAMES * 2];
static size_t          g_rd, g_wr;          /* in frames, free-running */
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       g_writer;
static volatile bool   g_audio_on, g_stop;
static volatile bool   g_muted;

/* Music in (TortOS plorpos-f1p.9): Muse sends its PCM - 48 kHz S16 stereo,
 * raw - over a unix socket, because MI_AO has one owner and it is this
 * process. A thread reads the socket into a ring, and the writer below plays
 * a music chunk INSTEAD of the game's: a game is silent while music plays, as
 * on every other port. The game's own chunk is still consumed, so its audio
 * pacing does not notice. A client going away empties the ring (that is how
 * Muse drops what it queued). */
#define MUSIC_SOCK   "/tmp/diatom-music.sock"
#define MUSIC_RING   4096
#define MUSIC_HOLD   28          /* chunks (~300 ms) music keeps the output after its last */
static int16_t         g_mring[MUSIC_RING * 2];
static size_t          g_mrd, g_mwr;        /* frames, free-running; under g_lock */
/* Game sound in (plorpos-f1p.78): native PICO-8, a process of its own, sends
 * its PCM - 48 kHz S16 stereo, raw, as Muse's - over a second socket into the
 * GAME ring, so it is played as a core's sound is (music over it, the volume
 * ladder on it) while this diatom runs no game. The fill is held near
 * PCM_FILL by backpressure, not the whole ring, to keep the latency down. */
#define PCM_SOCK     "/tmp/diatom-pcm.sock"
#define PCM_FILL     1536        /* frames (32 ms) the ring holds for it at most */

typedef struct {
	const char *path;
	int         listen;
	pthread_t   th;
	bool        on;
	void      (*push)(const int16_t *fr, size_t n);
	void      (*come)(void);             /* a client came */
	void      (*gone)(void);             /* the client went */
} sock_in;

static void *writer(void *arg)
{
	static int16_t chunk[AUDIO_CHUNK * 2], mchunk[AUDIO_CHUNK * 2];
	int hold = 0;
	(void)arg;

	while (!g_stop) {
		size_t have;
		bool music = false;

		pthread_mutex_lock(&g_lock);
		have = g_wr - g_rd;
		if (g_mwr - g_mrd >= AUDIO_CHUNK) {
			for (size_t i = 0; i < AUDIO_CHUNK; i++) {
				size_t at = (g_mrd + i) % MUSIC_RING;
				mchunk[2 * i]     = g_mring[2 * at];
				mchunk[2 * i + 1] = g_mring[2 * at + 1];
			}
			g_mrd += AUDIO_CHUNK;
			music = true;
			hold = MUSIC_HOLD;
		} else if (hold > 0) {
			hold--;
		}
		if (have >= AUDIO_CHUNK) {
			if (!music && hold == 0) {
				for (size_t i = 0; i < AUDIO_CHUNK; i++) {
					size_t at = (g_rd + i) % AUDIO_BUFFER_FRAMES;
					chunk[2 * i]     = g_ring[2 * at];
					chunk[2 * i + 1] = g_ring[2 * at + 1];
				}
			}
			g_rd += AUDIO_CHUNK;
		}
		pthread_mutex_unlock(&g_lock);
		/* Nothing to play: play silence. A starved MI_AO lets the amplifier
		 * pick up the Wi-Fi radio - three pops every couple of seconds, heard
		 * on the Flip (2026-11-04) - which is why Allium runs an audioserver
		 * that does exactly this. MI_AO's own queue paces the loop. Music, or
		 * the short hold after it, takes the output from the game; a gap
		 * inside the hold is silence, not the game. */
		if (music) memcpy(chunk, mchunk, sizeof chunk);
		else if (hold > 0 || have < AUDIO_CHUNK) memset(chunk, 0, sizeof chunk);
		if (g_muted) memset(chunk, 0, sizeof chunk);

		mi_audio_frame f;
		memset(&f, 0, sizeof f);
		f.eBitwidth = 0;            /* 16-bit */
		f.eSoundmode = 1;           /* stereo */
		f.u32Len = sizeof chunk;
		f.apVirAddr[0] = chunk;
		/* Nonzero is "no room yet" (MI_AO_ERR_NOBUF) or worse; either way,
		 * wait a little and try the same frame again. */
		while (!g_stop && mi.send(0, 0, &f, 1) != 0) usleep(2000);
	}
	return NULL;
}

/* Push frames into the music ring, waiting for room: the wait is the
 * backpressure that paces Muse. */
static void music_push(const int16_t *fr, size_t n)
{
	while (n && !g_stop) {
		size_t room, k;

		pthread_mutex_lock(&g_lock);
		room = MUSIC_RING - (g_mwr - g_mrd);
		k = n < room ? n : room;
		for (size_t i = 0; i < k; i++) {
			size_t at = (g_mwr + i) % MUSIC_RING;
			g_mring[2 * at]     = fr[2 * i];
			g_mring[2 * at + 1] = fr[2 * i + 1];
		}
		g_mwr += k;
		pthread_mutex_unlock(&g_lock);
		fr += 2 * k;
		n -= k;
		if (n) usleep(4000);
	}
}

static void music_gone(void)
{
	pthread_mutex_lock(&g_lock);   /* the client went: what it queued goes with it */
	g_mrd = g_mwr;
	pthread_mutex_unlock(&g_lock);
}

/* Push frames into the game ring up to PCM_FILL, waiting for room. */
static void pcm_push(const int16_t *fr, size_t n)
{
	while (n && !g_stop) {
		size_t fill, room, k;

		pthread_mutex_lock(&g_lock);
		fill = g_wr - g_rd;
		room = fill < PCM_FILL ? PCM_FILL - fill : 0;
		k = n < room ? n : room;
		for (size_t i = 0; i < k; i++) {
			size_t at = (g_wr + i) % AUDIO_BUFFER_FRAMES;
			g_ring[2 * at]     = fr[2 * i];
			g_ring[2 * at + 1] = fr[2 * i + 1];
		}
		g_wr += k;
		pthread_mutex_unlock(&g_lock);
		fr += 2 * k;
		n -= k;
		if (n) usleep(2000);
	}
}

/* PICO-8 runs at 60 (or 30) fps by its own clock, as fake08 reports 60.00: the
 * panel is retimed for it as for any game (ADR-0049) while its client is here,
 * and back to stock when it goes - an exit, a crash or a kill alike. */
void diatom_port_content_fps(double fps);
static bool g_pcm_retimed;

static void music_come(void) { }

static void pcm_come(void)
{
	diatom_port_content_fps(60.0);
	g_pcm_retimed = true;
}

static void pcm_gone(void)       /* what it queued plays out: under 32 ms */
{
	if (!g_pcm_retimed) return;
	g_pcm_retimed = false;
	diatom_port_content_fps(0.0);
}

static sock_in g_music_in = { MUSIC_SOCK, -1, 0, false, music_push, music_come, music_gone };
static sock_in g_pcm_in   = { PCM_SOCK,   -1, 0, false, pcm_push,   pcm_come,   pcm_gone };

static void *sock_thread(void *arg)
{
	sock_in *si = arg;
	uint8_t buf[2048];

	while (!g_stop) {
		struct pollfd pf = { si->listen, POLLIN, 0 };
		size_t have = 0;
		int c;

		if (poll(&pf, 1, 200) <= 0 || (c = accept4(si->listen, NULL, NULL, SOCK_CLOEXEC)) < 0) continue;
		pf.fd = c;
		si->come();
		while (!g_stop) {
			ssize_t r;

			if (poll(&pf, 1, 200) <= 0) continue;
			if ((r = read(c, buf + have, sizeof buf - have)) <= 0) {
				if (r < 0 && errno == EINTR) continue;
				break;
			}
			have += (size_t)r;
			si->push((const int16_t *)buf, have / 4);
			memmove(buf, buf + have / 4 * 4, have % 4);   /* a split frame waits for its rest */
			have %= 4;
		}
		close(c);
		si->gone();
	}
	return NULL;
}

static void sock_in_open(sock_in *si)
{
	struct sockaddr_un a;

	if ((si->listen = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0) return;
	memset(&a, 0, sizeof a);
	a.sun_family = AF_UNIX;
	snprintf(a.sun_path, sizeof a.sun_path, "%s", si->path);
	unlink(si->path);
	if (bind(si->listen, (struct sockaddr *)&a, sizeof a) < 0 || listen(si->listen, 1) < 0 ||
	    pthread_create(&si->th, NULL, sock_thread, si) != 0) {
		close(si->listen);
		si->listen = -1;
		return;
	}
	si->on = true;
}

static void sock_in_close(sock_in *si)
{
	if (!si->on) return;
	pthread_join(si->th, NULL);
	close(si->listen);
	unlink(si->path);
	si->listen = -1;
	si->on = false;
}

static bool mi_ready(void)
{
	static int loaded = -1;

	if (loaded < 0) loaded = mi_load() && mi.sys_init() == 0;
	return loaded;
}

/* Volume: MI_AO's own gain, in dB, set here because this process owns
 * MI_AO. 0 dB is the hardware's full level - far too loud on the Flip's
 * speaker (heard 2026-11-04) - so the ladder runs -40 dB..0 dB with the
 * bottom rung a mute, and starts quiet until the launcher says otherwise. */
static int g_vol_idx = 8, g_vol_cnt = 21;

static void volume_apply(void)
{
	int db;

	if (!g_audio_on || !mi.set_volume) return;
	db = g_vol_idx <= 0 ? -60 : -40 + 40 * g_vol_idx / (g_vol_cnt - 1);
	mi.set_volume(0, db);
}

static bool audio_open(void)
{
	mi_audio_attr a;

	if (!mi_ready()) return false;
	memset(&a, 0, sizeof a);
	a.eSamplerate = AUDIO_RATE;
	a.eBitwidth = 0;                /* E_MI_AUDIO_BIT_WIDTH_16 */
	a.eWorkmode = 1;                /* E_MI_AUDIO_MODE_I2S_MASTER */
	a.eSoundmode = 1;               /* E_MI_AUDIO_SOUND_MODE_STEREO */
	a.u32FrmNum = 6;
	a.u32PtNumPerFrm = AUDIO_CHUNK;
	a.u32ChnCnt = 2;
	if (mi.set_attr(0, &a) != 0 || mi.enable(0) != 0 || mi.enable_chn(0, 0) != 0) {
		fprintf(stderr, "[warn] audio: MI_AO would not open (busy?)\n");
		return false;
	}
	g_stop = false;
	if (pthread_create(&g_writer, NULL, writer, NULL) != 0) return false;
	g_audio_on = true;
	sock_in_open(&g_music_in);
	sock_in_open(&g_pcm_in);
	volume_apply();
	diatom_port_log(DIATOM_LOG_INFO, "audio: MI_AO 48000 Hz stereo, 512-frame chunks");
	return true;
}

static void audio_close(void)
{
	if (!g_audio_on) return;
	g_stop = true;
	pthread_join(g_writer, NULL);
	sock_in_close(&g_music_in);
	sock_in_close(&g_pcm_in);
	mi.disable_chn(0, 0);
	mi.disable(0);
	g_audio_on = false;
}

bool diatom_port_audio_set(const char *name, char *actual, size_t cap)
{
	(void)name;
	if (actual && cap) actual[0] = '\0';
	return name == NULL || !*name;      /* one sink: the speaker */
}

void diatom_port_audio_get(char *out, size_t cap) { if (out && cap) out[0] = '\0'; }

/* MI_AO stays open for diatom's whole life, fed silence between games (see
 * writer); Muse's music and native PICO-8's sound come in over sockets (sock_thread). */
size_t diatom_port_audio_write(const int16_t *frames, size_t n)
{
	size_t room;

	if (!g_audio_on || !frames || !n) return 0;
	pthread_mutex_lock(&g_lock);
	room = AUDIO_BUFFER_FRAMES - (g_wr - g_rd);
	if (n > room) n = room;
	for (size_t i = 0; i < n; i++) {
		size_t at = (g_wr + i) % AUDIO_BUFFER_FRAMES;
		g_ring[2 * at]     = frames[2 * i];
		g_ring[2 * at + 1] = frames[2 * i + 1];
	}
	g_wr += n;
	pthread_mutex_unlock(&g_lock);
	return n;
}

size_t diatom_port_audio_queued(void)
{
	size_t q;

	pthread_mutex_lock(&g_lock);
	q = g_wr - g_rd;
	pthread_mutex_unlock(&g_lock);
	return q;
}

/* ---------- video: fb0, CPU scaling, page flip ---------------------------- */

static int      g_fb = -1;
static uint8_t *g_fbmem;
static struct fb_var_screeninfo g_var;
static struct fb_fix_screeninfo g_fix;
static int      g_page;             /* the page on glass */
static diatom_rect g_last_dst[3];
/* MI_GFX blits still in flight (TortOS plorpos-f1p.95.1): present queues its blit and returns; the
 * flip thread waits a page's blits before the pan, the game thread before it writes the page with the
 * CPU. Waiting in present cost ~5 ms a frame on the game thread for a ~0.5 ms blit, and CPS1/CPS2 on
 * FBNeo then missed full speed. At most two blits per frame (scanlines). */
typedef struct { unsigned short f[2]; int n; } gfx_fences;
static gfx_fences g_pfence[3];
static int (*g_gfx_wait_fn)(unsigned char, unsigned short);
static unsigned g_gfx_err;          /* filter blits or waits that returned an error, shown in the game-end line */

static void fences_wait(gfx_fences *fs)
{
	for (int i = 0; i < fs->n; i++)
		if (g_gfx_wait_fn(0, fs->f[i]) != 0) g_gfx_err++;
	fs->n = 0;
}

static void page_fence_wait(int page) { fences_wait(&g_pfence[page]); }
static diatom_scaler g_scaler;
/* The Flip's display filter (plorpos-f1p.75), picked through the shader chain the launcher sends: a chain
 * naming flipfx-scanlines is FX_SCAN, none is FX_OFF. It needs the game at 2x or more; below that it
 * draws plainly. */
enum { FX_OFF, FX_SCAN };
static int g_fx;
/* The Look (ADR-9002), picked through the same chain: pass 1 names a screen
 * instead of the scanlines, and a pass 2 "flipfx-bezel-<lens>" a lens whose
 * images, "<lens>-<w>x<h>+<x>+<y>.png", are in bezels/ beside that path. */
static const diatom_look_screen *g_look;
static diatom_look g_lookr;
#define BEZEL_FILES 16
static struct { diatom_rect r; bool bad; char file[64]; } g_bz[BEZEL_FILES];
static int      g_bz_n;
static char     g_bz_lens[8], g_bz_dir[256];
static int      g_bz_loaded = -1;   /* the entry g_bezel was built from, or -1 */
static diatom_bezel g_bezel;
static unsigned g_bz_gen;           /* bumped whenever g_bezel is rebuilt */
static unsigned g_page_bg[3];       /* what each page has around its picture: 0 black, else a g_bz_gen */
static int      g_bz_miss_w, g_bz_miss_h;

static uint32_t *page_px(int page)
{
	return (uint32_t *)(g_fbmem + (size_t)page * g_var.yres * g_fix.line_length);
}

static void clear_page(int page)
{
	memset(page_px(page), 0, (size_t)g_var.yres * g_fix.line_length);
}

static void pan_to(int page)
{
	g_var.yoffset = (unsigned)page * g_var.yres;
	if (ioctl(g_fb, FBIOPAN_DISPLAY, &g_var) != 0)
		ioctl(g_fb, FBIOPUT_VSCREENINFO, &g_var);
	g_page = page;
}

/* The overlay: a borrowed BGRA image, alpha-blended over the frame. */
static const uint8_t *g_ov;
static int g_ov_w, g_ov_h;
static uint64_t g_ov_until;

void diatom_port_overlay(const uint8_t *bgra, int w, int h, unsigned ms)
{
	g_ov = NULL;
	if (!bgra || ms == 0 || w <= 0 || h <= 0) return;
	if (w > (int)g_var.xres || h > (int)g_var.yres) {
		diatom_port_log(DIATOM_LOG_WARN, "overlay larger than the panel; ignored");
		return;
	}
	g_ov = bgra; g_ov_w = w; g_ov_h = h;
	g_ov_until = diatom_port_now_us() + (uint64_t)ms * 1000ull;
}

static void draw_overlay(uint32_t *px, size_t pitch_px)
{
	int x0, y0;

	if (!g_ov || diatom_port_now_us() >= g_ov_until) return;
	x0 = ((int)g_var.xres - g_ov_w) / 2;
	y0 = (int)g_var.yres - g_ov_h - (int)g_var.yres / 24;
	for (int y = 0; y < g_ov_h; y++) {
		const uint8_t *s = g_ov + (size_t)y * (size_t)g_ov_w * 4;
		/* Turned 180 degrees, as the scaler draws (the panel is upside down). */
		uint32_t *d = px + (size_t)(g_var.yres - 1 - (unsigned)(y0 + y)) * pitch_px +
		              (g_var.xres - 1 - (unsigned)x0);
		for (int x = 0; x < g_ov_w; x++, s += 4) {
			unsigned a = s[3], na = 255 - a, dp = d[-x];
			unsigned r = (s[2] * a + ((dp >> 16) & 255) * na) / 255;
			unsigned g = (s[1] * a + ((dp >> 8) & 255) * na) / 255;
			unsigned b = (s[0] * a + (dp & 255) * na) / 255;
			d[-x] = 0xFF000000u | r << 16 | g << 8 | b;
		}
	}
}

/* The level bar after a Vol or MENU+Vol step (plorpos-f1p.50): 12 logical rows
 * across the top, written straight into the page after the blit - no read-back
 * of fb memory, and nothing at all while hidden but one compare in present.
 * Same tints as the launcher's UI_OSD_VOLUME / UI_OSD_BRIGHT. */
static uint64_t g_bar_until;
static int g_bar_level, g_bar_max = 1;
static bool g_bar_bright;

static void bar_show(bool bright, int level, int max)
{
	g_bar_bright = bright; g_bar_level = level; g_bar_max = max > 0 ? max : 1;
	g_bar_until = diatom_port_now_us() + 1500000ull;
}

static void draw_bar(uint32_t *px, size_t pitch_px)
{
	const uint32_t on = 0xFF000000u | (g_bar_bright ? (255u << 16 | 206u << 8 | 128u) : (61u << 16 | 214u << 8 | 255u));
	const uint32_t off = 0xFF000000u | (60u << 16 | 62u << 8 | 72u), scrim = 0xFF000000u | (24u << 16 | 24u << 8 | 30u);
	const int W = (int)g_var.xres, fill = W * g_bar_level / g_bar_max;

	for (int y = 0; y < 12; y++) {
		/* Turned 180 degrees, as the scaler draws (the panel is upside down). */
		uint32_t *row = px + (size_t)(g_var.yres - 1 - (unsigned)y) * pitch_px;
		for (int x = 0; x < W; x++)
			row[W - 1 - x] = y < 3 || y >= 9 ? scrim : x < fill ? on : off;
	}
}

static diatom_rect g_ov_drawn[3];
static bool g_scan_drawn[3];        /* the page was last drawn with scanlines */
static bool g_crisp_warned;         /* this game has logged that Crisp was too big */

/* The flip thread: FBIOPAN_DISPLAY waits for vblank here (12.7 ms a frame
 * measured, TortOS plorpos-f1p.14), and waiting in present halved every
 * game to 30 fps. So present hands its page over and returns; this thread
 * pans to it. Three pages: one on glass, one waiting, one being drawn - a
 * newer frame replaces a waiting one that has not flipped yet. */
static pthread_t       g_flip_thr;
static pthread_mutex_t g_flip_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_flip_cond = PTHREAD_COND_INITIALIZER;
static int             g_pending = -1;  /* page waiting for the pan, or -1 */
static int             g_inflight = -1; /* page being panned to, or -1 */
static bool            g_flipping, g_flip_stop;
static int             g_npages;

/* The vsync lock's state the flip thread reads (the lock itself is below). */
static volatile double g_panel_us;   /* the panel's period, measured here; 0 until known */
static bool     g_vlock;
static unsigned g_lk_off;            /* frames left with the lock stood down */
static unsigned g_replaced;          /* frames replaced before their pan, this game */
/* Per-game totals for the one summary line at game end (TortOS plorpos-f1p.91): a line every few seconds was a card
 * write every few seconds of play. */
static unsigned g_pans;              /* pages put on glass, this game */
static uint64_t g_blit_us, g_hand_us;
static unsigned g_presents, g_lk_downs, g_lk_down_miss;
static double   g_lk_down_fps;
static bool     g_gfx;               /* defined with MI_GFX below */
static diatom_pixfmt g_fmt;          /* the last frame's, for that line */
static unsigned g_blit_fail;         /* blits that failed, the frame drawn on the CPU instead */

/* How a frame reaches the page (ADR-9001). Chosen by choose_path whenever the
 * frame's size or format, the rect, the filter or the scanlines change. */
typedef enum {
	PATH_BLIT,    /* the frame as it is; the blitter scales it (Soft, scanlines) */
	PATH_CRISP,   /* the frame upscaled kx by ky on the CPU; the blitter scales that down */
	PATH_CPU,     /* the CPU scaler draws it (Integer, Crisp at whole factors, no blitter) */
	PATH_LOOK     /* the Look's renderer draws it on the CPU (ADR-9002) */
} present_path;
typedef struct {
	int           w, h;
	diatom_pixfmt fmt;
	diatom_rect   dst;
	diatom_filter filter;
	bool          scan;
	const diatom_look_screen *look;
	bool          bezel;
	present_path  path;
	int           kx, ky;
	diatom_filter cpu;       /* the CPU scaler's filter, also when a blit fails */
	char          what[48];  /* for the game-end line, e.g. "Crisp/upscale 3x4" */
} path_choice;
static path_choice g_path;

static bool     g_lk_slack;          /* the frame just presented followed a dupe: it has a vsync to spare */
static unsigned g_made[5];           /* locked: frames from one new picture of the core to the next */
static unsigned g_up[2][5];          /* [locked, free][vsyncs a picture stayed on glass: 1, 2, 3, 4 or more] */

static void *flipper(void *arg)
{
	uint64_t flast = 0, since = 0;
	int shown = -1;
	(void)arg;

	pthread_mutex_lock(&g_flip_lock);
	while (!g_flip_stop) {
		int page;

		if (g_pending < 0) { pthread_cond_wait(&g_flip_cond, &g_flip_lock); continue; }
		page = g_pending;
		g_pending = -1;
		g_inflight = page;
		g_flipping = true;
		gfx_fences fs = g_pfence[page];
		g_pfence[page].n = 0;
		pthread_cond_broadcast(&g_flip_cond);   /* the vsync lock waits for this take */
		pthread_mutex_unlock(&g_flip_lock);
		fences_wait(&fs);   /* the page's blit lands before it goes on glass */
		pan_to(page);
		{
			/* The panel's own period: gaps of one vsync each (a frame that came
			 * late is a gap of two, not the panel slowing), averaged over a few
			 * hundred of them. */
			uint64_t t = diatom_port_now_us();
			double g = flast ? (double)(t - flast) : 0;
			if (g > 15000 && g < 21000)   /* 60.3 .. 50 Hz (retimed, plorpos-f1p.68) */
				g_panel_us = g_panel_us > 0 ? g_panel_us + (g - g_panel_us) / 256.0 : g;
			flast = t;
			/* How long each picture stayed up, for the game-end line: a 60 fps game is all 1s, a 30 fps game
			 * all 2s; anything else was a picture a vsync short or long (plorpos-f1p.96). */
			if (page != shown) {
				if (since && g_panel_us > 0) {
					unsigned n = (unsigned)((double)(t - since) / g_panel_us + 0.5);
					g_up[g_vlock ? 0 : 1][n < 1 ? 1 : n > 4 ? 4 : n]++;
				}
				shown = page;
				since = t;
			}
		}
		pthread_mutex_lock(&g_flip_lock);
		g_flipping = false;
		g_inflight = -1;
		pthread_cond_broadcast(&g_flip_cond);
		g_pans++;
	}
	pthread_mutex_unlock(&g_flip_lock);
	return NULL;
}

/* A page that is neither on glass nor waiting to go there. */
static int free_page(void)
{
	int p;

	pthread_mutex_lock(&g_flip_lock);
	for (p = 0; p < g_npages; p++)
		if (p != g_page && p != g_pending && p != g_inflight) break;
	/* None free: one is on glass, one is being panned and one waits. Take the
	 * waiting page back and draw the newer frame on it; the flip thread has
	 * not touched it. Drawing on the page being panned showed half a frame. */
	if (p >= g_npages && g_pending >= 0) {
		p = g_pending;
		g_pending = -1;
		g_replaced++;
	}
	pthread_mutex_unlock(&g_flip_lock);
	return p < g_npages ? p : (g_page == 0 ? 1 : 0);
}

/* A locked frame with no new picture (pcsx_rearmed: every other frame of a 30 fps game): the page going up is
 * panned to once more, so this frame too waits for a vsync in diatom_port_vsync_wait and the loop keeps the
 * panel's time with no timer. It used to sleep instead, and this kernel's sleeps end up to 10 ms late (no
 * high-resolution timers: a 1.1 ms sleep measured 8.6 ms), so the next picture reached the flip thread at a
 * random point of the period: one picture in four of Tony Hawk's Pro Skater 2 stayed up 1 or 3 vsyncs instead
 * of 2, with CPU to spare, and the slip window read those sleeps as slips (plorpos-f1p.96). */
static void flip_again(void)
{
	pthread_mutex_lock(&g_flip_lock);
	if (g_pending < 0) {
		g_pending = g_inflight >= 0 ? g_inflight : g_page;
		pthread_cond_signal(&g_flip_cond);
	}
	pthread_mutex_unlock(&g_flip_lock);
}

static void flip_to(int page)
{
	pthread_mutex_lock(&g_flip_lock);
	if (g_pending >= 0) g_replaced++;   /* a frame never shown */
	g_pending = page;
	pthread_cond_signal(&g_flip_cond);
	pthread_mutex_unlock(&g_flip_lock);
}

/* Until nothing is waiting or panning: the display is about to change hands. */
static void flip_drain(void)
{
	pthread_mutex_lock(&g_flip_lock);
	while (g_pending >= 0 || g_flipping) pthread_cond_wait(&g_flip_cond, &g_flip_lock);
	pthread_mutex_unlock(&g_flip_lock);
}

/* ---------- vsync lock (TortOS plorpos-f1p.66, .68, ADR-0048) ----------------
 * Every core runs locked: the loop waits after each frame until the flip thread
 * has taken its page, so the game runs at the panel's rate and every frame is
 * shown; main's rate control resamples audio by the panel/core ratio. The panel
 * is retimed to the core's own fps at game start (below), so that ratio is about
 * 1.0 and the game keeps its true speed. Measured on the Flip, locked against
 * free: DKC (snes9x2010) 60.00 / 60.09 fps, Dank Tomb (fake-08) 60.01 / 60.00,
 * SMB3 (FCEUmm) 60.10, every one 0 audio dropped and 0 frames never shown.
 * Two ways out, each automatic, so no core list is needed:
 * - a core that cannot keep the panel (more than 2 of 120 frames slipping a
 *   vsync, or 120 frames taking 2 % longer than 120 periods: a heavy scene, a
 *   state load, a save flush) stands down and tries
 *   again later, waiting twice as long each time (10 s .. 5 min, never shorter again within a game);
 * - a core whose audio overflows while locked (more than 1 ms of audio dropped
 *   since it locked) runs free for the rest of the game. RACE is the one seen: one
 *   retro_run sometimes emulates two frames, so holding the loop does not hold the
 *   game (60.56 fps locked against its 60.25, 7188 audio frames dropped in 73 s).
 * Forced off by DIATOM_VSYNC=0 or plorpOS/diatom.novsync. */
uint64_t diatom_audio_dropped(void);   /* src/audio.c: frames the sink would not take */
static bool     g_lk_audio_off;        /* this game overflowed audio locked: free until it ends */
static unsigned g_lk_frames, g_lk_miss, g_lk_backoff = 600, g_lk_grace;
static uint64_t g_lk_last, g_lk_dropped, g_lk_win0;   /* g_lk_win0: when this 120-frame window began */
static unsigned g_lk_warm;        /* frames left of a game's start, when slow windows do not count */
static uint64_t g_lk_grace_dr;   /* audio frames dropped in the grace: forgiven, but reported with the exit */

/* The core's library_name, once per game as it loads. */
void diatom_port_core_name(const char *name)
{
	g_crisp_warned = false;
	g_lk_audio_off = false;
	g_lk_off = 0;
	g_lk_backoff = 600;
	g_lk_frames = g_lk_miss = 0;
	g_lk_grace = g_lk_warm = 300;   /* a game's first 5 s: a state loading, the dynarec filling, the card cold */
	g_lk_grace_dr = 0;
	g_lk_last = 0;
	pthread_mutex_lock(&g_flip_lock);
	g_pans = g_replaced = 0;
	memset(g_up, 0, sizeof g_up);
	memset(g_made, 0, sizeof g_made);
	pthread_mutex_unlock(&g_flip_lock);
	g_blit_us = g_hand_us = 0;
	g_presents = g_lk_downs = 0;
	fprintf(stderr, "vsync: lock on for %s\n", name ? name : "?");
}

double diatom_port_panel_hz(void) { return g_panel_us > 0 ? 1000000.0 / g_panel_us : 0.0; }

bool diatom_port_vsync_lock(bool want)
{
	static int on = -1;
	static unsigned calls;

	if (!(calls++ & 63) || on < 0) {
		const char *e = getenv("DIATOM_VSYNC");
		on = !((e && *e == '0') || access("/mnt/SDCARD/plorpOS/diatom.novsync", F_OK) == 0);
	}
	if (g_lk_off) { g_lk_off--; want = false; g_lk_last = 0; g_lk_frames = g_lk_miss = 0; }
	g_vlock = on > 0 && want && !g_lk_audio_off && g_fbmem && g_panel_us > 0;
	if (!g_vlock) g_lk_last = 0;   /* fast-forward, rewind, stood down: the next locked frame starts a new window */
	return g_vlock;
}

/* After each locked frame: wait (50 ms at most) until the flip thread has taken
 * the page just handed over - not until it is on glass, as on the Brick. With
 * three pages the loop may then run one frame ahead: a light core is still held
 * to the panel (its next frame waits for this pan to finish) and no frame is ever
 * replaced, while a heavy frame that runs past a vsync costs only its overrun.
 * Waiting for the pan itself made every late DKC frame cost a whole vsync. Two
 * returns one panel period apart = on time; 1.5 periods or more = a slip. */
void diatom_port_vsync_wait(void)
{
	struct timespec to;
	uint64_t t;

	if (!g_vlock) return;
	clock_gettime(CLOCK_REALTIME, &to);
	to.tv_nsec += 50 * 1000000L;
	if (to.tv_nsec >= 1000000000L) { to.tv_sec++; to.tv_nsec -= 1000000000L; }
	pthread_mutex_lock(&g_flip_lock);
	while (!g_flip_stop && g_pending >= 0)
		if (pthread_cond_timedwait(&g_flip_cond, &g_flip_lock, &to) != 0) break;
	pthread_mutex_unlock(&g_flip_lock);
	t = diatom_port_now_us();
	if (!g_lk_last) {   /* a window starts */
		g_lk_frames = g_lk_miss = 0; g_lk_dropped = diatom_audio_dropped(); g_lk_win0 = t;
		/* Every time the lock comes back, not only as the game starts: the queue is full when fast-forward ends, so the
		 * first locked frame after it overflowed and took the lock away for the rest of the game (the owner's Tony Hawk
		 * run: "781 audio frames dropped after 0 frames locked", then free for 90 s; plorpos-f1p.96). */
		if (g_lk_grace < 30) g_lk_grace = 30;
	}
	if (g_lk_last && g_panel_us > 0) {
		uint64_t dr = diatom_audio_dropped();

		/* Not in the first 30 locked frames of a game: the queue starts at its target and a chunky core (fake-08 pushes 1600
		 * frames every second frame, the sink takes them in steps of 1024) peaks a few hundred frames below the 4096
		 * capacity, so the level creeping up by ~60 a step can reach it once in the first half second, on a warm cache as
		 * well (measured 2026-11-12: frames 3 and 7, 126 and 252 frames refused, no slow frame in either). One such
		 * start-up overflow is a few ms of audio and must not cost the whole game its lock. RACE's steady overflow still
		 * trips the exit right after. */
		if (g_lk_grace) { g_lk_grace--; g_lk_grace_dr += dr - g_lk_dropped; g_lk_dropped = dr; }
		/* Checked every frame, so the lock lets go at the first overflow: clean cores drop 0 locked. */
		else if (dr > g_lk_dropped && dr - g_lk_dropped > AUDIO_RATE / 1000) {
			fprintf(stderr, "vsync: lock off for the rest of the game (%llu audio frames dropped after %u frames locked, %llu in the grace)\n",
			        (unsigned long long)(dr - g_lk_dropped), g_lk_frames, (unsigned long long)g_lk_grace_dr);
			g_lk_audio_off = true;
		}
		/* A game's first seconds are slow for reasons that pass (53.8 fps over the first window after a PlayStation
		 * state load) and standing down for them cost 10 s of free running: no window is judged yet. */
		if (g_lk_warm) { g_lk_warm--; g_lk_frames = g_lk_miss = 0; g_lk_win0 = t; g_lk_last = t; return; }
		/* A picture that follows a dupe goes up two vsyncs after the last one, so it makes its vsync when it is
		 * handed over within two periods: Crash Bandicoot's 25-28 ms frames were counted as slips, the lock stood
		 * down twice in 40 s, and every picture had been on time (plorpos-f1p.96). */
		if ((double)(t - g_lk_last) > g_panel_us * (g_lk_slack ? 1.9 : 1.5)) g_lk_miss++;
		if (++g_lk_frames >= 120) {
			/* Slow without slipping: frames a little over one period each never
			 * arrive 1.5 periods late, but 120 of them take longer than 120
			 * periods, and locked the frameskip cannot help (Super Mario RPG's
			 * SA-1 intro ran 56.8 fps locked). */
			double win = (double)(t - g_lk_win0);
			bool slow = win > 120 * g_panel_us * 1.02;

			if (g_lk_miss > 2 || slow) {
				g_lk_downs++;   /* reported in the game-end summary, not here */
				g_lk_down_miss = g_lk_miss;
				g_lk_down_fps = 120e6 / win;
				g_lk_off = g_lk_backoff;
				g_lk_backoff = g_lk_backoff < 18000 ? g_lk_backoff * 2 : g_lk_backoff;
			}   /* never back to 10 s within a game: each retry of a heavy game costs a slow window */
			g_lk_frames = g_lk_miss = 0;
			g_lk_win0 = t;
		}
	}
	g_lk_last = t;
}

/* ---------- panel retime (TortOS plorpos-f1p.68) -----------------------------
 * The panel is MIPI DSI in video mode, and its refresh follows the frame the DSI
 * host sends: retimed to the core's reported fps at game start, a free-running
 * core no longer drops or repeats a frame every 2-3 s. Three writes, found in
 * mhal.ko and measured on the device: the DSI horizontal front porch (bytes, even
 * steps: the fine step), then the timing generator's vertical total and the DSI
 * vertical front porch, changed by the same number of lines (one without the
 * other rolls the picture). Hz = 59.657 * 580/V * 2850/(2850 - d) for V lines
 * and d bytes off the 160-byte porch, within 0.015 Hz of the meter from 50.00 to
 * 60.31 Hz. A rate that no setting reaches within 0.05 Hz keeps stock timing.
 * Stock at resident start too, so a killed game cannot leave its rate behind; the
 * launcher and Muse run at stock. No suspend on the Flip, so nothing to redo at a
 * wake. Forced off by DIATOM_RETIME=0 or plorpOS/diatom.noretime. */
#define RT_TGEN_PG  0x1f225000u  /* bank 0x1129: vtotal = reg 0x12, 16-bit (bits 12:0) */
#define RT_TGEN_VTT 0x248
#define RT_DSI_PG   0x1f345000u  /* DSI host: 32-bit access only */
#define RT_DSI_VFP  0x228
#define RT_DSI_VACT 0x22c
#define RT_DSI_HFP  0x258
#define RT_V0       580          /* stock: 580 lines, VFP 10, HFP 160 bytes, 59.657 Hz */
#define RT_VFP0     10
#define RT_HFP0     160
static volatile uint8_t *g_rt_tgen, *g_rt_dsi;  /* NULL = no retime on this unit */
static int g_rt_v = RT_V0, g_rt_d;

static double rt_hz(int v, int d) { return 59.657 * RT_V0 / v * 2850.0 / (2850 - d); }

static void rt_write(int v, int d)
{
	volatile uint16_t *vtt = (volatile uint16_t *)(g_rt_tgen + RT_TGEN_VTT);
	volatile uint32_t *vfp = (volatile uint32_t *)(g_rt_dsi + RT_DSI_VFP);
	volatile uint32_t *hfp = (volatile uint32_t *)(g_rt_dsi + RT_DSI_HFP);

	/* The order the device was tested in: porch, then the vertical pair back to
	 * back going out; the pair, then the porch coming back. */
	if (v != RT_V0 || d) {
		*hfp = (uint32_t)(RT_HFP0 - d);
		*vtt = (uint16_t)((*vtt & 0xe000) | v);
		*vfp = (uint32_t)(RT_VFP0 + v - RT_V0);
	} else {
		*vfp = RT_VFP0;
		*vtt = (uint16_t)((*vtt & 0xe000) | RT_V0);
		*hfp = RT_HFP0;
	}
	g_rt_v = v; g_rt_d = d;
	/* The flip thread's measure takes 10-20 s to follow a change: start it at the
	 * new rate, for the vsync lock and the audio feed-forward. */
	g_panel_us = 1e6 / rt_hz(v, d);
}

/* Map the two register pages and put stock timing back. Only a state this code
 * could have written is accepted (560 active lines, vtotal and VFP 570 apart,
 * HFP 148..160): any other panel is left alone. */
static void rt_init(void)
{
	int fd = open("/dev/mem", O_RDWR | O_SYNC | O_CLOEXEC);
	void *t = MAP_FAILED, *d = MAP_FAILED;
	unsigned vtt, vfp, hfp, vact;

	if (fd >= 0) {
		t = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, RT_TGEN_PG);
		d = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, RT_DSI_PG);
		close(fd);
	}
	if (t == MAP_FAILED || d == MAP_FAILED) {
		fprintf(stderr, "[warn] panel: no retime (/dev/mem: %s)\n", strerror(errno));
		if (t != MAP_FAILED) munmap(t, 4096);
		if (d != MAP_FAILED) munmap(d, 4096);
		return;
	}
	vtt  = *(volatile uint16_t *)((uint8_t *)t + RT_TGEN_VTT) & 0x1fff;
	vfp  = *(volatile uint32_t *)((uint8_t *)d + RT_DSI_VFP);
	vact = *(volatile uint32_t *)((uint8_t *)d + RT_DSI_VACT);
	hfp  = *(volatile uint32_t *)((uint8_t *)d + RT_DSI_HFP);
	if (vact != 560 || vtt - vfp != RT_V0 - RT_VFP0 || hfp < RT_HFP0 - 12 || hfp > RT_HFP0 || (hfp & 1)) {
		fprintf(stderr, "[warn] panel: no retime (unknown timing: vtt %u, vfp %u, vact %u, hfp %u)\n",
		        vtt, vfp, vact, hfp);
		munmap(t, 4096); munmap(d, 4096);
		return;
	}
	g_rt_tgen = t; g_rt_dsi = d;
	if (vtt != RT_V0 || hfp != RT_HFP0) {
		fprintf(stderr, "panel: back to stock from vtt %u, hfp %u\n", vtt, hfp);
		rt_write(RT_V0, 0);
	}
}

void diatom_port_content_fps(double fps)
{
	int v = RT_V0, d = 0;
	uint64_t t0;

	if (fps <= 0 && g_presents) {   /* a game ends: its one summary line (plorpos-f1p.91) */
		unsigned pans, lost;

		pthread_mutex_lock(&g_flip_lock);
		pans = g_pans; lost = g_replaced;
		pthread_mutex_unlock(&g_flip_lock);
		fprintf(stderr, "flip: game: %u pans, %u never shown, panel %.3f Hz, blit %.2f / hand-over %.2f ms (%s, %s)",
		        pans, lost, g_panel_us > 0 ? 1e6 / g_panel_us : 0.0,
		        g_blit_us / (double)g_presents / 1000.0, g_hand_us / (double)g_presents / 1000.0,
		        g_path.what, g_fmt == DIATOM_PIX_RGB565 ? "RGB565" : "XRGB8888");
		if (g_gfx_err) fprintf(stderr, ", %u filter blit errors", g_gfx_err);
		if (g_blit_fail) fprintf(stderr, ", %u blits failed and drawn on the CPU", g_blit_fail);
		if (g_lk_downs)
			fprintf(stderr, ", lock stood down %ux (last %u/120 slipped, %.1f fps)",
			        g_lk_downs, g_lk_down_miss, g_lk_down_fps);
		fputc('\n', stderr);
		/* "made" is the game's own rhythm; where "up" differs from it, a picture was a vsync early or late. */
		fprintf(stderr, "flip: pictures up for 1/2/3/4+ vsyncs: locked %u/%u/%u/%u (made every %u/%u/%u/%u), free %u/%u/%u/%u\n",
		        g_up[0][1], g_up[0][2], g_up[0][3], g_up[0][4], g_made[1], g_made[2], g_made[3], g_made[4],
		        g_up[1][1], g_up[1][2], g_up[1][3], g_up[1][4]);
		g_presents = 0;
		g_blit_fail = 0;
	}
	if (!g_rt_tgen) return;
	if (fps > 0) {
		const char *e = getenv("DIATOM_RETIME");
		double best = 1e9;

		if ((e && *e == '0') || access("/mnt/SDCARD/plorpOS/diatom.noretime", F_OK) == 0) {
			fprintf(stderr, "panel: retime off, stock for a %.4f fps core\n", fps);
			fps = 0;
		}
		/* V >= 571 keeps VFP at 1 or more; 699 lines is 49.5 Hz. */
		for (int vv = 571; fps > 0 && vv <= 699; vv++)
			for (int dd = 0; dd <= 12; dd += 2) {
				double err = fabs(rt_hz(vv, dd) - fps);
				if (err < best) { best = err; v = vv; d = dd; }
			}
		if (fps > 0 && best > 0.05) {
			fprintf(stderr, "panel: no setting within 0.05 Hz of %.4f fps, stock\n", fps);
			v = RT_V0; d = 0;
		}
	}
	if (v == g_rt_v && d == g_rt_d) {
		if (fps > 0) fprintf(stderr, "panel: %.3f Hz for a %.4f fps core (unchanged)\n", rt_hz(v, d), fps);
		return;
	}
	t0 = diatom_port_now_us();
	rt_write(v, d);
	if (fps > 0)
		fprintf(stderr, "panel: %.3f Hz for a %.4f fps core (vtt %d, hfp %d) in %llu us\n",
		        rt_hz(v, d), fps, v, RT_HFP0 - d, (unsigned long long)(diatom_port_now_us() - t0));
	else
		fprintf(stderr, "panel: stock %.3f Hz in %llu us\n", rt_hz(v, d),
		        (unsigned long long)(diatom_port_now_us() - t0));
}

/* The hardware path: the core's frame copied into MMA memory (physically
 * contiguous, which the 2D engine needs), then one MI_GFX blit scales it,
 * converts it to xRGB and turns it 180 degrees into fb0's back page. It
 * always smooths when it scales; it has no nearest mode (ADR-9001). */
static bool g_gfx;
static unsigned long long g_src_phys[2];
static void *g_src_virts[2];
static gfx_fences g_src_fence[2];   /* blits still reading each source buffer */
static int g_src_i;                 /* the buffer the next present fills; two so it never waits on the last blit */
static unsigned g_src_size;

static void src_free(void)
{
	for (int i = 0; i < 2; i++) {
		fences_wait(&g_src_fence[i]);
		if (g_src_virts[i]) { mi.munmap(g_src_virts[i], g_src_size); mi.mma_free(g_src_phys[i]); g_src_virts[i] = NULL; }
	}
	g_src_size = 0;
}

/* A diatom that is killed (SIGKILL, the OOM killer, a crash, a deploy) cannot free
 * its MI_SYS video buffer, and the kernel does not: the chunk stays "app-mmaAlloc"
 * in the 21 MB heap until reboot (plorpos-f1p.31). So at start, when no other
 * diatom is running and nothing of ours can be live, free what is left. The heap
 * is listed in /proc as offset/length/used/task per chunk under a header row that
 * carries the CPU bus base; MI_SYS_MMA_Free takes the memory controller's
 * address, which is that base less 0x20000000, plus the chunk's offset. */
static void mma_reap_stale(void)
{
	const char *heap = "/proc/mi_modules/mi_sys_mma/mma_heap_name0";
	FILE *f;
	char line[256];
	unsigned long long base = 0, off, len;
	int used, freed = 0;
	char task[64];
	DIR *d = opendir("/proc");
	struct dirent *e;

	if (!mi.mma_free || !d) { if (d) closedir(d); return; }
	while ((e = readdir(d))) {
		char path[64], comm[32] = "";
		FILE *c;
		if (e->d_name[0] < '0' || e->d_name[0] > '9' || atoi(e->d_name) == (int)getpid()) continue;
		snprintf(path, sizeof path, "/proc/%s/comm", e->d_name);
		if ((c = fopen(path, "r"))) {
			if (fgets(comm, sizeof comm, c) && !strncmp(comm, "diatom", 6)) { fclose(c); closedir(d); return; }
			fclose(c);
		}
	}
	closedir(d);
	if (!(f = fopen(heap, "r"))) return;
	while (fgets(line, sizeof line, f)) {
		char name[64];
		if (sscanf(line, " %63s %llx", name, &off) == 2 && !strncmp(name, "mma_heap_name", 13)) { base = off; continue; }
		if (base && sscanf(line, " %llx %llx %d %63s", &off, &len, &used, task) == 4 &&
		    used == 1 && !strcmp(task, "app-mmaAlloc")) {
			if (mi.mma_free(base - 0x20000000ull + off) == 0) freed++;
		}
	}
	fclose(f);
	if (freed) fprintf(stderr, "[info] video: freed %d stale MMA chunk(s) of a killed diatom\n", freed);
}

static bool gfx_init(void)
{
	int rc = -1;

	if (!mi_ready() || !mi.gfx_open || !mi.gfx_blit || !mi.gfx_wait || !mi.mma_alloc ||
	    !mi.mmap || !mi.flush || (rc = mi.gfx_open()) != 0) {
		fprintf(stderr, "[warn] video: no MI_GFX (ready %d, open %p, rc %#x); scaling on the CPU\n",
		        mi_ready(), (void *)mi.gfx_open, (unsigned)rc);
		return false;
	}
	mma_reap_stale();
	diatom_port_log(DIATOM_LOG_INFO, "video: MI_GFX blit (scale + 180-degree turn)");
	return true;
}

static bool gfx_src(unsigned size)
{
	if (size <= g_src_size) return true;
	src_free();
	size = (size + 65535) & ~65535u;
	g_src_size = size;
	for (int i = 0; i < 2; i++) {
		if (mi.mma_alloc(NULL, size, &g_src_phys[i]) != 0) { src_free(); return false; }
		if (mi.mmap(g_src_phys[i], size, &g_src_virts[i], 1) != 0) {
			mi.mma_free(g_src_phys[i]);
			g_src_virts[i] = NULL;
			src_free();
			return false;
		}
	}
	return true;
}

/* The w x h picture at the start of the MMA buffer, rows packed, blitted to
 * rect d of the page. With fx, the scanline filter. */
static bool gfx_blit(int si, int w, int h, diatom_pixfmt fmt, diatom_rect d, int page, bool fx)
{
	unsigned bpp = fmt == DIATOM_PIX_RGB565 ? 2 : 4, row = (unsigned)w * bpp;
	mi_gfx_surface ss, ds;
	mi_gfx_rect sr, dr;
	mi_gfx_opt o;
	unsigned short fence = 0;
	gfx_fences *fs = &g_pfence[page];

	ss = (mi_gfx_surface){ g_src_phys[si], bpp == 2 ? MI_GFX_RGB565 : MI_GFX_ARGB8888,
	                       (unsigned)w, (unsigned)h, row };
	ds = (mi_gfx_surface){ g_fix.smem_start + (unsigned long long)page * g_var.yres * g_fix.line_length,
	                       MI_GFX_ARGB8888, g_var.xres, g_var.yres, g_fix.line_length };
	sr = (mi_gfx_rect){ 0, 0, (unsigned)w, (unsigned)h };
	/* Where the logical rect lands once turned. */
	dr = (mi_gfx_rect){ (int)g_var.xres - d.x - d.w, (int)g_var.yres - d.y - d.h,
	                    (unsigned)d.w, (unsigned)d.h };
	mi_gfx_rect full = dr;

	if (fx) {
		/* Scanlines: two panel rows lit, one dark, a fixed pitch of three whatever the scale (one panel row
		 * of two read as plain dimming on the glass). Two blits of the same source, each into every third
		 * row: a surface that starts at the rect's row k, three times the stride, a third of the height.
		 * The dark rows were cleared with the page and are never written. */
		unsigned long long base = ds.phy;

		for (unsigned k = 0; k < 2; k++) {
			unsigned rows = ((unsigned)full.h - k + 2) / 3;
			mi_gfx_rect rk = { full.x, 0, full.w, rows };
			mi_gfx_surface dk = ds;

			dk.phy = base + (unsigned long long)(full.y + (int)k) * g_fix.line_length;
			dk.h = rows;
			dk.stride = g_fix.line_length * 3;
			memset(&o, 0, sizeof o);
			o.clip = (mi_gfx_rect){ 0, 0, dk.w, dk.h };
			o.src_bld = 1;
			o.dst_bld = 0;
			o.rotate = MI_GFX_ROT180;
			if (mi.gfx_blit(&ss, &sr, &dk, &rk, &o, &fence) != 0) return false;
			fs->f[fs->n++] = fence;
		}
		g_src_fence[si] = *fs;
		return true;
	}
	memset(&o, 0, sizeof o);
	o.clip = (mi_gfx_rect){ 0, 0, ds.w, ds.h };
	o.src_bld = 1;                  /* ONE */
	o.dst_bld = 0;                  /* ZERO: a copy, no blending */
	o.rotate = MI_GFX_ROT180;
	if (mi.gfx_blit(&ss, &sr, &ds, &dr, &o, &fence) != 0) return false;
	fs->f[fs->n++] = fence;
	g_src_fence[si] = *fs;
	return true;
}

/* The frame copied into the MMA buffer as it is, then blitted. */
static bool gfx_frame(const void *src, int w, int h, size_t pitch, diatom_pixfmt fmt,
                      diatom_rect d, int page, bool fx)
{
	unsigned row = (unsigned)w * (fmt == DIATOM_PIX_RGB565 ? 2 : 4);

	if (!gfx_src(row * (unsigned)h)) return false;
	int si = g_src_i;
	uint8_t *sv = g_src_virts[si];

	g_src_i ^= 1;
	fences_wait(&g_src_fence[si]);
	for (int y = 0; y < h; y++)
		memcpy(sv + (size_t)y * row, (const uint8_t *)src + (size_t)y * pitch, row);
	mi.flush(sv, row * (unsigned)h);
	return gfx_blit(si, w, h, fmt, d, page, fx);
}

/* Crisp: the frame upscaled kx by ky with nearest into the MMA buffer, which
 * the blitter then scales down to the rect. */
static void  *g_line;                /* one widened row, for diatom_upscale */
static size_t g_line_size;

static bool gfx_crisp(const void *src, int w, int h, size_t pitch, diatom_pixfmt fmt,
                      diatom_rect d, int page, int kx, int ky)
{
	unsigned row = (unsigned)(w * kx) * (fmt == DIATOM_PIX_RGB565 ? 2 : 4), size = row * (unsigned)(h * ky);

	if (row > g_line_size) {
		void *n = realloc(g_line, row);

		if (!n) return false;
		g_line = n;
		g_line_size = row;
	}
	if (!gfx_src(size)) return false;
	int si = g_src_i;
	uint8_t *sv = g_src_virts[si];

	g_src_i ^= 1;
	fences_wait(&g_src_fence[si]);
	diatom_upscale(src, w, h, pitch, fmt, kx, ky, sv, row, g_line, false);
	mi.flush(sv, size);
	return gfx_blit(si, w * kx, h * ky, fmt, d, page, false);
}

/* The path for this geometry (ADR-9001):
 *   scanlines on              the blitter, which draws them (any filter);
 *   NEAREST (Integer)         the CPU, so the pixels are exact;
 *   Crisp, whole factors      the CPU with nearest: nothing to scale down;
 *   Crisp                     the upscale, unless its buffer would be bigger
 *                             than a panel page: then Soft;
 *   Soft                      the blitter;
 *   no blitter                the CPU with the filter asked for.
 * A panel page (752x560x4, 1645 KB) is the most the CPU writes for Integer
 * at full screen, so Crisp never writes more than that a frame. The common
 * RGB565 frames fit: a 160x144 Game Boy at 5x4 is 900 KB, a 320x240
 * PlayStation frame at 3x3 1350 KB. A 640x480 frame at 2x2 (2400 KB) does not. */
/* The blitter takes rectangles up to 4095 a side (the vendor's MI_GFX_Rect_t). */
#define GFX_MAX_SIDE 0xFFF

static void choose_path(int w, int h, diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter, bool scan,
                        const diatom_look_screen *look, bool bezel)
{
	if (g_path.w == w && g_path.h == h && g_path.fmt == fmt && g_path.filter == filter &&
	    g_path.scan == scan && g_path.look == look && g_path.bezel == bezel && !memcmp(&g_path.dst, &dst, sizeof dst))
		return;

	int kx = (dst.w + w - 1) / w, ky = (dst.h + h - 1) / h;
	bool whole = dst.w == kx * w && dst.h == ky * h;
	uint64_t bytes = (uint64_t)w * kx * h * ky * (fmt == DIATOM_PIX_RGB565 ? 2 : 4);

	g_path = (path_choice){ .w = w, .h = h, .fmt = fmt, .dst = dst, .filter = filter, .scan = scan,
	                           .look = look, .bezel = bezel, .path = PATH_CPU, .kx = kx, .ky = ky, .cpu = filter };
	if (look) {
		g_path.path = PATH_LOOK;
		snprintf(g_path.what, sizeof g_path.what, "Look/%s%s", look->name, bezel ? "+bezel" : "");
	} else if (!g_gfx) {
		snprintf(g_path.what, sizeof g_path.what, "%s/CPU, no blitter",
		         filter == DIATOM_FILTER_NEAREST ? "Integer" : filter == DIATOM_FILTER_SHARP ? "Crisp" : "Soft");
	} else if (scan) {
		g_path.path = PATH_BLIT;
		snprintf(g_path.what, sizeof g_path.what, "Scanlines/hardware");
	} else if (filter == DIATOM_FILTER_NEAREST) {
		snprintf(g_path.what, sizeof g_path.what, "Integer/CPU");
	} else if (filter == DIATOM_FILTER_SHARP && whole) {
		g_path.cpu = DIATOM_FILTER_NEAREST;
		snprintf(g_path.what, sizeof g_path.what, "Crisp/CPU %dx%d", kx, ky);
	} else if (filter == DIATOM_FILTER_SHARP && bytes <= (uint64_t)g_var.xres * g_var.yres * 4 &&
	           (int64_t)w * kx <= GFX_MAX_SIDE && (int64_t)h * ky <= GFX_MAX_SIDE) {
		g_path.path = PATH_CRISP;
		snprintf(g_path.what, sizeof g_path.what, "Crisp/upscale %dx%d", kx, ky);
	} else {
		g_path.path = PATH_BLIT;
		snprintf(g_path.what, sizeof g_path.what,
		         filter == DIATOM_FILTER_SHARP ? "Soft/hardware, Crisp too big" : "Soft/hardware");
		if (filter == DIATOM_FILTER_SHARP && !g_crisp_warned) {
			g_crisp_warned = true;      /* once a game: a core may alternate between two sizes */
			fprintf(stderr, "[info] video: Crisp drawn as Soft for %dx%d to %dx%d, its %dx%d upscale would be %llu KB\n",
			        w, h, dst.w, dst.h, kx, ky, (unsigned long long)bytes / 1024);
		}
	}
}

static void look_reset(void)
{
	diatom_look_free(&g_lookr);
	diatom_bezel_free(&g_bezel);
	g_look = NULL;
	g_bz_n = 0;
	g_bz_lens[0] = g_bz_dir[0] = '\0';
	g_bz_loaded = -1;
	g_bz_miss_w = g_bz_miss_h = 0;
}

static void bezel_scan(void)
{
	DIR *d = opendir(g_bz_dir);
	struct dirent *e;

	while (d && (e = readdir(d)) && g_bz_n < BEZEL_FILES) {
		diatom_rect r;

		if (strlen(e->d_name) >= sizeof g_bz[0].file || !diatom_bezel_parse(e->d_name, g_bz_lens, &r)) continue;
		g_bz[g_bz_n].r = r;
		g_bz[g_bz_n].bad = false;
		memcpy(g_bz[g_bz_n].file, e->d_name, strlen(e->d_name) + 1);
		g_bz_n++;
	}
	if (d) closedir(d);
}

/* Entry i decoded into g_bezel. A file that will not do is marked and said once. */
static bool bezel_load(int i)
{
	char path[sizeof g_bz_dir + sizeof g_bz[0].file + 1], msg[sizeof path + 96];
	const char *why;
	uint8_t *png, *rgba = NULL;
	size_t len;
	int w = 0, h = 0, n;

	snprintf(path, sizeof path, "%s/%s", g_bz_dir, g_bz[i].file);
	if ((png = diatom_bezel_read(path, (int)g_var.xres, (int)g_var.yres, &len, &why))) {
		why = "not a PNG it can decode";
		rgba = stbi_load_from_memory(png, (int)len, &w, &h, &n, 4);
		free(png);
	}
	if (rgba) {
		why = "out of memory";
		if (diatom_bezel_prepare(&g_bezel, rgba, w, h, g_look->panel, g_bz[i].r, (int)g_var.xres, (int)g_var.yres))
			why = NULL;
		stbi_image_free(rgba);
	}
	if (!why) return true;
	g_bz[i].bad = true;
	snprintf(msg, sizeof msg, "video: bezel %s: %s; Retro with no bezel", path, why);
	diatom_port_log(DIATOM_LOG_INFO, msg);
	return false;
}

/* The bezel for a picture this size, ready in g_bezel, or NULL. */
static const diatom_rect *bezel_for(int w, int h)
{
	char msg[sizeof g_bz_dir + 96];

	if (!g_bz_lens[0]) return NULL;
	for (int i = 0; i < g_bz_n; i++) {
		if (g_bz[i].bad || g_bz[i].r.w != w || g_bz[i].r.h != h) continue;
		if (i != g_bz_loaded) {
			g_bz_loaded = -1;
			if (!bezel_load(i)) continue;
			g_bz_loaded = i;
			g_bz_gen++;
		}
		return &g_bz[i].r;
	}
	if (w != g_bz_miss_w || h != g_bz_miss_h) {
		g_bz_miss_w = w; g_bz_miss_h = h;
		snprintf(msg, sizeof msg, "video: no %s bezel for %dx%d in %s; Retro with no bezel", g_bz_lens, w, h, g_bz_dir);
		diatom_port_log(DIATOM_LOG_INFO, msg);
	}
	return NULL;
}

void diatom_port_present(const void *src, int w, int h, size_t pitch,
                         diatom_pixfmt fmt, diatom_rect dst, diatom_filter filter)
{
	int back = free_page();
	uint32_t *px;
	size_t pitch_px = g_fix.line_length / 4;
	bool drawn = false;

	if (g_fbmem && g_vlock) {
		static unsigned run;

		if (src) { g_made[run > 3 ? 4 : run + 1]++; g_lk_slack = run > 0; run = 0; }
		else     { run++; g_lk_slack = false; flip_again(); }
	}
	if (!g_fbmem || !src || w <= 0 || h <= 0) return;
	g_fmt = fmt;
	px = page_px(back);
	page_fence_wait(back);   /* a replaced frame's blit may still be writing this page */
	/* The scanline filter needs the game at 2x or more. */
	bool scan = g_fx != FX_OFF && dst.h >= 2 * h;
	bool look = g_look && diatom_look_fits(g_look, w, h, dst);
	/* A bezel moves the picture to where its art has the window. */
	const diatom_rect *bz = look ? bezel_for(dst.w, dst.h) : NULL;
	unsigned bg = bz ? g_bz_gen : 0;

	if (bz) { dst.x = bz->x; dst.y = bz->y; }
	/* The rect moved, or an overlay was on this page: clear the borders.
	 * Scanlines started or stopped with the rect unchanged (the core's frame
	 * height changed): the rows they skip must not keep the last picture.
	 * Under a bezel the border is its page instead of black. */
	if (memcmp(&g_last_dst[back], &dst, sizeof dst) != 0 || g_ov_drawn[back].w || g_scan_drawn[back] != scan ||
	    g_page_bg[back] != bg) {
		if (bz) diatom_bezel_fill(&g_bezel, px, pitch_px);
		else clear_page(back);
		g_last_dst[back] = dst;
		g_ov_drawn[back].w = 0;
		g_scan_drawn[back] = scan;
		g_page_bg[back] = bg;
	}
	uint64_t t0 = diatom_port_now_us(), t1, t2;

	choose_path(w, h, fmt, dst, filter, scan, look ? g_look : NULL, bz != NULL);
	if (g_path.path == PATH_LOOK) {
		/* Out of memory for its tables: the picture as it would be with no look. */
		if ((drawn = diatom_look_prepare(&g_lookr, g_look, w, h, dst, (int)g_var.xres, (int)g_var.yres)))
			diatom_look_draw(&g_lookr, src, pitch, fmt, px, pitch_px);
	} else if (g_path.path == PATH_BLIT)
		drawn = gfx_frame(src, w, h, pitch, fmt, dst, back, scan);
	else if (g_path.path == PATH_CRISP)
		drawn = gfx_crisp(src, w, h, pitch, fmt, dst, back, g_path.kx, g_path.ky);
	if (!drawn && g_path.path != PATH_CPU && g_path.path != PATH_LOOK) {
		page_fence_wait(back);   /* a blit that got queued before one failed */
		g_blit_fail++;
		/* The CPU is about to fill the rows a scanline blit leaves dark: have
		 * the next scanline frame on this page clear them. */
		g_scan_drawn[back] = false;
	}
	if (!drawn && diatom_scaler_prepare(&g_scaler, w, h, dst, g_path.cpu, (int)g_var.xres, (int)g_var.yres))
		diatom_scaler_draw(&g_scaler, src, pitch, fmt, px, pitch_px);
	if (bz) diatom_bezel_reblend(&g_bezel, px, pitch_px);
	t1 = diatom_port_now_us();
	if ((g_ov && diatom_port_now_us() < g_ov_until) || (g_bar_until && t1 < g_bar_until))
		page_fence_wait(back);   /* the CPU draws over the blit: it must have landed */
	if (g_ov && diatom_port_now_us() < g_ov_until) {
		draw_overlay(px, pitch_px);
		g_ov_drawn[back].w = 1;
	}
	if (g_bar_until && t1 < g_bar_until) {
		draw_bar(px, pitch_px);
		g_ov_drawn[back].w = 1;
	}
	flip_to(back);
	t2 = diatom_port_now_us();
	/* Where present's time goes (TortOS plorpos-f1p.14): the blit, and the
	 * pan, which may wait for vblank. Summed for the game-end line. */
	g_blit_us += t1 - t0; g_hand_us += t2 - t1; g_presents++;
}

void diatom_port_present_stop(diatom_park park)
{
	flip_drain();
	for (int p = 0; p < 3; p++) page_fence_wait(p);
	pthread_mutex_lock(&g_lock);
	g_rd = g_wr = 0;
	pthread_mutex_unlock(&g_lock);
	if (!g_fbmem) return;
	if (park == DIATOM_PARK_BLANK) clear_page(g_page);
	memset(g_last_dst, 0, sizeof g_last_dst);
}

static const char *file_of(const char *path)
{
	const char *f = strrchr(path, '/');

	return f ? f + 1 : path;
}

/* A pass 2 of "flipfx-bezel-<lens>": the lens, and bezels/ beside the path. */
static bool bezel_pass(const char *path, char lens[8], char dir[256])
{
	static const char *const LENS[] = { "dmg", "pocket", "gbc", "gba" };
	const char *f = file_of(path), *q = strstr(f, "flipfx-bezel-");
	size_t n = 0;

	if (!q) return false;
	q += strlen("flipfx-bezel-");
	while (q[n] >= 'a' && q[n] <= 'z') n++;
	for (size_t i = 0; i < sizeof LENS / sizeof *LENS; i++)
		if (n == strlen(LENS[i]) && !strncmp(q, LENS[i], n)) {
			snprintf(lens, 8, "%s", LENS[i]);
			if ((size_t)snprintf(dir, 256, "%.*sbezels", (int)(f - path), path) >= 256) return false;
			return true;
		}
	return false;
}

bool diatom_port_shader_set(const diatom_shader_pass *p, int n, bool final_linear,
                            char *err, size_t cap)
{
	int fx = FX_OFF;
	const diatom_look_screen *look = NULL;
	char lens[8] = "", dir[256] = "";
	bool changed;

	(void)final_linear;
	for (int i = 0; i < n && i < 2; i++)
		if (!p[i].path) goto refuse;
	if (n == 1 && strstr(file_of(p[0].path), "flipfx-scanlines")) fx = FX_SCAN;
	else if (n == 1 || n == 2) {
		if (!(look = diatom_look_find(p[0].path))) goto refuse;
		if (n == 2 && !bezel_pass(p[1].path, lens, dir)) goto refuse;
	} else if (n != 0) {
		goto refuse;
	}
	changed = fx != g_fx || look != g_look || strcmp(lens, g_bz_lens) != 0 || strcmp(dir, g_bz_dir) != 0;
	look_reset();
	g_fx = fx;
	g_look = look;
	memcpy(g_bz_lens, lens, sizeof lens);
	memcpy(g_bz_dir, dir, sizeof dir);
	if (lens[0]) bezel_scan();
	/* Scanlines leave rows unwritten and a bezel leaves its page: start from clear pages. */
	if (changed) memset(g_last_dst, 0, sizeof g_last_dst);
	return true;
refuse:
	snprintf(err, cap, "this port has the scanline filter, the Look's screens and their bezels only");
	return false;
}

bool diatom_port_grab(uint8_t **rgb, int *w_out, int *h_out)
{
	int w = (int)g_var.xres, h = (int)g_var.yres;
	uint8_t *out;
	const uint32_t *px;

	if (!g_fbmem) return false;
	out = malloc((size_t)w * (size_t)h * 3);
	if (!out) return false;
	px = page_px(g_page);
	for (int y = 0; y < h; y++)
		for (int x = 0; x < w; x++) {
			uint32_t p = px[(size_t)(h - 1 - y) * (g_fix.line_length / 4) + (size_t)(w - 1 - x)];
			uint8_t *o = out + ((size_t)y * w + x) * 3;
			o[0] = p >> 16; o[1] = p >> 8; o[2] = p;
		}
	*rgb = out; *w_out = w; *h_out = h;
	return true;
}

/* ---------- init / shutdown ------------------------------------------------ */

static int g_pad = -1;

bool diatom_port_init(diatom_port_caps *out)
{
	g_fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
	if (g_fb < 0 || ioctl(g_fb, FBIOGET_VSCREENINFO, &g_var) != 0 ||
	    ioctl(g_fb, FBIOGET_FSCREENINFO, &g_fix) != 0) {
		fprintf(stderr, "fb0: %s\n", strerror(errno));
		return false;
	}
	if (g_var.bits_per_pixel != 32 || g_var.yres_virtual < 2 * g_var.yres) {
		fprintf(stderr, "fb0: need 32-bit and two pages\n");
		return false;
	}
	g_fbmem = mmap(NULL, g_fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, g_fb, 0);
	if (g_fbmem == MAP_FAILED) { g_fbmem = NULL; return false; }
	g_npages = (int)(g_var.yres_virtual / g_var.yres);
	if (g_npages > 3) g_npages = 3;
	g_page = (int)(g_var.yoffset / g_var.yres);
	if (g_page >= g_npages) g_page = 0;
	rt_init();
	if (pthread_create(&g_flip_thr, NULL, flipper, NULL) != 0) return false;

	g_gfx = gfx_init();
	if (g_gfx) g_gfx_wait_fn = mi.gfx_wait;
	g_pad = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (g_pad < 0) fprintf(stderr, "[warn] input: event0: %s\n", strerror(errno));

	/* Not fatal, as on every port: silence beats no emulator. */
	if (!audio_open()) fprintf(stderr, "[warn] audio unavailable; continuing without sound\n");

	out->surface_w = (int)g_var.xres;
	out->surface_h = (int)g_var.yres;
	out->audio_rate = AUDIO_RATE;
	out->audio_buffer_frames = g_audio_on ? AUDIO_BUFFER_FRAMES : 0;
	out->present_blocks = false;
	return true;
}

/* The vibration motor (TortOS plorpos-5tm.6): GPIO 48, active LOW - stock
 * /customer/main writes 1 to stop it "in case app crash". plorpOS's launch.sh
 * exports it high (off) at boot; its supply is axp_test poweron, which stock
 * main runs before the hook. Not variable in strength: above 0 is on. */
#define MOTOR_PATH "/sys/class/gpio/gpio48/value"
static int g_motor_fd = -1;
bool diatom_port_has_rumble(void) { return access(MOTOR_PATH, W_OK) == 0; }
void diatom_port_rumble(uint16_t strength)
{
	if (g_motor_fd < 0 && (g_motor_fd = open(MOTOR_PATH, O_WRONLY | O_CLOEXEC)) < 0) return;
	if (write(g_motor_fd, strength ? "0" : "1", 1) < 0) { /* a motor that will not move is not worth a message */ }
}

void diatom_port_shutdown(void)
{
	if (g_motor_fd >= 0) diatom_port_rumble(0);
	flip_drain();
	pthread_mutex_lock(&g_flip_lock);
	g_flip_stop = true;
	pthread_cond_signal(&g_flip_cond);
	pthread_mutex_unlock(&g_flip_lock);
	pthread_join(g_flip_thr, NULL);
	/* The MI_SYS contiguous-memory heap is 21 MB and owned by the kernel, not the
	 * process: a buffer never freed here stays "app-mmaAlloc" until reboot. About
	 * a hundred diatom launches filled it, and then every blit took a vblank
	 * longer (5 ms -> 22 ms) until a power cycle (plorpos-f1p.31). */
	if (g_src_size) src_free();
	diatom_scaler_free(&g_scaler);
	look_reset();
	free(g_line);
	g_line = NULL;
	g_line_size = 0;
	audio_close();
	if (g_pad >= 0) { close(g_pad); g_pad = -1; }
	if (g_fbmem) { munmap(g_fbmem, g_fix.smem_len); g_fbmem = NULL; }
	if (g_fb >= 0) { close(g_fb); g_fb = -1; }
}

/* ---------- backlight: pwm0, the launcher's ladder ---------------------------- */

/* The same twelve raw duties as the launcher's apply_brightness (TortOS
 * platform_miyoo.c; judged by eye, plorpos-f1p.53), so a level handed either
 * way lands on the same duty. */
#define PWM_DUTY   "/sys/class/pwm/pwmchip0/pwm0/duty_cycle"
#define BRIGHT_CNT 12
static int g_bright_idx = -1;

static void bright_apply(void)
{
	static const unsigned char ladder[BRIGHT_CNT] = { 3, 5, 8, 12, 17, 24, 33, 44, 56, 70, 85, 100 };
	FILE *f;

	if (g_bright_idx < 0) return;
	if (!(f = fopen(PWM_DUTY, "w"))) return;
	fprintf(f, "%d", ladder[g_bright_idx]);
	fclose(f);
}

static void bright_step(int step)
{
	int to = (g_bright_idx < 0 ? BRIGHT_CNT / 2 : g_bright_idx) + step;

	if (to < 0) to = 0;
	if (to > BRIGHT_CNT - 1) to = BRIGHT_CNT - 1;
	if (to != g_bright_idx) {
		g_bright_idx = to;
		bright_apply();
	}
	bar_show(true, g_bright_idx, BRIGHT_CNT - 1);
}

/* ---------- input ----------------------------------------------------------- */

static const struct { int code; int btn; } keymap[] = {
	{ KEY_UP, DIATOM_BTN_UP }, { KEY_DOWN, DIATOM_BTN_DOWN },
	{ KEY_LEFT, DIATOM_BTN_LEFT }, { KEY_RIGHT, DIATOM_BTN_RIGHT },
	{ KEY_SPACE, DIATOM_BTN_A }, { KEY_LEFTCTRL, DIATOM_BTN_B },
	{ KEY_LEFTSHIFT, DIATOM_BTN_X }, { KEY_LEFTALT, DIATOM_BTN_Y },
	{ KEY_E, DIATOM_BTN_L1 }, { KEY_T, DIATOM_BTN_R1 },
	{ KEY_TAB, DIATOM_BTN_L2 }, { KEY_BACKSPACE, DIATOM_BTN_R2 },
	{ KEY_RIGHTCTRL, DIATOM_BTN_SELECT }, { KEY_ENTER, DIATOM_BTN_START },
	{ KEY_ESC, DIATOM_BTN_MENU },
};
static uint32_t g_buttons;

/* The keys as the kernel holds them now, not as events said: while the
 * launcher's in-game menu is up it grabs the pad, so a release made then
 * never reaches this process - and a Menu still "held" paused the game again
 * the moment it resumed, so Quit could never leave it (2026-11-04). The
 * events are drained only so the queue does not fill. */
void diatom_port_input_poll(void)
{
	struct input_event ev;
	unsigned char bits[KEY_MAX / 8 + 1];
	uint32_t s = 0;

	while (g_pad >= 0 && read(g_pad, &ev, sizeof ev) == (ssize_t)sizeof ev) { }
	memset(bits, 0, sizeof bits);
	if (g_pad < 0 || ioctl(g_pad, EVIOCGKEY(sizeof bits), bits) < 0) { g_buttons = 0; return; }
	for (size_t i = 0; i < sizeof keymap / sizeof keymap[0]; i++)
		if (bits[keymap[i].code / 8] >> (keymap[i].code % 8) & 1) s |= DIATOM_BIT(keymap[i].btn);
	g_buttons = s;
	/* The volume keys, here in a game: this process owns MI_AO, and the
	 * launcher does not see them while a game runs (2026-11-04). Under MENU
	 * they are brightness (as on the shelf; plorpos-f1p.50), and LEVEL is
	 * held while one is down so that MENU's release is no menu tap. */
	{
		static bool up_was, dn_was, chord;
		bool up = bits[KEY_VOLUMEUP / 8] >> (KEY_VOLUMEUP % 8) & 1;
		bool dn = bits[KEY_VOLUMEDOWN / 8] >> (KEY_VOLUMEDOWN % 8) & 1;
		bool menu = s & DIATOM_BIT(DIATOM_BTN_MENU);
		int step = (up && !up_was) - (dn && !dn_was);

		up_was = up; dn_was = dn;
		if (step && menu) chord = true;
		if (!up && !dn) chord = false;
		if (chord) g_buttons |= DIATOM_BIT(DIATOM_BTN_LEVEL);
		if (step && menu) {
			bright_step(step);
		} else if (step) {
			int to = g_vol_idx + step;
			if (to < 0) to = 0;
			if (to > g_vol_cnt - 1) to = g_vol_cnt - 1;
			/* The launcher's Volume Limiter (TortOS plorpos-bn9.20). */
			if (to > diatom_volume_top(g_vol_cnt)) to = diatom_volume_top(g_vol_cnt);
			if (to != g_vol_idx) {
				g_vol_idx = to;
				volume_apply();
			}
			bar_show(false, g_vol_idx, g_vol_cnt - 1);
		}
	}
}

uint32_t diatom_port_input_state(void) { return g_buttons; }
bool     diatom_port_should_quit(void) { return false; }

uint64_t diatom_port_now_us(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return (uint64_t)t.tv_sec * 1000000ull + (uint64_t)t.tv_nsec / 1000ull;
}

void diatom_port_log(diatom_log_level lvl, const char *msg)
{
	static const char *tag[] = { "debug", "info", "warn", "error" };
	fprintf(stderr, "[%s] %s\n", tag[lvl], msg);
}

bool diatom_port_level_get(diatom_level_kind kind, int *index, int *count)
{
	if (kind == DIATOM_LEVEL_BRIGHTNESS) {
		if (g_bright_idx < 0) return false;   /* nothing handed over yet */
		*index = g_bright_idx;
		*count = BRIGHT_CNT;
		return true;
	}
	if (kind != DIATOM_LEVEL_VOLUME) return false;
	*index = g_vol_idx;
	*count = g_vol_cnt;
	return true;
}
bool diatom_port_level_set(diatom_level_kind kind, int index, int count)
{
	if (kind == DIATOM_LEVEL_BRIGHTNESS) {
		if (count < 2 || index < 0 || index >= count) return false;
		g_bright_idx = (index * (BRIGHT_CNT - 1) + (count - 1) / 2) / (count - 1);
		bright_apply();
		return true;
	}
	if (kind != DIATOM_LEVEL_VOLUME || count < 2 || index < 0 || index >= count) return false;
	g_vol_idx = index;
	g_vol_cnt = count;
	volume_apply();
	return true;
}
void diatom_port_level_invalidate(void) { }

void diatom_port_mute_set(bool on) { g_muted = on; }
bool diatom_port_mute_get(void) { return g_muted; }

bool diatom_port_take_switcher(void) { return false; }
/* New with main's port interface. No touch panel on the Flip (touch_core is a
 * no-op), and no volume-key hold for Muse track skip yet: returns 0 (unverified
 * port decision, plorpos-f1p.19). */
void diatom_port_touch_core(bool on) { (void)on; }
int  diatom_port_take_skip(void) { return 0; }

void diatom_port_split(bool on, diatom_rect top, diatom_rect bot) { (void)on; (void)top; (void)bot; }
bool diatom_port_pointer(int16_t *x, int16_t *y) { (void)x; (void)y; return false; }
void diatom_port_stylus(bool down) { (void)down; }

bool   diatom_port_mic_open(unsigned rate) { (void)rate; return false; }
void   diatom_port_mic_close(void) {}
void   diatom_port_mic_run(bool on) { (void)on; }
size_t diatom_port_mic_read(int16_t *mono, size_t max) { (void)mono; (void)max; return 0; }
