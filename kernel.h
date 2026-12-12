#pragma once
#include <stdint.h>
#include <stddef.h>

/* ── Console (console.c) ────────────────────────────────────────────────── *
 * kprintf goes to COM1 when a UART is present, and to the screen once
 * console_screen_enable() has been called (debug overlay).
 * Supports %s %c %u %d %x with optional zero-padded width (e.g. %08x). */
void console_init(void);
void console_screen_enable(void);
void kprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ── Timing (kernel.c) ──────────────────────────────────────────────────── *
 * Busy-wait delays on the TSC; they work with interrupts disabled. */
void udelay(uint32_t us);
void mdelay(uint32_t ms);

/* ── Memory (kernel.c) ──────────────────────────────────────────────────── *
 * Page-aligned bump allocator over the largest free RAM region below 4 GiB.
 * Nothing is ever freed. */
uint32_t kalloc_avail(void);
void    *kalloc(uint32_t bytes);

/* Make a physical device region (framebuffer, MMIO registers) addressable.
 * Below 4 GiB this is just the address itself.  Above 4 GiB - common for
 * framebuffers and device BARs on recent UEFI machines - it switches on PAE
 * paging and maps the region into a spare part of the address space.
 * `mmio` selects an uncached mapping for device registers.
 * Returns NULL if the region cannot be reached. */
void    *map_phys(uint64_t phys, uint32_t size, int mmio);

/* ── Video (video.c) ────────────────────────────────────────────────────── */
struct mb_info;
int      video_init(const struct mb_info *mbi);   /* 1 if a framebuffer is up */
void     video_clear(void);
void     video_draw_bmp(const uint8_t *bmp, uint32_t len);
void     video_fill_rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                         uint8_t r, uint8_t g, uint8_t b);
uint32_t video_width(void);
uint32_t video_height(void);
void     vga_text_puts(const char *s);

/* ── Multiboot 1 information structure ──────────────────────────────────── */
#define MB_BOOT_MAGIC      0x2BADB002u
#define MB_INFO_MEM        (1u << 0)
#define MB_INFO_CMDLINE    (1u << 2)
#define MB_INFO_MMAP       (1u << 6)
#define MB_INFO_FB         (1u << 12)

typedef struct mb_info {
    uint32_t flags;
    uint32_t mem_lower, mem_upper;
    uint32_t boot_device;
    uint32_t cmdline;
    uint32_t mods_count, mods_addr;
    uint32_t syms[4];
    uint32_t mmap_length, mmap_addr;
    uint32_t drives_length, drives_addr;
    uint32_t config_table;
    uint32_t boot_loader_name;
    uint32_t apm_table;
    uint32_t vbe_control_info, vbe_mode_info;
    uint16_t vbe_mode, vbe_interface_seg, vbe_interface_off, vbe_interface_len;
    uint64_t fb_addr;
    uint32_t fb_pitch, fb_width, fb_height;
    uint8_t  fb_bpp, fb_type;
    uint8_t  fb_red_pos, fb_red_size;
    uint8_t  fb_green_pos, fb_green_size;
    uint8_t  fb_blue_pos, fb_blue_size;
} __attribute__((packed)) mb_info_t;

typedef struct {
    uint32_t size;
    uint64_t base;
    uint64_t len;
    uint32_t type;
} __attribute__((packed)) mb_mmap_t;
