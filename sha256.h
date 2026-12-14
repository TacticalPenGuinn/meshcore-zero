#pragma once

#include <stddef.h>
#include <stdint.h>

// First 16 bytes of SHA-256. Hashtag channel keys are this digest of the name.
// Names fit in one block, so messages longer than 55 bytes are cut short.
void sha256_first16(const uint8_t* msg, size_t len, uint8_t out[16]);
