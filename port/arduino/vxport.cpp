/* vxport.cpp - the UNO R4 WiFi port of VX-OS.
 *
 * Implements every port_* function declared in vx.h on top of the Arduino
 * core, so the kernel (VM, MMU, scheduler, filesystem, compiler) stays the
 * exact same portable C code that runs in the PC simulator.
 *
 *   console  -> Serial (USB CDC bridge to the ESP32-S3, 115200 8N1)
 *   clock    -> millis()
 *   store    -> the RA4M1's 8 KB data flash through the EEPROM library
 *   gpio     -> pinMode / digitalWrite / digitalRead / analogRead / analogWrite
 *   restart  -> NVIC_SystemReset()
 */
#include <Arduino.h>
#include <Wire.h>                 /* I2C: the OLED on A4/A5 and the Qwiic header */
#include <EEPROM.h>
#include "virtualEEPROM.h"        /* veeprom: 1 KB batched data-flash writes */
#include "vx.h"

/* ================================ console ================================ */
extern "C" void port_console_putc(char c)
{
    Serial.write((uint8_t)c);
}

extern "C" void port_console_write(const char *s)
{
    Serial.print(s);
}

extern "C" void port_console_write_n(const char *s, u32 n)
{
    Serial.write((const uint8_t *)s, (size_t)n);
}

extern "C" int port_console_getc(void)
{
    if (Serial.available() > 0) return (int)Serial.read();
    return -1;
}

extern "C" int port_console_busy(void)
{
    return Serial.available() == 0;
}

/* ================================= clock ================================= */
extern "C" u32 port_time_ms(void)
{
    return (u32)millis();
}

extern "C" void port_idle(void)
{
    /* The Arduino core's SysTick keeps running, so nothing to do. */
}

/* ============================== backing store ============================ */
/* The filesystem image (1 KB of metadata + 24 x 128 B of file data = 4096 B)
 * lives in the RA4M1's 8 KB data flash.
 *
 * Do NOT use EEPROM.update() here.  In this core EERef::operator= calls
 * veeprom::write() for every single byte, and veeprom::write() erases and
 * reprograms the whole 1 KB data-flash block.  Writing a 128-byte VM packet
 * that way costs 128 block erases - 7 seconds per packet, measured - and the
 * host times out long before the ACK comes back.
 *
 * veeprom instead keeps one 1 KB RAM page: read_block() loads it, write_byte()
 * edits the RAM copy only, write() flushes (erase + program) once.  So we
 * walk the range block by block, apply every byte of that block, and flush
 * once: ~5 ms per 1 KB instead of ~500 ms per byte. */
extern "C" int port_store_read(u32 off, void *buf, u32 len)
{
    u8 *p = (u8 *)buf;
    u32 i;
    if (off + len > VX_STORE_SIZE) return -1;
    for (i = 0; i < len; i++) p[i] = veeprom::getInstance().read_byte(off + i);
    return 0;
}

extern "C" int port_store_write(u32 off, const void *buf, u32 len)
{
    const u8 *p = (const u8 *)buf;
    veeprom &v = veeprom::getInstance();
    u32 done = 0, guard = 0;

    if (off + len > VX_STORE_SIZE) return -1;
    while (done < len) {
        u32 addr = off + done;
        u32 avail = 0, i, chunk;
        ReadStatus st = v.read_block(addr, avail);
        if (st == ReadStatus::UNABLE_TO_ALLOC) return -1;
        if (st == ReadStatus::ALREADY_ALLOCATED) {
            /* a page was left allocated: flush it so ours can load */
            if (++guard > 8) return -1;
            v.write();
            continue;
        }
        chunk = len - done;
        if (chunk > avail) chunk = avail;
        for (i = 0; i < chunk; i++)
            if (v.read_byte(addr + i) != p[done + i])
                v.write_byte(p[done + i], addr + i);
        v.write();                      /* one erase + program for the block */
        done += chunk;
    }
    return 0;
}

/* ================================== GPIO ================================= */
/* UNO R4 WiFi pin map: D0..D21 digital, A0..A5 (14..19) analog.
 * The shell uses plain numbers, exactly like the silkscreen. */
#define R4_PIN_COUNT 22

extern "C" void port_gpio_mode(int pin, int mode)
{
    if (pin < 0 || pin >= R4_PIN_COUNT) return;
    switch (mode) {
    case 1:  pinMode(pin, OUTPUT);        break;
    case 2:  pinMode(pin, INPUT_PULLUP);  break;
    default: pinMode(pin, INPUT);         break;
    }
}

extern "C" void port_gpio_write(int pin, int val)
{
    if (pin < 0 || pin >= R4_PIN_COUNT) return;
    digitalWrite(pin, val ? HIGH : LOW);
}

extern "C" int port_gpio_read(int pin)
{
    if (pin < 0 || pin >= R4_PIN_COUNT) return 0;
    return digitalRead(pin) ? 1 : 0;
}

