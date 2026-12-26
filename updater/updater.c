// Ninja Gaiden II updater, ported from MHGU Recomp's (github.com/morerokk/MHGURecomp, updater/, MIT: updater/LICENSE).
// Started in place of ng2, it asks GitHub for this fork's latest release, installs it over the folder it sits in when it
// is newer than this build (after asking), and starts the game with the arguments it was given.
//
// - The archive must match its asset's size and SHA-256 (the digest GitHub keeps for every upload).
// - Only the files the release carries are written, never game_files/. Each file replaced is kept in update/backup/ and
//   put back if the install stops halfway.
// - No connection or GitHub's rate limit: the game starts as it is. A failed install leaves the window open.
//
//   --update-auto        install without asking           --update-no-launch   don't start the game afterwards
//   --update-force       update a development build too   NG2_UPDATE_API=url   another "latest release" address (tests)
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "updater.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <unistd.h>
#define START_SCRIPT "ng2"
#define GAME_EXE "ng2.bin"
#define GAME_LIB "librexruntime.so"
#define ASSET_NAME "NinjaGaiden2-linux-arm64.tar.gz"
#define LATEST_URL "https://api.github.com/repos/cerroverb/ng2recomp/releases/latest"

// what the archive must never write (first path component, any case): the player's
static const char *const KEEP[] = {"game_files", "update"};

static char root[1024];  // the game folder (this executable's), with the separator at its end
static SDL_IOStream *logf;
static SDL_Mutex *lock;

void ulog(const char *fmt, ...) {  // (each call one whole line: stamped with the local time, as the game's log is)
    char buf[1024];
    SDL_Time now;
    SDL_DateTime t;
    int n = 0;
    if (SDL_GetCurrentTime(&now) && SDL_TimeToDateTime(now, &t, true))
        n = snprintf(buf, sizeof buf, "[%02d:%02d:%02d.%03d] ", t.hour, t.minute, t.second, t.nanosecond / 1000000);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf + n, sizeof buf - n, fmt, ap);
    va_end(ap);
    SDL_LockMutex(lock);
    fputs(buf, stderr);
    if (logf) SDL_WriteIO(logf, buf, strlen(buf)), SDL_FlushIO(logf);
    SDL_UnlockMutex(lock);
}

static void path(char *out, size_t size, const char *rel) { snprintf(out, size, "%s%s", root, rel); }

// ---- versions: "0.10.3" (or v0.10.3) as numbers; clean: nothing after them
static bool version(const char *s, int v[4], bool *clean) {
    memset(v, 0, 4 * sizeof *v);
    if (*s == 'v' || *s == 'V') s++;
    int n = 0;
    while (n < 4 && *s >= '0' && *s <= '9') {
        v[n++] = (int)strtol(s, (char **)&s, 10);
        if (*s != '.') break;
        s++;
    }
    if (clean) *clean = n > 0 && !*s;
    return n > 0;
}
static int version_cmp(const int a[4], const int b[4]) {
    for (int i = 0; i < 4; i++) if (a[i] != b[i]) return a[i] < b[i] ? -1 : 1;
    return 0;
}

// ---- files
static SDL_EnumerationResult SDLCALL rm_entry(void *arg, const char *dir, const char *name) {
    char p[2048];
    snprintf(p, sizeof p, "%s%s", dir, name);
    SDL_PathInfo info;
    if (SDL_GetPathInfo(p, &info) && info.type == SDL_PATHTYPE_DIRECTORY) SDL_EnumerateDirectory(p, rm_entry, arg);
    if (!SDL_RemovePath(p)) *(bool *)arg = false;
    return SDL_ENUM_CONTINUE;
}
static bool rm_tree(const char *p) {  // (true: gone)
    SDL_PathInfo info;
    if (!SDL_GetPathInfo(p, &info)) return true;
    bool ok = true;
    if (info.type == SDL_PATHTYPE_DIRECTORY) SDL_EnumerateDirectory(p, rm_entry, &ok);
    return SDL_RemovePath(p) && ok;
}
static bool exists(const char *p) { return SDL_GetPathInfo(p, NULL); }
static bool make_parent(const char *p) {
    char d[2048];
    snprintf(d, sizeof d, "%s", p);
    char *s = strrchr(d, '/'), *b = strrchr(d, '\\');
    if (b > s) s = b;
    if (!s) return true;
    *s = 0;
    return SDL_CreateDirectory(d);
}

