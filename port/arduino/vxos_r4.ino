/* vxos_r4.ino - VX-OS on the Arduino UNO R4 WiFi (Renesas RA4M1, Cortex-M4F).
 *
 * The board is a two-chip design: an ESP32-S3 acts as USB bridge + debug probe
 * and forwards the serial port to the RA4M1 over UART, so `Serial` here is the
 * shell console.  Everything the shell does - VM, MMU, scheduler, filesystem,
 * C compiler, extension loader - is the very same portable C code that runs in
 * the PC simulator (port/host_main.c); only the port_* functions below differ.
 *
 * Build:  see ../build_arduino.ps1  (arduino-cli + arduino:renesas_uno core)
 */
#include <Arduino.h>
#include "vx.h"

/* defined in vxport.cpp: paints the free native stack area so MEM can report
 * the real high-water mark (a wrong guess here means a silent reset). */
extern "C" void port_stack_probe_init(void);

void setup()
{
    port_stack_probe_init();      /* must run before anything uses the stack */
    Serial.begin(115200);
    /* give the USB bridge a moment, but never block forever */
    unsigned long t0 = millis();
    while (!Serial && (millis() - t0) < 2000u) { }
    os_init();                    /* banner, mount filesystem, run VXAUTO.BAT */
}

void loop()
{
    os_poll();                    /* one kernel iteration */
}
