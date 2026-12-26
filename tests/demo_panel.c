/* panel: RTC date/time + DHT22 kept on the OLED (source limit is 1023 B) */
char g_t[24];
char g_r[24];
int g_p;
void pc(int c){if(g_p<21){g_r[g_p]=c;g_p=g_p+1;}g_r[g_p]=0;}
void num(int v){
int ip,i,d,st;
if(v<0){pc('-');v=-v;}
ip=v/10;st=0;
for(i=100;i>=1;i=i/10){d=(ip/i)%10;if(d!=0||st!=0||i==1){pc('0'+d);st=1;}}
pc('.');pc('0'+v%10);
}
int main(){
int t,h;
oled_clear();
oled_text(0,"VX-OS PANEL");
while(1){
if(rtc_now(g_t)==0)oled_text(1,g_t);
else oled_text(1,"NO RTC 0x32");
t=dht_temp(7);h=dht_hum(7);
if(h>=0){
g_p=0;pc('T');pc(' ');num(t);pc('~');pc('C');oled_text(2,g_r);
g_p=0;pc('H');pc(' ');num(h);pc('%');oled_text(3,g_r);
con_write("T=");con_writeint(t);con_write(" H=");con_writeint(h);con_writeln();
}else{oled_text(2,"DHT22 ERROR");oled_text(3,"CHECK PIN 7");}
sleep_ms(1000);
}
}
