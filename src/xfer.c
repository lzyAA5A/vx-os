/* xfer.c - host <-> device file transfer over the console (XMODEM-style).
 *
 * Design notes
 *  - 128-byte blocks: the same size as a VX-OS filesystem block, so a data
 *    packet is appended to the file with one fs_append_file() call.
 *  - CRC16 (0x1021, init 0) over the 128 payload bytes, big endian - the
 *    standard XMODEM-CRC checksum, so any terminal program that speaks
 *    XMODEM-CRC can be made to work with a small adapter.
 *  - The HOST always drives: it sends the command line, then the device either
 *    announces READY and polls with 'C' (PUT) or waits for the host's 'C'
 *    after announcing SENDING (GET).  Nothing is ever sent blind.
 *  - Transfers are exclusive: the shell is inside the command, so no other
 *    task runs and no console echo can corrupt the byte stream.
 */
#include "vx_xfer.h"
#include "vx_fs.h"
#include "vx_kern.h"
#include "vx_sched.h"

#define X_SOH   0x01
#define X_EOT   0x04
#define X_ACK   0x06
#define X_NAK   0x15
#define X_CAN   0x18
#define X_SUB   0x1A
#define X_CRCH  0x43              /* 'C' - "I speak CRC mode"            */

#define X_BLK   128u

static u16 crc16(const u8 *d, u32 n)
{
    u16 crc = 0;
    u32 i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= (u16)((u16)d[i] << 8);
        for (b = 0; b < 8; b++)
            crc = (u16)((crc & 0x8000u) ? (((u32)crc << 1) ^ 0x1021u) : ((u32)crc << 1));
    }
    return crc;
}

/* one raw byte from the console, with a timeout (-1 = nothing arrived) */
static int xgetc(u32 timeout_ms)
{
    u32 t0 = port_time_ms();
    for (;;) {
        int c = port_console_getc();
        if (c >= 0) return c;
        if ((u32)(port_time_ms() - t0) >= timeout_ms) return -1;
        port_idle();
    }
}

static void xputc(u8 c) { port_console_putc((char)c); }

/* drop whatever is still in the input buffer */
static void xdrain(void)
{
    u32 guard = 4096;
    while (guard-- && port_console_getc() >= 0) { }
}

/* -------------------------------------------------------------------- PUT -- */
/* Read one frame.
 *   returns X_SOH  : a good frame is in `data`, its block number in *pblk
 *           X_EOT  : the sender is done
 *           X_CAN  : the sender aborted
 *           -1     : timeout
 * A frame that arrives broken is NAKed and dropped; the receiver then hunts
 * for the next "SOH + complemented block number" pair.  Checking the
 * complement (instead of a bare SOH) matters: a payload byte may well be 0x01,
 * and syncing on it would lock the receiver onto the middle of a frame.
 * `have_soh` is set when the caller already consumed the frame's SOH byte. */
static int xread_frame(u8 *data, int *pblk, int have_soh)
{
    for (;;) {
        int hdr, blk, nblk, i, ch, cl;
        u16 crc;

        if (have_soh) { hdr = X_SOH; have_soh = 0; }
        else {
            hdr = xgetc(30000);
            if (hdr < 0) return -1;
            if (hdr == X_EOT || hdr == X_CAN) return hdr;
            if (hdr != X_SOH) continue;        /* noise while hunting */
        }

        blk  = xgetc(400);
        nblk = xgetc(400);
        if (blk < 0 || nblk < 0) return -1;
        if (((blk + nblk) & 0xFF) != 0xFF) {
            xputc(X_NAK);
#ifdef VX_XFER_DEBUG
            k_puts("[bad header]\r\n");
#endif
            continue;
        }

        for (i = 0; i < (int)X_BLK; i++) {
            int v = xgetc(1500);
            if (v < 0) break;
            data[i] = (u8)v;
        }
        ch = xgetc(1500);
        cl = xgetc(1500);
        if (i < (int)X_BLK || ch < 0 || cl < 0) {
            xputc(X_NAK);
#ifdef VX_XFER_DEBUG
            k_puts("[short frame]\r\n");
#endif
            continue;
        }

        crc = (u16)(((u16)ch << 8) | (u16)cl);
#ifdef VX_XFER_DEBUG
        k_puts("[f blk=");  k_putuint((u32)blk);
        k_puts(" exp=");    k_putuint((u32)*pblk);
        k_puts(" crc=");    k_puthex((u32)crc);
        k_puts(" got=");    k_puthex((u32)crc16(data, X_BLK));
        k_puts("]\r\n");
#endif
        if (crc != crc16(data, X_BLK)) {
            xputc(X_NAK);
#ifdef VX_XFER_DEBUG
            k_puts("[bad crc]\r\n");
#endif
            continue;
        }
        *pblk = blk;
        return X_SOH;
    }
}

