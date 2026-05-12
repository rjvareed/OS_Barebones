#include <stdint.h>
#include <stddef.h>
#include "io.h"
#include "sound.h"

/* ── Embedded BMP (linked in via objcopy -I binary) ────────────────────── */
extern uint8_t _binary_image_bmp_start[];
extern uint8_t _binary_image_bmp_end[];

/* ── BMP structures ─────────────────────────────────────────────────────── */
typedef struct __attribute__((packed)) {
    uint16_t sig;
    uint32_t file_size;
    uint32_t reserved;
    uint32_t px_offset;
} bmp_fhdr_t;

typedef struct __attribute__((packed)) {
    uint32_t dib_size;
    int32_t  width;
    int32_t  height;
    uint16_t planes;
    uint16_t bpp;
    uint32_t compression;
} bmp_ihdr_t;

/* ── Framebuffer blit ───────────────────────────────────────────────────── */
static void blit_bmp(uint8_t *fb, uint32_t pitch,
                     uint32_t fb_w, uint32_t fb_h, uint8_t fb_bpp,
                     const uint8_t *bmp, uint32_t bmp_len)
{
    if (bmp_len < 54) return;

    const bmp_fhdr_t *fh = (const bmp_fhdr_t *)bmp;
    const bmp_ihdr_t *ih = (const bmp_ihdr_t *)(bmp + 14);

    if (fh->sig != 0x4D42)    return;
    if (ih->compression != 0) return;
    if (ih->bpp != 24 && ih->bpp != 32) return;

    int iw        = ih->width;
    int ih_v      = ih->height;
    int bottom_up = (ih_v > 0);
    int rows      = bottom_up ? ih_v : -ih_v;

    uint32_t src_bpp    = (uint32_t)ih->bpp / 8;
    uint32_t src_stride = ((uint32_t)(iw * (int)src_bpp) + 3u) & ~3u;
    uint32_t dst_bpp    = (uint32_t)fb_bpp / 8;

    int ox = ((int)fb_w - iw) / 2;
    int oy = ((int)fb_h - rows) / 2;
    if (ox < 0) ox = 0;
    if (oy < 0) oy = 0;
    int draw_w = iw   < (int)fb_w - ox ? iw   : (int)fb_w - ox;
    int draw_h = rows < (int)fb_h - oy ? rows : (int)fb_h - oy;
    if (draw_w <= 0 || draw_h <= 0) return;

    const uint8_t *px = bmp + fh->px_offset;

    for (int y = 0; y < draw_h; y++) {
        int src_row = bottom_up ? (rows - 1 - y) : y;
        const uint8_t *src = px + (uint32_t)src_row * src_stride;
        uint8_t       *dst = fb + (uint32_t)(oy + y) * pitch
                                + (uint32_t)ox * dst_bpp;

        for (int x = 0; x < draw_w; x++, src += src_bpp, dst += dst_bpp) {
            uint8_t b = src[0], g = src[1], r = src[2];
            if (dst_bpp == 4) {
                dst[0] = b; dst[1] = g; dst[2] = r; dst[3] = 0xFF;
            } else if (dst_bpp == 3) {
                dst[0] = b; dst[1] = g; dst[2] = r;
            } else if (dst_bpp == 2) {
                uint16_t p = ((uint16_t)(r >> 3) << 11)
                           | ((uint16_t)(g >> 2) <<  5)
                           |  (uint16_t)(b >> 3);
                dst[0] = (uint8_t)(p & 0xFF);
                dst[1] = (uint8_t)(p >> 8);
            }
        }
    }
}

/* ── Bochs VBE (I/O port-based, exposed by QEMU -vga std) ───────────────── *
 * Completely bypasses GRUB's VBE handling — no BIOS INT 10h calls,          *
 * no GRUB hang. Finds the framebuffer address via PCI config space scan.    */
#define VBE_INDEX 0x01CE
#define VBE_DATA  0x01CF

static uint32_t pci_read32(uint8_t dev, uint8_t off) {
    outl(0xCF8, 0x80000000u | ((uint32_t)dev << 11) | (off & 0xFCu));
    return inl(0xCFC);
}

static void pci_write32(uint8_t dev, uint8_t off, uint32_t val) {
    outl(0xCF8, 0x80000000u | ((uint32_t)dev << 11) | (off & 0xFCu));
    outl(0xCFC, val);
}

