// Replies of the hotspot's DNS server (captive portal): every name is this device. Plain C, no ESP-IDF, so the
// PC simulator tests it.
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
#include <stddef.h>
#include <stdint.h>

// The reply to one DNS query: an A query (class IN) gets `ip`, any other type an empty answer (so a phone asking
// for IPv6 or HTTPS records does not wait for a timeout). Only the question is copied back: EDNS and other
// records of the query are dropped. Returns the reply length, or 0 when the packet gets no reply (a reply, not a
// standard query, not one question, malformed, or `cap` too small).
size_t dns_reply(const uint8_t *query, size_t len, uint8_t *out, size_t cap, const uint8_t ip[4]);

#ifdef __cplusplus
}
#endif
