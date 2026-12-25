/* vx_kern.h - kernel side helpers shared by shell.c / syslib.c / kernel.c */
#ifndef VX_KERN_H
#define VX_KERN_H

#include "vx.h"

/* tiny output helpers (no stdio on the MCU) */
void k_putc(char c);
void k_puts(const char *s);
void k_putint(i32 v);
void k_putuint(u32 v);
void k_puthex(u32 v);
void k_puthex4(u32 v);              /* 4 hex digits, for 16-bit addresses */
void k_puthex2(u32 v);              /* 2 hex digits, for I2C addresses */
void k_putpad(i32 v, int width);      /* right aligned number, width columns */
void k_newline(void);
void k_crlf(void);

/* small string helpers (kernel side) */
u32  ks_len(const char *s);
int  ks_cmp(const char *a, const char *b);
void ks_copy(char *dst, const char *src, u32 max);
void ks_cat(char *dst, const char *src, u32 max);
int  ks_ieq(const char *a, const char *b);        /* case-insensitive */
int  ks_starts(const char *s, const char *prefix);/* case-insensitive */
u32  ks_atou(const char *s);                      /* decimal, 0 on garbage */

/* shell */
void sh_line(const char *line);       /* execute one command line          */
void sh_prompt(void);
void sh_init(void);
void sh_poll(void);                   /* called from the kernel main loop   */
int  sh_busy(void);                   /* a foreground task owns the console */
void sh_quiet(int on);                /* suppress "finished" chatter        */
int  sh_quiet_on(void);
extern int sh_echo_on;

/* console line editor (kernel.c) */
int         console_line_ready(void);
const char *console_take_line(void);
void        console_reset_line(void);

#endif /* VX_KERN_H */
