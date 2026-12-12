/* Intel High Definition Audio playback of the embedded audio.wav.
 *
 * Design, chosen so the same code works in QEMU, VirtualBox and on real PCs:
 *
 *  - Every HDA controller on the PCI bus is brought up, and every codec on
 *    each controller is searched for analogue outputs (line out, speaker,
 *    headphone).  Real machines usually have a second, HDMI-only controller
 *    on the GPU, often enumerated first.
 *  - The WAV is converted once at boot to 16-bit stereo at 48 kHz (44.1 kHz
 *    if a codec lacks 48 kHz) - the one format every codec supports.
 *  - The converted audio sits in one contiguous buffer described by a static
 *    buffer descriptor list that the controller loops over by itself, so
 *    playback needs no interrupts and no servicing once started.
 *  - Every hardware wait is bounded and uses real-time delays. */
#include "io.h"
#include "kernel.h"
#include "sound.h"

/* Software volume applied while converting (100 = full scale).  All codec
 * amplifiers are set to 0 dB, which is as loud as the hardware goes. */
#define VOLUME_PERCENT 50

extern uint8_t _binary_audio_wav_start[];
extern uint8_t _binary_audio_wav_end[];

/* ── WAV parsing ────────────────────────────────────────────────────────── */
#define RD16(p) ((uint32_t)(p)[0] | ((uint32_t)(p)[1] << 8))
#define RD32(p) (RD16(p) | ((uint32_t)(p)[2] << 16) | ((uint32_t)(p)[3] << 24))

typedef struct {
    uint32_t       rate, ch, bits, tag;
    const uint8_t *data;
    uint32_t       size;
} wav_t;

static int wav_parse(const uint8_t *buf, uint32_t len, wav_t *w)
{
    if (len < 44) return 0;
    if (RD32(buf) != 0x46464952u || RD32(buf + 8) != 0x45564157u) return 0;   /* RIFF/WAVE */
    int got_fmt = 0;
    uint32_t pos = 12;
    while (pos + 8 <= len) {
        uint32_t id  = RD32(buf + pos);
        uint32_t csz = RD32(buf + pos + 4);
        pos += 8;
        if (csz > len - pos) csz = len - pos;             /* truncated file */
        if (id == 0x20746D66u && csz >= 16) {             /* "fmt " */
            w->tag  = RD16(buf + pos);
            w->ch   = RD16(buf + pos + 2);
            w->rate = RD32(buf + pos + 4);
            w->bits = RD16(buf + pos + 14);
            got_fmt = 1;
        } else if (id == 0x61746164u && got_fmt) {        /* "data" */
            w->data = buf + pos;
            w->size = csz;
            return 1;
        }
        pos += csz + (csz & 1);
    }
    return 0;
}

/* ── PCM conversion ─────────────────────────────────────────────────────── */
static uint8_t *pcm_buf;          /* 16-bit stereo, page aligned */
static uint32_t pcm_bytes;
static uint32_t pcm_rate;         /* 0 until a codec has picked the rate */

static inline int32_t rd_sample(const uint8_t *p, uint32_t bytes)
{
    switch (bytes) {
    case 1:  return ((int32_t)p[0] - 128) * 256;
    case 2:  return (int16_t)(p[0] | (p[1] << 8));
    case 3:  return (int16_t)(p[1] | (p[2] << 8));
    default: return (int16_t)(p[2] | (p[3] << 8));
    }
}

static uint32_t gcd(uint32_t a, uint32_t b)
{
    while (b) { uint32_t t = a % b; a = b; b = t; }
    return a;
}

