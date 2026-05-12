#include <stdint.h>
#include "io.h"
#include "sound.h"

extern uint8_t _binary_audio_wav_start[];
extern uint8_t _binary_audio_wav_end[];

/* ── WAV parsing ────────────────────────────────────────────────────────────── */
#define RD16(p) ((uint16_t)((p)[0]|((uint16_t)(p)[1]<<8)))
#define RD32(p) ((uint32_t)((p)[0]|((uint32_t)(p)[1]<<8)|((uint32_t)(p)[2]<<16)|((uint32_t)(p)[3]<<24)))

typedef struct { uint32_t rate; uint16_t ch, bits; const uint8_t *data; uint32_t size; } wav_t;

static int wav_parse(const uint8_t *buf, uint32_t len, wav_t *w)
{
    if (len < 44) return 0;
    if (RD32(buf) != 0x46464952u || RD32(buf+8) != 0x45564157u) return 0;
    int got_fmt = 0, got_data = 0;
    uint32_t pos = 12;
    while (pos + 8 <= len) {
        uint32_t id  = RD32(buf+pos);
        uint32_t csz = RD32(buf+pos+4);
        pos += 8;
        if (id == 0x20746D66u && csz >= 16) {
            w->ch   = RD16(buf+pos+2);
            w->rate = RD32(buf+pos+4);
            w->bits = RD16(buf+pos+14);
            got_fmt = 1;
        } else if (id == 0x61746164u) {
            w->data = buf + pos;
            w->size = csz;
            got_data = 1;
        }
        if (got_fmt && got_data) return 1;
        pos += csz + (csz & 1);
    }
    return 0;
}

/* ── PCI config space (full bus/dev/fn scan) ────────────────────────────────── */
static uint32_t pcir(uint8_t b, uint8_t d, uint8_t f, uint8_t o) {
    outl(0xCF8, 0x80000000u|((uint32_t)b<<16)|((uint32_t)d<<11)|((uint32_t)f<<8)|(o&0xFCu));
    return inl(0xCFC);
}
static void pciw(uint8_t b, uint8_t d, uint8_t f, uint8_t o, uint32_t v) {
    outl(0xCF8, 0x80000000u|((uint32_t)b<<16)|((uint32_t)d<<11)|((uint32_t)f<<8)|(o&0xFCu));
    outl(0xCFC, v);
}

/* Returns MMIO BAR0 of first HDA controller (PCI class 0x040300), 0 if none */
static uint32_t hda_pci_find(void)
{
    for (uint8_t b = 0; b < 8; b++) {
        for (uint8_t d = 0; d < 32; d++) {
            for (uint8_t f = 0; f < 8; f++) {
                uint32_t vd = pcir(b,d,f,0);
                if ((vd & 0xFFFFu) == 0xFFFFu) { if (!f) break; continue; }
                if ((pcir(b,d,f,8) >> 8) == 0x040300u) {
                    serial_puts("HDA: PCI "); serial_hex(vd); serial_puts("\n");
                    pciw(b,d,f,4, pcir(b,d,f,4)|0x06u); /* bus master + mem space */
                    return pcir(b,d,f,0x10) & ~0xFu;
                }
                if (!f && !((pcir(b,d,f,0x0C)>>16)&0x80u)) break;
            }
        }
    }
    return 0;
}

/* ── HDA MMIO ───────────────────────────────────────────────────────────────── */
static uint32_t hda_base;

#define HR8(r)    (*(volatile uint8_t  *)(hda_base+(r)))
#define HR16(r)   (*(volatile uint16_t *)(hda_base+(r)))
#define HR32(r)   (*(volatile uint32_t *)(hda_base+(r)))
#define HW8(r,v)  (*(volatile uint8_t  *)(hda_base+(r)) = (uint8_t)(v))
#define HW16(r,v) (*(volatile uint16_t *)(hda_base+(r)) = (uint16_t)(v))
#define HW32(r,v) (*(volatile uint32_t *)(hda_base+(r)) = (uint32_t)(v))

#define HDA_GCAP      0x00u
#define HDA_GCTL      0x08u
#define HDA_STATESTS  0x0Eu
#define HDA_INTCTL    0x20u
#define HDA_CORBLBASE 0x40u
#define HDA_CORBUBASE 0x44u
#define HDA_CORBWP    0x48u
#define HDA_CORBRP    0x4Au
#define HDA_CORBCTL   0x4Cu
#define HDA_CORBSIZE  0x4Eu
#define HDA_RIRBLBASE 0x50u
#define HDA_RIRBUBASE 0x54u
#define HDA_RIRBWP    0x58u
#define HDA_RINTCNT   0x5Au
#define HDA_RIRBCTL   0x5Cu
#define HDA_RIRBSIZE  0x5Eu
#define HDA_DPLBASE   0x70u