/* Receive a file from the host into `path`. */
void xfer_put(const char *path)
{
    u8 data[X_BLK];
    u32 size = 0, written = 0;
    u8 wrote = 0;                      /* anything appended yet?          */
    int expect = 0;                    /* 0 = the header packet           */
    int blk = 0, r, tries;

    k_puts("READY\r\n");
    xdrain();

    /* handshake: advertise CRC mode until the sender's first SOH shows up */
    for (tries = 0; ; tries++) {
        xputc(X_CRCH);
        r = xgetc(600);
        if (r == X_SOH) break;
        if (r == X_CAN) { k_puts("cancelled\r\n"); return; }
        if (tries >= 40) { k_puts("transfer timeout\r\n"); return; }
    }

    r = xread_frame(data, &blk, 1);      /* 1: the SOH is already eaten */
    for (;;) {
        if (r < 0) { k_puts("transfer timeout\r\n"); goto fail; }
        if (r == X_CAN) { k_puts("cancelled\r\n"); goto fail; }
        if (r == X_EOT) { xputc(X_ACK); break; }

        if (blk == ((expect - 1) & 0xFF)) {
            xputc(X_ACK);                /* duplicate: ack, store nothing   */
        } else if (blk != (expect & 0xFF)) {
            xputc(X_CAN);
            k_puts("out of order\r\n");
            goto fail;
        } else if (expect == 0) {
            /* header packet: "NAME\0" + decimal size */
            u32 k = 0, freeb;
            while (k < X_BLK && data[k]) k++;
            k++;
            size = 0;
            while (k < X_BLK && data[k] >= '0' && data[k] <= '9') {
                size = size * 10u + (u32)(data[k] - '0');
                k++;
            }
            /* the old file is released first, so its blocks count as free */
            fs_delete(path);
            freeb = fs_free_bytes();
            if ((size + X_BLK - 1u) / X_BLK * X_BLK > freeb) {
                xputc(X_CAN);
                k_puts("not enough room: ");
                k_putuint(size);
                k_puts(" bytes needed, ");
                k_putuint(freeb);
                k_puts(" free\r\n");
                goto fail;                   /* nothing written yet */
            }
            xputc(X_ACK);
            expect++;
        } else {
            u32 chunk = X_BLK;
            if (written + chunk > size) chunk = size - written;
            if (chunk) {
                if (fs_append_file(path, data, chunk) != 0) {
                    xputc(X_CAN);
                    k_puts("write failed at byte ");
                    k_putuint(written);
                    k_crlf();
                    goto fail;
                }
                written += chunk;
                wrote = 1;
            }
            xputc(X_ACK);
            expect++;
        }
        r = xread_frame(data, &blk, 0);
    }

    k_puts("OK ");
    k_putuint(written);
    k_puts(" bytes\r\n");
    return;

fail:
    /* never leave half a file behind on a disk this small */
    if (wrote) fs_delete(path);
    return;
}

/* -------------------------------------------------------------------- GET -- */
/* Send `path` to the host. */
static int xsend_block(u8 blk, const u8 *data)
{
    u32 i, tries;
    u16 crc = crc16(data, X_BLK);

    for (tries = 0; tries < 12; tries++) {
        int r;
        xputc(X_SOH);
        xputc(blk);
        xputc((u8)(0xFFu - blk));
        for (i = 0; i < X_BLK; i++) xputc(data[i]);
        xputc((u8)(crc >> 8));
        xputc((u8)(crc & 0xFF));
        r = xgetc(3000);
        if (r == X_ACK) return 0;
        if (r == X_CAN) return -1;
    }
    return -1;
}

void xfer_get(const char *path)
{
    u8 data[X_BLK];
    u8 idx;
    u32 size, off;
    int blk = 1, tries;
    const char *base;
    u32 k;

    if (fs_resolve(path, &idx) != 0 || fs_is_dir(idx)) {
        k_puts("no such file\r\n");
        return;
    }
    size = fs_file_size(path);

    k_puts("SENDING ");
    k_putuint(size);
    k_puts(" bytes\r\n");
    xdrain();

    /* the receiver starts the transfer */
    for (tries = 0; ; tries++) {
        int c = xgetc(20000);
        if (c == X_CRCH || c == X_NAK) break;
        if (c == X_CAN) { k_puts("cancelled\r\n"); return; }
        if (tries >= 5) { k_puts("transfer timeout\r\n"); return; }
    }

    /* header packet: name (no directory part) + decimal size */
    for (k = 0; k < X_BLK; k++) data[k] = 0;
    base = path;
    for (k = 0; path[k]; k++) if (path[k] == '\\' || path[k] == '/') base = path + k + 1;
    {
        u32 n = 0;
        while (base[n] && n + 1 < VX_SYM_LEN) { data[n] = (u8)base[n]; n++; }
        n++;
        /* decimal size right after the NUL */
        {
            char dec[11];
            u32 d = 0, v = size;
            if (v == 0) dec[d++] = '0';
            while (v) { dec[d++] = (char)('0' + (v % 10u)); v /= 10u; }
            while (d > 0 && n < X_BLK) data[n++] = (u8)dec[--d];
        }
    }
    if (xsend_block(0, data) != 0) { k_puts("transfer aborted\r\n"); return; }

    for (off = 0; off < size; ) {
        u32 chunk = size - off;
        u32 i;
        if (chunk > X_BLK) chunk = X_BLK;
        for (i = 0; i < X_BLK; i++) data[i] = X_SUB;
        if (fs_read_part(path, off, data, chunk) < 0) {
            xputc(X_CAN);
            k_puts("read error\r\n");
            return;
        }
        if (xsend_block((u8)blk, data) != 0) { k_puts("transfer aborted\r\n"); return; }
        blk++;
        off += chunk;
    }

    /* end of transmission */
    for (tries = 0; tries < 12; tries++) {
        int r;
        xputc(X_EOT);
        r = xgetc(3000);
        if (r == X_ACK) break;
        if (r == X_CAN) { k_puts("cancelled\r\n"); return; }
    }
    k_puts("OK ");
    k_putuint(size);
    k_puts(" bytes sent\r\n");
}