/* Resample (linear interpolation) and convert the WAV into pcm_buf. */
static int pcm_prepare(uint32_t out_rate)
{
    wav_t w = {0};
    uint32_t wav_len = (uint32_t)(_binary_audio_wav_end - _binary_audio_wav_start);
    if (!wav_parse(_binary_audio_wav_start, wav_len, &w)) {
        kprintf("PCM: audio.wav is not a valid WAV file\n");
        return 0;
    }
    kprintf("PCM: source %u Hz, %u ch, %u bit\n", w.rate, w.ch, w.bits);
    if ((w.tag != 1 && w.tag != 0xFFFE) || !w.ch || w.rate < 4000 || w.rate > 192000 ||
        (w.bits != 8 && w.bits != 16 && w.bits != 24 && w.bits != 32)) {
        kprintf("PCM: unsupported WAV format (tag %x)\n", w.tag);
        return 0;
    }

    uint32_t bps       = w.bits / 8;
    uint32_t block     = bps * w.ch;
    uint32_t in_frames = w.size / block;
    if (in_frames < 2) { kprintf("PCM: no audio data\n"); return 0; }

    /* out_frames = in_frames * out_rate / in_rate, without 64-bit division */
    uint32_t g = gcd(w.rate, out_rate), a = w.rate / g, b = out_rate / g;
    uint32_t rem = in_frames % a;
    uint64_t of  = (uint64_t)(in_frames / a) * b + (rem <= 0xFFFFFFFFu / b ? rem * b / a : 0);

    uint32_t max_frames = kalloc_avail() / 4;
    if (max_frames > 0x10000000u) max_frames = 0x10000000u;      /* 1 GiB cap */
    uint32_t out_frames = of > max_frames ? max_frames : (uint32_t)of;
    if (of > max_frames) kprintf("PCM: not enough RAM, audio truncated\n");

    int16_t *out = kalloc(out_frames * 4);
    if (!out || out_frames < 64) { kprintf("PCM: out of memory\n"); return 0; }

    const uint32_t vol   = VOLUME_PERCENT * 256u / 100u;
    const uint32_t recip = 0xFFFFFFFFu / out_rate;     /* acc/out_rate as 0.32 fixed point */
    const uint8_t *src   = w.data;
    int            stereo = w.ch >= 2;
    uint32_t idx = 0, acc = 0, n;

    for (n = 0; n < out_frames && idx < in_frames; n++) {
        const uint8_t *p0 = src + idx * block;
        const uint8_t *p1 = (idx + 1 < in_frames) ? p0 + block : p0;
        int32_t frac = (int32_t)(((uint64_t)acc * recip) >> 18);      /* 0..16383 */

        int32_t l0 = rd_sample(p0, bps), l1 = rd_sample(p1, bps);
        int32_t l  = l0 + (((l1 - l0) * frac) >> 14);
        int32_t r  = l;
        if (stereo) {
            int32_t r0 = rd_sample(p0 + bps, bps), r1 = rd_sample(p1 + bps, bps);
            r = r0 + (((r1 - r0) * frac) >> 14);
        }
        out[2 * n]     = (int16_t)((l * (int32_t)vol) >> 8);
        out[2 * n + 1] = (int16_t)((r * (int32_t)vol) >> 8);

        acc += w.rate;
        while (acc >= out_rate) { acc -= out_rate; idx++; }
    }

    pcm_buf   = (uint8_t *)out;
    pcm_bytes = n * 4;
    kprintf("PCM: %u frames at %u Hz, %u KiB at %08x\n", n, out_rate, pcm_bytes >> 10, (uint32_t)out);
    return 1;
}

/* ── HDA controller registers ───────────────────────────────────────────── */
#define GCAP      0x00
#define GCTL      0x08
#define WAKEEN    0x0C
#define STATESTS  0x0E
#define INTCTL    0x20
#define CORBLBASE 0x40
#define CORBUBASE 0x44
#define CORBWP    0x48
#define CORBRP    0x4A
#define CORBCTL   0x4C
#define CORBSIZE  0x4E
#define RIRBLBASE 0x50
#define RIRBUBASE 0x54
#define RIRBWP    0x58
#define RINTCNT   0x5A
#define RIRBCTL   0x5C
#define RIRBSTS   0x5D
#define RIRBSIZE  0x5E
#define ICOI      0x60
#define ICII      0x64
#define ICIS      0x68
#define DPLBASE   0x70
#define DPUBASE   0x74

/* stream descriptor registers, relative to the descriptor base */
#define SD_CTL    0x00
#define SD_STS    0x03
#define SD_LPIB   0x04
#define SD_CBL    0x08
#define SD_LVI    0x0C
#define SD_FMT    0x12
#define SD_BDPL   0x18
#define SD_BDPU   0x1C

#define STREAM_TAG 1

static uint32_t hb;               /* MMIO base of the controller being used */

