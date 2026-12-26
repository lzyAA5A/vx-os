/* demo_clock.c - SD2405 RTC on the OLED: rtc_now() fills "YYYY-MM-DD HH:MM:SS" */
char t[24];

void main()
{
    int rc, i;
    oled_clear();
    oled_text(0, "VX-OS CLOCK");
    rc = rtc_now(t);
    if (rc == 0) {
        oled_text(1, "SD2405 0x32 OK");
        oled_text(3, t);
        con_write(t);
        con_writeln();
    } else {
        oled_text(1, "NO CLOCK");
        con_write("rtc_now rc=");
        con_writeint(rc);
        con_writeln();
    }
    for (i = 0; i < 5; i++) {
        sleep_ms(1000);
        rc = rtc_now(t);
        if (rc == 0) oled_text(3, t);
    }
    oled_text(5, "done");
    con_write("clock demo done");
    con_writeln();
}
