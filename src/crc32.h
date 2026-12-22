/*
 * CRC32 for OpenLink ColdFire
 *
 * GDB-compatible CRC32 used by the qCRC packet.
 *
 * License: GPL v3
 */

#ifndef CRC32_H
#define CRC32_H

#include <stdint.h>

/*
 * Compute a GDB-compatible CRC32.
 *
 * Uses polynomial 0x04c11db7, MSB-first, no final XOR.
 *
 * @param buf   Data buffer
 * @param len   Length in bytes
 * @param init  Initial CRC value
 * @return      Computed CRC
 */
uint32_t xcrc32(const uint8_t *buf, uint32_t len, uint32_t init);

#endif /* CRC32_H */