/* ── CORB / RIRB ────────────────────────────────────────────────────────────── */
static uint32_t __attribute__((aligned(128))) corb[256];
typedef struct { uint32_t resp, resp_ex; } rirb_t;
static rirb_t   __attribute__((aligned(128))) rirb[256];

static uint8_t corb_wp;
static uint8_t rirb_rp;

static void hda_delay(uint32_t n) { for (volatile uint32_t i = 0; i < n; i++) {} }

static void corb_rirb_init(void)
{
    HW8(HDA_CORBCTL, 0); HW8(HDA_RIRBCTL, 0);
    hda_delay(10000);

    HW8(HDA_CORBSIZE, 0x02);
    HW32(HDA_CORBLBASE, (uint32_t)corb); HW32(HDA_CORBUBASE, 0);
    HW16(HDA_CORBRP, 0x8000);
    while (!(HR16(HDA_CORBRP) & 0x8000u)) {}
    HW16(HDA_CORBRP, 0x0000);
    HW16(HDA_CORBWP, 0);
    corb_wp = 0;

    HW8(HDA_RIRBSIZE, 0x02);
    HW32(HDA_RIRBLBASE, (uint32_t)rirb); HW32(HDA_RIRBUBASE, 0);
    HW16(HDA_RIRBWP, 0x8000);  /* RIRBWPRST */
    HW16(HDA_RINTCNT, 0x00FFu);
    rirb_rp = 0;

    HW8(HDA_CORBCTL, 0x02);  /* CORBRUN */
    HW8(HDA_RIRBCTL, 0x02);  /* RIRBRUN */
}

/* Send one codec verb (codec 0), return response */
static uint32_t hverb(uint8_t nid, uint32_t v)
{
    corb_wp = (corb_wp + 1) & 0xFFu;
    corb[corb_wp] = ((uint32_t)nid << 20) | (v & 0xFFFFFu);
    HW16(HDA_CORBWP, corb_wp);
    for (int i = 0; i < 1000000; i++) {
        if ((HR16(HDA_RIRBWP) & 0xFFu) != rirb_rp) {
            rirb_rp = (rirb_rp + 1) & 0xFFu;
            return rirb[rirb_rp].resp;
        }
    }
    serial_puts("HDA: verb timeout nid="); serial_hex(nid); serial_puts("\n");
    return 0xFFFFFFFFu;
}

#define GET_PARAM(nid, p)   hverb(nid, 0xF0000u|(p))
#define GET_CONN(nid, off)  hverb(nid, 0xF0200u|(off))
#define GET_CFG(nid)        hverb(nid, 0xF1C00u)
#define SET_POWER(nid, s)   hverb(nid, 0x70500u|(s))
#define SET_STCH(nid, v)    hverb(nid, 0x70600u|(v))
#define SET_FMT(nid, f)     hverb(nid, 0x20000u|(f))
#define SET_AMP(nid, v)     hverb(nid, 0x30000u|(v))
#define SET_PIN(nid, v)     hverb(nid, 0x70700u|(v))
#define SET_EAPD(nid, v)    hverb(nid, 0x70C00u|(v))
#define SET_CSEL(nid, i)    hverb(nid, 0x70100u|(i))

/* ── HDA stream format word ─────────────────────────────────────────────────── */
static uint16_t hda_fmt(uint32_t rate, uint16_t bits, uint16_t ch)
{
    static const uint32_t fam441[] = {44100,88200,176400,22050,11025,0};
    uint16_t base = 0;
    for (int i = 0; fam441[i]; i++) if (fam441[i] == rate) { base = 1; break; }
    uint32_t base_rate = base ? 44100u : 48000u;
    uint16_t mult = 0, div = 0;
    for (uint16_t m = 0; m < 4 && !div; m++) {
        for (uint16_t dd = 0; dd < 8; dd++) {
            if (base_rate * (uint32_t)(m+1) / (uint32_t)(dd+1) == rate) {
                mult = m; div = dd; break;
            }
        }
    }
    uint16_t bfield = (bits==8)?0:(bits==16)?1:(bits==20)?2:(bits==24)?3:4;
    return (uint16_t)((base<<14)|(mult<<11)|(div<<8)|(bfield<<4)|((ch-1)&0xF));
}