#define R8(r)     (*(volatile uint8_t  *)(hb + (r)))
#define R16(r)    (*(volatile uint16_t *)(hb + (r)))
#define R32(r)    (*(volatile uint32_t *)(hb + (r)))
#define W8(r, v)  (*(volatile uint8_t  *)(hb + (r)) = (uint8_t)(v))
#define W16(r, v) (*(volatile uint16_t *)(hb + (r)) = (uint16_t)(v))
#define W32(r, v) (*(volatile uint32_t *)(hb + (r)) = (uint32_t)(v))

/* Poll until (register & mask) == want; gives up after timeout_ms. */
static int wait_reg(uint32_t reg, int size, uint32_t mask, uint32_t want, uint32_t timeout_ms)
{
    for (uint32_t i = 0; ; i++) {
        uint32_t v = size == 1 ? R8(reg) : size == 2 ? R16(reg) : R32(reg);
        if ((v & mask) == want) return 1;
        if (i >= timeout_ms * 20) return 0;
        udelay(50);
    }
}

/* ── Codec command transport ────────────────────────────────────────────── */
typedef struct { uint32_t resp, resp_ex; } rirb_t;

static volatile uint32_t __attribute__((aligned(4096))) corb[256];
static volatile rirb_t   __attribute__((aligned(4096))) rirb[256];

static uint32_t corb_n, rirb_n;   /* ring sizes in entries */
static uint32_t rirb_rp;
static int      use_pio;          /* fall back to the immediate command registers */
static int      corb_worked;
static uint32_t verb_errors;

/* Select the largest ring size the controller supports; returns entries. */
static uint32_t ring_size(uint32_t reg)
{
    uint8_t v = R8(reg), cap = v >> 4, sel = v & 3;
    if      (cap & 4) sel = 2;
    else if (cap & 2) sel = 1;
    else if (cap & 1) sel = 0;
    if ((v & 3) != sel) W8(reg, (v & 0xFC) | sel);
    sel = R8(reg) & 3;
    return sel == 2 ? 256 : sel == 1 ? 16 : 2;
}

static void corb_rirb_stop(void)
{
    W8(CORBCTL, 0);
    W8(RIRBCTL, 0);
    wait_reg(CORBCTL, 1, 0x02, 0, 10);
    wait_reg(RIRBCTL, 1, 0x02, 0, 10);
}

static void corb_rirb_init(void)
{
    corb_rirb_stop();
    corb_n = ring_size(CORBSIZE);
    rirb_n = ring_size(RIRBSIZE);

    W32(CORBLBASE, (uint32_t)corb);
    W32(CORBUBASE, 0);
    W16(CORBWP, 0);
    /* Read-pointer reset handshake.  Some controllers never read the reset
     * bit back, so both waits are bounded and failure is not fatal. */
    W16(CORBRP, 0x8000);
    wait_reg(CORBRP, 2, 0x8000, 0x8000, 10);
    W16(CORBRP, 0);
    wait_reg(CORBRP, 2, 0x8000, 0, 10);

    W32(RIRBLBASE, (uint32_t)rirb);
    W32(RIRBUBASE, 0);
    W16(RIRBWP, 0x8000);
    /* One response per "interrupt": the status bit is acknowledged after
     * every response (no IRQ is actually delivered).  QEMU stops executing
     * commands once RINTCNT unacknowledged responses have accumulated. */
    W16(RINTCNT, 1);
    W8(RIRBSTS, 0x05);
    rirb_rp = 0;

    W8(RIRBCTL, 0x03);            /* DMA run + response status */
    W8(CORBCTL, 0x02);            /* DMA run */
    use_pio = 0;
    corb_worked = 0;
}

static uint32_t verb_corb(uint32_t cmd, int *ok)
{
    uint32_t wp = ((R16(CORBWP) & 0xFFu) + 1) % corb_n;
    corb[wp] = cmd;
    W16(CORBWP, wp);

    for (uint32_t i = 0; i < 50000; i++) {            /* up to ~100 ms */
        uint32_t wr = R16(RIRBWP) & 0xFFu;
        while (rirb_rp != wr) {
            rirb_rp = (rirb_rp + 1) % rirb_n;
            uint32_t resp = rirb[rirb_rp].resp, ex = rirb[rirb_rp].resp_ex;
            if (ex & 0x10) continue;                  /* unsolicited: skip */
            W8(RIRBSTS, 0x05);
            *ok = 1;
            return resp;
        }
        if (R8(RIRBSTS) & 0x05) W8(RIRBSTS, 0x05);
        udelay(2);
    }
    *ok = 0;
    return 0;
}

