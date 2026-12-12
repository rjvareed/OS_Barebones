#pragma once
#include <stdint.h>

/* ── Port I/O ───────────────────────────────────────────────────────────── */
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

static inline uint64_t rdtsc(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}
static inline void cpu_relax(void) { __asm__ volatile("pause"); }

/* ── PCI configuration space (mechanism #1) ─────────────────────────────── */
static inline uint32_t pci_addr(uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
    return 0x80000000u | ((uint32_t)b << 16) | ((uint32_t)d << 11)
                       | ((uint32_t)f << 8) | (off & 0xFCu);
}
static inline uint32_t pci_read32(uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
    outl(0xCF8, pci_addr(b, d, f, off));
    return inl(0xCFC);
}
static inline void pci_write32(uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint32_t v) {
    outl(0xCF8, pci_addr(b, d, f, off));
    outl(0xCFC, v);
}
static inline uint16_t pci_read16(uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
    outl(0xCF8, pci_addr(b, d, f, off));
    return inw((uint16_t)(0xCFC + (off & 2)));
}
static inline void pci_write16(uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint16_t v) {
    outl(0xCF8, pci_addr(b, d, f, off));
    outw((uint16_t)(0xCFC + (off & 2)), v);
}
static inline uint8_t pci_read8(uint8_t b, uint8_t d, uint8_t f, uint8_t off) {
    outl(0xCF8, pci_addr(b, d, f, off));
    return inb((uint16_t)(0xCFC + (off & 3)));
}
static inline void pci_write8(uint8_t b, uint8_t d, uint8_t f, uint8_t off, uint8_t v) {
    outl(0xCF8, pci_addr(b, d, f, off));
    outb((uint16_t)(0xCFC + (off & 3)), v);
}