// Is the game running from this folder? (It would go on with its old files, and load new ones it has not opened yet.)
static bool game_running(void) {
    char exe[4096], want[4096], got[4096];
    path(exe, sizeof exe, GAME_EXE);
    if (!realpath(exe, want)) return false;
    DIR *d = opendir("/proc");
    bool found = false;
    for (struct dirent *e; d && !found && (e = readdir(d));) {
        if (e->d_name[0] < '1' || e->d_name[0] > '9') continue;
        char link[300];
        snprintf(link, sizeof link, "/proc/%s/exe", e->d_name);
        ssize_t n = readlink(link, got, sizeof got - 1);
        if (n > 0) got[n] = 0, found = !strcmp(got, want);
    }
    if (d) closedir(d);
    return found;
}

// ---- what the window shows, set by the worker
enum { ST_CHECKING, ST_ASK, ST_DOWNLOADING, ST_INSTALLING, ST_DONE, ST_FAILED, ST_LAUNCH };
static SDL_AtomicInt state, answer, cancel, kb_done, kb_total;  // answer: 1 update, 2 not now
static char latest[64], failure[300];
static bool no_launch;  // (the game is running: don't start another)
static bool closed;
static bool launch_game = true;  // false: --update-no-launch, or the player chose "Update only"
static bool ask_launch;          // no --update-no-launch: the question offers "Update & launch" and "Update only", and
                                 // each question (Try again too) starts from launching the game
static char part[1100], part_tag[64];  // the checked download, kept when the game stopped the install
static bool part_ready;
static bool ask = true;  // false: --update-auto
static bool force;

