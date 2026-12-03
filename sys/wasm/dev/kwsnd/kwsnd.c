/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2026 Stanislav Sedov <stas@deglitch.com>
 *
 * kwsnd: a sound(4) device that plays to, and records from, the unkernel
 * host (js/core/sound.ts: Web Audio on a page, a sink of the embedder's
 * choice under Node).
 *
 * The protocol is that of unkernel's Linux driver (sound/drivers/kwsnd.c).
 * wasm_driver_sound_init() answers once, at attach: < 0 when the host has
 * no audio, else its preferred rate, with KWSND_INIT_CAPTURE set when it
 * has a capture source. The host hears of each state change through
 * wasm_driver_sound_event() (playback) or wasm_driver_sound_capture_event()
 * (capture): open, prepare (rate, channels, ALSA format), start, stop and
 * close. While a channel runs, a callout on the host's monotonic clock
 * hands the frames the elapsed time is worth to wasm_driver_sound_write(),
 * which copies them out during the call, or asks wasm_driver_sound_read()
 * for them, which writes them into the ring during the call. No import
 * suspends, and the host bounds every address against its memory.
 *
 * The device attaches whether or not the host has audio, so /dev/dsp is
 * always there and programs need no per-boot audio setup: without host
 * audio the playback channel runs on the same clock and its frames go
 * nowhere, as snd_dummy(4)'s do. Capture exists only when the host has a
 * source.
 *
 * Each channel has one hardware ring, which sound(4) keeps full ahead of
 * the pointer (with silence when the program is late), so a tick sends
 * whatever lies past the pointer. A tick every 2 to 10 ms (the block time,
 * clamped) works out how many frames are due since the stream started and
 * moves the pointer by as many, then calls chn_intr(). A late tick (a long
 * stay in the kernel, a host that did not run) moves by three ticks' worth
 * at most, 15 ms' worth when ticks are shorter than 5 ms, and skips the
 * rest of the missed time, so the frames already queued play at the normal
 * pace. sound(4) hears of the pointer through chn_intr() only when it
 * crossed a block boundary, as from hardware, so the ring is sized to hold
 * a burst past a block that was not reported yet: the pointer never moves
 * by a whole ring between two reports, which sound(4) could not see. A
 * capture tick fills what the host did not have with silence, so
 * recording never waits for the host.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/bus.h>
#include <sys/callout.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/module.h>
#include <sys/mutex.h>

#ifdef HAVE_KERNEL_OPTION_HEADERS
#include "opt_snd.h"
#endif

#include <dev/sound/pcm/sound.h>

#include "channel_if.h"

