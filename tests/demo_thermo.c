/* DEMO.C - read the DHT22 and paint the result on the OLED.
 * This is byte-for-byte the snippet printed in README section 14; run
 *   _tmp\cctest.exe demo_thermo.c      (compile only - it sleeps, and cctest
 *                                       has no scheduler to wake it up again)
 * to prove the documented example really is valid C for the on-board compiler. */
int main() {
    int t, h, i;
    oled_clear();
    oled_text(0, "VX-OS THERMO");
    for (i = 0; i < 3; i = i + 1) {
        t = dht_temp(7);            /* tenths of a degree, -9999 on failure */
        h = dht_hum(7);             /* tenths of a percent, -1 on failure  */
        con_write("t="); con_writeint(t);
        con_write(" h="); con_writeint(h);
        con_writeln();
        if (t > 0) { oled_text(2, "DHT22 OK"); }
        if (t < 0) { oled_text(2, "DHT22 FAIL"); }
        oled_text(5, "PIN 7  A4/A5 I2C");
        sleep_ms(200);
    }
    return 0;
}
