/* VX-OS : a small protected-multitasking shell OS for Arduino UNO R4 WiFi
 * ---------------------------------------------------------------------------
 * vx.h - global types, tunables and the platform (port) abstraction.
 *
 * The whole kernel is portable C99. Everything that touches hardware lives
 * behind the port_* functions declared at the bottom of this file, so the
 * very same kernel runs both on the PC simulator (port/host_main.c) and on
 * the RA4M1 inside the UNO R4 WiFi (port/arduino/vx_port_arduino.cpp).
 */
#ifndef VX_H
#define VX_H

#include <stdint.h>
#include <stddef.h>

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef int32_t  i32;
typedef int16_t  i16;
typedef int8_t   i8;

/* ======================= machine configuration ========================== */

/* Virtual memory: 64 KB address space, 1 KB pages, 64 virtual pages. */
#define VX_PAGE_SHIFT   10
#define VX_PAGE_SIZE    (1u << VX_PAGE_SHIFT)
#define VX_VIRT_PAGES   64u
#define VX_VA_LIMIT     (VX_VIRT_PAGES * VX_PAGE_SIZE)      /* 0x10000 */

/* Physical page pool. 12 * 1 KB on the MCU, 64 KB in the simulator. */
#ifndef VX_PHYS_PAGES
#define VX_PHYS_PAGES   12u   /* simulator; the board builds with -DVX_PHYS_PAGES=6 */
#endif

/* Address space layout (virtual pages) */
#define VX_CODE_PAGE0   0u          /* 0x0000..0x0FFF  code      (X)   4 pages */
#define VX_CODE_PAGES   4u
#define VX_RO_PAGE0     4u          /* 0x1000..0x17FF  rodata    (R)   2 pages */
#define VX_RO_PAGES     2u
#define VX_DATA_PAGE0   6u          /* 0x1800..0x27FF  globals   (RW)  4 pages */
#define VX_DATA_PAGES   4u
#define VX_HEAP_PAGE0   10u         /* 0x2800..0xF7FF  heap      (RW) on demand */

/* The stack sits at the very top of the address space.  Two 1 KB pages is the
 * default; a build that is short of physical frames can pass -DVX_STACK_PAGES=1
 * and the heap simply grows into the page that frees up. */
#ifndef VX_STACK_PAGES
#define VX_STACK_PAGES  2u
#endif
#define VX_STACK_PAGE0  (VX_VIRT_PAGES - VX_STACK_PAGES)
#define VX_HEAP_PAGES   (VX_STACK_PAGE0 - VX_HEAP_PAGE0)

#define VX_CODE_BASE    (VX_CODE_PAGE0  << VX_PAGE_SHIFT)
#define VX_RO_BASE      (VX_RO_PAGE0    << VX_PAGE_SHIFT)
#define VX_DATA_BASE    (VX_DATA_PAGE0  << VX_PAGE_SHIFT)
#define VX_HEAP_BASE    (VX_HEAP_PAGE0  << VX_PAGE_SHIFT)
#define VX_HEAP_END     ((VX_HEAP_PAGE0 + VX_HEAP_PAGES) << VX_PAGE_SHIFT)
#define VX_STACK_TOP    ((VX_STACK_PAGE0 + VX_STACK_PAGES) << VX_PAGE_SHIFT)

/* Protection bits stored in each page table entry */
#define PTE_R   1u
#define PTE_W   2u
#define PTE_X   4u
#define PTE_RWX (PTE_R | PTE_W | PTE_X)

/* Multitasking */
#define VX_MAX_PROC     4u          /* process slots (slot 0 is idle) */
#define VX_QUANTUM      1200u       /* VM instructions per scheduler slice */
#define VX_STACK_GUARD  64u         /* bytes of unmapped space below sp hint */

/* Filesystem geometry.  The backing store is the RA4M1's 8 KB data flash:
 * the first 1 KB block holds the metadata, the other 7 KB are the block pool,
 * so the whole part is used and a VX_NBLOCK of 56 x 128 B = 7 KB fits exactly
 * (a block bitmap of 64 bits covers it). */
#define VX_BLOCK        128u
#define VX_NBLOCK       56u         /* 56 * 128 = 7 KB of file data */
#define VX_MAX_ENT      24u         /* directory entries (files + dirs);
                                     * 24 x 20 B + header = 492 B of RAM on the
                                     * board, where every byte of SRAM counts */
#define VX_NAME_LEN     12u         /* 8.3 name + NUL */

/* Swap: a suspended task's 1 KB page can be pushed to 8 free filesystem
 * blocks so its frame can be reused.  Off until the shell's SWAP command
 * reserves blocks for it, because it costs disk and flash wear. */
#define VX_SWAP_MAX     4u          /* swap slots (pages) the table can hold */