static uint32_t verb_pio(uint32_t cmd, int *ok)
{
    *ok = 0;
    if (!wait_reg(ICIS, 2, 0x01, 0, 10)) return 0;
    W16(ICIS, 0x02);              /* clear "result valid" */
    W32(ICOI, cmd);
    W16(ICIS, 0x01);              /* go */
    if (!wait_reg(ICIS, 2, 0x03, 0x02, 100)) return 0;
    *ok = 1;
    return R32(ICII);
}

/* Send a verb to (codec, node); returns the response, 0 on failure. */
static uint32_t hverb(uint8_t cad, uint8_t nid, uint32_t verb)
{
    uint32_t cmd = ((uint32_t)cad << 28) | ((uint32_t)nid << 20) | (verb & 0xFFFFFu);
    int      ok;
    uint32_t resp = use_pio ? verb_pio(cmd, &ok) : verb_corb(cmd, &ok);

    if (!ok && !use_pio && !corb_worked) {
        kprintf("HDA: CORB/RIRB not responding, trying immediate commands\n");
        corb_rirb_stop();
        use_pio = 1;
        resp = verb_pio(cmd, &ok);
    }
    if (ok) { if (!use_pio) corb_worked = 1; }
    else    verb_errors++;
    return resp;
}

#define PARAM(cad, nid, p)  hverb(cad, nid, 0xF0000u | (p))

/* ── Codec topology ─────────────────────────────────────────────────────── */
#define W_AUDIO_OUT 0
#define W_MIXER     2
#define W_SELECTOR  3
#define W_PIN       4

#define WCAP_IN_AMP    (1u << 1)
#define WCAP_OUT_AMP   (1u << 2)
#define WCAP_AMP_OVR   (1u << 3)
#define WCAP_FMT_OVR   (1u << 4)
#define WCAP_CONN_LIST (1u << 8)
#define WCAP_DIGITAL   (1u << 9)
#define WCAP_POWER     (1u << 10)

#define PINCAP_HP      (1u << 3)
#define PINCAP_OUT     (1u << 4)
#define PINCAP_EAPD    (1u << 16)

#define MAX_WIDGETS 160
#define MAX_CONN    32
#define MAX_DEPTH   8

typedef struct {
    uint8_t  nid, type, nconn, visiting;
    uint32_t caps, pincap, cfg, amp_in, amp_out;
    uint8_t  conn[MAX_CONN];
} widget_t;

static widget_t wid[MAX_WIDGETS];
static uint32_t nwid;
static uint8_t  wid_first;

static widget_t *wfind(uint8_t nid)
{
    if (nid < wid_first || (uint32_t)(nid - wid_first) >= nwid) return NULL;
    return &wid[nid - wid_first];
}

static void read_conn_list(uint8_t cad, widget_t *w)
{
    uint32_t cl    = PARAM(cad, w->nid, 0x0E);
    int      lng   = (cl >> 7) & 1;
    uint32_t len   = cl & 0x7F;
    uint32_t per   = lng ? 2 : 4, bits = lng ? 16 : 8;
    uint32_t rflag = lng ? 0x8000u : 0x80u;
    uint32_t prev  = 0;

    for (uint32_t i = 0; i < len; i += per) {
        uint32_t resp = hverb(cad, w->nid, 0xF0200u | i);
        for (uint32_t k = 0; k < per && i + k < len; k++) {
            uint32_t v  = (resp >> (k * bits)) & (lng ? 0xFFFFu : 0xFFu);
            uint32_t id = v & (rflag - 1);
            /* a set range flag means "every node from the previous entry to this one" */
            uint32_t from = ((v & rflag) && (i + k) > 0) ? prev + 1 : id;
            for (uint32_t x = from; x <= id && w->nconn < MAX_CONN; x++)
                w->conn[w->nconn++] = (uint8_t)x;
            prev = id;
        }
    }
}

/* Depth-first search from a pin through mixers/selectors to an analogue DAC.
 * On success path_nid[0..len-1] is pin..DAC and path_idx[i] the connection
 * index chosen at path_nid[i]; returns len (0 if no DAC is reachable). */
