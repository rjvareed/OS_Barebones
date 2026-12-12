/* Linear framebuffer output.
 *
 * The framebuffer normally comes from the bootloader: the multiboot header
 * asks GRUB for a graphics mode, and GRUB sets one with whatever the machine
 * has (VBE on BIOS, GOP on UEFI) and describes it in the multiboot info.
 * That is the only path that works on real hardware.  On recent UEFI
 * machines the framebuffer is often above 4 GiB; map_phys() handles that.
 *
 * If the loader gave us no framebuffer (e.g. `qemu -kernel`, which ignores
 * the video request), fall back to programming the Bochs VBE ports that
 * QEMU and VirtualBox emulate. */
#include "io.h"
#include "kernel.h"

static struct {
    uint8_t *addr;
    uint32_t pitch, width, height;
    uint8_t  bytes;                         /* bytes per pixel: 2, 3 or 4 */
    uint8_t  rpos, rsize, gpos, gsize, bpos, bsize;
} fb;

uint32_t video_width(void)  { return fb.addr ? fb.width  : 0; }
uint32_t video_height(void) { return fb.addr ? fb.height : 0; }

/* ── Pixel helpers ──────────────────────────────────────────────────────── */
static inline uint32_t chan(uint8_t v, uint8_t pos, uint8_t size)
{
    uint32_t c = (size >= 8) ? (uint32_t)v << (size - 8) : (uint32_t)v >> (8 - size);
    return c << pos;
}

static inline uint32_t pack(uint8_t r, uint8_t g, uint8_t b)
{
    return chan(r, fb.rpos, fb.rsize) | chan(g, fb.gpos, fb.gsize)
         | chan(b, fb.bpos, fb.bsize);
}

static inline void put(uint8_t *p, uint32_t px)
{
    switch (fb.bytes) {
    case 4: *(uint32_t *)p = px; break;
    case 3: p[0] = (uint8_t)px; p[1] = (uint8_t)(px >> 8); p[2] = (uint8_t)(px >> 16); break;
    case 2: *(uint16_t *)p = (uint16_t)px; break;
    }
}

void video_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                     uint8_t r, uint8_t g, uint8_t b)
{
    if (!fb.addr || x >= fb.width || y >= fb.height) return;
    if (w > fb.width  - x) w = fb.width  - x;
    if (h > fb.height - y) h = fb.height - y;
    uint32_t px = pack(r, g, b);
    for (uint32_t j = 0; j < h; j++) {
        uint8_t *p = fb.addr + (y + j) * fb.pitch + x * fb.bytes;
        for (uint32_t i = 0; i < w; i++, p += fb.bytes) put(p, px);
    }
}

void video_clear(void)
{
    video_fill_rect(0, 0, fb.width, fb.height, 0, 0, 0);
}

/* ── BMP ────────────────────────────────────────────────────────────────── */
#define RD16(p) ((uint32_t)(p)[0] | ((uint32_t)(p)[1] << 8))
#define RD32(p) (RD16(p) | ((uint32_t)(p)[2] << 16) | ((uint32_t)(p)[3] << 24))

/* Draw an uncompressed 24/32-bit BMP centred on screen, enlarged by the
 * biggest whole-number factor that still fits. */
void video_draw_bmp(const uint8_t *bmp, uint32_t len)
{
    if (!fb.addr) return;
    if (len < 54 || bmp[0] != 'B' || bmp[1] != 'M') { kprintf("BMP: bad header\n"); return; }

    uint32_t px_off = RD32(bmp + 10);
    int32_t  iw     = (int32_t)RD32(bmp + 18);
    int32_t  ih     = (int32_t)RD32(bmp + 22);
    uint32_t bpp    = RD16(bmp + 28);
    uint32_t comp   = RD32(bmp + 30);

    int top_down = ih < 0;
    if (top_down) ih = -ih;
    /* compression 3 (bitfields) is accepted for 32-bit files, assuming the
     * standard BGRA layout */
    if (iw <= 0 || ih <= 0 || iw > 16384 || ih > 16384 ||
        (bpp != 24 && bpp != 32) || !(comp == 0 || (comp == 3 && bpp == 32))) {
        kprintf("BMP: unsupported (%dx%d %u bpp, compression %u)\n", iw, ih, bpp, comp);
        return;
    }

    uint32_t sbytes = bpp / 8;
    uint32_t stride = ((uint32_t)iw * sbytes + 3u) & ~3u;
    if (px_off > len || stride * (uint32_t)ih > len - px_off) {
        kprintf("BMP: truncated\n");
        return;
    }

    uint32_t scale = fb.width / (uint32_t)iw;
    if (fb.height / (uint32_t)ih < scale) scale = fb.height / (uint32_t)ih;
    if (scale < 1) scale = 1;

    /* visible part of the source image (cropped if larger than the screen) */
    uint32_t vw = (uint32_t)iw * scale <= fb.width  ? (uint32_t)iw : fb.width  / scale;
    uint32_t vh = (uint32_t)ih * scale <= fb.height ? (uint32_t)ih : fb.height / scale;
    uint32_t ox = (fb.width  - vw * scale) / 2;
    uint32_t oy = (fb.height - vh * scale) / 2;
    uint32_t sx0 = ((uint32_t)iw - vw) / 2;
    uint32_t sy0 = ((uint32_t)ih - vh) / 2;

    for (uint32_t y = 0; y < vh; y++) {
        uint32_t       sy  = sy0 + y;
        uint32_t       row = top_down ? sy : (uint32_t)ih - 1 - sy;
        const uint8_t *src = bmp + px_off + row * stride + sx0 * sbytes;
        for (uint32_t r = 0; r < scale; r++) {
            uint8_t       *dst = fb.addr + (oy + y * scale + r) * fb.pitch + ox * fb.bytes;
            const uint8_t *s   = src;
            for (uint32_t x = 0; x < vw; x++, s += sbytes) {
                uint32_t px = pack(s[2], s[1], s[0]);
                for (uint32_t k = 0; k < scale; k++, dst += fb.bytes) put(dst, px);
            }
        }
    }
}

