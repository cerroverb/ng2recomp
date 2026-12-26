// Reading a release archive (updater.h archive_extract): .tar.gz
// (ustar, with GNU and pax long names), streamed: nothing is held whole in memory.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>
#include <zlib.h>

#include "updater.h"

#define CHUNK (1 << 16)

static bool fail(char *error, size_t size, const char *fmt, const char *name) {
    snprintf(error, size, fmt, name);
    return false;
}

static bool write_all(SDL_IOStream *out, const void *data, size_t n) { return SDL_WriteIO(out, data, n) == n; }

// ---- tar.gz
typedef struct {
    SDL_IOStream *in;
    z_stream z;
    uint8_t ibuf[CHUNK];
    bool end;
} Gz;

static bool gz_read(Gz *g, void *buf, size_t n) {
    g->z.next_out = buf, g->z.avail_out = (uInt)n;
    while (g->z.avail_out) {
        if (!g->z.avail_in) {
            size_t got = SDL_ReadIO(g->in, g->ibuf, CHUNK);
            if (!got) return false;
            g->z.next_in = g->ibuf, g->z.avail_in = (uInt)got;
        }
        int zr = inflate(&g->z, Z_NO_FLUSH);
        if (zr == Z_STREAM_END) {  // (another gzip member may follow)
            if (inflateReset(&g->z) != Z_OK) return false;
        } else if (zr != Z_OK && zr != Z_BUF_ERROR) {
            return false;
        }
    }
    return true;
}

static uint64_t octal(const uint8_t *p, size_t n) {
    uint64_t v = 0;
    for (size_t i = 0; i < n && p[i] >= '0' && p[i] <= '7'; i++) v = v * 8 + (p[i] - '0');
    return v;
}

// a pax header's "path=" record (the long name)
static void pax_path(const char *data, size_t n, char *name, size_t size) {
    for (size_t at = 0; at < n;) {
        size_t len = (size_t)strtoul(data + at, NULL, 10);
        if (!len || at + len > n) return;
        const char *rec = memchr(data + at, ' ', len);
        if (rec && !strncmp(rec + 1, "path=", 5)) {
            const char *v = rec + 6;
            snprintf(name, size, "%.*s", (int)(data + at + len - 1 - v), v);
        }
        at += len;
    }
}

static bool tar_extract(SDL_IOStream *in, ArchiveEntry entry, void *ctx, char *error, size_t size) {
    Gz *g = calloc(1, sizeof *g);
    if (!g || inflateInit2(&g->z, 16 + MAX_WBITS) != Z_OK) { free(g); return fail(error, size, "%s", "zlib failed"); }
    g->in = in;
    static uint8_t buf[CHUNK];
    uint8_t h[512];
    char longname[1024] = "";
    bool ok = true;
    for (;;) {
        if (!gz_read(g, h, 512)) { ok = fail(error, size, "%s", "damaged or cut short .tar.gz"); break; }
        bool zero = true;
        for (int i = 0; i < 512 && zero; i++) zero = !h[i];
        if (zero) break;  // (the end)
        uint64_t len = octal(h + 124, 12), padded = (len + 511) & ~(uint64_t)511;
        char type = (char)h[156], name[1024];
        if (longname[0]) {
            snprintf(name, sizeof name, "%s", longname);
            longname[0] = 0;
        } else if (!memcmp(h + 257, "ustar", 5) && h[345]) {
            snprintf(name, sizeof name, "%.155s/%.100s", (const char *)h + 345, (const char *)h);
        } else {
            snprintf(name, sizeof name, "%.100s", (const char *)h);
        }
        if (type == 'L' || type == 'x') {  // the next entry's long name
            char *data = len < sizeof longname * 4 ? malloc(padded + 1) : NULL;
            if (!data || !gz_read(g, data, padded)) { free(data); ok = fail(error, size, "%s", "damaged .tar.gz"); break; }
            data[len] = 0;
            if (type == 'L') snprintf(longname, sizeof longname, "%s", data);
            else pax_path(data, len, longname, sizeof longname);
            free(data);
            continue;
        }
        bool file = type == '0' || type == 0, dir = type == '5';
        SDL_IOStream *out = file || dir ? entry(ctx, name, dir, (unsigned)octal(h + 100, 8) & 07777) : NULL;
        // (links and the rest: skipped)
        for (uint64_t left = padded; left;) {
            size_t n = left < CHUNK ? (size_t)left : CHUNK;
            if (!gz_read(g, buf, n)) { ok = fail(error, size, "%s: damaged or cut short .tar.gz", name); break; }
            uint64_t data = padded - left < len ? len - (padded - left) : 0;
            if (out && !write_all(out, buf, data < n ? (size_t)data : n))
                ok = fail(error, size, "%s: can't write (disk full?)", name);
            left -= n;
            if (!ok) break;
        }
        if (out && !SDL_CloseIO(out) && ok) ok = fail(error, size, "%s: can't write (disk full?)", name);
        if (!ok) break;
    }
    inflateEnd(&g->z);
    free(g);
    return ok;
}

bool archive_extract(const char *path, ArchiveEntry entry, void *ctx, char *error, size_t size) {
    SDL_IOStream *in = SDL_IOFromFile(path, "rb");
    if (!in) return fail(error, size, "can't open %s", path);
    bool ok = tar_extract(in, entry, ctx, error, size);
    SDL_CloseIO(in);
    return ok;
}