static uint8_t path_nid[MAX_DEPTH + 1], path_idx[MAX_DEPTH + 1];

static int find_dac(widget_t *w, int depth)
{
    path_nid[depth] = w->nid;
    if (w->type == W_AUDIO_OUT) return (w->caps & WCAP_DIGITAL) ? 0 : depth + 1;
    if (depth >= MAX_DEPTH || w->visiting) return 0;
    if (depth > 0 && w->type != W_MIXER && w->type != W_SELECTOR) return 0;

    int len = 0;
    w->visiting = 1;
    for (uint32_t ci = 0; ci < w->nconn && !len; ci++) {
        widget_t *c = wfind(w->conn[ci]);
        if (!c) continue;
        path_idx[depth] = (uint8_t)ci;
        len = find_dac(c, depth + 1);
    }
    w->visiting = 0;
    return len;
}

/* Unmute one amplifier and set it to 0 dB. */
static void amp_unmute(uint8_t cad, const widget_t *w, int output, uint32_t index)
{
    uint32_t caps  = output ? w->amp_out : w->amp_in;
    uint32_t gain  = caps & 0x7F;                    /* step that is 0 dB */
    uint32_t steps = (caps >> 8) & 0x7F;
    if (gain > steps) gain = steps;
    /* A fixed amplifier ignores the gain field; if the capabilities were
     * merely misreported as empty, maximum is the safe value to send. */
    if (!steps) gain = 0x7F;
    hverb(cad, w->nid, 0x30000u | (output ? 0x8000u : 0x4000u) | 0x3000u /* L+R */
                       | ((index & 0xF) << 8) | gain);
}

static const char *dev_name(uint32_t dev)
{
    return dev == 0 ? "line out" : dev == 1 ? "speaker" : dev == 2 ? "headphone" : "output";
}

/* Route, unmute and enable the path currently in path_nid/path_idx. */
static void path_activate(uint8_t cad, int len, uint16_t fmt)
{
    widget_t *pin = wfind(path_nid[0]);
    widget_t *dac = wfind(path_nid[len - 1]);
    uint32_t  dev = (pin->cfg >> 20) & 0xF;

    kprintf("HDA:   %s:", dev_name(dev));
    for (int i = 0; i < len; i++) kprintf(" %s%02x", i ? "<- " : "", path_nid[i]);
    kprintf("\n");

    for (int i = 0; i < len - 1; i++) {
        widget_t *p = wfind(path_nid[i]), *c = wfind(path_nid[i + 1]);
        if (p->nconn > 1 && p->type != W_MIXER)
            hverb(cad, p->nid, 0x70100u | path_idx[i]);           /* connection select */
        if (p->type != W_PIN && (p->caps & WCAP_IN_AMP))
            amp_unmute(cad, p, 0, path_idx[i]);
        if (c->caps & WCAP_OUT_AMP)
            amp_unmute(cad, c, 1, 0);
    }
    if (pin->caps & WCAP_OUT_AMP) amp_unmute(cad, pin, 1, 0);

    /* pin: output enable, plus the headphone amp where there is one */
    uint32_t pinctl = 0x40;
    if ((pin->pincap & PINCAP_HP) && dev == 2) pinctl |= 0x80;
    hverb(cad, pin->nid, 0x70700u | pinctl);

    hverb(cad, dac->nid, 0x20000u | fmt);                         /* converter format */
    hverb(cad, dac->nid, 0x70600u | (STREAM_TAG << 4));           /* stream tag, channel 0 */
}

