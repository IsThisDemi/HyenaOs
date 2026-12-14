/* arm64.h — memory layout of the ARM64 kernel.
 *
 * The kernel runs in the upper half of the address space (TTBR1).  All of
 * RAM is mapped linearly with the kernel image ("physmap"):
 *   kernel VA = physical address + g_pv_off,
 * g_pv_off = KOFF when the kernel runs where it is linked (physical
 * 0x4020_0000, QEMU virt's RAM + 2 MB); the UEFI loader may put it at any
 * physical address ≡ 2 MB mod 1 GB, with the device tree and the boot record
 * in the 2 MB below it.  Device registers are mapped with kmap_device().
 * The whole lower half (TTBR0, 39-bit) belongs to the current user process.
 * Devices must be given PHYSICAL addresses (V2P) for DMA. */
#pragma once
#include <stdint.h>

#define KOFF            0xFFFFFF8000000000ull
extern uint64_t g_pv_off;                 /* kernel VA − PA for the image and RAM (mmu.c, set by boot.S) */
#define P2V(pa)         ((void *)((uint64_t)(pa) + g_pv_off))
#define V2P(va)         ((uint64_t)(uintptr_t)(va) - g_pv_off)
uint64_t kernel_pa(void);                 /* where the kernel image was loaded */
void *kmap_device(uint64_t pa, uint64_t size);
void *kmap_framebuffer(uint64_t pa, uint64_t size);
void *kmap_firmware(uint64_t pa, uint64_t size);
void  mmu_map_ram(uint64_t pa, uint64_t size);

/* QEMU virt peripherals (physical) */
#define PA_GICD         0x08000000ull
#define PA_GICC         0x08010000ull
#define PA_UART0        0x09000000ull
#define PA_RTC          0x09010000ull
#define PA_VIRTIO_MMIO  0x0A000000ull

extern uint64_t g_uart_pa;                /* PL011: PA_UART0 unless the firmware says otherwise (platform.c) */
extern volatile uint8_t *g_uart;          /* its registers, mapped; 0 until known (output goes to the log ring) */
#define UART0_DR_REG    (*(volatile uint32_t *)g_uart)
void klog_putc(uint32_t c);                    /* kernel log: ring + UART (klog.c) */

/* User address space (TTBR0, 39-bit) */
#define USER_TOP        0x0000008000000000ull   /* 512 GB */
#define USER_STACK_TOP  0x0000007FFFFF0000ull
#define USER_STACK_SIZE (8ull << 20)
#define USER_MMAP_BASE  0x0000001000000000ull   /* 64 GB */

/* Device registers are read and written with single, plain ldr/str: accesses
 * with address write-back (what a compiler may emit in loops) carry no
 * syndrome, and hypervisors (Apple's HVF among them) cannot emulate them. */
static inline void mmio_w8(volatile void *a, uint8_t v)   { __asm__ volatile("strb %w0, [%1]" :: "r"(v), "r"(a) : "memory"); }
static inline void mmio_w32(volatile void *a, uint32_t v) { __asm__ volatile("str %w0, [%1]" :: "r"(v), "r"(a) : "memory"); }
static inline void mmio_w64(volatile void *a, uint64_t v) { __asm__ volatile("str %0, [%1]" :: "r"(v), "r"(a) : "memory"); }
static inline uint32_t mmio_r32(volatile void *a) { uint32_t v; __asm__ volatile("ldr %w0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
static inline uint64_t mmio_r64(volatile void *a) { uint64_t v; __asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(a) : "memory"); return v; }