extern "C" int port_gpio_analog_read(int pin)
{
    if (pin < 0 || pin >= R4_PIN_COUNT) return 0;
    return (int)analogRead(pin);          /* 0..1023 on the RA4M1 (12 bit->10) */
}

extern "C" void port_gpio_analog_write(int pin, int val)
{
    if (pin < 0 || pin >= R4_PIN_COUNT) return;
    if (val < 0) val = 0;
    if (val > 255) val = 255;
    analogWrite(pin, val);
}

extern "C" void port_gpio_tone(int pin, int freq, int ms)
{
    if (pin < 0 || pin >= R4_PIN_COUNT) return;
    if (freq <= 0 || ms == 0) { noTone(pin); return; }
    tone(pin, freq, ms);
}

extern "C" int port_gpio_pin_count(void)
{
    return R4_PIN_COUNT;
}

/* ============================= stack headroom ============================ */
/* HOW THE STACK IS SIZED ON THIS PART (measured, not guessed):
 *
 * The RA4M1 starts with MSP = __StackTopAll, and __StackTopAll is the end of
 * the linker script's `.stack` section.  In the stock script that section holds
 * exactly one object - the Arduino core's 1 KB g_main_stack - so the hardware
 * stack is 1 KB, no matter how much free RAM is left.  Everything below it is
 * the malloc arena, and a deeper call chain silently walks into it.
 *
 * VX-OS needs more than 1 KB (the C compiler recurses), so vx_stack_room below
 * adds 2 KB to the same `.stack` section (KEEP(*(.stack*)) in vx_fsp.ld) and
 * the script moves the section's bottom accordingly.  port/arduino/vx_fsp.ld's
 * VX_STACK_BYTES must equal 0x400 + sizeof(vx_stack_room).
 *
 * With the size fixed, port_stack_probe_init() paints the section at boot and
 * port_stack_free() reports how much of it the stack has not touched yet, so
 * MEM shows the real high-water mark instead of a guess.  Painting below the
 * section would corrupt the malloc arena (the EEPROM library keeps its 1 KB
 * flash page there) - a first attempt did exactly that and faulted with
 * BFAR=0xA5A5A5A5. */
extern "C" {
extern uint8_t __StackLimit;             /* bottom of the .stack section     */
extern uint8_t __StackTop;               /* first byte past it (also the MSP) */
}
#define VX_STACK_ROOM 2048u
__attribute__((used, section(".stack.vxos")))
static u8 vx_stack_room[VX_STACK_ROOM];
typedef char vx_stack_room_size_check[(sizeof(vx_stack_room) == VX_STACK_ROOM) ? 1 : -1];

static u32 g_stack_total;                /* painted bytes, 0 = not armed */

extern "C" void port_stack_probe_init(void)
{
    u32 sp;
    uint8_t *lo = &__StackLimit;
    uint8_t *hi;
    __asm volatile ("mov %0, sp" : "=r"(sp));
    hi = (uint8_t *)((sp - 64u) & ~3u);              /* keep clear of this frame */
    if (hi <= lo) return;
    if ((u32)(hi - lo) > (u32)(&__StackTop - lo)) return;
    memset(lo, 0xA5, (size_t)(hi - lo));
    g_stack_total = (u32)(hi - lo);
}

extern "C" u32 port_stack_free(void)
{
    uint8_t *lo = &__StackLimit;
    u32 i = 0;
    if (!g_stack_total) return 0;
    /* the paint survives at the BOTTOM of the region: every byte above the
     * deepest stack pointer the program ever reached has been overwritten */
    while (i < g_stack_total && lo[i] == 0xA5) i++;
    return i;                                        /* untouched = still free */
}

extern "C" u32 port_stack_total(void)
{
    return g_stack_total;
}

extern "C" u32 port_stack_now(void)
{
    u32 sp;
    __asm volatile ("mov %0, sp" : "=r"(sp));
    return sp;
}

/* ================================== I2C ================================== */
/* bus 0 = A4/A5 (SDA 18, SCL 19 - the header the OLED module sits on),
 * bus 1 = the Qwiic connector (SDA 27, SCL 26).  Both are brought up lazily so
 * a build that never touches I2C does not pay the Wire buffers' RAM. */
#ifndef VX_I2C_KHZ
#define VX_I2C_KHZ 400
#endif

static u8 g_i2c_begun;                    /* bit 0 = Wire, bit 1 = Wire1 */

static TwoWire *i2c_bus(int bus)
{
    if (bus == 1) {
        if (!(g_i2c_begun & 2u)) {
            Wire1.begin();
            Wire1.setClock(VX_I2C_KHZ * 1000u);
            g_i2c_begun |= 2u;
        }
        return &Wire1;
    }
    if (!(g_i2c_begun & 1u)) {
        Wire.begin();
        Wire.setClock(VX_I2C_KHZ * 1000u);
        g_i2c_begun |= 1u;
    }
    return &Wire;
}