/* ── Codec widget setup ─────────────────────────────────────────────────────── */
static void codec_setup(uint16_t fmt)
{
    /* Find Audio Function Group (type 0x01) */
    uint32_t nc  = GET_PARAM(0, 0x04);
    uint8_t  fs  = (nc >> 16) & 0xFF, fc = nc & 0xFF;
    uint8_t  afg = 0;
    for (uint8_t i = 0; i < fc; i++) {
        if ((GET_PARAM(fs+i, 0x05) & 0xFF) == 0x01) { afg = fs+i; break; }
    }
    if (!afg) { serial_puts("HDA: no AFG\n"); return; }
    serial_puts("HDA: AFG="); serial_hex(afg); serial_puts("\n");

    uint32_t wc  = GET_PARAM(afg, 0x04);
    uint8_t  ws  = (wc >> 16) & 0xFF, wn = wc & 0xFF;
    serial_puts("HDA: wids start="); serial_hex(ws);
    serial_puts(" n="); serial_hex(wn); serial_puts("\n");

    /* Collect all DAC nodes */
    uint8_t dacs[8]; uint8_t ndac = 0;
    /* Collect candidate output pins: conn!=None, dev<=2 */
    uint8_t  pins[8]; uint32_t ppri[8]; uint8_t npin = 0;

    for (uint8_t i = 0; i < wn; i++) {
        uint8_t  nid  = ws + i;
        uint32_t cap  = GET_PARAM(nid, 0x09);
        uint8_t  type = (cap >> 20) & 0xF;
        if (type == 0 && ndac < 8) dacs[ndac++] = nid;
        if (type == 4) {
            uint32_t cfg  = GET_CFG(nid);
            uint32_t dev  = (cfg >> 20) & 0xF;
            uint32_t conn = (cfg >> 30) & 0x3;
            serial_puts("HDA: pin nid="); serial_hex(nid);
            serial_puts(" cfg="); serial_hex(cfg); serial_puts("\n");
            if (conn != 0x1 && dev <= 2 && npin < 8) {
                pins[npin] = nid; ppri[npin] = dev; npin++;
            }
        }
    }

    /* Sort candidate pins by priority (insertion sort, small array) */
    for (uint8_t i = 1; i < npin; i++) {
        uint8_t pn = pins[i]; uint32_t pr = ppri[i]; uint8_t j = i;
        while (j > 0 && ppri[j-1] > pr) { pins[j]=pins[j-1]; ppri[j]=ppri[j-1]; j--; }
        pins[j]=pn; ppri[j]=pr;
    }

    /* For each candidate pin (best priority first), find its DAC by walking
     * connection list up to 1 hop through mixers/selectors. */
    uint8_t dac = 0, pin = 0, pin_csel = 0;
    for (uint8_t pi = 0; pi < npin && !dac; pi++) {
        uint8_t pnid = pins[pi];
        uint32_t cl  = GET_PARAM(pnid, 0x0E);
        uint8_t  cln = cl & 0x7F;
        for (uint8_t ci = 0; ci < cln && !dac; ci++) {
            uint32_t w   = GET_CONN(pnid, ci & ~3u);
            uint8_t  cnid = (w >> ((ci & 3) * 8)) & 0xFF;
            serial_puts("HDA: pin "); serial_hex(pnid);
            serial_puts(" conn["); serial_hex(ci);
            serial_puts("]="); serial_hex(cnid); serial_puts("\n");
            /* Direct DAC connection? */
            for (uint8_t d = 0; d < ndac; d++) {
                if (dacs[d] == cnid) { dac=cnid; pin=pnid; pin_csel=ci; break; }
            }
            if (dac) break;
            /* One hop through mixer/selector? */
            uint8_t ctype = (GET_PARAM(cnid, 0x09) >> 20) & 0xF;
            if (ctype == 2 || ctype == 3) {
                uint32_t mcl  = GET_PARAM(cnid, 0x0E);
                uint8_t  mcln = mcl & 0x7F;
                for (uint8_t mci = 0; mci < mcln && !dac; mci++) {
                    uint32_t mw   = GET_CONN(cnid, mci & ~3u);
                    uint8_t  mnid = (mw >> ((mci & 3) * 8)) & 0xFF;
                    for (uint8_t d = 0; d < ndac; d++) {
                        if (dacs[d] == mnid) { dac=mnid; pin=pnid; pin_csel=ci; break; }
                    }
                }
            }
        }
    }

    if (!dac) { serial_puts("HDA: no DAC path\n"); return; }
    if (!pin) { serial_puts("HDA: no output pin\n"); return; }
    serial_puts("HDA: DAC="); serial_hex(dac);
    serial_puts(" PIN="); serial_hex(pin); serial_puts("\n");
    serial_puts("HDA: dac_cap="); serial_hex(GET_PARAM(dac, 0x09)); serial_puts("\n");
    serial_puts("HDA: dac_rates="); serial_hex(GET_PARAM(dac, 0x0F)); serial_puts("\n");
    serial_puts("HDA: afg_rates="); serial_hex(GET_PARAM(afg, 0x0F)); serial_puts("\n");

    /* Collect all other output pins and their DACs — configure them all.
     * VirtualBox may route from HP_Out (0x0A) rather than Speaker pins. */
    uint8_t xdac[8], xpin[8], xcsel[8]; uint8_t nx = 0;
    for (uint8_t pi = 0; pi < npin && nx < 8; pi++) {
        uint8_t pnid = pins[pi];
        if (pnid == pin) continue;
        uint32_t cl = GET_PARAM(pnid, 0x0E);
        uint8_t  cln = cl & 0x7F;
        uint8_t  found_dac = 0, found_csel = 0;
        for (uint8_t ci = 0; ci < cln && !found_dac; ci++) {
            uint32_t w    = GET_CONN(pnid, ci & ~3u);
            uint8_t  cnid = (w >> ((ci & 3) * 8)) & 0xFF;
            for (uint8_t d = 0; d < ndac; d++)
                if (dacs[d] == cnid) { found_dac=cnid; found_csel=ci; break; }
            if (!found_dac) {
                uint8_t ct = (GET_PARAM(cnid, 0x09) >> 20) & 0xF;
                if (ct == 2 || ct == 3) {
                    uint8_t mcln = GET_PARAM(cnid, 0x0E) & 0x7F;
                    for (uint8_t mci = 0; mci < mcln && !found_dac; mci++) {
                        uint32_t mw   = GET_CONN(cnid, mci & ~3u);
                        uint8_t  mnid = (mw >> ((mci & 3) * 8)) & 0xFF;
                        for (uint8_t d = 0; d < ndac; d++)
                            if (dacs[d] == mnid) { found_dac=mnid; found_csel=ci; break; }
                    }
                }
            }
        }
        if (found_dac) {
            serial_puts("HDA: extra DAC="); serial_hex(found_dac);
            serial_puts(" PIN="); serial_hex(pnid); serial_puts("\n");
            xdac[nx]=found_dac; xpin[nx]=pnid; xcsel[nx]=found_csel; nx++;
        }
    }

    /* Power on */
    SET_POWER(afg, 0);
    hda_delay(100000);
    for (uint8_t i = 0; i < wn; i++) SET_POWER(ws+i, 0);
    hda_delay(100000);

    /* Unmute AFG-level master amp (present on some codecs, muted at reset) */
    {
        uint32_t afg_acap = GET_PARAM(afg, 0x09);
        serial_puts("HDA: afg_acap="); serial_hex(afg_acap); serial_puts("\n");
        if (afg_acap & (1u<<1)) SET_AMP(afg, 0xB07Fu);
        if (afg_acap & (1u<<2)) SET_AMP(afg, 0x7000u | 0x7Fu);
    }

    /* Unmute all output and input amps on all widgets */
    for (uint8_t i = 0; i < wn; i++) {
        uint8_t  nid = ws + i;
        uint32_t cap = GET_PARAM(nid, 0x09);
        if (cap & (1u<<1)) SET_AMP(nid, 0xB07Fu);  /* output: L+R, unmute, max */
        if (cap & (1u<<2)) {                        /* input: unmute every index */
            uint8_t clen = GET_PARAM(nid, 0x0E) & 0x7F;
            if (!clen) clen = 1;
            for (uint8_t ci = 0; ci < clen; ci++)
                SET_AMP(nid, 0x7000u | ((uint32_t)ci << 8) | 0x7Fu);
        }
    }

    /* Configure primary DAC + pin */
    SET_STCH(dac, 0x10);   /* stream tag=1, channel=0 */
    SET_FMT(dac, fmt);
    if (GET_PARAM(pin, 0x0C) & (1u<<16)) SET_EAPD(pin, 0x02);
    { uint32_t p_cfg = GET_CFG(pin); SET_PIN(pin, (((p_cfg>>20)&0xF)==2) ? 0xC0u : 0x40u); }
    if ((GET_PARAM(pin, 0x0E) & 0x7F) > 1) SET_CSEL(pin, pin_csel);

    /* Configure all extra output pins/DACs (same stream tag) */
    for (uint8_t xi = 0; xi < nx; xi++) {
        SET_STCH(xdac[xi], 0x10);
        SET_FMT(xdac[xi], fmt);
        if (GET_PARAM(xpin[xi], 0x0C) & (1u<<16)) SET_EAPD(xpin[xi], 0x02);
        { uint32_t x_cfg = GET_CFG(xpin[xi]); SET_PIN(xpin[xi], (((x_cfg>>20)&0xF)==2) ? 0xC0u : 0x40u); }
        if ((GET_PARAM(xpin[xi], 0x0E) & 0x7F) > 1) SET_CSEL(xpin[xi], xcsel[xi]);
    }
}

