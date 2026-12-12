#pragma once
#include <stdbool.h>
#include <stddef.h>
#ifdef __cplusplus
extern "C" {
#endif

// Join a saved network (saved_wifi.h), run `work`, then switch Wi-Fi off again. Blocking.
// Returns false when no saved network can be joined.
bool sta_session(void (*work)(void *ctx), void *ctx);
// Names of the networks on the air (strongest first, no duplicates).
size_t sta_scan(char names[][33], bool open[], size_t max); // open[i]: network i has no password
// HTTPS GET into buf (NUL terminated); only inside a session.
bool sta_get(const char *url, char *buf, size_t size);

#ifdef __cplusplus
}
#endif