extern "C" int port_i2c_probe(int bus, int addr7)
{
    TwoWire *w = i2c_bus(bus);
    w->beginTransmission((uint8_t)addr7);
    return (w->endTransmission() == 0) ? 0 : -1;
}

extern "C" int port_i2c_write(int bus, int addr7, const void *buf, u32 len)
{
    TwoWire *w = i2c_bus(bus);
    /* one transaction: an SSD1306 stream starts with a control byte, so the
     * payload must not be split (Wire's transmit buffer is 255 bytes) */
    if (len > 250u) return -2;
    w->beginTransmission((uint8_t)addr7);
    w->write((const uint8_t *)buf, (size_t)len);
    return (w->endTransmission() == 0) ? 0 : -1;
}

extern "C" int port_i2c_read(int bus, int addr7, void *buf, u32 len)
{
    TwoWire *w = i2c_bus(bus);
    u8 *p = (u8 *)buf;
    if (len > 250u) return -2;
    if (w->requestFrom((uint8_t)addr7, (size_t)len) != (size_t)len) return -1;
    for (u32 i = 0; i < len; i++) p[i] = (u8)w->read();
    return 0;
}

/* ================================= DHT22 ================================= */
/* One-wire protocol: the host pulls the line low for >1 ms, releases it, the
 * sensor answers 80 us low + 80 us high and then sends 40 bits, each one a
 * 50 us low followed by a high whose length says 0 (26-28 us) or 1 (70 us).
 * Reading that needs a timer far finer than millis(); the 1 ms SysTick would
 * also wreck a 70 us measurement, so the DWT cycle counter is used (48 ticks
 * per microsecond on the RA4M1) with interrupts masked for the 5 ms window.
 * If the DWT is unavailable the code falls back to micros() with interrupts
 * left on - less accurate, still worth trying. */
static u8  g_dht_tried;
static u8  g_dht_dwt;
static u32 g_dht_per_us;

static void dht_arm(void)
{
    u32 a, b;
    if (g_dht_tried) return;
    g_dht_tried = 1;
    g_dht_per_us = SystemCoreClock / 1000000u;
    if (!g_dht_per_us) g_dht_per_us = 48u;
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    a = DWT->CYCCNT;
    R_BSP_SoftwareDelay(50, BSP_DELAY_UNITS_MICROSECONDS);
    b = DWT->CYCCNT;
    g_dht_dwt = ((b - a) > 100u) ? 1u : 0u;      /* ~2400 cycles per 50 us */
}

static inline u32 dht_tick(void)
{
    return g_dht_dwt ? DWT->CYCCNT : (u32)micros();
}

static inline u32 dht_ticks(u32 us)
{
    return g_dht_dwt ? (us * g_dht_per_us) : us;
}

extern "C" int port_dht_raw(int pin, u8 out[5])
{
    u8 d[5];
    u32 t;
    int i;

    dht_arm();
    d[0] = d[1] = d[2] = d[3] = d[4] = 0;

    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
    delay(3);                             /* >1 ms start pulse */
    pinMode(pin, INPUT_PULLUP);           /* release: the sensor drives it */

    if (g_dht_dwt) __disable_irq();

    t = dht_tick();
    while (digitalRead(pin) == HIGH && (dht_tick() - t) < dht_ticks(200u)) { }
    t = dht_tick();
    while (digitalRead(pin) == LOW  && (dht_tick() - t) < dht_ticks(200u)) { }
    t = dht_tick();
    while (digitalRead(pin) == HIGH && (dht_tick() - t) < dht_ticks(200u)) { }
    if ((dht_tick() - t) < dht_ticks(20u)) {          /* no 80 us answer */
        if (g_dht_dwt) __enable_irq();
        return -1;
    }

    for (i = 0; i < 40; i++) {
        u32 hi;
        t = dht_tick();
        while (digitalRead(pin) == LOW  && (dht_tick() - t) < dht_ticks(200u)) { }
        t = dht_tick();
        while (digitalRead(pin) == HIGH && (dht_tick() - t) < dht_ticks(200u)) { }
        hi = dht_tick() - t;
        if (hi > dht_ticks(200u)) {
            if (g_dht_dwt) __enable_irq();
            return -2;
        }
        d[i >> 3] <<= 1;
        if (hi > dht_ticks(40u)) d[i >> 3] |= 1u;     /* 70 us = one, 27 us = zero */
    }

    if (g_dht_dwt) __enable_irq();
    for (i = 0; i < 5; i++) out[i] = d[i];
    return 0;
}

/* ================================== halt ================================= */
extern "C" void port_halt(const char *msg)
{
    Serial.print("\r\n*** ");
    Serial.print(msg);
    Serial.print(" ***\r\n");
    Serial.flush();
    delay(50);
    NVIC_SystemReset();                   /* REBOOT from the shell */
}
