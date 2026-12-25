/* vx_xfer.h - file transfer between a host PC and VX-OS over the console.
 *
 * Both directions use XMODEM/YMODEM-flavoured 128-byte blocks with a CRC16,
 * because that framing is self-synchronising (it does not care about the
 * console echo or a stray prompt) and its blocks are exactly the size of a
 * filesystem block on the device.
 *
 *   PUT <file>   host -> device   (the host drives it, the device is receiver)
 *   GET <file>   device -> host   (the host drives it, the device is sender)
 *
 * Packet layout:  SOH | block | 255-block | 128 data bytes | crc_hi | crc_lo
 *   block 0 is the header packet: "NAME\0" followed by the size in ASCII
 *   (the size is what lets the device write exactly `size` bytes instead of
 *   the 0x1A-padded blocks).
 */
#ifndef VX_XFER_H
#define VX_XFER_H

#include "vx.h"

void xfer_put(const char *path);   /* receive a file from the host  */
void xfer_get(const char *path);   /* send a file to the host       */

#endif /* VX_XFER_H */
