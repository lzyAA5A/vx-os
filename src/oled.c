/* oled.c - SSD1306 128x64 OLED driver over I2C.
 *
 * The panel is a 128-byte-wide, 8-page-tall bit of display RAM; a "page" is 8
 * pixels high and each byte in it is one column with bit 0 at the top.  That
 * is exactly the layout of the 5x7 font table in vx_font.h, so drawing text is
 * a straight copy with no bit shuffling - and no 1 KB framebuffer, which this
 * part cannot afford: we keep a 168-byte text grid and rebuild one page at a
 * time (128 bytes + control byte = one I2C transaction).
 *
 * Only the cells that are on screen are remembered: writing past column 21 is
 * clamped, lower case is folded to upper case (the font has no lower case).
 */
#include "vx.h"
#include "vx_dev.h"
#include "vx_font.h"
#include "vx_kern.h"

static char g_grid[OLED_ROWS][OLED_COLS + 1];
static u8   g_present;
static u8   g_addr;
static u8   g_inited;

/* the drivers only use bus 0 (A4/A5); the Qwiic header stays free for
 * extensions */
#define OLED_BUS 0

static int oled_cmd(const u8 *c, u32 n)
{
    u8 buf[32];
    if (n > (u32)(sizeof(buf) - 1)) return -1;
    buf[0] = 0x00;                     /* control byte: command stream follows */
    for (u32 i = 0; i < n; i++) buf[1 + i] = c[i];
    return port_i2c_write(OLED_BUS, g_addr, buf, n + 1);
}

/* the standard SSD1306 128x64 power-up sequence: charge pump on, horizontal
 * addressing, COM scan reversed so row 0 is at the top */
static const u8 g_init_seq[] = {
    0xAE,                    /* display off while we configure            */
    0xD5, 0x80,              /* display clock divide                      */
    0xA8, 0x3F,              /* multiplex ratio: 64 rows                  */
    0xD3, 0x00,              /* no display offset                         */
    0x40,                    /* start line 0                              */
    0x8D, 0x14,              /* charge pump on                            */
    0x20, 0x00,              /* horizontal addressing mode                */
    0xA1,                    /* segment remap: column 127 -> SEG0         */
    0xC8,                    /* COM scan direction: remapped (not flipped) */
    0xDA, 0x12,              /* COM pins: alternative, no remap           */
    0x81, 0xCF,              /* contrast                                  */
    0xD9, 0xF1,              /* pre-charge period                         */
    0xDB, 0x40,              /* VCOMH deselect level                      */
    0xA4,                    /* resume from display RAM                   */
    0xA6,                    /* normal (not inverted) video               */
    0x2E,                    /* deactivate scroll                         */
    0xAF                     /* display on                                */
};

static u8 font_index(char c)
{
    u8 u = (u8)c;
    if (u == '~') return VX_FONT_DEGREE;           /* degree sign */
    if (u >= 'a' && u <= 'z') u -= 0x20;           /* fold to upper case */
    if (u >= 0x20 && u <= 0x5F) return (u8)(u - 0x20);
    return (u8)('?' - 0x20);
}

int oled_present(void)
{
    return g_present ? 1 : 0;
}

int oled_addr(void)
{
    return g_addr;
}

static void grid_spaces(void)
{
    for (int r = 0; r < OLED_ROWS; r++) {
        for (int c = 0; c < OLED_COLS; c++) g_grid[r][c] = ' ';
        g_grid[r][OLED_COLS] = 0;
    }
}

/* send one page: 128 column bytes built from the text grid, row r */
static int oled_page(int r)
{
    u8 head[4];
    u8 data[1 + OLED_COLS * 6 + 2];
    u32 n = 1;
    int c;

    if (!g_present) return -1;
    head[0] = 0xB0 | (u8)(r & 7);      /* page start address */
    head[1] = 0x00;                    /* column low nibble  */
    head[2] = 0x10;                    /* column high nibble */
    if (oled_cmd(head, 3) != 0) return -2;

    data[0] = 0x40;                    /* control byte: display data */
    for (c = 0; c < OLED_COLS; c++) {
        const u8 *g = vx_font5x7[font_index(g_grid[r][c])];
        for (int k = 0; k < 5; k++) data[n++] = g[k];
        data[n++] = 0x00;              /* one column of spacing */
    }
    while (n < (u32)sizeof(data)) data[n++] = 0x00;   /* 128 columns total */
    return port_i2c_write(OLED_BUS, g_addr, data, n);
}

int oled_init(void)
{
    if (g_inited) return g_present ? 0 : -1;
    g_inited = 1;
    grid_spaces();

    if (port_i2c_probe(OLED_BUS, OLED_ADDR_A) == 0) g_addr = OLED_ADDR_A;
    else if (port_i2c_probe(OLED_BUS, OLED_ADDR_B) == 0) g_addr = OLED_ADDR_B;
    else { g_addr = 0; g_present = 0; return -1; }

    g_present = 1;
    if (oled_cmd(g_init_seq, (u32)sizeof(g_init_seq)) != 0) {
        g_present = 0;
        return -2;
    }
    oled_clear();
    return 0;
}

void oled_clear(void)
{
    grid_spaces();
    if (!g_present) return;
    for (int r = 0; r < OLED_ROWS; r++) (void)oled_page(r);
}

int oled_flush(void)
{
    int rc = 0;
    if (!g_present) return -1;
    for (int r = 0; r < OLED_ROWS; r++) {
        int p = oled_page(r);
        if (p != 0) rc = p;
    }
    return rc;
}

int oled_text(int row, const char *s)
{
    int i = 0;
    if (row < 0 || row >= OLED_ROWS) return -1;
    if (!g_inited) (void)oled_init();
    while (s && s[i] && i < OLED_COLS) {
        g_grid[row][i] = s[i];
        i++;
    }
    while (i < OLED_COLS) g_grid[row][i++] = ' ';
    g_grid[row][OLED_COLS] = 0;
    if (!g_present) return -1;
    return oled_page(row);
}

void oled_row_text(int row, char *out, int outlen)
{
    int i;
    if (row < 0 || row >= OLED_ROWS || outlen <= 0) return;
    for (i = 0; i < OLED_COLS && i < outlen - 1; i++) out[i] = g_grid[row][i];
    out[i] = 0;
}