static void set_state(int s) { SDL_SetAtomicInt(&state, s); }
static int failed(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int failed(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    SDL_LockMutex(lock);
    vsnprintf(failure, sizeof failure, fmt, ap);
    SDL_UnlockMutex(lock);
    va_end(ap);
    ulog("[update] failed: %s\n", failure);
    set_state(ST_FAILED);
    return 0;
}
static int quietly(const char *why) {  // nothing to do (or nothing worth bothering the player with): play
    ulog("[update] %s\n", why);
    set_state(ST_LAUNCH);
    return 0;
}

typedef struct { char *data; size_t size, cap; } Buf;
static bool to_buf(void *ctx, const void *data, size_t n) {
    Buf *b = ctx;
    if (b->size + n > (4u << 20)) return false;
    if (b->size + n + 1 > b->cap) {
        size_t cap = (b->size + n + 1) * 2;
        char *p = realloc(b->data, cap);
        if (!p) return false;
        b->data = p, b->cap = cap;
    }
    memcpy(b->data + b->size, data, n);
    b->size += n;
    b->data[b->size] = 0;
    return true;
}

typedef struct { SDL_IOStream *out; Sha256 sha; int64_t got; } Download;
static bool to_file(void *ctx, const void *data, size_t n) {
    Download *d = ctx;
    if (SDL_GetAtomicInt(&cancel)) return false;
    if (SDL_WriteIO(d->out, data, n) != n) return false;
    sha256_update(&d->sha, data, n);
    d->got += (int64_t)n;
    SDL_SetAtomicInt(&kb_done, (int)(d->got >> 10));
    return true;
}

// Is the download kept from an earlier attempt still the release's, whole and unchecked nothing? (Try again then
// installs it without asking GitHub or the network again.)
static bool part_intact(const Asset *a) {
    SDL_IOStream *in = SDL_IOFromFile(part, "rb");
    if (!in) return false;
    Sha256 s;
    sha256_init(&s);
    char buf[1 << 16];
    size_t n;
    int64_t size = 0;
    while ((n = SDL_ReadIO(in, buf, sizeof buf)) > 0) sha256_update(&s, buf, n), size += (int64_t)n;
    bool closed = SDL_CloseIO(in);
    char hex[65];
    sha256_hex(&s, hex);
    return closed && size == a->size && !strcmp(hex, a->digest + 7);
}

// ---- extracting into update/new/: the files to install, their paths relative to the game folder
typedef struct { char rel[512]; unsigned mode; } Item;
typedef struct {
    Item *items;
    int n, cap;
    char top[256];  // the archive's one top folder (NinjaGaiden2-arm64/), left out
    bool bad;
    char why[300];
} Extract;

static bool safe_rel(const char *rel) {
    if (!*rel || *rel == '/' || strchr(rel, ':') || strchr(rel, '\\') || strlen(rel) >= 500) return false;
    for (const char *p = rel; *p;) {
        size_t n = strcspn(p, "/");
        if (!n || (n == 1 && p[0] == '.') || (n == 2 && p[0] == '.' && p[1] == '.')) return false;
        p += n + (p[n] == '/');
    }
    return true;
}
static bool kept(const char *rel) {
    size_t n = strcspn(rel, "/");
    for (size_t i = 0; i < sizeof KEEP / sizeof *KEEP; i++)
        if (strlen(KEEP[i]) == n && !strncasecmp(rel, KEEP[i], n)) return true;
    return false;
}

static SDL_IOStream *on_entry(void *ctx, const char *name, bool dir, unsigned mode) {
    Extract *x = ctx;
    if (x->bad) return NULL;
    size_t tn = strcspn(name, "/");
    if (!name[tn]) {  // (a file at the top: not the layout of a release)
        if (dir) return NULL;
        snprintf(x->why, sizeof x->why, "unexpected archive layout (%s)", name);
        x->bad = true;
        return NULL;
    }
    if (!x->top[0]) snprintf(x->top, sizeof x->top, "%.*s", (int)tn, name);
    else if (strlen(x->top) != tn || strncmp(x->top, name, tn)) {
        snprintf(x->why, sizeof x->why, "unexpected archive layout (%s)", name);
        x->bad = true;
        return NULL;
    }
    char rel[1024];
    snprintf(rel, sizeof rel, "%s", name + tn + 1);
    size_t len = strlen(rel);
    while (len && rel[len - 1] == '/') rel[--len] = 0;
    if (!len) return NULL;
    if (!safe_rel(rel)) {
        snprintf(x->why, sizeof x->why, "unsafe path in the archive (%s)", name);
        x->bad = true;
        return NULL;
    }
    if (kept(rel)) return NULL;
    char p[2048];
    snprintf(p, sizeof p, "%supdate/new/%s", root, rel);
    if (dir) {
        SDL_CreateDirectory(p);
        return NULL;
    }
    if (x->n == x->cap) {
        Item *items = realloc(x->items, (x->cap = x->cap ? x->cap * 2 : 64) * sizeof *items);
        if (!items) { x->bad = true; snprintf(x->why, sizeof x->why, "out of memory"); return NULL; }
        x->items = items;
    }
    make_parent(p);
    SDL_IOStream *out = SDL_IOFromFile(p, "wb");
    if (!out) {
        snprintf(x->why, sizeof x->why, "can't write %s: %s", p, SDL_GetError());
        x->bad = true;
        return NULL;
    }
    Item *it = &x->items[x->n++];
    snprintf(it->rel, sizeof it->rel, "%s", rel);
    it->mode = mode;
    return out;
}

// Put the extracted files in place, each one it replaces kept in update/backup/; on a failure, all put back.
static bool install(const Extract *x, char *why, size_t why_size) {
    char src[2048], dst[2048], bak[2048];
    bool *moved = calloc(x->n ? x->n : 1, sizeof *moved), *placed = calloc(x->n ? x->n : 1, sizeof *placed);
    bool ok = moved && placed;
    for (int i = 0; ok && i < x->n; i++) {
        const char *rel = x->items[i].rel;
        snprintf(src, sizeof src, "%supdate/new/%s", root, rel);
        snprintf(dst, sizeof dst, "%s%s", root, rel);
        snprintf(bak, sizeof bak, "%supdate/backup/%s", root, rel);
        chmod(src, x->items[i].mode & 0777);
        if (exists(dst)) {
            if (!make_parent(bak) || !SDL_RenamePath(dst, bak)) {
                snprintf(why, why_size, "can't move %s aside: %s", dst, SDL_GetError());
                ok = false;
                break;
            }
            moved[i] = true;
        }
        if (!make_parent(dst) || !SDL_RenamePath(src, dst)) {
            snprintf(why, why_size, "can't write %s: %s", dst, SDL_GetError());
            ok = false;
            break;
        }
        placed[i] = true;
    }
    if (!ok && moved && placed) {
        ulog("[update] putting the old files back\n");
        for (int i = x->n; i-- > 0;) {
            snprintf(dst, sizeof dst, "%s%s", root, x->items[i].rel);
            snprintf(bak, sizeof bak, "%supdate/backup/%s", root, x->items[i].rel);
            if (placed[i]) SDL_RemovePath(dst);
            if (moved[i] && !SDL_RenamePath(bak, dst)) ulog("[update] can't put back %s: %s\n", dst, SDL_GetError());
        }
    }
    free(moved), free(placed);
    return ok;
}

static const Asset *pick_asset(const Release *r) {
    for (int i = 0; i < r->nassets; i++)
        if (!strcmp(r->assets[i].name, ASSET_NAME)) return &r->assets[i];
    return NULL;
}

// Only https: a release or a download over plain http could be swapped on the way. (http to this machine itself too,
// for a test release server: NG2_UPDATE_API.)
static bool secure_url(const char *u) {
    if (!strncasecmp(u, "https://", 8)) return true;
    const char *loop[] = {"http://127.0.0.1", "http://localhost"};
    for (size_t i = 0; i < sizeof loop / sizeof *loop; i++) {
        size_t n = strlen(loop[i]);
        if (!strncasecmp(u, loop[i], n) && (u[n] == ':' || u[n] == '/' || !u[n])) return true;
    }
    return false;
}

static int SDLCALL worker(void *arg) {
    (void)arg;
    no_launch = false;
    char p[1100], etag_path[1100];
    path(p, sizeof p, "update/latest.json");
    path(etag_path, sizeof etag_path, "update/latest.etag");
    char *etag = SDL_LoadFile(etag_path, NULL);
    bool cached = etag && *etag && exists(p), asked_again = false;
    const char *url = SDL_getenv("NG2_UPDATE_API");
    if (!url || !*url) url = LATEST_URL;
    if (!secure_url(url)) {
        SDL_free(etag);
        return quietly("the release address isn't https");
    }
    Buf body;
    HttpResult r;
    bool ok;
fetch:
    body = (Buf){0};
    ok = http_get(url, "application/vnd.github+json", cached ? etag : NULL, 5, to_buf, &body, &r);
    SDL_free(etag);
    etag = NULL;
    if (!ok) return quietly(r.error[0] ? r.error : "no answer");
    ulog("[update] %s: %d%s (rate limit: %ld left)\n", url, r.status, r.status == 304 ? " unchanged" : "",
         r.rate_remaining);
    if (r.status == 304) {  // (unchanged since the last check: the release saved then)
        size_t n;
        free(body.data);
        if (asked_again) return quietly("GitHub answered 304 to a plain request");  // (not to be trusted either)
        body.data = SDL_LoadFile(p, &n), body.size = n;
        if (!body.data) return quietly("the saved release is gone");
    } else if (r.status == 200) {
        SDL_SaveFile(p, body.data, body.size);
        SDL_SaveFile(etag_path, r.etag, strlen(r.etag));
    } else if (r.status == 403 || r.status == 429) {
        return quietly("GitHub's rate limit: next time");
    } else {
        char why[64];
        snprintf(why, sizeof why, "GitHub answered %d", r.status);
        return quietly(why);
    }
    Release rel;
    ok = json_release(body.data, body.size, &rel);
    if (r.status == 304) SDL_free(body.data); else free(body.data);
    if (!ok) return quietly("can't read the release");
    if (rel.draft || rel.prerelease) return quietly("the latest release is a draft or pre-release");
    int have[4], want[4];
    bool clean;
    if (!version(rel.tag, want, &clean) || !clean) return quietly("the latest release's tag is not a version");
    version(NG2_RELEASE, have, NULL);
    ulog("[update] this build %s, latest release %s\n", NG2_RELEASE, rel.tag);
    if (version_cmp(want, have) <= 0) return quietly("up to date");
    if (r.status == 304 && !asked_again) {
        // (the saved release says there is something to install, and it was read from the game folder, where anything
        // could have written it, its download's address and digest too: GitHub is asked for it again, whole, first)
        ulog("[update] the saved release is newer than this build: fetching it again before using it\n");
        cached = false, asked_again = true;
        goto fetch;
    }
    const Asset *a = pick_asset(&rel);
    if (!a) return quietly("no download for this system in the release");
    if (!secure_url(a->url)) return quietly("the release's download address isn't https: not installed");
    if (strncmp(a->digest, "sha256:", 7) || strlen(a->digest) != 7 + 64)
        return quietly("the release's download has no SHA-256 digest: not installed");
    if (a->size < (1 << 20) || a->size > ((int64_t)2 << 30)) return quietly("the release's download has an odd size");
    snprintf(latest, sizeof latest, "%s", rel.tag);

    if (SDL_GetAtomicInt(&cancel)) return quietly("skipped");
    if (ask) {
        set_state(ST_ASK);
        while (!SDL_GetAtomicInt(&answer)) SDL_Delay(20);
        if (SDL_GetAtomicInt(&answer) != 1) return quietly("not now");
    }

    // download (update/<asset>.part), checked
    snprintf(part, sizeof part, "%supdate/%s.part", root, a->name);
    if (part_ready && !strcmp(part_tag, latest) && part_intact(a)) {
        ulog("[update] the download from the last attempt is still the one: not downloaded again\n");
    } else {
        part_ready = false;
        set_state(ST_DOWNLOADING);
        SDL_SetAtomicInt(&kb_total, (int)(a->size >> 10));
        Download d = {SDL_IOFromFile(part, "wb")};
        if (!d.out) return failed("can't write %s: %s", part, SDL_GetError());
        sha256_init(&d.sha);
        ulog("[update] downloading %s (%lld bytes)\n", a->url, (long long)a->size);
        ok = http_get(a->url, "application/octet-stream", NULL, 15, to_file, &d, &r);
        if (!SDL_CloseIO(d.out)) ok = false;
        if (SDL_GetAtomicInt(&cancel)) { SDL_RemovePath(part); return quietly("download cancelled"); }
        if (!ok || r.status != 200) {
            SDL_RemovePath(part);
            return r.status && r.status != 200 ? failed("download: GitHub answered %d", r.status)
                                               : failed("download: %s", r.error[0] ? r.error : "no answer");
        }
        char hex[65];
        sha256_hex(&d.sha, hex);
        if (d.got != a->size || strcmp(hex, a->digest + 7)) {
            SDL_RemovePath(part);
            return failed("the download is damaged (%lld of %lld bytes, SHA-256 %.12s..., expected %.12s...)",
                          (long long)d.got, (long long)a->size, hex, a->digest + 7);
        }
        ulog("[update] download checked: %lld bytes, sha256 %s\n", (long long)d.got, hex);
    }
    part_ready = true;
    snprintf(part_tag, sizeof part_tag, "%s", latest);

    // install
    set_state(ST_INSTALLING);
    if (game_running()) {
        no_launch = true;
        return failed("Ninja Gaiden II is running: close it, then press Try again.");  // (the download is kept)
    }
    char newdir[1100];
    path(newdir, sizeof newdir, "update/new");
    rm_tree(newdir);
    SDL_CreateDirectory(newdir);
    Extract x = {0};
    char why[300] = "";
    ok = archive_extract(part, on_entry, &x, why, sizeof why);
    if (x.bad) ok = false, snprintf(why, sizeof why, "%s", x.why);
    bool complete = false, has_lib = false;
    for (int i = 0; i < x.n; i++) complete |= !strcmp(x.items[i].rel, GAME_EXE), has_lib |= !strcmp(x.items[i].rel, GAME_LIB);
    if (ok && !(complete && has_lib)) ok = false, snprintf(why, sizeof why, "the release has no %s or %s", GAME_EXE, GAME_LIB);
    if (ok) {
        ulog("[update] installing %d files\n", x.n);
        ok = install(&x, why, sizeof why);
    }
    free(x.items);
    rm_tree(newdir);
    SDL_RemovePath(part);
    if (!ok) return failed("%s", why);
    char bak[1100];
    path(bak, sizeof bak, "update/backup");
    rm_tree(bak);
    ulog("[update] updated to %s\n", latest);
    set_state(ST_DONE);
    return 0;
}

// ---- the window: 8x8 text (SDL's own), keyboard, mouse and controller
#define W 800
#define H 300
typedef struct { const char *label; int action; } Button;  // action: 1 update, 2 not now / cancel / skip, 3 continue,
                                                           // 4 check and install again, 5 update only (no game after)
static int sel;

static void text(SDL_Renderer *rd, float x, float y, const char *s, int scale) {
    SDL_SetRenderScale(rd, (float)scale, (float)scale);
    SDL_RenderDebugText(rd, x / scale, y / scale, s);
    SDL_SetRenderScale(rd, 1, 1);
}
static float wrap(SDL_Renderer *rd, float x, float y, const char *s, int cols) {  // (2x: 16 px a character)
    while (*s) {
        int n = (int)strlen(s);
        if (n > cols) {
            n = cols;
            while (n > 0 && s[n] != ' ') n--;
            if (!n) n = cols;
        }
        char line[256];
        snprintf(line, sizeof line, "%.*s", n, s);
        text(rd, x, y, line, 2);
        y += 24;
        s += n;
        while (*s == ' ') s++;
    }
    return y;
}

// (each as wide as its label needs, 200 at least: "Update & launch" doesn't fit 200)
static float button_w(const Button *b) {
    float w = 16.0f * (float)strlen(b->label) + 32;
    return w < 200 ? 200 : w;
}
static SDL_FRect button_rect(const Button *b, int i, int n) {
    float gap = n > 2 ? 16 : 24, total = (n - 1) * gap;
    for (int k = 0; k < n; k++) total += button_w(&b[k]);
    float x = (W - total) / 2;
    for (int k = 0; k < i; k++) x += button_w(&b[k]) + gap;
    return (SDL_FRect){x, H - 70, button_w(&b[i]), 44};
}

static int draw(SDL_Renderer *rd, int st, const Button *b, int nb) {
    SDL_SetRenderDrawColor(rd, 24, 26, 32, 255);
    SDL_RenderClear(rd);
    SDL_SetRenderDrawColor(rd, 240, 180, 60, 255);
    text(rd, 32, 28, "Ninja Gaiden II updater", 3);
    SDL_SetRenderDrawColor(rd, 230, 230, 235, 255);
    char msg[512];
    SDL_LockMutex(lock);
    switch (st) {
    case ST_CHECKING: snprintf(msg, sizeof msg, "Checking for updates..."); break;
    case ST_ASK:
        snprintf(msg, sizeof msg, "Version %s is available (this is %s). Update now? Your settings, saves, mods and "
                 "game files are kept.", latest, NG2_RELEASE);
        break;
    case ST_DOWNLOADING:
        snprintf(msg, sizeof msg, "Downloading %s...   %.1f / %.1f MB", latest, SDL_GetAtomicInt(&kb_done) / 1024.0,
                 SDL_GetAtomicInt(&kb_total) / 1024.0);
        break;
    case ST_INSTALLING: snprintf(msg, sizeof msg, "Installing %s...", latest); break;
    case ST_DONE:
        if (launch_game) snprintf(msg, sizeof msg, "Updated to %s. Starting the game...", latest);
        else snprintf(msg, sizeof msg, "Updated to %s.", latest);
        break;
    case ST_FAILED: snprintf(msg, sizeof msg, "The update was not installed: %s", failure); break;
    default: msg[0] = 0;
    }
    SDL_UnlockMutex(lock);
    wrap(rd, 32, 90, msg, (W - 64) / 16);
    if (st == ST_DOWNLOADING) {
        int total = SDL_GetAtomicInt(&kb_total);
        float f = total ? (float)SDL_GetAtomicInt(&kb_done) / total : 0;
        SDL_FRect bar = {32, 170, W - 64, 20}, fill = {32, 170, (W - 64) * (f > 1 ? 1 : f), 20};
        SDL_SetRenderDrawColor(rd, 60, 64, 76, 255);
        SDL_RenderFillRect(rd, &bar);
        SDL_SetRenderDrawColor(rd, 240, 180, 60, 255);
        SDL_RenderFillRect(rd, &fill);
    }
    for (int i = 0; i < nb; i++) {
        SDL_FRect r = button_rect(b, i, nb);
        if (i == sel) SDL_SetRenderDrawColor(rd, 240, 180, 60, 255);
        else SDL_SetRenderDrawColor(rd, 60, 64, 76, 255);
        SDL_RenderFillRect(rd, &r);
        if (i == sel) SDL_SetRenderDrawColor(rd, 24, 26, 32, 255);
        else SDL_SetRenderDrawColor(rd, 230, 230, 235, 255);
        text(rd, r.x + (r.w - 16 * strlen(b[i].label)) / 2, r.y + 14, b[i].label, 2);
    }
    SDL_RenderPresent(rd);
    return 0;
}

static int buttons(int st, Button *b) {
    switch (st) {
    case ST_CHECKING: b[0] = (Button){"Skip", 2}; return 1;
    case ST_ASK:
        if (!ask_launch) { b[0] = (Button){"Update", 1}, b[1] = (Button){"Not now", 2}; return 2; }
        b[0] = (Button){"Update & launch", 1}, b[1] = (Button){"Update only", 5}, b[2] = (Button){"Not now", 2};
        return 3;
    case ST_DOWNLOADING: b[0] = (Button){"Cancel", 2}; return 1;
    case ST_DONE:
        if (launch_game || !ask_launch) return 0;  // (it goes on by itself: to the game, or out with the flag)
        b[0] = (Button){"Close", 3};
        return 1;
    case ST_FAILED:
        b[0] = (Button){"Try again", 4};
        // (the game runs: not another one; or the player asked for no game)
        b[1] = no_launch || !launch_game ? (Button){"Close", 3} : (Button){"Start game", 3};
        return 2;
    default: return 0;
    }
}

// a button's action: 0 go on, 1 leave the window
static int act(int st, int action) {
    if (st == ST_ASK) {
        if (action == 5) launch_game = false, action = 1;  // (update only: the same install, no game after it)
        SDL_SetAtomicInt(&answer, action);
        return 0;
    }
    if (st == ST_DONE) return 1;
    if (st == ST_CHECKING && action == 2) return 1;  // (the check goes on unheard: its answer no longer matters)
    if (st == ST_DOWNLOADING && action == 2) { SDL_SetAtomicInt(&cancel, 1); return 0; }
    if (st == ST_FAILED && action == 4) return 0;  // (run_window runs the worker again)
    return st == ST_FAILED;
}

// The window's icon, built in (the path is relative to the repo, where build.sh compiles this)
__asm__(".pushsection .rodata\n.globl ng2_icon_png\nng2_icon_png:\n"
        ".incbin \"packaging/appimage/ng2.png\"\n"
        ".globl ng2_icon_png_end\nng2_icon_png_end:\n.popsection");
extern const unsigned char ng2_icon_png[], ng2_icon_png_end[];

static void set_window_icon(SDL_Window *win) {
    size_t n = (size_t)(ng2_icon_png_end - ng2_icon_png);
    SDL_Surface *s = SDL_LoadPNG_IO(SDL_IOFromConstMem(ng2_icon_png, n), true);
    if (s) SDL_SetWindowIcon(win, s);
    SDL_DestroySurface(s);
}

// The window, while the worker runs: false when the worker is left behind (skipped while checking)
static bool run_window(SDL_Thread *th) {
    SDL_Window *win = NULL;
    SDL_Renderer *rd = NULL;
    SDL_Thread *thread = th;
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD) &&
        SDL_CreateWindowAndRenderer("Ninja Gaiden II updater", W, H, SDL_WINDOW_HIDDEN, &win, &rd)) {
        SDL_SetRenderVSync(rd, 1);
        set_window_icon(win);
    }
    else
        ulog("[update] no window (%s)%s\n", SDL_GetError(), ask ? ": not asking" : "");
    if (!rd && ask) SDL_SetAtomicInt(&answer, 2);
    Uint64 start = SDL_GetTicks(), state_at = start;
    int last = -1;
    bool shown = false, left = false;
    for (;;) {
        int st = SDL_GetAtomicInt(&state);
        if (st != last) last = st, state_at = SDL_GetTicks(), sel = 0;
        if (st == ST_LAUNCH) break;
        // (after "Update only": Close)
        if (st == ST_DONE && (launch_game || !ask_launch) && SDL_GetTicks() - state_at > 1500) break;
        if (!rd) {
            if (st == ST_FAILED || st == ST_DONE) break;
            SDL_Delay(50);
            continue;
        }
        // shown when there is something to say: not for a quick "up to date"
        if (!shown && (st != ST_CHECKING || SDL_GetTicks() - start > 700)) SDL_ShowWindow(win), shown = true;
        Button b[3];
        int nb = buttons(st, b), action = 0;
        if (sel >= nb) sel = 0;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            int key = e.type == SDL_EVENT_KEY_DOWN ? (int)e.key.key : 0;
            int pad = e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN ? e.gbutton.button : -1;
            if (e.type == SDL_EVENT_GAMEPAD_ADDED) SDL_OpenGamepad(e.gdevice.which);
            if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED || key == SDLK_ESCAPE ||
                pad == SDL_GAMEPAD_BUTTON_EAST || pad == SDL_GAMEPAD_BUTTON_BACK) {
                action = nb ? b[nb - 1].action : 0;
                if (st == ST_FAILED) closed = true;  // closing is not "Start game": leave without starting it
            } else if (key == SDLK_LEFT || pad == SDL_GAMEPAD_BUTTON_DPAD_LEFT) {
                if (nb) sel = (sel + nb - 1) % nb;
            } else if (key == SDLK_RIGHT || key == SDLK_TAB || pad == SDL_GAMEPAD_BUTTON_DPAD_RIGHT) {
                if (nb) sel = (sel + 1) % nb;
            } else if (key == SDLK_RETURN || key == SDLK_SPACE || key == SDLK_KP_ENTER || pad == SDL_GAMEPAD_BUTTON_SOUTH ||
                       pad == SDL_GAMEPAD_BUTTON_START) {
                if (nb) action = b[sel].action;
            } else if (e.type == SDL_EVENT_MOUSE_MOTION || e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) {
                SDL_FPoint m = {e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.x : e.button.x,
                                e.type == SDL_EVENT_MOUSE_MOTION ? e.motion.y : e.button.y};
                for (int i = 0; i < nb; i++) {
                    SDL_FRect r = button_rect(b, i, nb);
                    if (SDL_PointInRectFloat(&m, &r)) {
                        sel = i;
                        if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN) action = b[i].action;
                    }
                }
            }
        }
        if (action == 4 && st == ST_FAILED && thread) {  // try again: another check and install, from here
            SDL_WaitThread(thread, NULL);
            no_launch = false, closed = false;
            launch_game = ask_launch;  // (the question comes again: "Update only" was the last answer's, not this one's)
            SDL_SetAtomicInt(&answer, 0), SDL_SetAtomicInt(&cancel, 0);
            set_state(ST_CHECKING);
            thread = SDL_CreateThread(worker, "update", NULL);
            if (!thread) break;
            continue;
        }
        if (action && act(st, action)) {
            left = st == ST_CHECKING;
            break;
        }
        if (shown) draw(rd, st, b, nb);
        else SDL_Delay(16);
    }
    if (rd) SDL_DestroyRenderer(rd);
    if (win) SDL_DestroyWindow(win);
    SDL_Quit();
    if (left) {  // (it stops before downloading anything)
        SDL_SetAtomicInt(&cancel, 1), SDL_SetAtomicInt(&answer, 2);
        if (thread) SDL_DetachThread(thread);
        return false;
    }
    if (SDL_GetAtomicInt(&state) == ST_ASK) SDL_SetAtomicInt(&answer, 2);
    if (thread) SDL_WaitThread(thread, NULL);
    return true;
}

