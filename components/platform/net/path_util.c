#include "path_util.h"

#include <string.h>
#include <strings.h>

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool path_url_decode(const char *in, char *out, size_t out_len)
{
    if (!in || !out || out_len == 0) {
        return false;
    }
    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; ++i) {
        char c = in[i];
        if (c == '+') {
            c = ' ';
        } else if (c == '%') {
            const int hi = hex_val(in[i + 1]);
            const int lo = hi < 0 ? -1 : hex_val(in[i + 2]);
            if (hi < 0 || lo < 0) {
                return false;
            }
            c = (char)((hi << 4) | lo);
            i += 2;
        }
        if (c == '\0' || o + 1 >= out_len) {
            return false;
        }
        out[o++] = c;
    }
    out[o] = '\0';
    return true;
}

bool path_is_hidden_name(const char *name)
{
    return strncasecmp(name, PATH_TMP_PREFIX, strlen(PATH_TMP_PREFIX)) == 0;
}

static bool component_ok(const char *s, size_t len)
{
    if (len == 0 || len > 255) {
        return false;
    }
    if (len == 1 && s[0] == '.') {
        return false;
    }
    if (len == 2 && s[0] == '.' && s[1] == '.') {
        return false;
    }
    // FAT silently strips trailing dots/spaces, so "a." would alias "a".
    if (s[len - 1] == '.' || s[len - 1] == ' ') {
        return false;
    }
    if (len >= strlen(PATH_TMP_PREFIX) && strncasecmp(s, PATH_TMP_PREFIX, strlen(PATH_TMP_PREFIX)) == 0) {
        return false;
    }
    for (size_t i = 0; i < len; ++i) {
        const unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7f || strchr("\\:*?\"<>|", c)) {
            return false;
        }
        // FatFs also matches 8.3 short names ("WT-UP~1.TMP", "LONGBO~1.EPU"), which
        // would reach hidden temps or alias another file. Refuse "~<digits>" followed
        // by '.' or end of name.
        if (c == '~' && i + 1 < len && s[i + 1] >= '0' && s[i + 1] <= '9') {
            size_t j = i + 1;
            while (j < len && s[j] >= '0' && s[j] <= '9') {
                ++j;
            }
            if (j == len || s[j] == '.') {
                return false;
            }
        }
    }
    return true;
}

bool path_web_to_fs(const char *root, const char *web, char *out, size_t out_len, bool *is_root)
{
    if (!root || !web || !out || web[0] != '/') {
        return false;
    }
    size_t o = strlen(root);
    if (o + 1 > out_len) {
        return false;
    }
    memcpy(out, root, o + 1);

    bool any = false;
    const char *p = web;
    while (*p) {
        while (*p == '/') {
            ++p;
        }
        if (!*p) {
            break;
        }
        const char *start = p;
        while (*p && *p != '/') {
            ++p;
        }
        const size_t len = (size_t)(p - start);
        if (!component_ok(start, len)) {
            return false;
        }
        if (o + 1 + len + 1 > out_len) {
            return false;
        }
        out[o++] = '/';
        memcpy(out + o, start, len);
        o += len;
        out[o] = '\0';
        any = true;
    }
    if (is_root) {
        *is_root = !any;
    }
    return true;
}