/* Set up one audio function group; returns the number of outputs enabled. */
static int afg_setup(uint8_t cad, uint8_t afg)
{
    hverb(cad, afg, 0x70500u);                                    /* power state D0 */
    mdelay(20);

    uint32_t sub = PARAM(cad, afg, 0x04);
    wid_first = (sub >> 16) & 0xFF;
    nwid      = sub & 0xFF;
    if (nwid > MAX_WIDGETS) nwid = MAX_WIDGETS;

    uint32_t afg_amp_in  = PARAM(cad, afg, 0x0D);
    uint32_t afg_amp_out = PARAM(cad, afg, 0x12);
    uint32_t afg_pcm     = PARAM(cad, afg, 0x0A);

    for (uint32_t i = 0; i < nwid; i++) {
        widget_t *w = &wid[i];
        *w = (widget_t){0};
        w->nid  = (uint8_t)(wid_first + i);
        w->caps = PARAM(cad, w->nid, 0x09);
        w->type = (w->caps >> 20) & 0xF;
        if (w->caps & WCAP_POWER) hverb(cad, w->nid, 0x70500u);
        if (w->caps & WCAP_IN_AMP)
            w->amp_in  = (w->caps & WCAP_AMP_OVR) ? PARAM(cad, w->nid, 0x0D) : afg_amp_in;
        if (w->caps & WCAP_OUT_AMP)
            w->amp_out = (w->caps & WCAP_AMP_OVR) ? PARAM(cad, w->nid, 0x12) : afg_amp_out;
        if (w->caps & WCAP_CONN_LIST) read_conn_list(cad, w);
        if (w->type == W_PIN) {
            w->pincap = PARAM(cad, w->nid, 0x0C);
            w->cfg    = hverb(cad, w->nid, 0xF1C00u);
        }
    }
    mdelay(10);                                                   /* widgets powering up */

    /* Pass 0: analogue pins the firmware describes as a connected line out,
     * speaker or headphone.  Pass 1 (only if that found nothing, e.g. the
     * firmware left the pin defaults blank): any analogue output pin. */
    int outputs = 0;
    for (int pass = 0; pass < 2 && !outputs; pass++) {
        for (uint32_t i = 0; i < nwid; i++) {
            widget_t *w = &wid[i];
            if (w->type != W_PIN || !(w->pincap & PINCAP_OUT) || (w->caps & WCAP_DIGITAL))
                continue;
            uint32_t dev = (w->cfg >> 20) & 0xF, port = w->cfg >> 30;
            if (pass == 0 && (port == 1 || dev > 2)) continue;

            int len = find_dac(w, 0);
            if (len < 2) continue;

            if (!pcm_rate) {
                /* first DAC decides the sample rate: 48 kHz unless it only does 44.1 */
                widget_t *dac = wfind(path_nid[len - 1]);
                uint32_t  pcm = (dac->caps & WCAP_FMT_OVR) ? PARAM(cad, dac->nid, 0x0A) : 0;
                if (!pcm) pcm = afg_pcm;
                pcm_rate = (!(pcm & (1u << 6)) && (pcm & (1u << 5))) ? 44100 : 48000;
            }
            /* stream format: 16-bit, 2 channels, base rate 48 or 44.1 kHz */
            path_activate(cad, len, (uint16_t)((pcm_rate == 44100 ? 0x4000 : 0) | 0x0011));
            outputs++;
        }
    }

    /* External amplifiers (laptop speakers) are switched by EAPD, and not
     * always on the pin that carries the audio: enable it everywhere. */
    if (outputs) {
        for (uint32_t i = 0; i < nwid; i++) {
            widget_t *w = &wid[i];
            if (w->type == W_PIN && (w->pincap & PINCAP_EAPD)) {
                uint32_t v = hverb(cad, w->nid, 0xF0C00u);
                hverb(cad, w->nid, 0x70C00u | (v & 0x05) | 0x02);
            }
        }
    }
    return outputs;
}

static int codec_setup(uint8_t cad)
{
    uint32_t vendor = PARAM(cad, 0, 0x00);
    uint32_t sub    = PARAM(cad, 0, 0x04);
    uint8_t  first  = (sub >> 16) & 0xFF, count = sub & 0xFF;
    int      outputs = 0;

    kprintf("HDA:  codec %u: id %08x\n", cad, vendor);
    for (uint8_t i = 0; i < count; i++) {
        if ((PARAM(cad, first + i, 0x05) & 0xFF) == 0x01)         /* audio function group */
            outputs += afg_setup(cad, first + i);
    }
    if (!outputs) kprintf("HDA:   no analogue output\n");
    return outputs;
}

/* ── Buffer descriptor list ─────────────────────────────────────────────── */
typedef struct { uint32_t addr_lo, addr_hi, len, flags; } bdl_t;

static bdl_t    __attribute__((aligned(4096))) bdl[256];
static uint32_t bdl_entries;

/* Describe pcm_buf with up to 256 page-aligned chunks.  No entry requests an
 * interrupt: the controller simply wraps from the last entry to the first. */