static uint32_t bochs_vbe_init(uint16_t w, uint16_t h, uint16_t bpp)
{
    /* Verify Bochs VBE is present: ID index returns 0xB0C0–0xB0C5 */
    outw(VBE_INDEX, 0);
    uint16_t vbe_id = inw(VBE_DATA);
    serial_puts("DBG: vbe_id="); serial_hex(vbe_id); serial_puts("\n");
    if (vbe_id < 0xB0C0) return 0;

    outw(VBE_INDEX, 4); outw(VBE_DATA, 0);      /* disable */
    outw(VBE_INDEX, 1); outw(VBE_DATA, w);       /* xres */
    outw(VBE_INDEX, 2); outw(VBE_DATA, h);       /* yres */
    outw(VBE_INDEX, 3); outw(VBE_DATA, bpp);     /* bpp */
    outw(VBE_INDEX, 6); outw(VBE_DATA, w);       /* virt_width = phys width */
    outw(VBE_INDEX, 4); outw(VBE_DATA, 0xC1);    /* enable + LFB + NOCLEARMEM */

    /* Scan PCI bus 0 for QEMU Bochs VGA (vendor 0x1234, device 0x1111) */
    for (uint8_t d = 0; d < 16; d++) {
        uint32_t id = pci_read32(d, 0);
        if (id == 0x11111234u || id == 0xBEEF80EEu) {
            uint32_t bar0 = pci_read32(d, 0x10) & ~0xFu;
            /* Ensure PCI memory space access is enabled (bit 1 of command reg).
             * GRUB in text mode never enables this, so framebuffer writes are
             * silently dropped by the PCI bus without it. */
            uint32_t cmd = pci_read32(d, 0x04);
            serial_puts("DBG: pci dev="); serial_hex(d);
            serial_puts(" bar0="); serial_hex(bar0);
            serial_puts(" cmd="); serial_hex(cmd); serial_puts("\n");
            pci_write32(d, 0x04, cmd | 0x2u);
            return bar0;
        }
    }
    serial_puts("DBG: bochs vga not found on pci, using fallback\n");
    return 0xE0000000u;
}

/* ── IDT ────────────────────────────────────────────────────────────────── */
typedef struct __attribute__((packed)) {
    uint16_t off_lo;
    uint16_t sel;
    uint8_t  zero;
    uint8_t  flags;
    uint16_t off_hi;
} idt_entry_t;

typedef struct __attribute__((packed)) {
    uint16_t limit;
    uint32_t base;
} idtr_t;

static idt_entry_t idt[256];
extern void irq_default_stub(void);
extern void irq0_stub(void);
extern void irq5_stub(void);

static void idt_set(uint8_t vec, void (*fn)(void))
{
    uint32_t addr   = (uint32_t)fn;
    idt[vec].off_lo = (uint16_t)(addr & 0xFFFF);
    idt[vec].sel    = 0x10;
    idt[vec].zero   = 0;
    idt[vec].flags  = 0x8E;
    idt[vec].off_hi = (uint16_t)(addr >> 16);
}

static void idt_install(void)
{
    idtr_t r = { .limit = sizeof(idt) - 1, .base = (uint32_t)idt };
    __asm__ volatile("lidt %0" : : "m"(r));
}

/* ── IRQ0 handler (PIT timer diagnostic) ────────────────────────────────── */
static volatile uint32_t irq0_count = 0;
void irq0_handler(void)
{
    irq0_count++;
    outb(0x20, 0x20);
}

/* ── 8259 PIC ────────────────────────────────────────────────────────────── */
static void pic_init(void)
{
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, (uint8_t)~(1u << 0));  /* unmask IRQ0 (timer) only */
    outb(0xA1, 0xFF);
}

/* ── PIT channel 0: mode 3 square wave, ~500 Hz ─────────────────────────── */
static void pit_init(void)
{
    uint16_t div = 2386;   /* ~500 Hz: 1193180/2386 */
    outb(0x43, 0x36);      /* channel 0, LSB/MSB, mode 3, binary */
    outb(0x40, (uint8_t)(div & 0xFF));
    outb(0x40, (uint8_t)(div >> 8));
}

/* ── VGA text fallback ───────────────────────────────────────────────────── */
static void vga_puts(const char *s)
{
    volatile uint16_t *vga = (volatile uint16_t *)0xB8000;
    for (int i = 0; *s; s++, i++)
        vga[i] = (uint16_t)(uint8_t)*s | (0x0F << 8);
}