/* ── BDL ────────────────────────────────────────────────────────────────────── */
typedef struct __attribute__((packed)) { uint32_t addr_lo, addr_hi, len, ioc; } bdl_t;
static bdl_t __attribute__((aligned(128))) bdl[256];

/* Stream descriptor register offsets (relative to stream base) */
#define SD_CTL  0x00u
#define SD_STS  0x03u
#define SD_CBL  0x08u
#define SD_LVI  0x0Cu
#define SD_FMT  0x12u
#define SD_BDPL 0x18u
#define SD_BDPU 0x1Cu

/* ── Live state (for sound_poll) ────────────────────────────────────────────── */
static uint32_t s_sd_off;
static uint32_t s_prev_lpib;

/* ── Public API ─────────────────────────────────────────────────────────────── */

void sb16_irq_handler(void) { outb(0x20, 0x20); }  /* no-op: boot.asm compat */

/* BDL covers entire song in 256 large entries — no in-place updates needed.
 * Hardware loops entry 255 → 0 automatically for gapless playback. */
void sound_poll(void)
{
    if (!s_sd_off) return;
    uint32_t lpib = HR32(s_sd_off + 0x04u);
    if (lpib < s_prev_lpib)
        serial_puts("HDA: song loop\n");
    s_prev_lpib = lpib;
}

