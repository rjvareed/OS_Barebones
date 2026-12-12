#include "io.h"
#include "kernel.h"
#include "sound.h"

/* ── Embedded BMP (linked in via objcopy -I binary) ─────────────────────── */
extern uint8_t _binary_image_bmp_start[];
extern uint8_t _binary_image_bmp_end[];
extern uint8_t _kernel_end[];

/* ── Timing ─────────────────────────────────────────────────────────────── *
 * Delays busy-wait on the TSC, calibrated once against PIT channel 2 by
 * polling (no interrupts involved).  Device bring-up needs real time
 * delays; counting loop iterations is far too short on a fast CPU. */
static uint32_t tsc_per_us;

static void tsc_calibrate(void)
{
    const uint32_t count = 11932;                  /* 10 ms at 1.193182 MHz */

    outb(0x61, (uint8_t)((inb(0x61) & ~0x02u) | 0x01u));   /* gate on, speaker off */
    outb(0x43, 0xB0);                              /* ch 2, lo/hi, mode 0 */
    outb(0x42, (uint8_t)(count & 0xFF));
    outb(0x42, (uint8_t)(count >> 8));

    uint64_t t0 = rdtsc();
    uint32_t i;
    for (i = 0; i < 4000000u && !(inb(0x61) & 0x20); i++) {}
    uint32_t dt = (uint32_t)(rdtsc() - t0);

    tsc_per_us = dt / 10000u;
    if (i == 4000000u || tsc_per_us < 50 || tsc_per_us > 20000) {
        /* PIT missing or gated (some recent chipsets): assume a fast TSC so
         * delays err on the long side. */
        kprintf("TSC: PIT calibration failed (%u ticks/us), assuming 5 GHz\n", tsc_per_us);
        tsc_per_us = 5000;
    } else {
        kprintf("TSC: %u MHz\n", tsc_per_us);
    }
}

void udelay(uint32_t us)
{
    uint64_t ticks = (uint64_t)us * tsc_per_us;
    uint64_t start = rdtsc();
    while (rdtsc() - start < ticks) cpu_relax();
}

void mdelay(uint32_t ms)
{
    while (ms--) udelay(1000);
}

/* ── Memory ─────────────────────────────────────────────────────────────── */
static uint32_t heap_cur, heap_end;

/* Pick the largest stretch of free RAM above the kernel image and below
 * 4 GiB.  The multiboot info itself may sit inside it, so nothing from the
 * loader may be touched after the first kalloc(). */
static void mem_init(const mb_info_t *mbi)
{
    uint32_t floor = ((uint32_t)_kernel_end + 0xFFFu) & ~0xFFFu;
    uint32_t best_base = 0, best_len = 0;

    if (mbi->flags & MB_INFO_MMAP) {
        uint32_t p = mbi->mmap_addr, end = mbi->mmap_addr + mbi->mmap_length;
        while (p + sizeof(mb_mmap_t) <= end) {
            const mb_mmap_t *e = (const mb_mmap_t *)p;
            if (e->size < sizeof(mb_mmap_t) - 4) break;      /* malformed map */
            p += e->size + 4;
            if (e->type != 1 || (e->base >> 32)) continue;
            uint64_t top64 = e->base + e->len;
            uint32_t top   = top64 > 0xFFFFF000ull ? 0xFFFFF000u : (uint32_t)top64;
            uint32_t base  = (uint32_t)e->base;
            if (base < floor) base = floor;
            base = (base + 0xFFFu) & ~0xFFFu;
            top &= ~0xFFFu;
            if (top > base && top - base > best_len) { best_base = base; best_len = top - base; }
        }
    } else if (mbi->flags & MB_INFO_MEM) {
        uint32_t kb  = mbi->mem_upper > 0x3FF000u ? 0x3FF000u : mbi->mem_upper;
        uint32_t top = (0x100000u + kb * 1024u) & ~0xFFFu;
        if (top > floor) { best_base = floor; best_len = top - floor; }
    }

    heap_cur = best_base;
    heap_end = best_base + best_len;
    kprintf("MEM: heap %08x-%08x (%u MiB)\n", heap_cur, heap_end, best_len >> 20);
}

