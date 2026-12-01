#include "common/yappo_crc32c.h"

uint32_t YAP_crc32c_extend(uint32_t checksum, const unsigned char *data, size_t length) {
  uint32_t crc = ~checksum;
  size_t i;
  for (i = 0U; i < length; i++) {
    unsigned int bit;
    crc ^= data[i];
    for (bit = 0U; bit < 8U; bit++)
      crc = (crc >> 1U) ^ ((crc & 1U) ? UINT32_C(0x82f63b78) : 0U);
  }
  return ~crc;
}