static void bdl_build(void)
{
    uint32_t chunk = ((pcm_bytes / 256u) + 0xFFFu + 1u) & ~0xFFFu;
    uint32_t n     = (pcm_bytes + chunk - 1) / chunk;
    if (n < 2) {                                  /* the spec requires two entries */
        chunk = (pcm_bytes / 2) & ~0x7Fu;
        n     = 2;
    }
    for (uint32_t i = 0; i < n; i++) {
        bdl[i].addr_lo = (uint32_t)pcm_buf + i * chunk;
        bdl[i].addr_hi = 0;
        bdl[i].len     = (i == n - 1) ? pcm_bytes - i * chunk : chunk;
        bdl[i].flags   = 0;
    }
    bdl_entries = n;
}

/* ── Controllers ────────────────────────────────────────────────────────── */
#define MAX_CTRL 4

static struct { uint32_t base, sd; } playing[MAX_CTRL];
static uint32_t nplaying;

static int stream_start(void)
{
    uint16_t gcap = R16(GCAP);
    uint32_t iss = (gcap >> 8) & 0xF, oss = (gcap >> 12) & 0xF, bss = (gcap >> 3) & 0x1F;
    if (!oss && !bss) { kprintf("HDA:  controller has no output streams\n"); return 0; }

    /* first output stream; if there are none, the first bidirectional one
     * (same index, as bidirectional streams follow the output streams) */
    uint32_t idx = iss;
    uint32_t sd  = 0x80 + idx * 0x20;
    uint8_t  dir = oss ? 0x00 : 0x08;

    W8(sd + SD_CTL, R8(sd + SD_CTL) & ~0x02u);                    /* stop */
    wait_reg(sd + SD_CTL, 1, 0x02, 0, 10);
    W8(sd + SD_CTL, 0x01);                                        /* enter stream reset */
    wait_reg(sd + SD_CTL, 1, 0x01, 0x01, 10);
    W8(sd + SD_CTL, 0x00);                                        /* leave stream reset */
    if (!wait_reg(sd + SD_CTL, 1, 0x01, 0, 10)) kprintf("HDA:  stream reset stuck\n");
    W8(sd + SD_STS, 0x1C);

    W32(sd + SD_BDPL, (uint32_t)bdl);
    W32(sd + SD_BDPU, 0);
    W32(sd + SD_CBL, pcm_bytes);
    W16(sd + SD_LVI, bdl_entries - 1);
    W16(sd + SD_FMT, (pcm_rate == 44100 ? 0x4000 : 0) | 0x0011);
    W8(sd + SD_CTL + 2, (STREAM_TAG << 4) | dir);

    /* Global + stream interrupt enable and IOCE: no descriptor ever raises an
     * interrupt and the line stays masked at the PIC, but VirtualBox only
     * schedules stream DMA with these set. */
    W32(INTCTL, 0x80000000u | (1u << idx));
    W8(sd + SD_CTL, 0x06);                                        /* RUN + IOCE */

    uint32_t p0 = R32(sd + SD_LPIB);
    mdelay(100);
    uint32_t p1 = R32(sd + SD_LPIB);
    kprintf("HDA:  stream %u %s (position %u -> %u)\n", idx,
            p1 != p0 ? "running" : "NOT ADVANCING", p0, p1);

    if (p1 != p0 && nplaying < MAX_CTRL) {
        playing[nplaying].base = hb;
        playing[nplaying].sd   = sd;
        nplaying++;
    }
    return 1;
}

static void controller_setup(uint32_t base)
{
    hb = base;

    /* Controller reset.  Codecs get 521 us after reset ends to announce
     * themselves; be generous. */
    W16(WAKEEN, 0);
    W16(STATESTS, 0x7FFF);
    W32(GCTL, R32(GCTL) & ~1u);
    wait_reg(GCTL, 4, 1, 0, 100);
    udelay(500);
    W32(GCTL, R32(GCTL) | 1u);
    if (!wait_reg(GCTL, 4, 1, 1, 100)) { kprintf("HDA:  controller stuck in reset\n"); return; }
    mdelay(2);
    for (int i = 0; i < 100 && !R16(STATESTS); i++) mdelay(1);
    mdelay(5);

    uint16_t codecs = R16(STATESTS) & 0x7FFF;
    kprintf("HDA:  version %u.%u, codec mask %04x\n", R8(0x03), R8(0x02), codecs);
    if (!codecs) { kprintf("HDA:  no codecs\n"); return; }
    W16(STATESTS, codecs);

    W32(INTCTL, 0);
    W32(DPLBASE, 0);                                              /* no DMA position buffer */
    W32(DPUBASE, 0);
    corb_rirb_init();

    int outputs = 0;
    verb_errors = 0;
    for (uint8_t cad = 0; cad < 15; cad++)
        if (codecs & (1u << cad)) outputs += codec_setup(cad);
    if (verb_errors) kprintf("HDA:  %u codec commands failed\n", verb_errors);
    corb_rirb_stop();                                             /* rings are reused by the next controller */

    if (!outputs) return;
    if (!pcm_buf) {
        if (!pcm_prepare(pcm_rate)) return;
        bdl_build();
    }
    stream_start();
}