uint32_t kalloc_avail(void) { return heap_end - heap_cur; }

static void *kalloc_aligned(uint32_t bytes, uint32_t align)
{
    uint32_t start = (heap_cur + align - 1) & ~(align - 1);
    bytes = (bytes + 0xFFFu) & ~0xFFFu;
    if (!bytes || start < heap_cur || start > heap_end || bytes > heap_end - start) return NULL;
    heap_cur = start + bytes;
    return (void *)start;
}

void *kalloc(uint32_t bytes)
{
    return kalloc_aligned(bytes, 0x1000);
}

/* ── Paging (only when a device sits above 4 GiB) ───────────────────────── *
 * PAE page tables with 2 MiB pages: the low 4 GiB are identity-mapped, so
 * every existing pointer and all DMA addresses stay valid.  A high region is
 * mapped over a chunk of address space taken from the heap, which guarantees
 * the window collides with nothing else in use (the RAM behind it is simply
 * given up). */
#define PAGE_2M 0x200000u

static uint64_t pdpt[4]    __attribute__((aligned(32)));
static uint64_t pd[4][512] __attribute__((aligned(4096)));
static int      paging_on;

static int paging_enable(void)
{
    /* CPUID present (EFLAGS.ID toggles) and PAE supported? */
    uint32_t f0, f1;
    __asm__ volatile("pushfl; popl %0; movl %0, %1; xorl $0x200000, %1; "
                     "pushl %1; popfl; pushfl; popl %1; pushl %0; popfl"
                     : "=&r"(f0), "=&r"(f1));
    if (!((f0 ^ f1) & 0x200000)) return 0;
    uint32_t a = 1, b, c, d;
    __asm__ volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    (void)b; (void)c;
    if (!(d & (1u << 6))) return 0;

    for (uint32_t i = 0; i < 4; i++) {
        for (uint32_t j = 0; j < 512; j++)
            pd[i][j] = ((uint64_t)i << 30) | ((uint64_t)j << 21) | 0x83;   /* P, RW, 2 MiB */
        pdpt[i] = (uint32_t)pd[i] | 0x1;
    }
    uint32_t cr;
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint32_t)pdpt));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr));
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr | 0x20u));                 /* PAE */
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr));
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr | 0x80000000u));           /* PG */
    paging_on = 1;
    kprintf("MEM: PAE paging enabled\n");
    return 1;
}

void *map_phys(uint64_t phys, uint32_t size, int mmio)
{
    if (!size) return NULL;
    if (phys + size <= 0x100000000ull) return (void *)(uint32_t)phys;
    if (!paging_on && !paging_enable()) {
        kprintf("MEM: cannot map %08x%08x: CPU has no PAE\n",
                (uint32_t)(phys >> 32), (uint32_t)phys);
        return NULL;
    }

    uint32_t off  = (uint32_t)phys & (PAGE_2M - 1);
    uint32_t span = (off + size + PAGE_2M - 1) & ~(PAGE_2M - 1);
    uint32_t virt = (uint32_t)kalloc_aligned(span, PAGE_2M);
    if (!virt) { kprintf("MEM: no address space for a %u MiB mapping\n", span >> 20); return NULL; }

    uint64_t base  = phys - off;
    uint64_t flags = mmio ? 0x9B : 0x83;                 /* + PWT, PCD: uncached */
    for (uint32_t v = virt; v != virt + span; v += PAGE_2M, base += PAGE_2M)
        pd[v >> 30][(v >> 21) & 511] = base | flags;
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint32_t)pdpt));            /* flush TLB */

    kprintf("MEM: mapped %08x%08x at %08x\n", (uint32_t)(phys >> 32), (uint32_t)phys, virt + off);
    return (void *)(virt + off);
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

typedef struct {
    uint32_t edi, esi, ebp, esp, ebx, edx, ecx, eax;
    uint32_t vec, err;
    uint32_t eip, cs, eflags;
} int_frame_t;

static idt_entry_t idt[256];
extern uint32_t isr_table[48];
extern void isr_ignore(void);