/* ── Kernel entry ────────────────────────────────────────────────────────── */
void kernel_main(uint32_t magic, uint32_t mbi_phys)
{
    (void)magic;
    (void)mbi_phys;

    serial_puts("DBG: kernel_main\n");

    uint32_t fb_phys = bochs_vbe_init(800, 600, 32);
    if (!fb_phys) {
        vga_puts("Bochs VBE not found. Use -vga std.");
        serial_puts("DBG: vbe FAILED\n");
        while (1) __asm__ volatile("hlt");
    }
    serial_puts("DBG: vbe done\n");

    uint8_t  *fb    = (uint8_t *)fb_phys;
    uint32_t  pitch = 800u * 4u;

    uint32_t *fb32 = (uint32_t *)fb;
    for (uint32_t i = 0; i < 800u * 600u; i++) fb32[i] = 0xFF000000u;
    uint32_t bmp_len = (uint32_t)(_binary_image_bmp_end - _binary_image_bmp_start);
    blit_bmp(fb, pitch, 800, 600, 32, _binary_image_bmp_start, bmp_len);
    serial_puts("DBG: bmp blitted\n");

    /* Fill all 256 IDT slots with safe default before setting specific ones.
     * Prevents triple fault if BSS happens to contain garbage present-bits. */
    for (uint32_t i = 0; i < 256; i++) idt_set(i, irq_default_stub);
    idt_set(0x20 + 0, irq0_stub);
    idt_set(0x20 + 5, irq5_stub);
    idt_install();
    pit_init();
    pic_init();
    serial_puts("DBG: idt+pic+pit done\n");

    sound_init();
    serial_puts("DBG: sound_init done\n");

    __asm__ volatile("sti");

    /* BLANK→GRAPH forces a full_update=1 display-timer fire after our blit is
     * already in VRAM.  That fire re-creates the shared VRAM-backed Cairo surface
     * and calls gd_update_full_redraw → gtk_widget_queue_draw_area.
     *
     * Phase 1 (100 ms): wait for the initial TEXT→GRAPH timer to fire so that
     *   last_scr_width/height are set to 800×600 before we enter BLANK.  Without
     *   this, the BLANK surface would inherit text-mode dimensions, and the later
     *   BLANK→GRAPH transition would trigger a window resize instead of a direct
     *   full-redraw queue, losing the GTK paint event.
     *
     * Phase 2 (100 ms BLANK): surface is unshared (non-VRAM shadow zeroed black).
     *   We blit our image into VRAM here so it is present for the next GRAPH fire.
     *
     * Phase 3 (300 ms GRAPH): the first 30 ms timer fire is full_update=1
     *   (BLANK→GRAPH mode change) — creates shared VRAM surface, queues full GTK
     *   redraw.  Subsequent fires are full_update=0 — snapshot_and_clear_dirty
     *   re-protects VRAM pages, finds dirty bits from our blit, calls
     *   dpy_gfx_update → another GTK draw.  300 ms ≈ 10 timer fires gives GTK
     *   ample time to process at least one draw event and paint our image. */
#define WAIT_TICKS 50
#define WAIT_IRQ0(n) do {                           \
        uint32_t _s = irq0_count;                   \
        while (irq0_count - _s < (n))               \
            __asm__ volatile("hlt");                \
    } while (0)

    WAIT_IRQ0(WAIT_TICKS);                /* phase 1: TEXT→GRAPH fire, sets last_scr_w/h */

    inb(0x3DA); outb(0x3C0, 0x10);        /* PAS=0 → GMODE_BLANK */
    WAIT_IRQ0(WAIT_TICKS);                /* phase 2: BLANK timer fires */
    blit_bmp(fb, pitch, 800, 600, 32, _binary_image_bmp_start, bmp_len);
    inb(0x3DA); outb(0x3C0, 0x30);        /* PAS=1 → GMODE_GRAPH */
    WAIT_IRQ0(WAIT_TICKS * 3);            /* phase 3: 300 ms, ~10 timer fires */
    serial_puts("DBG: AR toggle done\n");

    while (1) {
        sound_poll();
        blit_bmp(fb, pitch, 800, 600, 32, _binary_image_bmp_start, bmp_len);
        __asm__ volatile("hlt");
    }
}