// ---- starting the game, with the arguments given here (the updater's own left out)
static int launch(int argc, char **argv) {
    char exe[1100];
    path(exe, sizeof exe, START_SCRIPT);
    ulog("[update] starting %s\n", exe);
    SDL_LockMutex(lock);
    if (logf) SDL_CloseIO(logf), logf = NULL;
    SDL_UnlockMutex(lock);
    char **args = calloc((size_t)argc + 2, sizeof *args);
    if (!args) return 1;
    args[0] = exe;
    for (int i = 0; i < argc; i++) args[i + 1] = argv[i];
    execv(exe, args);  // (the same process: Steam sees the game as what it started)
    fprintf(stderr, "can't start %s: %s\n", exe, strerror(errno));
    return 1;
}

int main(int argc, char **argv) {
    char **pass = calloc((size_t)argc + 1, sizeof *pass);
    int npass = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--update-force")) force = true;
        else if (!strcmp(argv[i], "--update-auto")) ask = false;
        else if (!strcmp(argv[i], "--update-no-launch")) launch_game = false;
        else pass[npass++] = argv[i];
    }
    ask_launch = launch_game;
    lock = SDL_CreateMutex();
    const char *base = SDL_GetBasePath();
    if (!base) return 1;
    snprintf(root, sizeof root, "%s", base);
    char p[1100];
    path(p, sizeof p, "update");
    SDL_CreateDirectory(p);
    path(p, sizeof p, "update/updater.log");
    logf = SDL_IOFromFile(p, "w");
    ulog("[update] Ninja Gaiden II updater %s in %s\n", NG2_RELEASE, root);
    // leftovers of an update that was interrupted
    path(p, sizeof p, "update/backup");
    rm_tree(p);
    path(p, sizeof p, "update/new");
    rm_tree(p);

    path(p, sizeof p, GAME_EXE);
    if (!exists(p)) {
        ulog("[update] %s is not here\n", p);
        char msg[1300];
        snprintf(msg, sizeof msg, "%s was not found: the updater belongs in the game folder, next to it.", p);
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Ninja Gaiden II updater", msg, NULL);
        return 1;
    }
    int have[4];
    bool clean;
    if ((!version(NG2_RELEASE, have, &clean) || !clean) && !force) {
        ulog("[update] %s is a development build: not updated (--update-force)\n", NG2_RELEASE);
    } else {
        SDL_Thread *th = SDL_CreateThread(worker, "update", NULL);
        if (th) run_window(th);
    }
    return launch_game && !no_launch && !closed ? launch(npass, pass) : 0;
}