/* Extension module registry */
#define VX_MAX_MOD      3u
#define VX_MAX_SYM      48u
#define VX_SYM_LEN      20u

/* ============================ small helpers ============================= */

#define VX_BIT(n)       (1u << (n))
#define VX_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* ============================== port layer ============================== */
/* The port functions are C in the kernel and in the simulator, and are
 * implemented in C++ by the Arduino port - so give them C linkage when this
 * header is seen by a C++ compiler. */
#ifdef __cplusplus
extern "C" {
#endif

/* Console (USB CDC serial on the board, stdin/stdout in the simulator) */
void port_console_putc(char c);
void port_console_write(const char *s);
void port_console_write_n(const char *s, u32 n);
int  port_console_getc(void);           /* -1 when nothing is waiting */
int  port_console_busy(void);           /* 0 when input buffer is empty */

/* Monotonic millisecond clock */
u32  port_time_ms(void);

/* Idle hook, called by the kernel when there is nothing to run */
void port_idle(void);

/* Non-volatile backing store for the filesystem (data flash / image file).
 * Layout: the first FS_META_SIZE (1024) bytes hold the filesystem metadata,
 * the file data follows at FS_DATA_OFF.  The store must therefore be
 * metadata + the whole block pool, not just the block pool. */
int  port_store_read(u32 off, void *buf, u32 len);
int  port_store_write(u32 off, const void *buf, u32 len);
#define VX_META_BYTES   1024u
#define VX_STORE_SIZE   (VX_META_BYTES + VX_NBLOCK * VX_BLOCK)   /* 8192 = the
                                     * whole RA4M1 data flash: 1 KB of metadata
                                     * plus 56 x 128 B of file data */

/* GPIO (mirrored in RAM by the simulator, real pins on the board) */
void port_gpio_mode(int pin, int mode);     /* mode: 0=in 1=out 2=in-pullup */
void port_gpio_write(int pin, int val);
int  port_gpio_read(int pin);
int  port_gpio_analog_read(int pin);        /* 0..1023 */
void port_gpio_analog_write(int pin, int val); /* 0..255 PWM duty */
void port_gpio_tone(int pin, int freq, int ms); /* square wave, 0 ms = stop */
int  port_gpio_pin_count(void);

/* I2C bus.  bus 0 = the A4/A5 header pins (UNO R4: SDA = pin 18, SCL = pin 19),
 * bus 1 = the Qwiic connector (SDA = 27, SCL = 26).  Every call returns 0 when
 * the device acknowledged, non-zero otherwise (no ACK / bus error). */
int  port_i2c_probe(int bus, int addr7);
int  port_i2c_write(int bus, int addr7, const void *buf, u32 len);
int  port_i2c_read(int bus, int addr7, void *buf, u32 len);

/* DHT22 / AM2302 single-wire sensor on `pin`.  Fills out[0..4] with the raw
 * humidity-hi, humidity-lo, temp-hi, temp-lo, checksum bytes.  Returns 0 when
 * the sensor answered with 40 bits, non-zero on timeout.  The microsecond
 * timing lives in the port; the checksum and the scaling live in the portable
 * driver (src/dht.c) so the simulator can fake the same bytes. */
int  port_dht_raw(int pin, u8 out[5]);

/* Interactive halt (fatal kernel error): print and stop */
void port_halt(const char *msg);

/* Native (hardware) stack headroom, in bytes, still untouched since boot, and
 * the size of the area that was painted.  Both 0 means "this port cannot tell"
 * (the simulator has no fixed stack area).  The board implements it by painting
 * the free RAM between .bss and the initial stack pointer, so MEM can show how
 * close a deep shell command or a deep compiler expression came to the ~3 KB
 * this part has left. */
u32  port_stack_free(void);
u32  port_stack_total(void);
u32  port_stack_now(void);      /* live stack pointer (for MEM) */

/* ============================ kernel entry ============================== */

void os_init(void);      /* mount fs, start shell task                     */
void os_poll(void);      /* one kernel iteration: run a VM slice, then shell */

#ifdef __cplusplus
}
#endif

/* Boot banner / identification */
#define VX_VERSION "0.9.10"
#define VX_BANNER  "VX-OS " VX_VERSION " 32-bit protected-multitasking shell"

/* Which port is this build for?  Override with -DVX_PORT_NAME_BARE=sim etc.
 * (a bare token, so it survives command lines without quoting games) */
#ifdef VX_PORT_NAME_BARE
#  define VX_STR2(x) #x
#  define VX_STR(x)  VX_STR2(x)
#  define VX_PORT_NAME VX_STR(VX_PORT_NAME_BARE)
#else
#  define VX_PORT_NAME "unknown"
#endif

#endif /* VX_H */
