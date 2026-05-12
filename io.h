#pragma once
#include <stdint.h>

static inline void outb(uint16_t port, uint8_t val) {
    __asm__ volatile("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint8_t inb(uint16_t port) {
    uint8_t val;
    __asm__ volatile("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}
static inline void outw(uint16_t port, uint16_t val) {
    __asm__ volatile("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint16_t inw(uint16_t port) {
    uint16_t val;
    __asm__ volatile("inw %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}
static inline void outl(uint16_t port, uint32_t val) {
    __asm__ volatile("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline uint32_t inl(uint16_t port) {
    uint32_t val;
    __asm__ volatile("inl %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}

/* ── Serial (COM1) debug helpers — add -serial stdio to QEMU to see output ── */
static inline void serial_putc(char c) {
    for (int _i = 0; _i < 100000 && !(inb(0x3FD) & 0x20); _i++) {}
    outb(0x3F8, (uint8_t)c);
}
static inline void serial_puts(const char *s) {
    for (; *s; s++) {
        if (*s == '\n') serial_putc('\r');
        serial_putc(*s);
    }
}
static inline void serial_hex(uint32_t v) {
    const char *h = "0123456789ABCDEF";
    serial_putc('0'); serial_putc('x');
    for (int i = 7; i >= 0; i--)
        serial_putc(h[(v >> (i * 4)) & 0xF]);
}