static void idt_set(uint32_t vec, uint32_t addr)
{
    idt[vec].off_lo = (uint16_t)(addr & 0xFFFF);
    idt[vec].sel    = 0x08;                 /* our GDT's code segment */
    idt[vec].zero   = 0;
    idt[vec].flags  = 0x8E;                 /* present, ring 0, interrupt gate */
    idt[vec].off_hi = (uint16_t)(addr >> 16);
}

static void idt_init(void)
{
    for (uint32_t i = 0; i < 48; i++)   idt_set(i, isr_table[i]);
    for (uint32_t i = 48; i < 256; i++) idt_set(i, (uint32_t)isr_ignore);
    idtr_t r = { .limit = sizeof(idt) - 1, .base = (uint32_t)idt };
    __asm__ volatile("lidt %0" : : "m"(r));
}

static volatile uint32_t ticks;

void interrupt_dispatch(int_frame_t *f)
{
    if (f->vec < 32) {
        kprintf("\nCPU EXCEPTION %u err=%x eip=%08x cs=%x eflags=%x\n",
                f->vec, f->err, f->eip, f->cs, f->eflags);
        for (;;) __asm__ volatile("cli; hlt");
    }

    uint32_t irq = f->vec - 32;
    if (irq == 7 || irq == 15) {            /* possibly spurious: check ISR */
        uint16_t port = irq == 7 ? 0x20 : 0xA0;
        outb(port, 0x0B);
        if (!(inb(port) & 0x80)) {
            if (irq == 15) outb(0x20, 0x20);
            return;
        }
    }
    if (irq == 0) ticks++;
    if (irq >= 8) outb(0xA0, 0x20);
    outb(0x20, 0x20);
}

/* ── 8259 PIC: remap to vectors 32-47, leave only the timer unmasked ────── */
static void pic_init(void)
{
    outb(0x20, 0x11); outb(0xA0, 0x11);
    outb(0x21, 0x20); outb(0xA1, 0x28);
    outb(0x21, 0x04); outb(0xA1, 0x02);
    outb(0x21, 0x01); outb(0xA1, 0x01);
    outb(0x21, 0xFE);
    outb(0xA1, 0xFF);
}

/* ── PIT channel 0: 100 Hz tick ─────────────────────────────────────────── *
 * Only used to wake the idle loop; nothing depends on it firing. */
static void pit_init(void)
{
    uint16_t div = 11932;
    outb(0x43, 0x36);
    outb(0x40, (uint8_t)(div & 0xFF));
    outb(0x40, (uint8_t)(div >> 8));
}

/* ── Kernel entry ───────────────────────────────────────────────────────── */
static int cmdline_has(const char *s, const char *word)
{
    for (; *s; s++) {
        const char *a = s, *b = word;
        while (*b && *a == *b) { a++; b++; }
        if (!*b && (*a == ' ' || *a == '\0')) return 1;
    }
    return 0;
}

void kernel_main(uint32_t magic, const mb_info_t *mbi)
{
    console_init();
    kprintf("\nMyOS booting\n");

    if (magic != MB_BOOT_MAGIC) {
        kprintf("Not loaded by a multiboot loader (magic %08x)\n", magic);
        vga_text_puts("Not loaded by a multiboot loader");
        for (;;) __asm__ volatile("cli; hlt");
    }

    /* "debug" on the kernel command line shows the log on screen */
    int debug = (mbi->flags & MB_INFO_CMDLINE) &&
                cmdline_has((const char *)mbi->cmdline, "debug");

    tsc_calibrate();
    mem_init(mbi);

    if (video_init(mbi)) {
        video_clear();
        video_draw_bmp(_binary_image_bmp_start,
                       (uint32_t)(_binary_image_bmp_end - _binary_image_bmp_start));
        if (debug) console_screen_enable();
    } else {
        vga_text_puts("No framebuffer available");
    }

    idt_init();
    pic_init();
    pit_init();

    sound_init();

    __asm__ volatile("sti");
    kprintf("Boot complete\n");

    for (;;) {
        __asm__ volatile("hlt");
        sound_poll();
    }
}
