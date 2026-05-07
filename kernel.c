#include <stdint.h>
#include <stddef.h>

#define VGA_BASE    ((volatile uint16_t *)0xB8000)
#define VGA_WIDTH   80
#define VGA_HEIGHT  25

/* VGA color byte: high nibble = background, low nibble = foreground */
#define COLOR_WHITE_ON_BLACK  0x0F
#define COLOR_GRAY_ON_BLACK   0x07

static int col = 0;
static int row = 0;

static inline uint16_t vga_cell(char c, uint8_t color) {
    return (uint16_t)(uint8_t)c | ((uint16_t)color << 8);
}

static void scroll(void) {
    volatile uint16_t *buf = VGA_BASE;
    for (int r = 1; r < VGA_HEIGHT; r++)
        for (int c2 = 0; c2 < VGA_WIDTH; c2++)
            buf[(r - 1) * VGA_WIDTH + c2] = buf[r * VGA_WIDTH + c2];
    for (int c2 = 0; c2 < VGA_WIDTH; c2++)
        buf[(VGA_HEIGHT - 1) * VGA_WIDTH + c2] = vga_cell(' ', COLOR_GRAY_ON_BLACK);
    row = VGA_HEIGHT - 1;
}

void clear_screen(void) {
    volatile uint16_t *buf = VGA_BASE;
    for (int i = 0; i < VGA_WIDTH * VGA_HEIGHT; i++)
        buf[i] = vga_cell(' ', COLOR_GRAY_ON_BLACK);
    col = 0;
    row = 0;
}

void putchar(char c) {
    volatile uint16_t *buf = VGA_BASE;
    if (c == '\n') {
        col = 0;
        row++;
    } else if (c == '\r') {
        col = 0;
    } else {
        buf[row * VGA_WIDTH + col] = vga_cell(c, COLOR_WHITE_ON_BLACK);
        col++;
        if (col >= VGA_WIDTH) {
            col = 0;
            row++;
        }
    }
    if (row >= VGA_HEIGHT)
        scroll();
}

void print(const char *s) {
    while (*s)
        putchar(*s++);
}

void kernel_main(void) {
    clear_screen();
    print("Hello from the kernel!\n");
    print("Barebones OS booted successfully.\n");
    print("\nPress nothing -- there is no keyboard driver yet :)\n");

    /* Hang forever */
    while (1)
        __asm__ volatile ("hlt");
}