/* Vendor-specific PCI setup, as done by other HDA drivers. */
static void pci_quirks(uint8_t b, uint8_t d, uint8_t f, uint32_t vd)
{
    uint16_t vendor = vd & 0xFFFF, device = vd >> 16;
    if (vendor == 0x8086) {
        /* Intel: clear TCSEL so audio uses traffic class 0 */
        pci_write8(b, d, f, 0x44, pci_read8(b, d, f, 0x44) & 0xF8);
    } else if ((vendor == 0x1002 && (device == 0x437B || device == 0x4383)) ||
               (vendor == 0x1022 && device == 0x780D)) {
        /* ATI/AMD SB4x0-SB8x0, Hudson: enable DMA snooping */
        pci_write8(b, d, f, 0x42, (pci_read8(b, d, f, 0x42) & 0xF8) | 0x02);
    } else if (vendor == 0x10DE) {
        /* NVIDIA: enable coherency bits */
        pci_write8(b, d, f, 0x4E, pci_read8(b, d, f, 0x4E) | 0x0F);
    }
}

/* ── Public API ─────────────────────────────────────────────────────────── */
void sound_init(void)
{
    uint32_t found = 0;

    for (uint32_t b = 0; b < 256; b++) {
        for (uint32_t d = 0; d < 32; d++) {
            for (uint32_t f = 0; f < 8; f++) {
                uint32_t vd = pci_read32(b, d, f, 0x00);
                if ((vd & 0xFFFF) == 0xFFFF) { if (!f) break; continue; }

                /* HD Audio class, or an Intel audio DSP device (class 0401),
                 * which exposes the same HDA registers on BAR 0 */
                uint32_t cls = pci_read32(b, d, f, 0x08) >> 16;
                if (cls == 0x0403 || (cls == 0x0401 && (vd & 0xFFFF) == 0x8086)) {
                    uint32_t bar = pci_read32(b, d, f, 0x10);
                    uint64_t phys = bar & ~0xFu;
                    if ((bar & 0x6) == 0x4) phys |= (uint64_t)pci_read32(b, d, f, 0x14) << 32;
                    kprintf("HDA: controller %04x:%04x at %02x:%02x.%u\n",
                            vd & 0xFFFF, vd >> 16, b, d, f);
                    found++;
                    if ((bar & 1) || !phys) {
                        kprintf("HDA:  no memory BAR assigned\n");
                    } else {
                        /* memory space + bus mastering */
                        pci_write16(b, d, f, 0x04, pci_read16(b, d, f, 0x04) | 0x06);
                        pci_quirks(b, d, f, vd);
                        void *regs = map_phys(phys, 0x4000, 1);
                        if (regs) controller_setup((uint32_t)regs);
                        else      kprintf("HDA:  registers unreachable\n");
                    }
                }
                if (!f && !(pci_read8(b, d, f, 0x0E) & 0x80)) break;        /* single-function */
            }
        }
    }

    if (!found)         kprintf("HDA: no controller found\n");
    else if (!nplaying) kprintf("HDA: nothing is playing\n");
    else                kprintf("HDA: playing on %u controller(s)\n", nplaying);
}

/* Called from the idle loop; only logs when playback wraps around. */
void sound_poll(void)
{
    static uint32_t prev;
    if (!nplaying) return;
    uint32_t lpib = *(volatile uint32_t *)(playing[0].base + playing[0].sd + SD_LPIB);
    if (lpib < prev) kprintf("HDA: audio looped\n");
    prev = lpib;
}
