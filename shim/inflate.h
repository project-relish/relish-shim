#pragma once
#include <stdint.h>

/*
 * Raw DEFLATE (RFC 1951) decoder for compressed payloads (2026-12-11). Decodes in[0..inlen) into out[0..outmax);
 * returns the number of bytes written, or -1 if the stream is bad or does not fit. No allocation, no tables with
 * pointers (the shim runs unrelocated); ~1.5 KiB of stack.
 */
int64_t inflate_raw(uint8_t *out, uint64_t outmax, const uint8_t *in, uint64_t inlen);
