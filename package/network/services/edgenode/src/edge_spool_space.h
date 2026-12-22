#pragma once

#include <stdint.h>

/* Firmware and spooling share /tmp. Round up and avoid overflowing the
 * intermediate byte count on large filesystems or 32-bit targets. */
static inline uint64_t edge_tmpfs_reserved_blocks(uint64_t blocks) {
    return blocks / 100U * 15U + (blocks % 100U * 15U + 99U) / 100U;
}
