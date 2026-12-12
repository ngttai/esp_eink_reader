#pragma once
#include <stdbool.h>
#include <stddef.h>

// Prefix for our own temporary files; such names are hidden and cannot be addressed.
#define PATH_TMP_PREFIX ".wt-"

// Decode %XX and '+' in place-safe fashion. Rejects bad escapes, NUL and overflow.
bool path_url_decode(const char *in, char *out, size_t out_len);

// Turn a decoded web path ("/a/b.epub", "/" = root) into "<root>/a/b.epub".
// Rejects "", ".", "..", control chars, \ : * ? " < > |, names starting with
// PATH_TMP_PREFIX, trailing dot/space, and anything that does not fit.
// *is_root is set when the web path names the root itself.
bool path_web_to_fs(const char *root, const char *web, char *out, size_t out_len, bool *is_root);

// True if a directory entry name should be hidden from listings.
bool path_is_hidden_name(const char *name);