#define	__unkernel_import(name)						\
	__attribute__((import_module("unkernel"), import_name(#name)))

/* Events for wasm_driver_sound_event() and _capture_event(). */
#define	KWSND_EV_CLOSE		0
#define	KWSND_EV_OPEN		1
#define	KWSND_EV_PREPARE	2	/* rate, channels, format */
#define	KWSND_EV_START		3
#define	KWSND_EV_STOP		4	/* rate = 1 when the stream drained */

/* ALSA's SNDRV_PCM_FORMAT_*, as the host takes them. */
#define	KWSND_FMT_U8		1
#define	KWSND_FMT_S16_LE	2

/* In what wasm_driver_sound_init() returns: the host has a capture source. */
#define	KWSND_INIT_CAPTURE	(1L << 30)

#define	KWSND_RATE_MIN		8000
#define	KWSND_RATE_MAX		48000
#define	KWSND_BUFSZ		(64 * 1024)	/* the most a ring holds */
#define	KWSND_BLKSZ_MIN		64
#define	KWSND_TICK_MIN		(2 * SBT_1MS)
#define	KWSND_TICK_MAX		(10 * SBT_1MS)
/* A late tick hands over this much at least, however short the tick. */
#define	KWSND_BURST_MIN		(15 * SBT_1MS)

/*
 * Host imports, module "unkernel". < 0: no audio; else the preferred rate
 * in Hz (0: none), with KWSND_INIT_CAPTURE when there is a capture source.
 */
long	wasm_driver_sound_init(void)
	    __unkernel_import(wasm_driver_sound_init);
void	wasm_driver_sound_event(uint32_t event, uint32_t rate,
	    uint32_t channels, uint32_t format)
	    __unkernel_import(wasm_driver_sound_event);
/* Copies bytes of PCM at buf; returns the frames the host has queued. */
long	wasm_driver_sound_write(const void *buf, long bytes)
	    __unkernel_import(wasm_driver_sound_write);
void	wasm_driver_sound_capture_event(uint32_t event, uint32_t rate,
	    uint32_t channels, uint32_t format)
	    __unkernel_import(wasm_driver_sound_capture_event);
/* Writes up to bytes of captured PCM at buf; returns the bytes written. */
long	wasm_driver_sound_read(void *buf, long bytes)
	    __unkernel_import(wasm_driver_sound_read);

struct kwsnd_softc;

struct kwsnd_chan {
	struct kwsnd_softc	*sc;
	struct pcm_channel	*chan;
	struct snd_dbuf		*buf;
	struct callout		callout;	/* the tick, under sc->lock */
	bool			capture;
	bool			running;
	uint32_t		fmt;		/* SND_FORMAT() */
	uint32_t		speed;
	uint32_t		frame;		/* bytes per frame */
	uint32_t		ptr;		/* the pointer in the ring, bytes */
	sbintime_t		base;		/* when frame 0 was due */
	uint64_t		done;		/* frames moved since base */
	uint32_t		burst;		/* most frames one tick moves */
	sbintime_t		tick;
};

struct kwsnd_softc {
	struct snddev_info	info;		/* sound(4)'s, first */
	device_t		dev;
	struct mtx		lock;
	bool			has_audio;	/* the host has audio */
	struct pcmchan_caps	caps;
	struct kwsnd_chan	play;
	struct kwsnd_chan	rec;
};

static uint32_t kwsnd_fmts[] = {
	SND_FORMAT(AFMT_S16_LE, 2, 0),
	SND_FORMAT(AFMT_S16_LE, 1, 0),
	SND_FORMAT(AFMT_U8, 2, 0),
	SND_FORMAT(AFMT_U8, 1, 0),
	0
};

static void
kwsnd_send(struct kwsnd_chan *ch, uint32_t event, uint32_t rate,
    uint32_t channels, uint32_t format)
{
	if (!ch->sc->has_audio)
		return;
	if (ch->capture)
		wasm_driver_sound_capture_event(event, rate, channels, format);
	else
		wasm_driver_sound_event(event, rate, channels, format);
}

/* Moves nbytes past the pointer to or from the host. */
static void
kwsnd_xfer(struct kwsnd_chan *ch, uint32_t nbytes)
{
	struct snd_dbuf *b = ch->buf;
	uint8_t *p;
	uint32_t n;
	long got;

	/* A guard: sound(4) does not resize a running ring. */
	if (ch->ptr >= b->bufsize)
		ch->ptr = 0;
	while (nbytes > 0) {
		n = min(nbytes, b->bufsize - ch->ptr);
		p = b->buf + ch->ptr;
		if (ch->capture) {
			got = wasm_driver_sound_read(p, n);
			if (got < 0 || got > n)
				got = 0;
			got -= got % ch->frame;
			if (got < n)
				memset(p + got, sndbuf_zerodata(ch->fmt),
				    n - got);
		} else if (ch->sc->has_audio)
			(void)wasm_driver_sound_write(p, n);
		ch->ptr = (ch->ptr + n) % b->bufsize;
		nbytes -= n;
	}
}

static void
kwsnd_tick(void *arg)
{
	struct kwsnd_chan *ch = arg;
	struct kwsnd_softc *sc = ch->sc;
	sbintime_t now, elapsed;
	uint64_t due, want;
	bool crossed;

	mtx_assert(&sc->lock, MA_OWNED);
	if (!ch->running)
		return;

	now = sbinuptime();
	elapsed = now - ch->base;
	/* base stays within a second or so of now; more is a long stall. */
	if (elapsed >= 0 && elapsed < 4 * SBT_1S)
		due = ((uint64_t)elapsed * ch->speed) >> 32;
	else
		due = UINT64_MAX;
	want = due > ch->done ? due - ch->done : 0;
	if (want > ch->burst) {
		/* Skip the missed time instead of catching up. */
		want = ch->burst;
		ch->base = now -
		    (sbintime_t)((ch->done + want) * SBT_1S / ch->speed);
	}
	/*
	 * sound(4) takes each chn_intr() for a block: a sleeper woken with no
	 * block moved counts the wakeup as a stall, and a drain gives up.
	 */
	crossed = want > 0 &&
	    ch->ptr % ch->buf->blksz + want * ch->frame >= ch->buf->blksz;
	if (want > 0)
		kwsnd_xfer(ch, want * ch->frame);
	ch->done += want;
	while (ch->done >= ch->speed) {
		ch->done -= ch->speed;
		ch->base += SBT_1S;
	}

	/* chn_intr() takes the channel lock, which the trigger holds. */
	mtx_unlock(&sc->lock);
	if (crossed)
		chn_intr(ch->chan);
	mtx_lock(&sc->lock);
	if (ch->running)
		callout_reset_sbt(&ch->callout, ch->tick, 0, kwsnd_tick, ch,
		    C_PREL(1));
}

static void *
kwsnd_chan_init(kobj_t obj, void *devinfo, struct snd_dbuf *b,
    struct pcm_channel *c, int dir)
{
	struct kwsnd_softc *sc = devinfo;
	struct kwsnd_chan *ch;
	void *ring;

	ch = dir == PCMDIR_REC ? &sc->rec : &sc->play;
	ch->sc = sc;
	ch->chan = c;
	ch->buf = b;
	ch->capture = dir == PCMDIR_REC;
	ch->fmt = kwsnd_fmts[0];
	ch->speed = KWSND_RATE_MAX;
	callout_init_mtx(&ch->callout, &sc->lock, 0);

	ring = malloc(KWSND_BUFSZ, M_DEVBUF, M_WAITOK | M_ZERO);
	if (sndbuf_setup(b, ring, KWSND_BUFSZ) != 0) {
		free(ring, M_DEVBUF);
		return (NULL);
	}
	return (ch);
}

static int
kwsnd_chan_free(kobj_t obj, void *data)
{
	struct kwsnd_chan *ch = data;
	struct kwsnd_softc *sc = ch->sc;

	mtx_lock(&sc->lock);
	ch->running = false;
	mtx_unlock(&sc->lock);
	callout_drain(&ch->callout);
	free(ch->buf->buf, M_DEVBUF);
	ch->buf->buf = NULL;
	return (0);
}

static int
kwsnd_chan_setformat(kobj_t obj, void *data, uint32_t format)
{
	struct kwsnd_chan *ch = data;
	int i;

	for (i = 0; kwsnd_fmts[i] != 0; i++) {
		if (format == kwsnd_fmts[i]) {
			ch->fmt = format;
			return (0);
		}
	}
	return (EINVAL);
}

static uint32_t
kwsnd_chan_setspeed(kobj_t obj, void *data, uint32_t speed)
{
	struct kwsnd_chan *ch = data;

	RANGE(speed, KWSND_RATE_MIN, KWSND_RATE_MAX);
	ch->speed = speed;
	return (speed);
}

/* The tick for blocks of blksz bytes: the block time, clamped. */
static sbintime_t
kwsnd_tick_sbt(struct kwsnd_chan *ch, uint32_t blksz)
{
	uint32_t frame = AFMT_BPS(ch->fmt) * AFMT_CHANNEL(ch->fmt);
	sbintime_t blk = (sbintime_t)(blksz / frame) * SBT_1S / ch->speed;

	return (MIN(MAX(blk, KWSND_TICK_MIN), KWSND_TICK_MAX));
}

/* The most bytes a late tick moves with blocks of blksz bytes. */
static uint32_t
kwsnd_burst_bytes(struct kwsnd_chan *ch, uint32_t blksz)
{
	uint32_t frame = AFMT_BPS(ch->fmt) * AFMT_CHANNEL(ch->fmt);
	sbintime_t t = MAX(3 * kwsnd_tick_sbt(ch, blksz), KWSND_BURST_MIN);

	return ((uint32_t)(((uint64_t)t * ch->speed) >> 32) * frame);
}

static int
kwsnd_chan_setfragments(kobj_t obj, void *data, uint32_t blksz,
    uint32_t blkcnt)
{
	struct kwsnd_chan *ch = data;
	struct snd_dbuf *b = ch->buf;

	/* A multiple of 4 bytes holds whole frames of every format. */
	RANGE(blksz, KWSND_BLKSZ_MIN, b->maxsize / 2);
	blksz &= ~3u;
	/*
	 * Room for a burst past an unreported block: a ring shorter than
	 * that would make every tick a late one and play slow.
	 */
	blkcnt = MAX(blkcnt, howmany(kwsnd_burst_bytes(ch, blksz), blksz) + 1);
	RANGE(blkcnt, 2, b->maxsize / blksz);
	if ((b->blksz != blksz || b->blkcnt != blkcnt) &&
	    sndbuf_resize(b, blkcnt, blksz) != 0)
		return (EINVAL);
	return (0);
}

static uint32_t
kwsnd_chan_setblocksize(kobj_t obj, void *data, uint32_t blksz)
{
	struct kwsnd_chan *ch = data;

	kwsnd_chan_setfragments(obj, data, blksz, 2);
	return (ch->buf->blksz);
}

/* Starts the clock: tick and burst from the block time and the rate. */
static void
kwsnd_start(struct kwsnd_chan *ch)
{
	struct snd_dbuf *b = ch->buf;

	ch->frame = AFMT_BPS(ch->fmt) * AFMT_CHANNEL(ch->fmt);
	ch->tick = kwsnd_tick_sbt(ch, b->blksz);
	/*
	 * A burst and the part of a block not reported yet stay within the
	 * ring, which setfragments sized for it where maxsize allows.
	 */
	ch->burst = MIN(kwsnd_burst_bytes(ch, b->blksz),
	    b->bufsize - b->blksz) / ch->frame;
	ch->ptr = 0;
	ch->done = 0;
	ch->base = sbinuptime();
	ch->running = true;
	callout_reset_sbt(&ch->callout, ch->tick, 0, kwsnd_tick, ch,
	    C_PREL(1));
}

static int
kwsnd_chan_trigger(kobj_t obj, void *data, int go)
{
	struct kwsnd_chan *ch = data;
	struct kwsnd_softc *sc = ch->sc;

	if (!PCMTRIG_COMMON(go))
		return (0);

	mtx_lock(&sc->lock);
	switch (go) {
	case PCMTRIG_START:
		if (ch->running)
			break;
		kwsnd_send(ch, KWSND_EV_OPEN, 0, 0, 0);
		kwsnd_send(ch, KWSND_EV_PREPARE, ch->speed,
		    AFMT_CHANNEL(ch->fmt), AFMT_ENCODING(ch->fmt) == AFMT_U8 ?
		    KWSND_FMT_U8 : KWSND_FMT_S16_LE);
		kwsnd_send(ch, KWSND_EV_START, 0, 0, 0);
		kwsnd_start(ch);
		break;
	case PCMTRIG_STOP:
	case PCMTRIG_ABORT:
		if (!ch->running)
			break;
		ch->running = false;
		callout_stop(&ch->callout);
		kwsnd_send(ch, KWSND_EV_STOP, 0, 0, 0);
		kwsnd_send(ch, KWSND_EV_CLOSE, 0, 0, 0);
		break;
	}
	mtx_unlock(&sc->lock);
	return (0);
}

static uint32_t
kwsnd_chan_getptr(kobj_t obj, void *data)
{
	struct kwsnd_chan *ch = data;
	uint32_t ptr;

	mtx_lock(&ch->sc->lock);
	ptr = ch->ptr;
	mtx_unlock(&ch->sc->lock);
	return (ptr);
}

static struct pcmchan_caps *
kwsnd_chan_getcaps(kobj_t obj, void *data)
{
	struct kwsnd_chan *ch = data;

	return (&ch->sc->caps);
}

static kobj_method_t kwsnd_chan_methods[] = {
	KOBJMETHOD(channel_init,		kwsnd_chan_init),
	KOBJMETHOD(channel_free,		kwsnd_chan_free),
	KOBJMETHOD(channel_setformat,		kwsnd_chan_setformat),
	KOBJMETHOD(channel_setspeed,		kwsnd_chan_setspeed),
	KOBJMETHOD(channel_setblocksize,	kwsnd_chan_setblocksize),
	KOBJMETHOD(channel_setfragments,	kwsnd_chan_setfragments),
	KOBJMETHOD(channel_trigger,		kwsnd_chan_trigger),
	KOBJMETHOD(channel_getptr,		kwsnd_chan_getptr),
	KOBJMETHOD(channel_getcaps,		kwsnd_chan_getcaps),
	KOBJMETHOD_END
};
CHANNEL_DECLARE(kwsnd_chan);

static void
kwsnd_identify(driver_t *driver, device_t parent)
{
	if (device_find_child(parent, driver->name, DEVICE_UNIT_ANY) != NULL)
		return;
	if (BUS_ADD_CHILD(parent, 0, driver->name, DEVICE_UNIT_ANY) == NULL)
		device_printf(parent, "add child failed\n");
}

static int
kwsnd_probe(device_t dev)
{
	device_set_desc(dev, "kwsnd unkernel host audio");
	return (BUS_PROBE_DEFAULT);
}

static int
kwsnd_attach(device_t dev)
{
	struct kwsnd_softc *sc = device_get_softc(dev);
	char status[SND_STATUSLEN];
	long v = wasm_driver_sound_init();

	sc->dev = dev;
	sc->has_audio = v >= 0;
	mtx_init(&sc->lock, device_get_nameunit(dev), "kwsnd", MTX_DEF);
	sc->caps = (struct pcmchan_caps){
		KWSND_RATE_MIN, KWSND_RATE_MAX, kwsnd_fmts, 0
	};

	pcm_setflags(dev, pcm_getflags(dev) | SD_F_MPSAFE);
	pcm_init(dev, sc);
	pcm_addchan(dev, PCMDIR_PLAY, &kwsnd_chan_class, sc);
	if (sc->has_audio && (v & KWSND_INIT_CAPTURE) != 0)
		pcm_addchan(dev, PCMDIR_REC, &kwsnd_chan_class, sc);

	if (!sc->has_audio)
		snprintf(status, sizeof(status), "no host audio");
	else if ((v & ~KWSND_INIT_CAPTURE) != 0)
		snprintf(status, sizeof(status), "host rate %ld Hz",
		    v & ~KWSND_INIT_CAPTURE);
	else
		snprintf(status, sizeof(status), "host audio");
	if (pcm_register(dev, status) != 0)
		return (ENXIO);
	return (0);
}

static device_method_t kwsnd_methods[] = {
	DEVMETHOD(device_identify,	kwsnd_identify),
	DEVMETHOD(device_probe,		kwsnd_probe),
	DEVMETHOD(device_attach,	kwsnd_attach),
	DEVMETHOD_END
};

static driver_t kwsnd_driver = {
	"pcm",
	kwsnd_methods,
	sizeof(struct kwsnd_softc),
};

DRIVER_MODULE(snd_kwsnd, nexus, kwsnd_driver, 0, 0);
MODULE_DEPEND(snd_kwsnd, sound, 1, 1, 1);
MODULE_VERSION(snd_kwsnd, 1);
