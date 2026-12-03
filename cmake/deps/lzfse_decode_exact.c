/* Runs the LZFSE decoder of lzfse_decode.c and reports what
   lzfse_decode_buffer() does not: the decoder status (LZFSE_STATUS_OK only
   after the end-of-stream block), the bytes written, and the source bytes
   read, so the caller can tell an exact stream from a longer or shorter one. */
#include "lzfse_internal.h"

#include <string.h>

int packer_lzfse_decode(uint8_t *dst, size_t dst_size, const uint8_t *src, size_t src_size, void *scratch,
                        size_t *written, size_t *read) {
  lzfse_decoder_state *s = (lzfse_decoder_state *)scratch;
  memset(s, 0x00, sizeof(*s));
  s->src = src;
  s->src_begin = src;
  s->src_end = src + src_size;
  s->dst = dst;
  s->dst_begin = dst;
  s->dst_end = dst + dst_size;
  const int status = lzfse_decode(s);
  *written = (size_t)(s->dst - dst);
  *read = (size_t)(s->src - src);
  return status;
}
