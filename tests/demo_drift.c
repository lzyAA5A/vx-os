char t[24];
char r[24];
int p;
int c0;
int m0;
void pc(int c){if(p<21){r[p]=c;p=p+1;}r[p]=0;}
void num(int v){int i;if(v<0){pc(45);v=-v;}i=v/10;if(i>=100)pc('0'+i/100%10);if(i>=10)pc('0'+i/10%10);pc('0'+i%10);pc(46);pc('0'+v%10);}
void two(int v){pc('0'+v/10);pc('0'+v%10);}
int sod(char*s){return((s[11]-48)*10+s[12]-48)*3600+((s[14]-48)*10+s[15]-48)*60+(s[17]-48)*10+s[18]-48;}
void main(){
int m,now,ms,d,x;
oled_clear();
p=0;pc(82);pc(84);pc(67);oled_text(0,r);
rtc_now(t);
c0=sod(t);m0=time_ms();
while(1){
rtc_now(t);m=time_ms();
now=sod(t);ms=m-m0;
oled_text(1,t);
x=(c0+ms/1000)%86400;
p=0;pc(77);pc(67);pc(85);pc(32);two(x/3600);pc(58);two(x/60%60);pc(58);two(x%60);
oled_text(2,r);
d=ms-(now-c0)*1000;
p=0;pc(100);if(d<0){pc(45);d=-d;}else pc(43);
num(d/100);pc(115);
oled_text(3,r);
p=0;pc(84);num(dht_temp(7));pc(126);pc(67);pc(32);pc(72);num(dht_hum(7));pc(37);
oled_text(4,r);
sleep_ms(1000);
}
}
