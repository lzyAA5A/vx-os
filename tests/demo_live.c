/* live DHT22 panel: PUT LIVE.C, START LIVE.C, KILL <pid> to stop */
char g_row[24];
int g_p;
void pc(int c)
{
 if (g_p < 21) { g_row[g_p] = c; g_p = g_p + 1; }
 g_row[g_p] = 0;
}
void num(int v)
{
 int ip, i, d, st;
 if (v < 0) { pc('-'); v = -v; }
 ip = v / 10;
 st = 0;
 for (i = 100; i >= 1; i = i / 10) {
  d = (ip / i) % 10;
  if (d != 0 || st != 0 || i == 1) { pc('0' + d); st = 1; }
 }
 pc('.');
 pc('0' + v % 10);
}
int main()
{
 int t, h;
 oled_clear();
 oled_text(0, "VX-OS THERMO  LIVE");
 oled_text(1, "DHT22 PIN7  I2C 0x3C");
 while (1) {
  t = dht_temp(7);
  h = dht_hum(7);
  if (h >= 0) {
   g_p = 0;
   pc('T'); pc(' '); num(t); pc('~'); pc('C');
   oled_text(2, g_row);
   g_p = 0;
   pc('H'); pc(' '); num(h); pc('%');
   oled_text(3, g_row);
   con_write("T="); con_writeint(t);
   con_write(" H="); con_writeint(h);
   con_writeln();
  } else {
   oled_text(2, "SENSOR ERROR");
   oled_text(3, "CHECK PIN 7");
  }
  sleep_ms(2100);
 }
}
