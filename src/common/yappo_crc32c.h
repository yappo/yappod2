#ifndef YAPPO_CRC32C_H
#define YAPPO_CRC32C_H

#include <stddef.h>
#include <stdint.h>

/* Start with zero. The returned checksum can be stored or extended with more bytes. */
uint32_t YAP_crc32c_extend(uint32_t checksum, const unsigned char *data, size_t length);

static inline uint32_t YAP_crc32c(const unsigned char *data, size_t length) {
  return YAP_crc32c_extend(0U, data, length);
}

#endif