void sound_init(void)
{
    uint32_t wav_len = (uint32_t)(_binary_audio_wav_end - _binary_audio_wav_start);
    wav_t w;
    if (!wav_parse(_binary_audio_wav_start, wav_len, &w)) {
        serial_puts("HDA: wav parse failed\n"); return;
    }
    serial_puts("HDA: wav rate="); serial_hex(w.rate);
    serial_puts(" ch="); serial_hex(w.ch);
    serial_puts(" bits="); serial_hex(w.bits); serial_puts("\n");

    uint32_t bar0 = hda_pci_find();
    if (!bar0) { serial_puts("HDA: controller not found\n"); return; }
    hda_base = bar0;
    serial_puts("HDA: bar0="); serial_hex(bar0); serial_puts("\n");

    /* Controller reset: GCTL.CRST=0 then =1 */
    HW32(HDA_GCTL, 0);
    hda_delay(50000);
    HW32(HDA_GCTL, 1);
    for (int i = 0; i < 1000000; i++) if (HR32(HDA_GCTL) & 1u) break;
    hda_delay(200000);  /* codec link settle time */

    uint16_t statests = HR16(HDA_STATESTS);
    serial_puts("HDA: STATESTS="); serial_hex(statests); serial_puts("\n");
    if (!statests) { serial_puts("HDA: no codecs\n"); return; }
    HW16(HDA_STATESTS, statests);  /* clear */

    HW32(HDA_DPLBASE, 0);  /* disable DMA position buffer */

    corb_rirb_init();
    serial_puts("HDA: CORB/RIRB ready\n");

    uint16_t fmt = hda_fmt(w.rate, w.bits, w.ch);
    serial_puts("HDA: fmt="); serial_hex(fmt); serial_puts("\n");

    codec_setup(fmt);

    /* Output stream descriptor: base = 0x80 + ISS*0x20 */
    uint16_t gcap = HR16(HDA_GCAP);
    uint8_t  iss  = (gcap >> 8) & 0xFu;
    uint32_t sd   = 0x80u + (uint32_t)iss * 0x20u;
    serial_puts("HDA: gcap="); serial_hex(gcap);
    serial_puts(" iss="); serial_hex(iss);
    serial_puts(" sd="); serial_hex(sd); serial_puts("\n");

    /* Print DAC capabilities and supported rates for diagnostics */
    /* codec_setup already found dac — re-read from AFG for now via direct verb */
    serial_puts("HDA: pcm_addr="); serial_hex((uint32_t)w.data);
    serial_puts(" align="); serial_hex((uint32_t)w.data & 0x7Fu); serial_puts("\n");
    serial_puts("HDA: pcm_size="); serial_hex(w.size); serial_puts("\n");

    /* Align PCM start to 128-byte boundary (HDA DMA spec requirement) */
    uint32_t pcm_phys = (uint32_t)w.data;
    uint32_t skip     = (0x80u - (pcm_phys & 0x7Fu)) & 0x7Fu;
    pcm_phys         += skip;
    uint32_t pcm_size = (w.size > skip) ? (w.size - skip) & ~1u : 0u;
    if (!pcm_size) { serial_puts("HDA: pcm too small after align\n"); return; }
    serial_puts("HDA: pcm_aligned="); serial_hex(pcm_phys);
    serial_puts(" size="); serial_hex(pcm_size); serial_puts("\n");

    /* Stream reset */
    HW8(sd + SD_CTL, HR8(sd + SD_CTL) | 0x01u);  /* SRST=1 */
    for (int i = 0; i < 100000; i++) if (HR8(sd+SD_CTL) & 0x01u) break;
    HW8(sd + SD_CTL, HR8(sd + SD_CTL) & ~0x01u); /* SRST=0 */
    for (int i = 0; i < 100000; i++) if (!(HR8(sd+SD_CTL) & 0x01u)) break;
    HW8(sd + SD_STS, 0x1Cu);  /* clear status */
    serial_puts("HDA: fifos="); serial_hex(HR16(sd + 0x10)); serial_puts("\n");

    /* BDL: 256 entries covering the entire song.
     * entry_size = floor(pcm_size/256) rounded down to DWORD — covers all but
     * the last ≤512 bytes (~12 ms).  No in-place updates ever needed; hardware
     * loops entry 255→0 automatically.  IOC=0 everywhere avoids VirtualBox's
     * IOC-offset timer period computation that clamps to 3 Hz. */
    uint32_t entry_size = (pcm_size / 256u) & ~3u;
    if (!entry_size) { serial_puts("HDA: pcm too small\n"); return; }
    uint32_t nent = 256u;
    uint32_t cbl  = nent * entry_size;
    for (uint32_t i = 0; i < nent; i++) {
        bdl[i].addr_lo = pcm_phys + i * entry_size;
        bdl[i].addr_hi = 0;
        bdl[i].len     = entry_size;
        bdl[i].ioc     = 0;
    }
    serial_puts("HDA: bdl="); serial_hex((uint32_t)bdl);
    serial_puts(" nent="); serial_hex(nent);
    serial_puts(" esz="); serial_hex(entry_size); serial_puts("\n");

    HW32(sd + SD_BDPL, (uint32_t)bdl);
    HW32(sd + SD_BDPU, 0);
    HW32(sd + SD_CBL,  cbl);
    HW16(sd + SD_LVI,  (uint16_t)(nent - 1u));
    HW16(sd + SD_FMT,  fmt);

    /* Set stream tag=1 (bits [23:20] of CTL = byte 2 bits [7:4]) */
    HW8(sd + SD_CTL + 2, 0x10u);
    /* RUN + IOCE (some VirtualBox versions require IOCE to start DMA timer) */
    HW8(sd + SD_CTL, 0x06u);

    /* Save state for sound_poll() */
    s_sd_off    = sd;
    s_prev_lpib = 0u;

    /* Enable GIE + output stream 0 interrupt in INTCTL (needed by some emulators) */
    HW32(HDA_INTCTL, 0xC0000000u | (1u << iss));

    hda_delay(200000);
    serial_puts("HDA: lpib1="); serial_hex(HR32(sd + 0x04)); serial_puts("\n");
    hda_delay(500000);
    serial_puts("HDA: lpib2="); serial_hex(HR32(sd + 0x04)); serial_puts("\n");
    serial_puts("HDA: sd_ctl32="); serial_hex(HR32(sd+SD_CTL));
    serial_puts(" sd_fmt="); serial_hex(HR16(sd+SD_FMT));
    serial_puts(" sd_sts="); serial_hex(HR8(sd+SD_STS)); serial_puts("\n");
    serial_puts("HDA: stream started\n");
}