/* ── Bochs VBE fallback (QEMU -vga std, VirtualBox) ─────────────────────── */
#define VBE_INDEX 0x01CE
#define VBE_DATA  0x01CF

static void vbe_write(uint16_t idx, uint16_t val)
{
    outw(VBE_INDEX, idx);
    outw(VBE_DATA, val);
}

static int bochs_vbe_init(uint16_t w, uint16_t h)
{
    outw(VBE_INDEX, 0);
    uint16_t id = inw(VBE_DATA);
    if (id < 0xB0C0 || id > 0xB0CF) return 0;

    /* Find the adapter's framebuffer BAR: a known Bochs-compatible device,
     * else the first VGA-class device on bus 0. */
    uint32_t bar = 0;
    for (int pass = 0; pass < 2 && !bar; pass++) {
        for (uint8_t d = 0; d < 32 && !bar; d++) {
            uint32_t vd = pci_read32(0, d, 0, 0x00);
            if ((vd & 0xFFFF) == 0xFFFF) continue;
            int known = (vd == 0x11111234u || vd == 0xBEEF80EEu);
            int vga   = (pci_read32(0, d, 0, 0x08) >> 16) == 0x0300u;
            if (pass == 0 ? !known : !vga) continue;
            uint32_t b = pci_read32(0, d, 0, 0x10);
            if ((b & 1) || !(b & ~0xFu)) continue;          /* I/O or unassigned */
            pci_write16(0, d, 0, 0x04, pci_read16(0, d, 0, 0x04) | 0x2);
            bar = b & ~0xFu;
        }
    }
    if (!bar) return 0;

    vbe_write(4, 0x00);                 /* disable while reprogramming */
    vbe_write(1, w);
    vbe_write(2, h);
    vbe_write(3, 32);
    vbe_write(6, w);                    /* virtual width */
    vbe_write(7, h);                    /* virtual height */
    vbe_write(8, 0);                    /* x offset */
    vbe_write(9, 0);                    /* y offset */
    vbe_write(4, 0x41);                 /* enable + linear framebuffer */

    fb.addr   = (uint8_t *)bar;
    fb.pitch  = (uint32_t)w * 4;
    fb.width  = w;
    fb.height = h;
    fb.bytes  = 4;
    fb.rpos = 16; fb.gpos = 8; fb.bpos = 0;
    fb.rsize = fb.gsize = fb.bsize = 8;
    return 1;
}

/* ── Init ───────────────────────────────────────────────────────────────── */
int video_init(const mb_info_t *mbi)
{
    if (mbi && (mbi->flags & MB_INFO_FB)) {
        /* Copy everything out first: mapping a high framebuffer may reuse
         * the address range the multiboot info lives in. */
        const mb_info_t m = *mbi;
        uint32_t bytes = ((uint32_t)m.fb_bpp + 7) / 8;
        kprintf("VID: loader fb %ux%u %ubpp type %u at %08x%08x pitch %u\n",
                m.fb_width, m.fb_height, m.fb_bpp, m.fb_type,
                (uint32_t)(m.fb_addr >> 32), (uint32_t)m.fb_addr, m.fb_pitch);
        if (m.fb_type != 1) {
            kprintf("VID: not a direct-colour mode\n");
        } else if (bytes < 2 || bytes > 4 || !m.fb_width || !m.fb_height ||
                   m.fb_width > 16384 || m.fb_height > 16384 ||
                   m.fb_pitch < m.fb_width * bytes || m.fb_pitch > 0x20000) {
            kprintf("VID: unsupported mode\n");
        } else if (!(fb.addr = map_phys(m.fb_addr, m.fb_pitch * m.fb_height, 0))) {
            kprintf("VID: framebuffer unreachable\n");
        } else {
            fb.pitch  = m.fb_pitch;
            fb.width  = m.fb_width;
            fb.height = m.fb_height;
            fb.bytes  = (uint8_t)bytes;
            fb.rpos = m.fb_red_pos;     fb.rsize = m.fb_red_size;
            fb.gpos = m.fb_green_pos;   fb.gsize = m.fb_green_size;
            fb.bpos = m.fb_blue_pos;    fb.bsize = m.fb_blue_size;
            if (!fb.rsize || !fb.gsize || !fb.bsize) {      /* loader left them blank */
                if (bytes == 2) { fb.rpos = 11; fb.rsize = 5; fb.gpos = 5; fb.gsize = 6; fb.bpos = 0; fb.bsize = 5; }
                else            { fb.rpos = 16; fb.gpos = 8; fb.bpos = 0; fb.rsize = fb.gsize = fb.bsize = 8; }
            }
            return 1;
        }
    }

    if (bochs_vbe_init(800, 600)) {
        kprintf("VID: Bochs VBE 800x600x32 at %08x\n", (uint32_t)fb.addr);
        return 1;
    }
    kprintf("VID: no framebuffer available\n");
    return 0;
}

/* Last resort when there is no framebuffer at all: legacy VGA text memory.
 * Harmless (but invisible) on machines without VGA text mode. */
void vga_text_puts(const char *s)
{
    volatile uint16_t *vga = (volatile uint16_t *)0xB8000;
    for (int i = 0; *s && i < 80; s++, i++)
        vga[i] = (uint16_t)(uint8_t)*s | (0x0F << 8);
}
