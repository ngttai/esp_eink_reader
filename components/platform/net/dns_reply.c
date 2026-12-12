#include "dns_reply.h"

#include <string.h>

#define DNS_HEADER 12
#define DNS_TTL_S 10 // short: a phone that leaves the hotspot soon asks its own network again

size_t dns_reply(const uint8_t *query, size_t len, uint8_t *out, size_t cap, const uint8_t ip[4])
{
    if (query == NULL || out == NULL || len < DNS_HEADER) {
        return 0;
    }
    const uint8_t flags_hi = query[2];
    if ((flags_hi & 0x80) != 0 || ((flags_hi >> 3) & 0x0F) != 0) { // a reply, or not a standard query
        return 0;
    }
    if (query[4] != 0 || query[5] != 1) { // exactly one question
        return 0;
    }
    // The name: labels of at most 63 bytes, no compression in a question, 255 bytes at most.
    size_t p = DNS_HEADER;
    for (;;) {
        if (p >= len) {
            return 0;
        }
        const uint8_t label = query[p];
        if (label == 0) {
            ++p;
            break;
        }
        if (label > 63 || p - DNS_HEADER + label + 1 > 255) {
            return 0;
        }
        p += (size_t)label + 1;
    }
    if (p + 4 > len) {
        return 0;
    }
    const unsigned qtype = ((unsigned)query[p] << 8) | query[p + 1];
    const unsigned qclass = ((unsigned)query[p + 2] << 8) | query[p + 3];
    const size_t question_end = p + 4;
    const int answer = qtype == 1 && qclass == 1; // A, IN
    const size_t total = question_end + (answer ? 16 : 0);
    if (total > cap) {
        return 0;
    }
    memcpy(out, query, question_end);
    out[2] = (uint8_t)(0x80 | 0x04 | (flags_hi & 0x01)); // response, authoritative, the query's RD
    out[3] = 0x80;                                       // RA, no error
    out[4] = 0;
    out[5] = 1;
    out[6] = 0;
    out[7] = answer ? 1 : 0;
    memset(out + 8, 0, 4); // no authority, no additional records
    if (answer) {
        uint8_t *a = out + question_end;
        const uint8_t rr[16] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, DNS_TTL_S, 0, 4, ip[0], ip[1], ip[2], ip[3]};
        memcpy(a, rr, sizeof(rr));
    }
    return total;
}
